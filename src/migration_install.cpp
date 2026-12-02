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

    std::optional<native_identity> plain_identity(const native_handle &handle, bool directory) {
      native_identity info {};
      constexpr auto unsupported = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE;
      if (!handle || !GetFileInformationByHandle(handle.value, &info) || (info.dwFileAttributes & unsupported) || static_cast<bool>(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory || (!directory && info.nNumberOfLinks != 1)) {
        return std::nullopt;
      }
      return info;
    }

    bool same_identity(const native_identity &first, const native_identity &second) {
      return first.dwVolumeSerialNumber == second.dwVolumeSerialNumber && first.nFileIndexHigh == second.nFileIndexHigh && first.nFileIndexLow == second.nFileIndexLow;
    }

    bool path_has_identity(const fs::path &path, const native_identity &expected, bool directory) {
      const native_handle handle {CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, share_all, nullptr, OPEN_EXISTING, open_directory, nullptr)};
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

    destination_entry inspect_destination(const fs::path &path) {
      if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return destination_entry::present;
      }
      return GetLastError() == ERROR_FILE_NOT_FOUND ? destination_entry::absent : destination_entry::unknown;
    }

    struct staged_file {
      native_handle handle;
      std::optional<native_identity> identity;
      bool created = false;
    };

    bool write_new_file(const fs::path &path, std::string_view bytes, staged_file &file) {
      file.handle = native_handle {CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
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

    bool rebind_file(staged_file &file, const fs::path &path) {
      if (!file.identity) {
        return false;
      }
      if (!file.handle) {
        file.handle = native_handle {CreateFileW(path.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
      }
      const auto current = plain_identity(file.handle, false);
      if (!current || !same_identity(*current, *file.identity) || !path_has_identity(path, *file.identity, false)) {
        file.handle.close();
        return false;
      }
      return true;
    }

    bool verify_file(staged_file &file, const fs::path &path, std::string_view expected) {
      LARGE_INTEGER size {};
      if (!rebind_file(file, path) || !GetFileSizeEx(file.handle.value, &size) || size.QuadPart != static_cast<LONGLONG>(expected.size()) || !SetFilePointerEx(file.handle.value, LARGE_INTEGER {}, nullptr, FILE_BEGIN)) {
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

    bool remove_file(staged_file &file, const fs::path &path) {
      if (!file.created) {
        return true;
      }
      if (!rebind_file(file, path) || !delete_open_entry(file.handle)) {
        return false;
      }
      file.created = false;
      return true;
    }

    bool publish_directory(const native_handle &stage, const fs::path &destination) {
      // FILE_FLAG_WRITE_THROUGH requests NTFS metadata persistence for the rename.
      const auto &name = destination.native();
      const auto name_bytes = name.size() * sizeof(wchar_t);
      const auto size = sizeof(FILE_RENAME_INFO) + name_bytes;
      std::vector<std::byte> bytes(size);
      auto *info = reinterpret_cast<FILE_RENAME_INFO *>(bytes.data());
      info->ReplaceIfExists = FALSE;
      info->FileNameLength = static_cast<DWORD>(name_bytes);
      std::ranges::copy(name, info->FileName);
      return SetFileInformationByHandle(stage.value, FileRenameInfo, info, static_cast<DWORD>(size));
    }

    bool valid_contents(const fs::path &stage) {
      std::error_code error;
      fs::directory_iterator current {stage, error};
      const fs::directory_iterator end;
      for (unsigned count = 0; count < 2; ++count, current.increment(error)) {
        if (error || current == end) {
          return false;
        }
        const auto leaf = current->path().filename();
        if (leaf != settings_name && leaf != apps_name) {
          return false;
        }
      }
      return !error && current == end;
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
  #endif
  }  // namespace

  struct staged_import::storage {
    fs::path destination;
    fs::path path;
    std::vector<native_handle> parent_chain;
    native_handle directory;
    std::optional<native_identity> identity;
    staged_file settings;
    staged_file apps;
    std::string settings_bytes;
    std::string apps_bytes;
    bool directory_created = false;

    bool bind_parent(const fs::path &requested) {
      auto native = requested.native();
      std::ranges::replace(native, L'/', L'\\');
      const auto normalized = fs::path {std::move(native)};
      if (!normalized.is_absolute() || !normalized.has_filename() || normalized.native().size() > 32000) {
        return false;
      }
      const auto root = normalized.root_name().native();
      if (root.size() != 2 || root[1] != L':' || GetDriveTypeW(normalized.root_path().c_str()) != DRIVE_FIXED) {
        return false;
      }
      auto current = fs::path {L"\\\\?\\" + normalized.root_path().native()};
      const auto tail = normalized.relative_path();
      auto last = std::prev(tail.end());
      const auto hold = [&]() {
        native_handle handle {CreateFileW(current.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, open_directory, nullptr)};
        if (!plain_identity(handle, true)) {
          return false;
        }
        parent_chain.push_back(std::move(handle));
        return true;
      };
      if (!normal_component(last->native()) || !hold()) {
        return false;
      }
      for (auto item = tail.begin(); item != last; ++item) {
        if (!normal_component(item->native())) {
          return false;
        }
        current /= *item;
        if (!hold()) {
          return false;
        }
      }
      std::array<wchar_t, 16> volume {};
      if (!GetVolumeInformationByHandleW(parent_chain.back().value, nullptr, 0, nullptr, nullptr, nullptr, volume.data(), static_cast<DWORD>(volume.size())) || std::wstring_view {volume.data()} != L"NTFS") {
        return false;
      }
      destination = current / *last;
      return true;
    }

    bool create_directory() {
      path = destination.parent_path() / (".miranda-import-" + uuid_util::uuid_t::generate().string());
      PSECURITY_DESCRIPTOR descriptor = nullptr;
      if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) {
        return false;
      }
      SECURITY_ATTRIBUTES security {sizeof(security), descriptor, FALSE};
      directory_created = CreateDirectoryW(path.c_str(), &security);
      LocalFree(descriptor);
      if (!directory_created) {
        return false;
      }
      directory = native_handle {CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, open_directory | FILE_FLAG_WRITE_THROUGH, nullptr)};
      identity = plain_identity(directory, true);
      return identity.has_value() && directory_matches();
    }

    bool directory_matches() const {
      return identity && std::ranges::all_of(parent_chain, [](const auto &parent) {
               return plain_identity(parent, true).has_value();
             }) &&
             path_has_identity(path, *identity, true);
    }
  };

  staged_import::staged_import(std::unique_ptr<storage> data):
      data {std::move(data)} {}

  staged_import::~staged_import() {
    abandon();
  }

  import_status staged_import::commit() {
    if (!data || !data->directory_created) {
      return import_status::inactive;
    }
    auto &stage = *data;
    try {
      if (!stage.directory_matches()) {
        return import_status::stage_changed;
      }
      const auto availability = inspect_destination(stage.destination);
      if (availability != destination_entry::absent) {
        return availability == destination_entry::present ? import_status::destination_exists : import_status::publish_failed;
      }
      if (!valid_contents(stage.path) || !verify_file(stage.settings, stage.path / settings_name, stage.settings_bytes) || !verify_file(stage.apps, stage.path / apps_name, stage.apps_bytes)) {
        return import_status::stage_changed;
      }
      // NTFS requires descendant handles to close for a directory rename. The
      // verified stage directory and its trusted ancestry stay locked throughout.
      if (!stage.settings.handle.close() || !stage.apps.handle.close() || !stage.directory_matches()) {
        return import_status::publish_failed;
      }
  #ifdef SUNSHINE_TESTS
      if (import_publish_hook) {
        import_publish_hook(stage.destination);
      }
  #endif
      if (!publish_directory(stage.directory, stage.destination)) {
        return inspect_destination(stage.destination) == destination_entry::present ? import_status::destination_exists : import_status::publish_failed;
      }
    } catch (const std::exception &) {
      return import_status::publish_failed;
    }
    data.reset();
    return import_status::committed;
  }

  import_status staged_import::abandon() noexcept {
    if (!data || !data->directory_created) {
      return import_status::inactive;
    }
    try {
      auto &stage = *data;
      if (!stage.directory_matches()) {
        return import_status::cleanup_failed;
      }
      const bool settings_removed = remove_file(stage.settings, stage.path / settings_name);
      const bool apps_removed = remove_file(stage.apps, stage.path / apps_name);
      std::error_code error;
      if (!settings_removed || !apps_removed || !fs::is_empty(stage.path, error) || error || !delete_open_entry(stage.directory)) {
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
      const auto availability = inspect_destination(stage.destination);
      if (availability != destination_entry::absent) {
        result.status = availability == destination_entry::present ? import_status::destination_exists : import_status::unsupported_storage;
        return result;
      }
      if (stage.create_directory() && write_new_file(stage.path / settings_name, stage.settings_bytes, stage.settings) &&
  #ifdef SUNSHINE_TESTS
          (!apps_write_hook || apps_write_hook(stage.path)) &&
  #endif
          write_new_file(stage.path / apps_name, stage.apps_bytes, stage.apps) && valid_contents(stage.path) && stage.directory_matches()) {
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
  }  // namespace test_support
  #endif
#else
  struct staged_import::storage {};

  staged_import::~staged_import() = default;

  import_status staged_import::commit() {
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
