/**
 * @file src/migration_install.cpp
 * @brief Stage and publish a fresh migration config directory.
 */

// standard includes
#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

// lib includes
#ifdef _WIN32
  #include <boost/crc.hpp>
#endif

// platform includes
#ifdef _WIN32
// clang-format off
  #include <windows.h>
  #include <sddl.h>
  #include <winternl.h>
// clang-format on
#endif

// local includes
#include "migration.h"
#ifdef _WIN32
  #include "app_catalog.h"
  #include "utility.h"
  #include "uuid.h"
#endif

namespace migration {
#ifdef _WIN32
  namespace {
    namespace fs = std::filesystem;

    constexpr auto settings_name = L"sunshine.conf";
    constexpr auto apps_name = L"apps.json";
    constexpr auto share_all = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    constexpr auto open_directory = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
    constexpr auto directory_access = FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES;
    constexpr auto directory_share = FILE_SHARE_READ | FILE_SHARE_WRITE;

    struct native_handle {
      HANDLE value = INVALID_HANDLE_VALUE;

      native_handle() = default;

      explicit native_handle(HANDLE handle):
          value {handle} {}

      native_handle(native_handle &&other) noexcept:
          value {std::exchange(other.value, INVALID_HANDLE_VALUE)} {}

      native_handle &operator=(native_handle &&other) noexcept {
        close();
        value = std::exchange(other.value, INVALID_HANDLE_VALUE);
        return *this;
      }

      ~native_handle() {
        close();
      }

      explicit operator bool() const {
        return value != INVALID_HANDLE_VALUE;
      }

      bool close() noexcept {
        return !*this || CloseHandle(std::exchange(value, INVALID_HANDLE_VALUE));
      }
    };

    using native_identity = BY_HANDLE_FILE_INFORMATION;

    native_handle open_child(const native_handle &parent, const fs::path &leaf, ACCESS_MASK access, ULONG share, ULONG disposition, ULONG options, PSECURITY_DESCRIPTOR descriptor = nullptr, DWORD *error = nullptr) {
      UNICODE_STRING name {};
      RtlInitUnicodeString(&name, leaf.c_str());
      OBJECT_ATTRIBUTES attributes {};
      const auto flags = disposition == FILE_CREATE ? OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE : OBJ_CASE_INSENSITIVE;
      InitializeObjectAttributes(&attributes, &name, flags, parent.value, descriptor);
      IO_STATUS_BLOCK io {};
      HANDLE handle {};
      const auto status = NtCreateFile(&handle, access | SYNCHRONIZE, &attributes, &io, nullptr, FILE_ATTRIBUTE_NORMAL, share, disposition, options | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
      if (status < 0) {
        if (error) {
          *error = RtlNtStatusToDosError(status);
        }
        return {};
      }
      return native_handle {handle};
    }

    std::optional<native_identity> plain_identity(const native_handle &handle, bool directory) {
      native_identity info {};
      constexpr auto unsupported = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE;
      if (!handle || !GetFileInformationByHandle(handle.value, &info) || (info.dwFileAttributes & unsupported) || static_cast<bool>(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory || (!directory && info.nNumberOfLinks != 1)) {
        return std::nullopt;
      }
      return info;
    }

    bool fixed_ntfs_volume_root(const native_handle &handle) {
      // A drive alias can resolve directly to a directory below the volume root.
      // Query the opened object's volume-relative name before walking its children.
      FILE_NAME_INFO name {};
      if (!plain_identity(handle, true) || !GetFileInformationByHandleEx(handle.value, FileNameInfo, &name, sizeof(name)) || name.FileNameLength != sizeof(wchar_t) || name.FileName[0] != L'\\') {
        return false;
      }

      std::array<wchar_t, MAX_PATH> volume_path {};
      const auto length = GetFinalPathNameByHandleW(handle.value, volume_path.data(), volume_path.size(), FILE_NAME_OPENED | VOLUME_NAME_GUID);
      std::array<wchar_t, 16> filesystem {};
      return length && length < volume_path.size() && GetDriveTypeW(volume_path.data()) == DRIVE_FIXED &&
             GetVolumeInformationByHandleW(handle.value, nullptr, 0, nullptr, nullptr, nullptr, filesystem.data(), filesystem.size()) &&
             std::wstring_view {filesystem.data()} == L"NTFS";
    }

    bool same_identity(const native_identity &first, const native_identity &second) {
      return first.dwVolumeSerialNumber == second.dwVolumeSerialNumber && first.nFileIndexHigh == second.nFileIndexHigh && first.nFileIndexLow == second.nFileIndexLow;
    }

    bool child_has_identity(const native_handle &parent, const fs::path &leaf, const native_identity &expected, bool directory) {
      const auto handle = open_child(parent, leaf, FILE_READ_ATTRIBUTES, share_all, FILE_OPEN, FILE_OPEN_REPARSE_POINT);
      const auto actual = plain_identity(handle, directory);
      return actual && same_identity(*actual, expected);
    }

    bool name_equals(std::wstring_view first, std::wstring_view second) {
      return CompareStringOrdinal(first.data(), static_cast<int>(first.size()), second.data(), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
    }

    bool normal_component(std::wstring_view name) {
      if (name.empty() || name.size() > 255 || name.back() == L' ' || name.back() == L'.' || std::ranges::any_of(name, [](wchar_t ch) {
            return ch < 0x20 || std::wstring_view {L"<>:\"/\\|?*"}.find(ch) != std::wstring_view::npos;
          })) {
        return false;
      }
      const auto basename = name.substr(0, name.find(L'.'));
      for (auto reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"}) {
        if (name_equals(basename, reserved)) {
          return false;
        }
      }
      return basename.size() != 4 || !(name_equals(basename.substr(0, 3), L"COM") || name_equals(basename.substr(0, 3), L"LPT")) ||
             std::wstring_view {L"123456789\u00b9\u00b2\u00b3"}.find(basename.back()) == std::wstring_view::npos;
    }

    enum class destination_entry {
      absent,
      present,
      unknown
    };

    destination_entry inspect_destination(const native_handle &parent, const fs::path &leaf) {
      DWORD error = ERROR_SUCCESS;
      if (open_child(parent, leaf, FILE_READ_ATTRIBUTES, share_all, FILE_OPEN, FILE_OPEN_REPARSE_POINT, nullptr, &error)) {
        return destination_entry::present;
      }
      return error == ERROR_FILE_NOT_FOUND ? destination_entry::absent : destination_entry::unknown;
    }

    struct staged_file {
      native_handle handle;
      std::optional<native_identity> identity;
      bool created = false;
    };

    bool write_new_file(const native_handle &directory, const fs::path &leaf, std::string_view bytes, staged_file &file) {
      file.handle = open_child(directory, leaf, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ, FILE_CREATE, FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH);
      if (!file.handle) {
        return false;
      }
      file.created = true;
      file.identity = plain_identity(file.handle, false);
      if (!file.identity) {
        return false;
      }
      while (!bytes.empty()) {
        DWORD count = 0;
        const auto limit = static_cast<DWORD>(std::min<std::size_t>(bytes.size(), MAXDWORD));
        if (!WriteFile(file.handle.value, bytes.data(), limit, &count, nullptr) || !count) {
          return false;
        }
        bytes.remove_prefix(count);
      }
      return FlushFileBuffers(file.handle.value);
    }

    bool rebind_file(staged_file &file, const native_handle &directory, const fs::path &leaf) {
      if (!file.identity) {
        return false;
      }
      if (!file.handle) {
        file.handle = open_child(directory, leaf, GENERIC_READ | DELETE, FILE_SHARE_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT);
      }
      const auto current = plain_identity(file.handle, false);
      if (!current || !same_identity(*current, *file.identity) || !child_has_identity(directory, leaf, *file.identity, false)) {
        file.handle.close();
        return false;
      }
      return true;
    }

    bool verify_file(staged_file &file, const native_handle &directory, const fs::path &leaf, std::string_view expected) {
      LARGE_INTEGER size {};
      if (!rebind_file(file, directory, leaf) || !GetFileSizeEx(file.handle.value, &size) || size.QuadPart != static_cast<LONGLONG>(expected.size()) || !SetFilePointerEx(file.handle.value, LARGE_INTEGER {}, nullptr, FILE_BEGIN)) {
        return false;
      }
      std::array<char, 8192> data;
      while (!expected.empty()) {
        DWORD count = 0;
        const auto limit = static_cast<DWORD>(std::min(expected.size(), data.size()));
        if (!ReadFile(file.handle.value, data.data(), limit, &count, nullptr) || !count || expected.substr(0, count) != std::string_view {data.data(), count}) {
          return false;
        }
        expected.remove_prefix(count);
      }
      return true;
    }

    bool delete_open_entry(native_handle &handle) {
      FILE_DISPOSITION_INFO action {TRUE};
      return SetFileInformationByHandle(handle.value, FileDispositionInfo, &action, sizeof(action)) && handle.close();
    }

    bool remove_file(staged_file &file, const native_handle &directory, const fs::path &leaf) {
      if (!file.created) {
        return true;
      }
      if (!rebind_file(file, directory, leaf) || !delete_open_entry(file.handle)) {
        return false;
      }
      file.created = false;
      return true;
    }

    bool rename_directory(const native_handle &directory, const native_handle &parent, const fs::path &leaf) {
      const auto &name = leaf.native();
      const auto name_bytes = name.size() * sizeof(wchar_t);
      const auto size = sizeof(FILE_RENAME_INFORMATION) + name_bytes;
      std::vector<std::byte> bytes(size);
      auto *info = reinterpret_cast<FILE_RENAME_INFORMATION *>(bytes.data());
      info->ReplaceIfExists = FALSE;
      info->RootDirectory = parent.value;
      info->FileNameLength = static_cast<DWORD>(name_bytes);
      std::ranges::copy(name, info->FileName);
      IO_STATUS_BLOCK io {};
      return NtSetInformationFile(directory.value, &io, info, static_cast<ULONG>(size), FileRenameInformation) >= 0;
    }

    bool valid_contents(const native_handle &directory) {
      alignas(FILE_ID_BOTH_DIR_INFO) std::array<std::byte, 4096> bytes {};
      auto mode = FileIdBothDirectoryRestartInfo;
      bool settings = false;
      bool apps = false;
      while (GetFileInformationByHandleEx(directory.value, mode, bytes.data(), bytes.size())) {
        std::size_t offset = 0;
        const FILE_ID_BOTH_DIR_INFO *entry;
        do {
          entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO *>(bytes.data() + offset);
          const std::wstring_view name {entry->FileName, entry->FileNameLength / sizeof(wchar_t)};
          if (name == settings_name && !settings) {
            settings = true;
          } else if (name == apps_name && !apps) {
            apps = true;
          } else if (name != L"." && name != L"..") {
            return false;
          }
          offset += entry->NextEntryOffset;
        } while (entry->NextEntryOffset);
        mode = FileIdBothDirectoryInfo;
      }
      return GetLastError() == ERROR_NO_MORE_FILES && settings && apps;
    }

    struct file_stamp {
      LONGLONG changed;
      LONGLONG written;
      DWORD attributes;

      bool operator==(const file_stamp &) const = default;
    };

    std::optional<file_stamp> inspect_stamp(const native_handle &handle, bool directory) {
      FILE_BASIC_INFO basic {};
      if (!GetFileInformationByHandleEx(handle.value, FileBasicInfo, &basic, sizeof(basic))) {
        return std::nullopt;
      }
      alignas(FILE_STREAM_INFO) std::array<std::byte, sizeof(FILE_STREAM_INFO) + sizeof(L"::$DATA")> bytes {};
      const bool streams = GetFileInformationByHandleEx(handle.value, FileStreamInfo, bytes.data(), bytes.size());
      if (directory) {
        if (streams || GetLastError() != ERROR_HANDLE_EOF) {
          return std::nullopt;
        }
      } else {
        const auto *info = reinterpret_cast<const FILE_STREAM_INFO *>(bytes.data());
        constexpr std::wstring_view unnamed = L"::$DATA";
        if (!streams || info->NextEntryOffset || info->StreamNameLength != unnamed.size() * sizeof(wchar_t) || std::wstring_view {info->StreamName, unnamed.size()} != unnamed) {
          return std::nullopt;
        }
      }
      return file_stamp {basic.ChangeTime.QuadPart, basic.LastWriteTime.QuadPart, basic.FileAttributes};
    }

    bool qualified_image(const proc::catalog::json &value) {
      return value == "" || value == "desktop.png" || value == "steam.png" || value == "./assets/steam.png";
    }

    std::string prepare_catalog(std::string_view serialized, std::vector<issue> &issues) {
      auto tree = proc::catalog::parse(std::string {serialized});
      auto &apps = tree.at("apps");
      for (std::size_t i = 0; i < apps.size(); ++i) {
        auto &app = apps[i];
        const auto image = app.find("image-path");
        if (image != app.end()) {
          if (!qualified_image(*image)) {
            app.erase(image);
            issues.push_back({document::applications, issue_code::asset_path_omitted, i + 1, "image-path"});
          } else if (*image == "./assets/steam.png") {
            *image = "steam.png";
          }
        }
      }
      proc::catalog::allocation allocation;
      allocation.uuid = []() {
        return uuid_util::uuid_t::generate().string();
      };
      allocation.candidate = [](const std::string &uuid) {
        boost::crc_32_type crc;
        crc.process_bytes(uuid.data(), uuid.size());
        return crc.checksum();
      };
      // Only supplied identities describe confirmed predecessor targets. Computing
      // older implicit IDs could read unqualified assets or depend on the host environment.
      proc::catalog::normalize(tree, allocation);
      return tree.dump(2) + '\n';
    }

  #ifdef SUNSHINE_TESTS
    thread_local bool (*apps_write_hook)(const fs::path &) = nullptr;
    thread_local void (*import_publish_hook)(const fs::path &) = nullptr;
    thread_local void (*import_published_hook)(const fs::path &) = nullptr;
    thread_local void (*import_withdraw_hook)(const fs::path &, const fs::path &) = nullptr;
  #endif
  }  // namespace

  struct staged_import::storage {
    struct snapshot {
      file_stamp directory;
      file_stamp settings;
      file_stamp apps;

      bool operator==(const snapshot &) const = default;
    };

    fs::path destination;
    fs::path path;
    fs::path destination_leaf;
    fs::path stage_leaf;
    std::vector<native_handle> parent_chain;
    native_handle directory;
    std::optional<native_identity> identity;
    staged_file settings;
    staged_file apps;
    std::string settings_bytes;
    std::string apps_bytes;
    bool published = false;
    std::optional<snapshot> published_snapshot;

    const native_handle &parent() const {
      return parent_chain.back();
    }

    bool bind_parent(const fs::path &requested) {
      auto native = requested.native();
      std::ranges::replace(native, L'/', L'\\');
      const auto normalized = fs::path {std::move(native)};
      if (!normalized.is_absolute() || !normalized.has_filename() || normalized.native().size() > 32000) {
        return false;
      }
      const auto root = normalized.root_name().native();
      if (root.size() != 2 || root[1] != L':') {
        return false;
      }
      const auto root_path = fs::path {L"\\\\?\\" + normalized.root_path().native()};
      const auto tail = normalized.relative_path();
      const auto last = std::prev(tail.end());
      const auto hold = [&](native_handle handle) {
        if (!plain_identity(handle, true)) {
          return false;
        }
        parent_chain.push_back(std::move(handle));
        return true;
      };
      // FILE_LIST_DIRECTORY participates in sharing, so a held directory cannot be opened for DELETE.
      native_handle volume_root {CreateFileW(root_path.c_str(), directory_access, directory_share, nullptr, OPEN_EXISTING, open_directory, nullptr)};
      if (!normal_component(last->native()) || !fixed_ntfs_volume_root(volume_root)) {
        return false;
      }
      parent_chain.push_back(std::move(volume_root));
      for (auto item = tail.begin(); item != last; ++item) {
        if (!normal_component(item->native())) {
          return false;
        }
        if (!hold(open_child(parent(), *item, directory_access, directory_share, FILE_OPEN, FILE_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT))) {
          return false;
        }
      }
      destination = normalized;
      destination_leaf = *last;
      return true;
    }

    bool create_directory() {
      stage_leaf = ".miranda-import-" + uuid_util::uuid_t::generate().string();
      path = destination.parent_path() / stage_leaf;
      PSECURITY_DESCRIPTOR descriptor = nullptr;
      if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) {
        return false;
      }
      directory = open_child(parent(), stage_leaf, DELETE | directory_access, directory_share, FILE_CREATE, FILE_DIRECTORY_FILE | FILE_WRITE_THROUGH, descriptor);
      LocalFree(descriptor);
      identity = plain_identity(directory, true);
      return directory_matches(stage_leaf);
    }

    bool directory_matches(const fs::path &leaf) const {
      const auto current = plain_identity(directory, true);
      return identity && current && same_identity(*current, *identity) &&
             std::ranges::all_of(parent_chain, [](const auto &ancestor) {
               return plain_identity(ancestor, true).has_value();
             }) &&
             child_has_identity(parent(), leaf, *identity, true);
    }

    std::optional<snapshot> inspect_import(const fs::path &leaf, staged_file &verified_settings, staged_file &verified_apps) const {
      verified_settings.identity = settings.identity;
      verified_apps.identity = apps.identity;
      if (!directory_matches(leaf) || !verify_file(verified_settings, directory, settings_name, settings_bytes) || !verify_file(verified_apps, directory, apps_name, apps_bytes)) {
        return std::nullopt;
      }
      const auto dir_stamp = inspect_stamp(directory, true);
      const auto settings_stamp = inspect_stamp(verified_settings.handle, false);
      const auto apps_stamp = inspect_stamp(verified_apps.handle, false);
      if (!dir_stamp || !settings_stamp || !apps_stamp || !valid_contents(directory) || inspect_stamp(directory, true) != dir_stamp) {
        return std::nullopt;
      }
      return snapshot {*dir_stamp, *settings_stamp, *apps_stamp};
    }
  };

  staged_import::staged_import(std::unique_ptr<storage> data):
      data {std::move(data)} {}

  staged_import::~staged_import() {
    abandon();
  }

  import_status staged_import::commit() {
    return publish(false);
  }

  import_status staged_import::publish_for_installer() {
    return publish(true);
  }

  import_status staged_import::publish(bool retain_for_rollback) {
    if (!data || !data->directory || data->published) {
      return import_status::inactive;
    }
    auto &stage = *data;
    try {
      if (!stage.directory_matches(stage.stage_leaf)) {
        return import_status::stage_changed;
      }
      const auto availability = inspect_destination(stage.parent(), stage.destination_leaf);
      if (availability != destination_entry::absent) {
        return availability == destination_entry::present ? import_status::destination_exists : import_status::publish_failed;
      }
      if (!valid_contents(stage.directory) || !verify_file(stage.settings, stage.directory, settings_name, stage.settings_bytes) || !verify_file(stage.apps, stage.directory, apps_name, stage.apps_bytes)) {
        return import_status::stage_changed;
      }
      // NTFS requires descendant handles to close for a directory rename. The
      // verified stage directory and its trusted ancestry stay locked throughout.
      if (!stage.settings.handle.close() || !stage.apps.handle.close() || !stage.directory_matches(stage.stage_leaf)) {
        return import_status::publish_failed;
      }
  #ifdef SUNSHINE_TESTS
      if (import_publish_hook) {
        import_publish_hook(stage.destination);
      }
  #endif
      if (!rename_directory(stage.directory, stage.parent(), stage.destination_leaf)) {
        return inspect_destination(stage.parent(), stage.destination_leaf) == destination_entry::present ? import_status::destination_exists : import_status::publish_failed;
      }
    } catch (const std::exception &) {
      return import_status::publish_failed;
    }
    stage.published = true;
    if (retain_for_rollback) {
      try {
  #ifdef SUNSHINE_TESTS
        if (import_published_hook) {
          import_published_hook(stage.destination);
        }
  #endif
        staged_file settings;
        staged_file apps;
        stage.published_snapshot = stage.inspect_import(stage.destination_leaf, settings, apps);
      } catch (const std::exception &) {
        // The publish succeeded. Any failure to observe it leaves rollback unarmed.
      }
      if (stage.published_snapshot) {
        return import_status::committed;
      }
      data.reset();
      return import_status::published_without_rollback;
    } else {
      data.reset();
    }
    return import_status::committed;
  }

  import_status staged_import::rollback() noexcept {
    if (!data || !data->published) {
      return import_status::inactive;
    }
    auto stage = std::move(data);
    bool withdrawn = false;
    try {
      staged_file settings;
      staged_file apps;
      if (!stage->published_snapshot || stage->inspect_import(stage->destination_leaf, settings, apps) != stage->published_snapshot) {
        return import_status::rollback_changed;
      }
      if (!settings.handle.close() || !apps.handle.close() || !stage->directory_matches(stage->destination_leaf) || !rename_directory(stage->directory, stage->parent(), stage->stage_leaf)) {
        return import_status::withdrawal_failed;
      }
      withdrawn = true;
  #ifdef SUNSHINE_TESTS
      if (import_withdraw_hook) {
        import_withdraw_hook(stage->destination, stage->path);
      }
  #endif
      const auto observed = stage->inspect_import(stage->stage_leaf, settings, apps);
      const auto &expected = *stage->published_snapshot;
      // The rename changes the directory's change timestamp. The child stamps and
      // the directory's write timestamp and attributes must still match.
      if (!observed || observed->settings != expected.settings || observed->apps != expected.apps || observed->directory.written != expected.directory.written || observed->directory.attributes != expected.directory.attributes) {
        if (settings.handle.close() && apps.handle.close() && stage->directory_matches(stage->stage_leaf) && rename_directory(stage->directory, stage->parent(), stage->destination_leaf)) {
          return import_status::rollback_changed;
        }
        return import_status::reconciliation_required;
      }
      if (delete_open_entry(settings.handle) && delete_open_entry(apps.handle) && delete_open_entry(stage->directory)) {
        return import_status::rolled_back;
      }
    } catch (const std::exception &) {
      // After withdrawal, a failure leaves the remaining entries at the inert sibling.
    }
    return withdrawn ? import_status::reconciliation_required : import_status::withdrawal_failed;
  }

  import_status staged_import::abandon() noexcept {
    if (!data || !data->directory || data->published) {
      return import_status::inactive;
    }
    try {
      auto &stage = *data;
      if (!stage.directory_matches(stage.stage_leaf)) {
        return import_status::cleanup_failed;
      }
      const bool settings_removed = remove_file(stage.settings, stage.directory, settings_name);
      const bool apps_removed = remove_file(stage.apps, stage.directory, apps_name);
      if (!settings_removed || !apps_removed || !delete_open_entry(stage.directory)) {
        return import_status::cleanup_failed;
      }
      data.reset();
      return import_status::abandoned;
    } catch (const std::exception &) {
      return import_status::cleanup_failed;
    }
  }

  stage_result stage_import(const preview_result &source, const fs::path &destination) {
    stage_result result {import_status::invalid_preview, nullptr, source.issues};
    if (!source.ready || !source.settings || !source.applications) {
      return result;
    }
    auto transaction = std::unique_ptr<staged_import> {new staged_import(std::make_unique<staged_import::storage>())};
    auto &stage = *transaction->data;
    try {
      // The public review result contains editable strings. Accept only the exact
      // canonical settings and catalog form produced by the allowlisted converter.
      const auto checked = detail::revalidate_preview(*source.settings, *source.applications);
      if (!checked.ready || checked.settings != source.settings || checked.applications != source.applications) {
        result.issues.insert(result.issues.end(), checked.issues.begin(), checked.issues.end());
        return result;
      }
      stage.settings_bytes = *source.settings;
      stage.apps_bytes = prepare_catalog(*source.applications, result.issues);
    } catch (const std::exception &) {
      return result;
    }
    try {
      if (!stage.bind_parent(destination)) {
        result.status = import_status::unsupported_storage;
        return result;
      }
      const auto availability = inspect_destination(stage.parent(), stage.destination_leaf);
      if (availability != destination_entry::absent) {
        result.status = availability == destination_entry::present ? import_status::destination_exists : import_status::unsupported_storage;
        return result;
      }
      if (stage.create_directory() && write_new_file(stage.directory, settings_name, stage.settings_bytes, stage.settings) &&
  #ifdef SUNSHINE_TESTS
          (!apps_write_hook || apps_write_hook(stage.path)) &&
  #endif
          write_new_file(stage.directory, apps_name, stage.apps_bytes, stage.apps) && valid_contents(stage.directory) && stage.directory_matches(stage.stage_leaf)) {
        result.transaction = std::move(transaction);
        result.status = import_status::staged;
        return result;
      }
    } catch (const std::exception &) {
      // The owned directory is still unpublished and eligible for bounded cleanup.
    }
    result.status = transaction->abandon() == import_status::cleanup_failed ? import_status::cleanup_failed : import_status::prepare_failed;
    return result;
  }

  #ifdef SUNSHINE_TESTS
  namespace test_support {
    void set_apps_write_hook(bool (*hook)(const std::filesystem::path &)) {
      apps_write_hook = hook;
    }

    void set_import_publish_hook(void (*hook)(const std::filesystem::path &)) {
      import_publish_hook = hook;
    }

    void set_import_published_hook(void (*hook)(const std::filesystem::path &)) {
      import_published_hook = hook;
    }

    void set_import_withdraw_hook(void (*hook)(const std::filesystem::path &, const std::filesystem::path &)) {
      import_withdraw_hook = hook;
    }
  }  // namespace test_support
  #endif
#else
  struct staged_import::storage {};

  staged_import::~staged_import() = default;

  import_status staged_import::commit() {
    return import_status::unsupported_storage;
  }

  import_status staged_import::publish_for_installer() {
    return import_status::unsupported_storage;
  }

  import_status staged_import::rollback() noexcept {
    return import_status::unsupported_storage;
  }

  import_status staged_import::abandon() noexcept {
    return import_status::unsupported_storage;
  }

  stage_result stage_import(const preview_result &source, const std::filesystem::path &) {
    return {import_status::unsupported_storage, nullptr, source.issues};
  }
#endif
}  // namespace migration
