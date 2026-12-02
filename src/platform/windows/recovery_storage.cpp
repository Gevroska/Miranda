/**
 * @file src/platform/windows/recovery_storage.cpp
 * @brief Inspection and fresh provisioning of protected machine recovery storage.
 */
// header include
#include "recovery_storage.h"

// standard includes
#include <algorithm>
#include <bit>
#include <cstddef>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

// platform includes
// clang-format off
#include <WinSock2.h>
#include <Windows.h>
#include <aclapi.h>
#include <knownfolders.h>
#include <sddl.h>
#include <shlobj.h>
#include <winternl.h>
// clang-format on

// local includes
#include "src/utility.h"

// These registry declarations are absent from the pinned MinGW user-mode headers.
extern "C" {
  NTSTATUS NTAPI NtCreateKey(PHANDLE key, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes, ULONG title_index, PUNICODE_STRING key_class, ULONG options, PULONG disposition);
  NTSTATUS NTAPI NtOpenKeyEx(PHANDLE key, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes, ULONG options);
  NTSTATUS NTAPI NtQueryKey(HANDLE key, int information_class, PVOID information, ULONG length, PULONG returned);
}

namespace platf::recovery_storage {
  namespace {
    // Win32 uses the same opaque pointer types for both read-only and mutating calls.
    using registry_handle_t = std::unique_ptr<std::remove_pointer_t<HKEY>, util::Destroy<HKEY, LSTATUS, &RegCloseKey>>;
    using file_handle_t = std::unique_ptr<void, util::Destroy<HANDLE, BOOL, &CloseHandle>>;
    using local_ptr_t = std::unique_ptr<void, util::Destroy<HLOCAL, HLOCAL, &LocalFree>>;
    using known_path_t = util::safe_ptr<void, &CoTaskMemFree>;
    template<class T>
    using result_t = std::expected<T, error_e>;
    using startup_layout_t = result_t<std::optional<provisioned_leaf_t>>;
    using provision_t = std::expected<provision_result_t, provision_error_e>;

    constexpr wchar_t machine_key[] = L"\\REGISTRY\\MACHINE";
    constexpr wchar_t product_name[] = L"Miranda";
    constexpr wchar_t recovery_name[] = L"DisplayRecovery";
    constexpr wchar_t manifest_name[] = L"Manifest";
    constexpr wchar_t journal_name[] = L"owned.state";
    constexpr REGSAM registry_access = KEY_WOW64_64KEY | KEY_QUERY_VALUE | READ_CONTROL;
    constexpr std::size_t max_path = 2048;
    constexpr std::size_t max_directories = 24;
    constexpr std::size_t manifest_size = 64;
    constexpr std::array<std::uint8_t, 16> manifest_family {'M', 'i', 'r', 'a', 'n', 'd', 'a', 'R', 'e', 'c', 'o', 'v', 'e', 'r', 'y', 0};
    constexpr std::array<std::uint8_t, 4> manifest_version {1, 0, 1, 0};
    constexpr int key_name_information = 3;  ///< KeyNameInformation in KEY_INFORMATION_CLASS.
    constexpr auto security_information = OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;

    enum class policy_e {
      windows_ancestor,
      windows_program_data,
      product
    };

    struct inputs_t {
#ifdef SUNSHINE_TESTS
      std::optional<test::roots_t> fixture;
#endif
    };

    bool same_name(std::wstring_view left, std::wstring_view right) {
      return left.size() == right.size() && CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
    }

    bool safe_component(std::wstring_view name) {
      return !name.empty() && name.back() != L'.' && name.back() != L' ' &&
             std::ranges::none_of(name, [](wchar_t c) {
               return c < L' ' || std::wstring_view {L"\\/:*?\"<>|"}.find(c) != std::wstring_view::npos;
             });
    }

    bool nonzero(const std::array<std::uint8_t, 16> &bytes) {
      return std::ranges::any_of(bytes, [](std::uint8_t byte) {
        return byte != 0;
      });
    }

    bool valid_mode(mode_e mode) {
      return mode == mode_e::native_only || mode == mode_e::recovery_managed;
    }

    bool compatible_journal_attributes(DWORD attributes) {
      // The state replacement writer refuses both attributes. Directories can pass them to new children.
      return !(attributes & (FILE_ATTRIBUTE_COMPRESSED | FILE_ATTRIBUTE_ENCRYPTED));
    }

    std::array<std::uint8_t, manifest_size> encode_manifest(const installation_t &manifest) {
      std::array<std::uint8_t, manifest_size> bytes {};
      std::ranges::copy(manifest_family, bytes.begin());
      std::ranges::copy(manifest_version, bytes.begin() + 16);
      bytes[20] = static_cast<std::uint8_t>(manifest.mode);
      std::ranges::copy(manifest.deployment_id, bytes.begin() + 24);
      for (std::size_t index = 0; index < 8; ++index) {
        bytes[40 + index] = static_cast<std::uint8_t>(manifest.directory.volume_serial >> (index * 8));
      }
      std::ranges::copy(manifest.directory.file_id, bytes.begin() + 48);
      return bytes;
    }

    result_t<installation_t> read_manifest(HKEY key) {
      // Bytes 0-15 family, 16-17 schema LE, 18-19 policy LE, 20 mode, 21-23 reserved,
      // 24-39 deployment UUID, 40-47 volume serial LE, 48-63 opaque FileIdInfo identifier.
      std::array<std::uint8_t, manifest_size> bytes {};
      DWORD length = bytes.size();
      DWORD type {};
      const auto status = RegQueryValueExW(key, manifest_name, nullptr, &type, bytes.data(), &length);
      if (status == ERROR_FILE_NOT_FOUND) {
        return std::unexpected(error_e::incomplete);
      }
      if (status == ERROR_MORE_DATA || (status == ERROR_SUCCESS && (type != REG_BINARY || length != bytes.size()))) {
        return std::unexpected(error_e::unsafe);
      }
      if (status != ERROR_SUCCESS) {
        return std::unexpected(error_e::unreadable);
      }
      if (!std::equal(manifest_family.begin(), manifest_family.end(), bytes.begin()) || !std::equal(manifest_version.begin(), manifest_version.end(), bytes.begin() + 16) || bytes[21] || bytes[22] || bytes[23]) {
        return std::unexpected(error_e::unsafe);
      }

      installation_t manifest {};
      manifest.mode = static_cast<mode_e>(bytes[20]);
      std::copy_n(bytes.begin() + 24, manifest.deployment_id.size(), manifest.deployment_id.begin());
      for (std::size_t index = 0; index < 8; ++index) {
        manifest.directory.volume_serial |= static_cast<std::uint64_t>(bytes[40 + index]) << (index * 8);
      }
      std::copy_n(bytes.begin() + 48, manifest.directory.file_id.size(), manifest.directory.file_id.begin());
      if (!valid_mode(manifest.mode) || !nonzero(manifest.deployment_id) || !nonzero(manifest.directory.file_id)) {
        return std::unexpected(error_e::unsafe);
      }
      return manifest;
    }

    struct security_snapshot_t {
      SECURITY_DESCRIPTOR_CONTROL control {};
      std::vector<BYTE> owner;
      std::vector<BYTE> dacl;
      bool operator==(const security_snapshot_t &) const = default;
    };

    DWORD permitted_ancestor_rights(PSID trustee, bool registry, bool program_data_default, BYTE ace_flags) {
      constexpr DWORD directory_read = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
      constexpr DWORD sibling_creation = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
      // Default ProgramData grants 0x116 to Builtin Users. On NTFS, a held present child
      // keeps its parent nonempty (reparse insertion requires an empty directory), and
      // changing case sensitivity requires delete-child in addition to these bits.
      constexpr DWORD program_data_users = sibling_creation | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES;
      static_assert(program_data_users == 0x116);
      if (IsWellKnownSid(trustee, WinCreatorOwnerSid) && (ace_flags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE))) {
        // This placeholder is substituted on inheritance; it grants no other principal
        // access to the current object. Every product descendant has a protected DACL.
        return registry ? KEY_ALL_ACCESS : FILE_ALL_ACCESS;
      }
      if (registry) {
        return KEY_READ;
      }
      if (program_data_default && IsWellKnownSid(trustee, WinBuiltinUsersSid)) {
        return directory_read | program_data_users;
      }
      return directory_read | sibling_creation;
    }

    result_t<security_snapshot_t> observe_security(HANDLE handle, SE_OBJECT_TYPE kind, policy_e policy, PSID fixture_owner) {
      const bool registry = kind == SE_REGISTRY_KEY;
      const bool product = policy == policy_e::product;
      PSID owner {};
      PACL dacl {};
      PSECURITY_DESCRIPTOR raw {};
      const auto status = GetSecurityInfo(handle, kind, security_information, &owner, nullptr, &dacl, nullptr, &raw);
      const local_ptr_t descriptor {raw};
      if (status != ERROR_SUCCESS || !descriptor) {
        return std::unexpected(error_e::unreadable);
      }

      SECURITY_DESCRIPTOR_CONTROL control {};
      DWORD revision {};
      ACL_SIZE_INFORMATION acl_size {};
      if (!IsValidSecurityDescriptor(raw) || !GetSecurityDescriptorControl(raw, &control, &revision) || !(control & SE_DACL_PRESENT) || !owner || !IsValidSid(owner) || !dacl || !IsValidAcl(dacl) || !GetAclInformation(dacl, &acl_size, sizeof(acl_size), AclSizeInformation)) {
        return std::unexpected(error_e::unsafe);
      }

      // Canonical Windows Modules Installer service SID; arbitrary service SIDs are untrusted.
      static const local_ptr_t servicing_sid {[] {
        PSID sid {};
        ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464", &sid);
        return sid;
      }()};
      const auto system_principal = [fixture_owner](PSID sid) {
        return fixture_owner ? EqualSid(sid, fixture_owner) : IsWellKnownSid(sid, WinLocalSystemSid);
      };
      const auto administrators = [](PSID sid) {
        return IsWellKnownSid(sid, WinBuiltinAdministratorsSid);
      };
      const auto servicing = [&](PSID sid) {
        return !product && servicing_sid && EqualSid(sid, servicing_sid.get());
      };
      if ((!system_principal(owner) && !administrators(owner) && !servicing(owner)) || (product && (!(control & SE_DACL_PROTECTED) || dacl->AclRevision != ACL_REVISION || acl_size.AceCount != 2))) {
        return std::unexpected(error_e::unsafe);
      }

      const bool program_data_default = policy == policy_e::windows_program_data &&
                                        system_principal(owner) && (control & SE_DACL_PROTECTED);
      const DWORD all_rights = registry ? KEY_ALL_ACCESS : FILE_ALL_ACCESS;
      GENERIC_MAPPING generic = registry ?
                                  GENERIC_MAPPING {KEY_READ, KEY_WRITE, KEY_EXECUTE, KEY_ALL_ACCESS} :
                                  GENERIC_MAPPING {FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
      constexpr auto inheritance_flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | NO_PROPAGATE_INHERIT_ACE | INHERIT_ONLY_ACE | INHERITED_ACE;
      // The access-allowed and access-denied ACEs have the same mask/SID layout.
      constexpr auto sid_offset = offsetof(ACCESS_ALLOWED_ACE, SidStart);
      bool product_system {};
      bool product_administrators {};
      for (DWORD index = 0; index < acl_size.AceCount; ++index) {
        void *raw_ace {};
        if (!GetAce(dacl, index, &raw_ace)) {
          return std::unexpected(error_e::unsafe);
        }
        const auto *ace = static_cast<ACCESS_ALLOWED_ACE *>(raw_ace);
        const auto header = ace->Header;
        if ((header.AceType != ACCESS_ALLOWED_ACE_TYPE && header.AceType != ACCESS_DENIED_ACE_TYPE) || (header.AceFlags & ~inheritance_flags) || header.AceSize < sid_offset + GetSidLengthRequired(0)) {
          return std::unexpected(error_e::unsafe);
        }
        auto *sid = reinterpret_cast<SID *>(&static_cast<ACCESS_ALLOWED_ACE *>(raw_ace)->SidStart);
        if (header.AceSize != sid_offset + GetSidLengthRequired(sid->SubAuthorityCount) || !IsValidSid(sid)) {
          return std::unexpected(error_e::unsafe);
        }
        DWORD rights = ace->Mask;
        MapGenericMask(&rights, &generic);
        if (rights & ~all_rights) {
          return std::unexpected(error_e::unsafe);
        }

        if (product) {
          if (header.AceType != ACCESS_ALLOWED_ACE_TYPE || header.AceFlags || rights != all_rights) {
            return std::unexpected(error_e::unsafe);
          }
          product_system |= system_principal(sid);
          product_administrators |= administrators(sid);
        } else if (header.AceType == ACCESS_ALLOWED_ACE_TYPE && !(header.AceFlags & INHERIT_ONLY_ACE) && !system_principal(sid) && !administrators(sid) && !servicing(sid) && (rights & ~permitted_ancestor_rights(sid, registry, program_data_default, header.AceFlags))) {
          // Ignore denies for the purpose of giving credit to fewer rights. The allowed mask
          // must exclude substitution even if every deny is ineffective for a particular token.
          return std::unexpected(error_e::unsafe);
        }
      }
      if (product && (!product_system || !product_administrators)) {
        return std::unexpected(error_e::unsafe);
      }

      const auto *owner_bytes = static_cast<const BYTE *>(owner);
      const auto *dacl_bytes = reinterpret_cast<const BYTE *>(dacl);
      return security_snapshot_t {control, {owner_bytes, owner_bytes + GetLengthSid(owner)}, {dacl_bytes, dacl_bytes + acl_size.AclBytesInUse}};
    }

    result_t<std::wstring> registry_name(HKEY key) {
      // KEY_NAME_INFORMATION has a byte length followed by UTF-16 without a terminator.
      struct {
        ULONG length;
        wchar_t name[max_path];
      } information {};

      ULONG returned {};
      if (NtQueryKey(key, key_name_information, &information, sizeof(information), &returned) < 0 || returned < offsetof(decltype(information), name) || information.length % sizeof(wchar_t) || information.length == 0 || information.length > sizeof(information.name) || information.length > returned - offsetof(decltype(information), name)) {
        return std::unexpected(error_e::unreadable);
      }
      return std::wstring {information.name, information.length / sizeof(wchar_t)};
    }

    result_t<registry_handle_t> open_registry_anchor(const inputs_t &inputs) {
#ifdef SUNSHINE_TESTS
      if (inputs.fixture) {
        HKEY key {};
        const auto &name = inputs.fixture->registry_anchor;
        if (!safe_component(name) || name.size() > 255) {
          return std::unexpected(error_e::unsafe);
        }
        if (RegOpenKeyExW(HKEY_CURRENT_USER, name.c_str(), REG_OPTION_OPEN_LINK, registry_access, &key) != ERROR_SUCCESS) {
          return std::unexpected(error_e::unreadable);
        }
        return registry_handle_t {key};
      }
#endif
#ifdef _WIN64
      // Open the native machine root to get a real handle and bypass predefined-key overrides.
      // Native 64-bit callers cannot be redirected by UAC registry virtualization.
      HANDLE key {};
      UNICODE_STRING name {};
      RtlInitUnicodeString(&name, machine_key);
      OBJECT_ATTRIBUTES attributes {};
      InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, nullptr, nullptr);
      if (NtOpenKeyEx(&key, registry_access, &attributes, REG_OPTION_OPEN_LINK) >= 0) {
        return registry_handle_t {static_cast<HKEY>(key)};
      }
#endif
      return std::unexpected(error_e::unreadable);
    }

    struct registry_snapshot_t {
      std::uint64_t last_write {};
      security_snapshot_t security;
      bool operator==(const registry_snapshot_t &) const = default;
    };

    struct registry_key_t {
      registry_handle_t handle;
      std::wstring name;
      policy_e policy;
      registry_snapshot_t snapshot;
    };

    result_t<registry_snapshot_t> observe_key(const registry_key_t &key, PSID fixture_owner) {
      const auto name = registry_name(key.handle.get());
      if (!name) {
        return std::unexpected(name.error());
      }
      if (!same_name(*name, key.name)) {
        return std::unexpected(error_e::unsafe);
      }

      // A link opened with OPEN_LINK has only SymbolicLinkValue and has no subkeys.
      // An uninitialized link cannot supply the required descendants or terminal manifest.
      const auto link = RegQueryValueExW(key.handle.get(), L"SymbolicLinkValue", nullptr, nullptr, nullptr, nullptr);
      if (link != ERROR_FILE_NOT_FOUND) {
        return std::unexpected(link == ERROR_SUCCESS ? error_e::unsafe : error_e::unreadable);
      }
      auto security = observe_security(key.handle.get(), SE_REGISTRY_KEY, key.policy, fixture_owner);
      if (!security) {
        return std::unexpected(security.error());
      }
      FILETIME last_write {};
      if (RegQueryInfoKeyW(key.handle.get(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &last_write) != ERROR_SUCCESS) {
        return std::unexpected(error_e::unreadable);
      }
      return registry_snapshot_t {(static_cast<std::uint64_t>(last_write.dwHighDateTime) << 32) | last_write.dwLowDateTime, std::move(*security)};
    }

    result_t<std::vector<registry_key_t>> open_registry(const inputs_t &inputs, PSID fixture_owner, bool ancestors_only = false) {
      auto anchor = open_registry_anchor(inputs);
      if (!anchor) {
        return std::unexpected(anchor.error());
      }
      std::wstring name {machine_key};
#ifdef SUNSHINE_TESTS
      if (inputs.fixture) {
        auto fixture_name = registry_name(anchor->get());
        if (!fixture_name) {
          return std::unexpected(fixture_name.error());
        }
        name = std::move(*fixture_name);
      }
#endif
      std::vector<registry_key_t> keys;
      keys.reserve(4);
      keys.push_back({std::move(*anchor), std::move(name), policy_e::windows_ancestor, {}});
      constexpr std::array children {L"SOFTWARE", product_name, recovery_name};
      const auto count = ancestors_only ? 1 : children.size();
      for (std::size_t index = 0; index < count; ++index) {
        const auto *child = children[index];
        auto &parent = keys.back();
        auto snapshot = observe_key(parent, fixture_owner);
        if (!snapshot) {
          return std::unexpected(snapshot.error());
        }
        parent.snapshot = std::move(*snapshot);

        HKEY key {};
        const auto access = ancestors_only ? registry_access | KEY_CREATE_SUB_KEY : registry_access;
        const auto status = RegOpenKeyExW(parent.handle.get(), child, REG_OPTION_OPEN_LINK, access, &key);
        if (status != ERROR_SUCCESS) {
          if (status == ERROR_FILE_NOT_FOUND) {
            return std::unexpected(keys.size() == 2 ? error_e::no_install_record : error_e::incomplete);
          }
          return std::unexpected(error_e::unreadable);
        }
        const auto policy = keys.size() == 1 ? policy_e::windows_ancestor : policy_e::product;
        keys.push_back({registry_handle_t {key}, parent.name + L'\\' + child, policy, {}});
      }
      auto snapshot = observe_key(keys.back(), fixture_owner);
      if (!snapshot) {
        return std::unexpected(snapshot.error());
      }
      keys.back().snapshot = std::move(*snapshot);
      return keys;
    }

    result_t<std::filesystem::path> program_data_path(const inputs_t &inputs) {
#ifdef SUNSHINE_TESTS
      if (inputs.fixture) {
        return inputs.fixture->program_data;
      }
#endif
      PWSTR path {};
      const auto status = SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DONT_VERIFY, nullptr, &path);
      const known_path_t owned_path {path};
      if (FAILED(status) || !owned_path) {
        return std::unexpected(error_e::unreadable);
      }
      return std::filesystem::path {static_cast<const wchar_t *>(owned_path.get())};
    }

    result_t<std::vector<std::wstring>> directory_names(const std::filesystem::path &program_data) {
      const auto &path = program_data.native();
      if (path.size() < 4 || path.size() > max_path - 80 || !((L'A' <= path[0] && path[0] <= L'Z') || (L'a' <= path[0] && path[0] <= L'z')) || path[1] != L':' || path[2] != L'\\') {
        return std::unexpected(error_e::unsafe);
      }
      std::vector<std::wstring> names {path.substr(0, 3)};
      for (std::size_t start = 3; start <= path.size();) {
        const auto end = path.find(L'\\', start);
        const auto part = std::wstring_view {path}.substr(start, end == path.npos ? path.size() - start : end - start);
        if (!safe_component(part) || part.size() > 255 || names.size() >= max_directories - 2) {
          return std::unexpected(error_e::unsafe);
        }
        names.emplace_back(part);
        if (end == path.npos) {
          break;
        }
        start = end + 1;
      }
      names.emplace_back(product_name);
      names.emplace_back(recovery_name);
      return names;
    }

    struct directory_snapshot_t {
      directory_id_t id;
      DWORD attributes {};
      std::optional<security_snapshot_t> security;
      bool operator==(const directory_snapshot_t &) const = default;
    };

    struct directory_t {
      file_handle_t handle;
      std::wstring dos_path;
      std::wstring volume_path;
      std::optional<policy_e> policy;  ///< Omitted only for ancestors outside a private test fixture.
      directory_snapshot_t snapshot;
    };

    result_t<void> check_final_path(HANDLE handle, DWORD volume_mode, const std::wstring &expected) {
      std::array<wchar_t, max_path> path {};
      const auto length = GetFinalPathNameByHandleW(handle, path.data(), path.size(), FILE_NAME_NORMALIZED | volume_mode);
      if (!length || length >= path.size()) {
        return std::unexpected(error_e::unreadable);
      }
      if (!same_name(std::wstring_view {path.data(), length}, expected)) {
        return std::unexpected(error_e::unsafe);
      }
      return {};
    }

    result_t<directory_snapshot_t> observe_directory(const directory_t &directory, PSID fixture_owner) {
      const auto handle = directory.handle.get();
      FILE_ATTRIBUTE_TAG_INFO tags {};
      FILE_CASE_SENSITIVE_INFORMATION case_info {};
      FILE_ID_INFO id {};
      if (GetFileType(handle) != FILE_TYPE_DISK) {
        return std::unexpected(error_e::unsafe);
      }
      if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tags, sizeof(tags))) {
        return std::unexpected(error_e::unreadable);
      }
      if (!(tags.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (tags.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || tags.ReparseTag) {
        return std::unexpected(error_e::unsafe);
      }
      if (!GetFileInformationByHandleEx(handle, FileCaseSensitiveInfo, &case_info, sizeof(case_info)) || !GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id))) {
        return std::unexpected(error_e::unreadable);
      }
      if (case_info.Flags) {
        return std::unexpected(error_e::unsafe);
      }
      for (const auto mode : {VOLUME_NAME_DOS, VOLUME_NAME_GUID}) {
        const auto &expected = mode == VOLUME_NAME_DOS ? directory.dos_path : directory.volume_path;
        if (auto path = check_final_path(handle, mode, expected); !path) {
          return std::unexpected(path.error());
        }
      }

      directory_snapshot_t snapshot {};
      snapshot.attributes = tags.FileAttributes;
      snapshot.id.volume_serial = id.VolumeSerialNumber;
      std::ranges::copy(id.FileId.Identifier, snapshot.id.file_id.begin());
      if (!nonzero(snapshot.id.file_id)) {
        return std::unexpected(error_e::unsafe);
      }
      if (directory.policy) {
        auto security = observe_security(handle, SE_FILE_OBJECT, *directory.policy, fixture_owner);
        if (!security) {
          return std::unexpected(security.error());
        }
        snapshot.security = std::move(*security);
      }
      return snapshot;
    }

    result_t<std::vector<directory_t>> open_directories(const inputs_t &inputs, const std::filesystem::path &program_data, PSID fixture_owner, bool ancestors_only = false) {
      const auto names = directory_names(program_data);
      if (!names) {
        return std::unexpected(names.error());
      }
      const auto &drive = names->front();
      if (GetDriveTypeW(drive.c_str()) != DRIVE_FIXED) {
        return std::unexpected(error_e::unsafe);
      }
      std::array<wchar_t, 50> volume {};
      if (!GetVolumeNameForVolumeMountPointW(drive.c_str(), volume.data(), volume.size())) {
        return std::unexpected(error_e::unreadable);
      }
      const std::wstring_view volume_name {volume.data()};
      if (volume_name.size() != 49 || !volume_name.starts_with(L"\\\\?\\Volume{") || !volume_name.ends_with(L"}\\")) {
        return std::unexpected(error_e::unsafe);
      }
      std::wstring dos_path = L"\\\\?\\" + drive;
      std::wstring volume_path {volume_name};
      const auto program_data_index = names->size() - 3;
      const auto count = ancestors_only ? program_data_index + 1 : names->size();
      std::vector<directory_t> directories;
      directories.reserve(names->size());
      for (std::size_t index = 0; index < count; ++index) {
        if (index != 0) {
          const auto separator = index == 1 ? L"" : L"\\";
          dos_path += separator + (*names)[index];
          volume_path += separator + (*names)[index];
        }
        const auto handle = CreateFileW(dos_path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
          const auto error = GetLastError();
          return std::unexpected(error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? error_e::incomplete : error_e::unreadable);
        }
        std::optional policy {policy_e::windows_ancestor};
        if (index == program_data_index) {
          policy = policy_e::windows_program_data;
        } else if (index > program_data_index) {
          policy = policy_e::product;
        }
#ifdef SUNSHINE_TESTS
        if (inputs.fixture && index < program_data_index) {
          policy.reset();
        }
#endif
        directory_t directory {file_handle_t {handle}, dos_path, volume_path, policy, {}};
        if (index == 0) {
          std::array<wchar_t, 16> filesystem {};
          if (!GetVolumeInformationByHandleW(handle, nullptr, 0, nullptr, nullptr, nullptr, filesystem.data(), filesystem.size())) {
            return std::unexpected(error_e::unreadable);
          }
          if (std::wstring_view {filesystem.data()} != L"NTFS") {
            return std::unexpected(error_e::unsafe);
          }
        }
        auto snapshot = observe_directory(directory, fixture_owner);
        if (!snapshot) {
          return std::unexpected(snapshot.error());
        }
        if (index != 0 && snapshot->id.volume_serial != directories.front().snapshot.id.volume_serial) {
          return std::unexpected(error_e::unsafe);
        }
        directory.snapshot = std::move(*snapshot);
        directories.push_back(std::move(directory));
      }
      return directories;
    }

    bool directory_chains_match(const std::vector<directory_t> &retained, const std::vector<directory_t> &fresh, PSID fixture_owner) {
      return std::ranges::equal(retained, fresh, [&](const directory_t &directory, const directory_t &new_directory) {
        const auto snapshot = observe_directory(directory, fixture_owner);
        return snapshot && *snapshot == directory.snapshot && new_directory.snapshot == directory.snapshot && directory.dos_path == new_directory.dos_path && directory.volume_path == new_directory.volume_path;
      });
    }

    struct leaf_snapshot_t {
      file_id_t id;
      LONGLONG change_time;
      LONGLONG size;
      DWORD attributes;
      security_snapshot_t security;
      bool operator==(const leaf_snapshot_t &) const = default;
    };

    result_t<file_handle_t> open_leaf(const directory_t &directory) {
      const auto path = directory.volume_path + L'\\' + journal_name;
      // FILE_READ_DATA makes NTFS enforce sharing for this open even though we only query metadata.
      const auto handle = CreateFileW(path.c_str(), FILE_READ_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
      if (handle == INVALID_HANDLE_VALUE) {
        return std::unexpected(GetLastError() == ERROR_FILE_NOT_FOUND ? error_e::incomplete : error_e::unreadable);
      }
      return file_handle_t {handle};
    }

    result_t<leaf_snapshot_t> observe_leaf(HANDLE handle, const directory_t &directory, PSID fixture_owner) {
      FILE_BASIC_INFO before {}, after {};
      FILE_ATTRIBUTE_TAG_INFO tags {};
      FILE_STANDARD_INFO standard {};
      FILE_ID_INFO native_id {};
      SetLastError(ERROR_SUCCESS);
      const auto type = GetFileType(handle);
      if (type == FILE_TYPE_UNKNOWN && GetLastError() != ERROR_SUCCESS) {
        return std::unexpected(error_e::unreadable);
      }
      if (type != FILE_TYPE_DISK) {
        return std::unexpected(error_e::unsafe);
      }
      if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &before, sizeof(before)) || !GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tags, sizeof(tags)) || !GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard)) || !GetFileInformationByHandleEx(handle, FileIdInfo, &native_id, sizeof(native_id))) {
        return std::unexpected(error_e::unreadable);
      }
      constexpr auto nonregular = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE;
      file_id_t id {native_id.VolumeSerialNumber};
      std::ranges::copy(native_id.FileId.Identifier, id.file_id.begin());
      if ((tags.FileAttributes & nonregular) || tags.ReparseTag || standard.Directory || standard.DeletePending || standard.NumberOfLinks != 1 || id.volume_serial != directory.snapshot.id.volume_serial || !nonzero(id.file_id)) {
        return std::unexpected(error_e::unsafe);
      }
      for (const auto mode : {VOLUME_NAME_DOS, VOLUME_NAME_GUID}) {
        const auto &parent = mode == VOLUME_NAME_DOS ? directory.dos_path : directory.volume_path;
        if (const auto path = check_final_path(handle, mode, parent + L'\\' + journal_name); !path) {
          return std::unexpected(path.error());
        }
      }
      auto security = observe_security(handle, SE_FILE_OBJECT, policy_e::product, fixture_owner);
      if (!security) {
        return std::unexpected(security.error());
      }
      if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &after, sizeof(after))) {
        return std::unexpected(error_e::unreadable);
      }
      if (before.ChangeTime.QuadPart != after.ChangeTime.QuadPart || before.FileAttributes != tags.FileAttributes || after.FileAttributes != tags.FileAttributes) {
        return std::unexpected(error_e::changed);
      }
      return leaf_snapshot_t {id, after.ChangeTime.QuadPart, standard.EndOfFile.QuadPart, tags.FileAttributes, std::move(*security)};
    }

    result_t<local_ptr_t> fixture_owner(const inputs_t &inputs) {
#ifdef SUNSHINE_TESTS
      if (inputs.fixture && !inputs.fixture->fixture_owner_sid.empty()) {
        PSID owner {};
        if (!ConvertStringSidToSidW(inputs.fixture->fixture_owner_sid.c_str(), &owner)) {
          return std::unexpected(error_e::unreadable);
        }
        return local_ptr_t {owner};
      }
#endif
      return local_ptr_t {};
    }

    result_t<local_ptr_t> product_descriptor(PSID fixture_sid, std::wstring_view rights) {
      LPWSTR sid_text {};
      if (fixture_sid && !ConvertSidToStringSidW(fixture_sid, &sid_text)) {
        return std::unexpected(error_e::unreadable);
      }
      const local_ptr_t owned_sid {sid_text};
      const auto sddl = std::format(L"O:{}D:P(A;;{};;;{})(A;;{};;;BA)", sid_text ? sid_text : L"BA", rights, sid_text ? sid_text : L"SY", rights);
      PSECURITY_DESCRIPTOR descriptor {};
      if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
        return std::unexpected(error_e::unreadable);
      }
      return local_ptr_t {descriptor};
    }

    result_t<registry_key_t> create_product_key(const registry_key_t &parent, const wchar_t *child, PSECURITY_DESCRIPTOR descriptor, ACCESS_MASK access) {
      UNICODE_STRING name {};
      RtlInitUnicodeString(&name, child);
      OBJECT_ATTRIBUTES attributes {};
      InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE | OBJ_OPENLINK | OBJ_DONT_REPARSE, parent.handle.get(), descriptor);
      HANDLE raw {};
      ULONG disposition {};
      const auto status = NtCreateKey(&raw, registry_access | access, &attributes, 0, nullptr, REG_OPTION_NON_VOLATILE, &disposition);
      if (status < 0) {
        return std::unexpected(error_e::unreadable);
      }
      registry_handle_t key {static_cast<HKEY>(raw)};
      if (disposition != REG_CREATED_NEW_KEY) {
        return std::unexpected(error_e::unsafe);
      }
      return registry_key_t {std::move(key), parent.name + L'\\' + child, policy_e::product, {}};
    }

    std::expected<file_handle_t, DWORD> open_relative_file(HANDLE parent, const wchar_t *child, ACCESS_MASK access, ULONG disposition, ULONG options, PSECURITY_DESCRIPTOR descriptor = nullptr) {
      UNICODE_STRING name {};
      RtlInitUnicodeString(&name, child);
      OBJECT_ATTRIBUTES attributes {};
      const auto flags = disposition == FILE_CREATE ? OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE : OBJ_CASE_INSENSITIVE;
      InitializeObjectAttributes(&attributes, &name, flags, parent, descriptor);
      HANDLE raw {};
      IO_STATUS_BLOCK io {};
      const auto status = NtCreateFile(&raw, access | SYNCHRONIZE, &attributes, &io, nullptr, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, disposition, options | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
      if (status < 0) {
        return std::unexpected(RtlNtStatusToDosError(status));
      }
      return file_handle_t {raw};
    }

    result_t<bool> product_directory_absent(const directory_t &program_data) {
      const auto entry = open_relative_file(program_data.handle.get(), product_name, FILE_READ_ATTRIBUTES, FILE_OPEN, FILE_OPEN_REPARSE_POINT);
      if (entry) {
        return false;
      }
      if (entry.error() != ERROR_FILE_NOT_FOUND) {
        return std::unexpected(error_e::unreadable);
      }
      return true;
    }

    result_t<directory_t> create_product_directory(const directory_t &parent, const wchar_t *child, PSECURITY_DESCRIPTOR descriptor, PSID fixture_sid) {
      auto created = open_relative_file(parent.handle.get(), child, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | READ_CONTROL, FILE_CREATE, FILE_DIRECTORY_FILE | FILE_WRITE_THROUGH, descriptor);
      if (!created) {
        return std::unexpected(error_e::unreadable);
      }
      directory_t result {std::move(*created), parent.dos_path + L'\\' + child, parent.volume_path + L'\\' + child, policy_e::product, {}};
      auto snapshot = observe_directory(result, fixture_sid);
      if (!snapshot) {
        return std::unexpected(snapshot.error());
      }
      if (snapshot->id.volume_serial != parent.snapshot.id.volume_serial || !compatible_journal_attributes(snapshot->attributes)) {
        return std::unexpected(error_e::unsafe);
      }
      result.snapshot = std::move(*snapshot);
      return result;
    }

    struct empty_leaf_t {
      file_handle_t handle;
      leaf_snapshot_t snapshot;
    };

    result_t<empty_leaf_t> create_empty_leaf(const directory_t &directory, PSECURITY_DESCRIPTOR descriptor, PSID fixture_sid) {
      auto writer = open_relative_file(directory.handle.get(), journal_name, GENERIC_WRITE | FILE_READ_DATA | FILE_READ_ATTRIBUTES | READ_CONTROL, FILE_CREATE, FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH, descriptor);
      if (!writer || !FlushFileBuffers(writer->get())) {
        return std::unexpected(error_e::unreadable);
      }
      const auto created = observe_leaf(writer->get(), directory, fixture_sid);
      if (!created || created->size != 0 || !compatible_journal_attributes(created->attributes)) {
        return std::unexpected(error_e::unsafe);
      }

      writer->reset();
      auto reader = open_leaf(directory);
      if (!reader) {
        return std::unexpected(reader.error());
      }
      auto pinned = observe_leaf(reader->get(), directory, fixture_sid);
      if (!pinned || pinned->id != created->id || pinned->security != created->security || pinned->attributes != created->attributes || pinned->size != 0) {
        return std::unexpected(error_e::changed);
      }
      return empty_leaf_t {std::move(*reader), std::move(*pinned)};
    }

    bool has_only_journal(const directory_t &directory) {
      std::error_code error;
      std::filesystem::directory_iterator entry {directory.volume_path, error}, end;
      if (error || entry == end || !same_name(entry->path().filename().native(), journal_name)) {
        return false;
      }
      entry.increment(error);
      return !error && entry == end;
    }

    bool pending_registry_matches(const inputs_t &inputs, const registry_key_t &product, const registry_key_t &recovery, PSID fixture_sid) {
      const auto reopened = open_registry(inputs, fixture_sid);
      const auto product_now = observe_key(product, fixture_sid);
      const auto recovery_now = observe_key(recovery, fixture_sid);
      if (!reopened || !product_now || !recovery_now || reopened->at(2).snapshot != *product_now || reopened->back().snapshot != *recovery_now) {
        return false;
      }
      return RegQueryValueExW(recovery.handle.get(), manifest_name, nullptr, nullptr, nullptr, nullptr) == ERROR_FILE_NOT_FOUND;
    }
  }  // namespace

  struct observation_t::state_t {
    inputs_t inputs;
    local_ptr_t fixture_owner;
    std::vector<registry_key_t> registry;
    std::vector<directory_t> directories;
    installation_t manifest;
    std::filesystem::path journal;
  };

  struct inspector_t {
    using state_t = observation_t::state_t;

    static result_t<state_t> scan(const inputs_t &inputs) {
      auto owner = fixture_owner(inputs);
      if (!owner) {
        return std::unexpected(owner.error());
      }
      auto registry = open_registry(inputs, owner->get());
      if (!registry) {
        return std::unexpected(registry.error());
      }
      const auto manifest = read_manifest(registry->back().handle.get());
      if (!manifest) {
        return std::unexpected(manifest.error());
      }

      const auto program_data = program_data_path(inputs);
      if (!program_data) {
        return std::unexpected(program_data.error());
      }
      auto directories = open_directories(inputs, *program_data, owner->get());
      if (!directories) {
        return std::unexpected(directories.error());
      }
      if (directories->back().snapshot.id != manifest->directory) {
        return std::unexpected(error_e::unsafe);
      }
      return state_t {inputs, std::move(*owner), std::move(*registry), std::move(*directories), *manifest, *program_data / product_name / recovery_name / journal_name};
    }

    static bool still_matches(const state_t &retained) {
      const auto fresh = scan(retained.inputs);
      if (!fresh || fresh->manifest != retained.manifest || fresh->journal != retained.journal || fresh->registry.size() != retained.registry.size()) {
        return false;
      }
      for (std::size_t index = 0; index < retained.registry.size(); ++index) {
        const auto &key = retained.registry[index];
        const auto &new_key = fresh->registry[index];
        auto snapshot = observe_key(key, retained.fixture_owner.get());
        if (!snapshot || *snapshot != key.snapshot || new_key.snapshot != key.snapshot || !same_name(key.name, new_key.name)) {
          return false;
        }
      }
      if (!directory_chains_match(retained.directories, fresh->directories, retained.fixture_owner.get())) {
        return false;
      }
      const auto manifest = read_manifest(retained.registry.back().handle.get());
      return manifest && *manifest == retained.manifest;
    }

#ifdef SUNSHINE_TESTS
    static result_t<provisioned_leaf_t> inspect_leaf(const inputs_t &inputs, const std::function<void()> &between_scans = {}) {
#else
    static result_t<provisioned_leaf_t> inspect_leaf(const inputs_t &inputs) {
#endif
      auto retained = scan(inputs);
      if (!retained) {
        return std::unexpected(retained.error());
      }
      const auto &directory = retained->directories.back();
      const auto owner = retained->fixture_owner.get();
      const auto held = open_leaf(directory);
      if (!held) {
        return std::unexpected(held.error());
      }
      const auto first = observe_leaf(held->get(), directory, owner);
      if (!first) {
        return std::unexpected(first.error());
      }
#ifdef SUNSHINE_TESTS
      if (between_scans) {
        between_scans();
      }
#endif
      if (!still_matches(*retained)) {
        return std::unexpected(error_e::changed);
      }

      // A retained handle can still describe a displaced file. Check the name afresh as well.
      const auto fresh = open_leaf(directory);
      if (!fresh) {
        return std::unexpected(error_e::changed);
      }
      const auto reopened = observe_leaf(fresh->get(), directory, owner);
      const auto current = observe_leaf(held->get(), directory, owner);
      if (!reopened || !current || *reopened != *first || *current != *first) {
        return std::unexpected(error_e::changed);
      }
      return provisioned_leaf_t {retained->manifest, std::move(retained->journal), first->id};
    }

#ifdef SUNSHINE_TESTS
    static result_t<observation_t> inspect(const inputs_t &inputs, const std::function<void()> &between_scans = {}) {
#else
    static result_t<observation_t> inspect(const inputs_t &inputs) {
#endif
      auto first = scan(inputs);
    if (!first) {
      return std::unexpected(first.error());
    }
#ifdef SUNSHINE_TESTS
    if (between_scans) {
      between_scans();
    }
#endif
    if (!still_matches(*first)) {
      return std::unexpected(error_e::changed);
    }
    return observation_t {std::make_unique<state_t>(std::move(*first))};
  }

};  // namespace platf::recovery_storage

namespace {
  startup_layout_t startup_layout(const inputs_t &inputs) {
    auto installation = inspector_t::inspect_leaf(inputs);
    if (installation) {
      return std::optional {std::move(*installation)};
    }
    if (installation.error() != error_e::no_install_record) {
      return std::unexpected(installation.error());
    }

    const auto owner = fixture_owner(inputs);
    const auto program_data = program_data_path(inputs);
    if (!owner || !program_data) {
      return std::unexpected(!owner ? owner.error() : program_data.error());
    }
    const auto retained = open_directories(inputs, *program_data, owner->get(), true);
    if (!retained) {
      return std::unexpected(retained.error());
    }
    const auto absent = product_directory_absent(retained->back());
    if (!absent || !*absent) {
      return std::unexpected(absent ? error_e::incomplete : absent.error());
    }

    const auto fresh = open_directories(inputs, *program_data, owner->get(), true);
    if (!fresh || !directory_chains_match(*retained, *fresh, owner->get())) {
      return std::unexpected(error_e::changed);
    }
    const auto still_absent = product_directory_absent(fresh->back());
    if (!still_absent || !*still_absent) {
      return std::unexpected(error_e::changed);
    }
    // Recheck the registry last because the create-only provisioner reserves it before writing storage.
    const auto registry = open_registry(inputs, owner->get());
    if (registry || registry.error() != error_e::no_install_record) {
      return std::unexpected(error_e::changed);
    }
    return std::nullopt;
  }
}  // namespace

observation_t::observation_t(std::unique_ptr<state_t> state):
    state_ {std::move(state)} {}

observation_t::~observation_t() = default;
observation_t::observation_t(observation_t &&) noexcept = default;
observation_t &observation_t::operator=(observation_t &&) noexcept = default;

const installation_t &observation_t::installation() const {
  return state_->manifest;
}

const std::filesystem::path &observation_t::journal_path() const {
  return state_->journal;
}

std::expected<void, error_e> observation_t::recheck() const {
  if (!state_ || !inspector_t::still_matches(*state_)) {
    return std::unexpected(error_e::changed);
  }
  return {};
}

std::expected<observation_t, error_e> inspect_machine_storage() {
  return inspector_t::inspect({});
}

std::expected<provisioned_leaf_t, error_e> inspect_machine_provisioned_leaf() {
  return inspector_t::inspect_leaf({});
}

std::expected<std::optional<provisioned_leaf_t>, error_e> inspect_machine_startup_storage() {
  return startup_layout({});
}

namespace {
#ifdef SUNSHINE_TESTS
  provision_t provision_storage(const inputs_t &inputs, mode_e mode, const test::provision_hooks_t &hooks = {}) {
#else
    provision_t provision_storage(const inputs_t &inputs, mode_e mode) {
#endif
    using failure = provision_error_e;
    if (!valid_mode(mode)) {
      return std::unexpected(failure::invalid_mode);
    }
    auto existing = inspector_t::inspect_leaf(inputs);
    if (existing) {
      return provision_result_t {provision_disposition_e::already_provisioned, std::move(*existing)};
    }
    if (existing.error() != error_e::no_install_record) {
      return std::unexpected(failure::existing_unverified);
    }

    auto owner = fixture_owner(inputs);
    const auto program_data = program_data_path(inputs);
    if (!owner || !program_data) {
      return std::unexpected(failure::unavailable);
    }
    const auto fixture_sid = owner->get();
    const auto registry = open_registry(inputs, fixture_sid, true);
    auto directories = open_directories(inputs, *program_data, fixture_sid, true);
    const auto key_security = product_descriptor(fixture_sid, L"KA");
    const auto file_security = product_descriptor(fixture_sid, L"FA");
    GUID guid {};
    if (!registry || !directories || !key_security || !file_security || FAILED(CoCreateGuid(&guid))) {
      return std::unexpected(failure::unavailable);
    }
    const auto program_data_index = directories->size() - 1;
    if (!compatible_journal_attributes(directories->back().snapshot.attributes)) {
      return std::unexpected(failure::incompatible_storage);
    }
    installation_t install {mode, std::bit_cast<decltype(installation_t::deployment_id)>(guid), {}};
    if (!nonzero(install.deployment_id)) {
      return std::unexpected(failure::unavailable);
    }

    const auto absent = product_directory_absent(directories->back());
    if (!absent || !*absent) {
      return std::unexpected(failure::existing_unverified);
    }

    // Only a newly created protected product key reserves the installation. An abandoned
    // reservation is kept so another caller cannot assume earlier recovery custody was empty.
    const auto product = create_product_key(registry->back(), product_name, key_security->get(), KEY_CREATE_SUB_KEY);
    if (!product) {
      return std::unexpected(failure::existing_unverified);
    }
    if (!observe_key(*product, fixture_sid)) {
      return std::unexpected(failure::incomplete);
    }
#ifdef SUNSHINE_TESTS
    if (hooks.after_reservation) {
      hooks.after_reservation();
    }
#endif
    const auto recovery = create_product_key(*product, recovery_name, key_security->get(), KEY_SET_VALUE);
    if (!recovery || !observe_key(*recovery, fixture_sid)) {
      return std::unexpected(failure::incomplete);
    }

    for (const auto *name : {product_name, recovery_name}) {
      auto directory = create_product_directory(directories->back(), name, file_security->get(), fixture_sid);
      if (!directory) {
        return std::unexpected(failure::incomplete);
      }
      directories->push_back(std::move(*directory));
    }
    const auto &directory = directories->back();
    const auto leaf = create_empty_leaf(directory, file_security->get(), fixture_sid);
    if (!leaf) {
      return std::unexpected(failure::incomplete);
    }
#ifdef SUNSHINE_TESTS
    if (hooks.before_publication_checks) {
      hooks.before_publication_checks();
    }
#endif

    const auto reopened = open_directories(inputs, *program_data, fixture_sid);
    if (!reopened || !directory_chains_match(*directories, *reopened, fixture_sid) || !has_only_journal(reopened->back())) {
      return std::unexpected(failure::incomplete);
    }
    if (!std::ranges::all_of(reopened->begin() + program_data_index, reopened->end(), [](const directory_t &entry) {
          return compatible_journal_attributes(entry.snapshot.attributes);
        })) {
      return std::unexpected(failure::incomplete);
    }
    const auto leaf_again = open_leaf(reopened->back());
    const auto current = observe_leaf(leaf->handle.get(), directory, fixture_sid);
    const auto fresh = leaf_again ? observe_leaf(leaf_again->get(), reopened->back(), fixture_sid) : result_t<leaf_snapshot_t> {std::unexpected(error_e::changed)};
    if (!current || !fresh || *current != leaf->snapshot || *fresh != leaf->snapshot || !pending_registry_matches(inputs, *product, *recovery, fixture_sid)) {
      return std::unexpected(failure::incomplete);
    }

    install.directory = directory.snapshot.id;
    const auto bytes = encode_manifest(install);
    // Publish only after the fixed directory and the flushed, idle journal are both pinned.
    // A failure from this point can leave an observable marker, so keep all objects intact.
    const auto key = recovery->handle.get();
    if (RegSetValueExW(key, manifest_name, 0, REG_BINARY, bytes.data(), bytes.size()) != ERROR_SUCCESS || RegFlushKey(key) != ERROR_SUCCESS) {
      return std::unexpected(failure::publication_uncertain);
    }
    auto confirmed = inspector_t::inspect_leaf(inputs);
    if (!confirmed || confirmed->installation != install || confirmed->journal_id != leaf->snapshot.id) {
      return std::unexpected(failure::publication_uncertain);
    }
    return provision_result_t {provision_disposition_e::created, std::move(*confirmed)};
  }
}  // namespace

std::expected<provision_result_t, provision_error_e> provision_machine_storage(mode_e mode) {
  return provision_storage({}, mode);
}

#ifdef SUNSHINE_TESTS
std::pair<HKEY, HANDLE> observation_t::test_handles() const {
  return {state_->registry.back().handle.get(), state_->directories.back().handle.get()};
}

std::expected<observation_t, error_e> test::inspect(const roots_t &roots, const std::function<void()> &between_scans) {
  return inspector_t::inspect({roots}, between_scans);
}

std::expected<provisioned_leaf_t, error_e> test::inspect_provisioned_leaf(const roots_t &roots, const std::function<void()> &between_scans) {
  return inspector_t::inspect_leaf({roots}, between_scans);
}

std::expected<std::optional<provisioned_leaf_t>, error_e> test::inspect_startup_storage(const roots_t &roots) {
  return startup_layout({roots});
}

std::expected<provision_result_t, provision_error_e> test::provision(const roots_t &roots, mode_e mode, const provision_hooks_t &hooks) {
  return provision_storage({roots}, mode, hooks);
}
#endif
}  // namespace platf::recovery_storage
