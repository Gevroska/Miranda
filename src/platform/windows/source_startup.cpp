/**
 * @file src/platform/windows/source_startup.cpp
 * @brief Checked startup reads and explicit recovery without ordinary display initialization.
 */
// header include
#include "source_startup.h"

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <format>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// lib includes
#include <display_device/windows/json.h>
#include <nlohmann/json.hpp>

// local includes
#include "src/utility.h"
#include "utf_utils.h"

namespace platf::source_startup {
  namespace {
    constexpr std::size_t owned_limit {24 * 1024 * 1024};
    constexpr std::size_t settings_limit {1024 * 1024};
    std::once_flag runtime_inspection;
#ifdef SUNSHINE_TESTS
    // Most route fixtures construct an ordinary runtime directly without going through main.
    std::atomic<runtime_status_e> published_runtime {runtime_status_e::legacy_runtime};
#else
    std::atomic<runtime_status_e> published_runtime {runtime_status_e::uninspected};
#endif

    struct handle_t {
      HANDLE value {INVALID_HANDLE_VALUE};

      explicit handle_t(HANDLE value):
          value {value} {}

      handle_t(handle_t &&other) noexcept:
          value {std::exchange(other.value, INVALID_HANDLE_VALUE)} {}

      handle_t(const handle_t &) = delete;
      handle_t &operator=(const handle_t &) = delete;

      ~handle_t() {
        if (value != INVALID_HANDLE_VALUE) {
          CloseHandle(value);
        }
      }
    };

    struct file_t {
      store_state_e access {store_state_e::unreadable};
      std::string bytes;
    };

    struct storage_t {
      file_t owned;
      file_t ordinary;
      bool residue {};
      std::vector<handle_t> handles;  ///< Retain checked objects through classification and safe gate release.
    };

    bool same_path(const std::wstring &left, const std::wstring &right) {
      return left.size() == right.size() && CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
    }

    bool safe_absolute_path(const std::filesystem::path &path) {
      const auto text = path.native();
      if (text.size() < 4 || text.size() > 32760 || !path.is_absolute() || path != path.lexically_normal() || path.root_name().native().size() != 2 || text[1] != L':' || text[2] != L'\\' || text.find(L'\0') != std::wstring::npos || text.find_first_of(L"/*?\"") != std::wstring::npos || text.find(L':', 2) != std::wstring::npos || GetDriveTypeW(path.root_path().c_str()) != DRIVE_FIXED) {
        return false;
      }
      for (const auto &part : path.relative_path()) {
        const auto component = part.native();
        if (component.empty() || component.back() == L'.' || component.back() == L' ') {
          return false;
        }
      }
      return true;
    }

    bool checked_handle(HANDLE handle, const std::filesystem::path &path, bool directory) {
      BY_HANDLE_FILE_INFORMATION information {};
      if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &information) || (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || static_cast<bool>(information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory || (!directory && information.nNumberOfLinks != 1)) {
        return false;
      }
      std::array<wchar_t, 32768> final_path {};
      const auto length = GetFinalPathNameByHandleW(handle, final_path.data(), static_cast<DWORD>(final_path.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
      if (!length || length >= final_path.size()) {
        return false;
      }
      return same_path(std::wstring {final_path.data(), length}, L"\\\\?\\" + path.native());
    }

    store_state_e open_ancestors(const std::filesystem::path &path, storage_t &storage) {
      auto current = path.root_path();
      const auto open = [&](const std::filesystem::path &directory) {
        handle_t handle {CreateFileW(directory.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        if (handle.value == INVALID_HANDLE_VALUE) {
          return store_state_e::unreadable;
        }
        if (!checked_handle(handle.value, directory, true)) {
          return store_state_e::unsafe_path;
        }
        // Deny write/delete sharing to fence in-place reparse conversion as well as replacement.
        storage.handles.push_back(std::move(handle));
        return store_state_e::completed_empty;
      };
      if (const auto access = open(current); access != store_state_e::completed_empty) {
        return access;
      }
      for (const auto &part : path.parent_path().relative_path()) {
        current /= part;
        if (const auto access = open(current); access != store_state_e::completed_empty) {
          return access;
        }
      }
      return store_state_e::completed_empty;
    }

    file_t read_file(const std::filesystem::path &path, std::size_t limit, storage_t &storage, const recovery_storage::file_id_t *required_id = nullptr) {
      if (!safe_absolute_path(path)) {
        return {store_state_e::unsafe_path, {}};
      }
      if (const auto access = open_ancestors(path, storage); access != store_state_e::completed_empty) {
        return {access, {}};
      }
      handle_t file {CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
      if (file.value == INVALID_HANDLE_VALUE) {
        return {GetLastError() == ERROR_FILE_NOT_FOUND ? store_state_e::absent : store_state_e::unreadable, {}};
      }
      if (!checked_handle(file.value, path, false)) {
        return {store_state_e::unsafe_path, {}};
      }
      if (required_id) {
        FILE_ID_INFO id {};
        if (!GetFileInformationByHandleEx(file.value, FileIdInfo, &id, sizeof(id))) {
          return {store_state_e::unreadable, {}};
        }
        if (id.VolumeSerialNumber != required_id->volume_serial || !std::ranges::equal(id.FileId.Identifier, required_id->file_id)) {
          return {store_state_e::unsafe_path, {}};
        }
      }
      BY_HANDLE_FILE_INFORMATION before {};
      if (!GetFileInformationByHandle(file.value, &before)) {
        return {store_state_e::unreadable, {}};
      }
      if (before.nFileSizeHigh || before.nFileSizeLow > limit) {
        return {store_state_e::malformed, {}};
      }
      std::string bytes(before.nFileSizeLow, '\0');
      DWORD read {};
      if (!bytes.empty() && (!ReadFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size())) {
        return {store_state_e::unreadable, {}};
      }
      char extra {};
      BY_HANDLE_FILE_INFORMATION after {};
      if (!ReadFile(file.value, &extra, 1, &read, nullptr) || read || !GetFileInformationByHandle(file.value, &after) || before.nFileSizeHigh != after.nFileSizeHigh || before.nFileSizeLow != after.nFileSizeLow || before.ftLastWriteTime.dwLowDateTime != after.ftLastWriteTime.dwLowDateTime || before.ftLastWriteTime.dwHighDateTime != after.ftLastWriteTime.dwHighDateTime) {
        return {store_state_e::unreadable, {}};
      }
      storage.handles.push_back(std::move(file));
      return {store_state_e::completed_empty, std::move(bytes)};
    }

    std::optional<bool> transaction_residue(const std::filesystem::path &path) {
      const auto temporary = path.filename().native() + L".tmp-";
      const auto backup = path.filename().native() + L".backup-";
      WIN32_FIND_DATAW data {};
      const auto search = FindFirstFileW((path.parent_path() / (path.filename().native() + L".*")).c_str(), &data);
      if (search == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_FILE_NOT_FOUND ? std::make_optional(false) : std::nullopt;
      }
      bool residue {};
      bool complete {};
      for (std::size_t count = 0; count < 4096; ++count) {
        const std::wstring name {data.cFileName};
        if ((name.size() >= temporary.size() && same_path(name.substr(0, temporary.size()), temporary)) || (name.size() >= backup.size() && same_path(name.substr(0, backup.size()), backup))) {
          residue = true;
          break;
        }
        if (!FindNextFileW(search, &data)) {
          complete = GetLastError() == ERROR_NO_MORE_FILES;
          break;
        }
      }
      const bool closed = FindClose(search);
      return closed && (residue || complete) ? std::make_optional(residue) : std::nullopt;
    }

    storage_t read_storage(const paths_t &paths, const recovery_storage::file_id_t *required_journal = nullptr) {
      storage_t result;
      if (same_path(paths.owned_journal.native(), paths.ordinary_state.native())) {
        result.owned.access = result.ordinary.access = store_state_e::unsafe_path;
        return result;
      }
      result.owned = read_file(paths.owned_journal, owned_limit, result, required_journal);
      result.ordinary = read_file(paths.ordinary_state, settings_limit, result);
      if (result.owned.access == store_state_e::absent || result.owned.access == store_state_e::completed_empty) {
        const auto residue = transaction_residue(paths.owned_journal);
        if (!residue) {
          result.owned.access = store_state_e::unreadable;
        } else {
          result.residue = *residue;
        }
      }
      // Existing leaves are pinned against writing/replacement. Recheck missing leaves so a file
      // appearing while the other store was inspected is uncertainty, never a clear snapshot.
      if (result.owned.access == store_state_e::absent && (required_journal || read_file(paths.owned_journal, owned_limit, result).access != store_state_e::absent)) {
        result.owned.access = store_state_e::unreadable;
      }
      if (result.ordinary.access == store_state_e::absent && read_file(paths.ordinary_state, settings_limit, result).access != store_state_e::absent) {
        result.ordinary.access = store_state_e::unreadable;
      }
      return result;
    }

    nlohmann::json checked_json(const std::string &bytes) {
      std::vector<std::set<std::string>> keys;
      return nlohmann::json::parse(bytes, [&](int depth, nlohmann::json::parse_event_t event, nlohmann::json &value) {
        if (depth > 64) {
          throw std::invalid_argument {"Startup state exceeds the supported nesting limit"};
        }
        if (event == nlohmann::json::parse_event_t::object_start) {
          keys.emplace_back();
        } else if (event == nlohmann::json::parse_event_t::object_end) {
          keys.pop_back();
        } else if (event == nlohmann::json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second) {
          throw std::invalid_argument {"Duplicate startup state field"};
        }
        return true;
      });
    }

    bool valid_id(const std::string &id) {
      return !id.empty() && id.size() <= 1024 && id.find('\0') == std::string::npos;
    }

    bool library_state(const std::string &bytes, display_device::SingleDisplayConfigState &state) {
      return bytes.size() <= settings_limit && checked_json(bytes).is_object() && display_device::fromJson(bytes, state);
    }

    struct owned_summary_t {
      std::uint64_t generation;
      std::string deployment;
    };

    std::optional<owned_summary_t> summarize_owned(const std::string &bytes) {
      if (bytes.size() > owned_limit) {
        return std::nullopt;
      }
      const auto data = checked_json(bytes);
      if (!data.is_object() || data.size() != 13 || data.at("schema") != 2 || data.at("cleanup_pending") != true || !data.at("add_armed").is_boolean() || !data.at("source_retired").is_boolean() || !data.at("generation").is_number_unsigned() || !data.at("generation").get<std::uint64_t>() || !data.at("initially_headless").is_boolean()) {
        return std::nullopt;
      }
      const auto &identity = data.at("identity");
      if (!identity.is_array() || identity.size() != sizeof(GUID) || std::ranges::any_of(identity, [](const auto &byte) {
            return !byte.is_number_unsigned() || byte.template get<std::uint64_t>() > 255;
          }) ||
          std::ranges::all_of(identity, [](const auto &byte) {
            return byte == 0;
          })) {
        return std::nullopt;
      }
      const auto deployment = data.at("deployment").get<std::string>();
      const auto baseline = data.at("baseline").get<std::string>();
      const auto settings = data.at("settings").get<std::string>();
      const auto restoration = data.at("restoration_state").get<std::string>();
      const auto ids = data.at("recovery_ids").get<std::vector<std::string>>();
      if (deployment.empty() || deployment.size() > 128 || deployment.find('\0') != std::string::npos || baseline.size() > settings_limit || settings.size() > settings_limit || restoration.size() > settings_limit || data.at("initially_headless").get<bool>() != baseline.empty() || (!settings.empty() && settings != restoration) || ids.size() > 256 || !std::ranges::all_of(ids, valid_id)) {
        return std::nullopt;
      }
      display_device::SingleDisplayConfigState state;
      for (const auto *encoded : {&baseline, &settings, &restoration}) {
        if (!encoded->empty() && !library_state(*encoded, state)) {
          return std::nullopt;
        }
      }
      const auto &mapping = data.at("mapping");
      if (!mapping.is_null()) {
        if (!mapping.is_object() || mapping.size() != 7 || !mapping.at("generation").is_number_unsigned() || mapping.at("generation") != data.at("generation") || mapping.at("identity") != identity || !mapping.at("adapter_low").is_number_unsigned() || mapping.at("adapter_low").get<std::uint64_t>() > std::numeric_limits<ULONG>::max() || !mapping.at("adapter_high").is_number_integer() || (mapping.at("adapter_high").is_number_unsigned() && mapping.at("adapter_high").get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<LONG>::max())) || mapping.at("adapter_high").get<std::int64_t>() < std::numeric_limits<LONG>::min() || mapping.at("adapter_high").get<std::int64_t>() > std::numeric_limits<LONG>::max() || !mapping.at("target").is_number_unsigned() || mapping.at("target").get<std::uint64_t>() > std::numeric_limits<UINT>::max()) {
          return std::nullopt;
        }
        const auto monitor_path = utf_utils::from_utf8(mapping.at("monitor_path").get<std::string>());
        const auto id = mapping.at("device_id").get<std::string>();
        if (monitor_path.empty() || monitor_path.size() > 32768 || monitor_path.find(L'\0') != std::wstring::npos || !valid_id(id) || std::ranges::find(ids, id) == ids.end()) {
          return std::nullopt;
        }
      }
      return owned_summary_t {data.at("generation").get<std::uint64_t>(), deployment};
    }

    bool clear(store_state_e value) {
      return value == store_state_e::absent || value == store_state_e::completed_empty;
    }

    status_t classify(const storage_t &storage, std::string *owned_deployment = nullptr) {
      status_t result {.owned = storage.owned.access, .ordinary = storage.ordinary.access, .disposition = disposition_e::blocked, .exclusion_held = true};
      if (storage.owned.access == store_state_e::completed_empty && !storage.owned.bytes.empty()) {
        try {
          const auto summary = summarize_owned(storage.owned.bytes);
          result.owned = summary ? store_state_e::pending : store_state_e::malformed;
          if (summary) {
            result.owned_generation = summary->generation;
            if (owned_deployment) {
              *owned_deployment = summary->deployment;
            }
          }
        } catch (const std::exception &) {
          result.owned = store_state_e::malformed;
        }
      }
      if (storage.ordinary.access == store_state_e::completed_empty && !storage.ordinary.bytes.empty()) {
        display_device::SingleDisplayConfigState state;
        try {
          if (library_state(storage.ordinary.bytes, state)) {
            result.ordinary = store_state_e::pending;
            result.ordinary_recovery = std::move(state);
          } else {
            result.ordinary = store_state_e::malformed;
          }
        } catch (const std::exception &) {
          result.ordinary = store_state_e::malformed;
        }
      }
      if (storage.residue) {
        result.owned = store_state_e::transaction_residue;
      }
      if (clear(result.owned) && clear(result.ordinary)) {
        result.disposition = disposition_e::ordinary_clear;
      } else if (clear(result.owned) && result.ordinary == store_state_e::pending) {
        result.disposition = disposition_e::ordinary_recovery;
      } else if (result.owned == store_state_e::pending && clear(result.ordinary)) {
        result.disposition = disposition_e::owned_requires_authority;
      } else if (result.owned == store_state_e::pending && result.ordinary == store_state_e::pending) {
        result.disposition = disposition_e::conflicting_recovery;
      }
      return result;
    }

    std::string deployment_name(const recovery_storage::installation_t &installation) {
      // The manifest stores the native Windows GUID bytes. Journal text uses the lowercase
      // hyphenated GUID in Windows field order, independent of the manifest byte representation.
      const auto guid = std::bit_cast<GUID>(installation.deployment_id);
      return std::format("{:08x}-{:04x}-{:04x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}", guid.Data1, guid.Data2, guid.Data3, guid.Data4[0], guid.Data4[1], guid.Data4[2], guid.Data4[3], guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7]);
    }

  }  // namespace

  template<class Recheck>
  runtime_status_e coordinator_t::inspect_runtime(
    const std::expected<std::optional<recovery_storage::provisioned_leaf_t>, recovery_storage::error_e> &layout,
    const std::filesystem::path &ordinary_state,
    Recheck recheck
  ) {
    using enum runtime_status_e;
    if (layout && !*layout) {
      return legacy_runtime;
    }

    const auto gate = display_device::ordinary_startup_exclusion_t::acquire();
    if (!gate || !layout) {
      return installation_unverified;
    }
    const auto &installed = **layout;
    const auto storage = read_storage({installed.journal_path, ordinary_state}, &installed.journal_id);
    const auto confirmed = recheck();
    if (!confirmed || confirmed->installation != installed.installation || confirmed->journal_path != installed.journal_path || confirmed->journal_id != installed.journal_id) {
      return installation_unverified;
    }

    std::string deployment;
    const auto current = classify(storage, &deployment);
    if (current.owned == store_state_e::pending) {
      if (installed.installation.mode == recovery_storage::mode_e::native_only) {
        return unexpected_owned_journal;
      }
      if (deployment != deployment_name(installed.installation)) {
        return foreign_journal;
      }
    }

    switch (current.disposition) {
      case disposition_e::ordinary_clear:
        return custody_required;
      case disposition_e::ordinary_recovery:
        return ordinary_recovery_pending;
      case disposition_e::owned_requires_authority:
        return owned_recovery_pending;
      case disposition_e::conflicting_recovery:
        return conflicting_recovery;
      default:
        return invalid_recovery;
    }
  }

  runtime_status_e coordinator_t::initialize_runtime(const std::filesystem::path &ordinary_state) {
    std::call_once(runtime_inspection, [&] {
      auto status = runtime_status_e::installation_unverified;
      try {
        status = inspect_runtime(recovery_storage::inspect_machine_startup_storage(), ordinary_state, recovery_storage::inspect_machine_provisioned_leaf);
      } catch (const std::exception &) {
        std::ignore = display_device::ordinary_startup_exclusion_t::acquire();
      }
      published_runtime = status;
    });
    return runtime_status();
  }

  runtime_status_e runtime_status() {
    return published_runtime.load();
  }

  std::string_view status_name(runtime_status_e status) {
    switch (status) {
      case runtime_status_e::legacy_runtime:
        return "legacy_runtime";
      case runtime_status_e::installation_unverified:
        return "installation_unverified";
      case runtime_status_e::custody_required:
        return "custody_required";
      case runtime_status_e::ordinary_recovery_pending:
        return "ordinary_recovery_pending";
      case runtime_status_e::owned_recovery_pending:
        return "owned_recovery_pending";
      case runtime_status_e::foreign_journal:
        return "foreign_journal";
      case runtime_status_e::unexpected_owned_journal:
        return "unexpected_owned_journal";
      case runtime_status_e::conflicting_recovery:
        return "conflicting_recovery";
      case runtime_status_e::invalid_recovery:
        return "invalid_recovery";
      default:
        return "uninspected";
    }
  }

  bool runtime_blocked() {
    return runtime_status() != runtime_status_e::legacy_runtime;
  }

#ifdef SUNSHINE_TESTS
  runtime_status_e test_exchange_runtime_status(runtime_status_e status) {
    return published_runtime.exchange(status);
  }

  runtime_status_e coordinator_t::test_inspect_runtime(
    const std::expected<std::optional<recovery_storage::provisioned_leaf_t>, recovery_storage::error_e> &layout,
    const std::filesystem::path &ordinary_state,
    const std::function<std::expected<recovery_storage::provisioned_leaf_t, recovery_storage::error_e>()> &recheck
  ) {
    return inspect_runtime(layout, ordinary_state, recheck);
  }
#endif

  /** @brief Exact startup obligation retained independently of coordinator and owner lifetimes. */
  struct recovery_proof_t {
    explicit recovery_proof_t(paths_t paths):
        paths {std::move(paths)} {}

    const paths_t paths;  ///< Immutable checked-store locations for the later completion proof.
    bool recovery_proof_required {};  ///< Sticky owned obligation; empty files cannot discharge it.
    bool prior_uncertainty {};  ///< Earlier uncertainty cannot be erased by reinspection.
    std::optional<std::string> pending_bytes;  ///< Original observed bytes before B takes custody.
    std::shared_ptr<display_device::ordinary_startup_exclusion_t> exclusion;  ///< Exact gate, never released by destruction.
#ifdef SUNSHINE_TESTS
    std::function<coordinator_t::test_storage_t()> test_read;  ///< Retained native-read boundary; survives coordinator destruction.
#endif
  };

  struct coordinator_t::state_t {
    explicit state_t(paths_t paths):
        proof {std::make_shared<recovery_proof_t>(std::move(paths))} {}

    std::shared_ptr<recovery_proof_t> proof;  ///< No recovery-context pointer, so the handoff cannot form a cycle.
    std::mutex operation;  ///< Serialize explicit inspection and release on the operation lane.
    mutable std::mutex publication;  ///< Protect copied status only.
    status_t published;
    std::shared_ptr<source_backend::recovery_context_t> recovery;  ///< Retained before fallible authorization/B/lease reconstruction.
    std::shared_ptr<source_backend::authority_verifier_t> recovery_verifier;  ///< Refuse competing reconstruction inputs.
    std::optional<storage_t> inspection;  ///< Guards live only through the explicit inspection/release operation.
#ifdef SUNSHINE_TESTS
    std::optional<source_backend::test_dependencies_t> test_dependencies;
#endif
  };

  coordinator_t::coordinator_t(paths_t paths):
      state_ {std::make_unique<state_t>(std::move(paths))} {}

  coordinator_t::~coordinator_t() = default;

  status_t coordinator_t::status() const {
    std::lock_guard lock {state_->publication};
    return state_->published;
  }

  status_t coordinator_t::inspect_locked() {
    status_t result {.disposition = disposition_e::blocked};
    try {
      if (!state_->proof->exclusion) {
        state_->proof->exclusion = display_device::ordinary_startup_exclusion_t::acquire();
      }
      if (state_->proof->exclusion) {
        if (state_->recovery && !state_->recovery->fence()) {
          throw std::runtime_error {"Retained owned recovery could not be fenced for inspection"};
        }
#ifdef SUNSHINE_TESTS
        if (state_->proof->test_read) {
          const auto input = state_->proof->test_read();
          state_->inspection.emplace();
          state_->inspection->owned = {input.owned.access, input.owned.bytes};
          state_->inspection->ordinary = {input.ordinary.access, input.ordinary.bytes};
          state_->inspection->residue = input.transaction_residue;
        } else
#endif
        {
          state_->inspection = read_storage(state_->proof->paths);
        }
        result = classify(*state_->inspection);
        state_->proof->prior_uncertainty = state_->proof->prior_uncertainty || result.disposition == disposition_e::blocked || result.disposition == disposition_e::conflicting_recovery;
        if (result.disposition == disposition_e::owned_requires_authority && !state_->recovery) {
          const auto &bytes = state_->inspection->owned.bytes;
          if (state_->proof->pending_bytes && *state_->proof->pending_bytes != bytes) {
            state_->proof->prior_uncertainty = true;
          } else if (!state_->proof->pending_bytes) {
            state_->proof->pending_bytes = bytes;
          }
        }
        state_->proof->recovery_proof_required = state_->proof->recovery_proof_required || !clear(result.owned) ||
                                                 (!clear(result.ordinary) && result.ordinary != store_state_e::pending);
      } else {
        result.exclusion_held = display_device::ordinary_startup_recovery().mutation_excluded;
      }
    } catch (const std::exception &) {
      result.owned = result.ordinary = store_state_e::unreadable;
      result.exclusion_held = display_device::ordinary_startup_recovery().mutation_excluded;
      state_->proof->recovery_proof_required = true;
      state_->proof->prior_uncertainty = true;
    }
    result.recovery_proof_required = state_->proof->recovery_proof_required;
    result.prior_uncertainty = state_->proof->prior_uncertainty;
    if (result.recovery_proof_required && (result.disposition == disposition_e::ordinary_clear || result.disposition == disposition_e::ordinary_recovery)) {
      result.disposition = disposition_e::recovery_proof_required;
    }
    std::lock_guard lock {state_->publication};
    state_->published = result;
    return result;
  }

  status_t coordinator_t::inspect() {
    std::lock_guard operation {state_->operation};
    const auto recovery = state_->recovery;
    if (recovery && !recovery->begin_coordinator_operation()) {
      return status();
    }
    auto release = util::fail_guard([&]() {
      if (recovery) {
        recovery->end_coordinator_operation();
      }
    });
    const auto result = inspect_locked();
    state_->inspection.reset();
    return result;
  }

  bool coordinator_t::release_for_ordinary() {
    std::lock_guard operation {state_->operation};
    const auto recovery = state_->recovery;
    if (recovery && !recovery->begin_coordinator_operation()) {
      return false;
    }
    auto release = util::fail_guard([&]() {
      if (recovery) {
        recovery->end_coordinator_operation();
      }
    });
    auto result = inspect_locked();
    const bool allowed = result.disposition == disposition_e::ordinary_clear || result.disposition == disposition_e::ordinary_recovery;
    const bool released = allowed && state_->proof->exclusion && state_->proof->exclusion->release_to_ordinary(result.ordinary == store_state_e::pending, state_->proof->paths.ordinary_state);
    if (released) {
      result.exclusion_held = false;
      result.ordinary_released = true;
      state_->proof->exclusion.reset();
      std::lock_guard lock {state_->publication};
      state_->published = std::move(result);
    }
    state_->inspection.reset();
    return released;
  }

  bool coordinator_t::release_recovery(source_backend::recovery_context_t &context, std::uint64_t generation) {
    if (context.completion_phase() != source_backend::recovery_context_t::completion_phase_e::release_pending) {
      return false;
    }
    const auto proof = context.retained_startup_proof(generation);
    if (!proof || !proof->exclusion || !proof->recovery_proof_required || proof->prior_uncertainty || !proof->pending_bytes) {
      return false;
    }
    // This is a fresh checked read, deliberately independent of obsolete coordinator custody
    // and sticky inspection classification. Keep its handles through the exact gate decision.
    storage_t storage;
#ifdef SUNSHINE_TESTS
    if (proof->test_read) {
      const auto input = proof->test_read();
      storage.owned = {input.owned.access, input.owned.bytes};
      storage.ordinary = {input.ordinary.access, input.ordinary.bytes};
      storage.residue = input.transaction_residue;
    } else
#endif
    {
      storage = read_storage(proof->paths);
    }
    const auto current = classify(storage);
    if (!clear(current.owned) || !clear(current.ordinary) || storage.residue || !proof->exclusion->release_to_ordinary(false, proof->paths.ordinary_state)) {
      return false;
    }
    // Nothing fallible may separate opening the original gate from recording the effect.
    proof->exclusion.reset();
    context.finish_startup_release();
    return true;
  }

  std::shared_ptr<source_backend::recovery_context_t> coordinator_t::reconstruct(source_backend::options_t options) {
    std::lock_guard operation {state_->operation};
    if (options.journal_path != state_->proof->paths.owned_journal || (state_->recovery && options.authority != state_->recovery_verifier)) {
      return {};
    }
    auto recovery = state_->recovery;
    if (recovery && !recovery->begin_coordinator_operation()) {
      return recovery;
    }
    auto release = util::fail_guard([&]() {
      if (recovery) {
        recovery->end_coordinator_operation();
      }
    });
    const auto observed = inspect_locked();
    const bool allowed = state_->proof->exclusion && !observed.prior_uncertainty && observed.disposition == disposition_e::owned_requires_authority;
    if (!allowed) {
      state_->inspection.reset();
      return {};
    }
    if (!state_->recovery) {
      std::shared_ptr<rtsp_stream::source_backend_t> backend;
#ifdef SUNSHINE_TESTS
      if (state_->test_dependencies) {
        backend = source_backend::test_make_backend(options, *state_->test_dependencies);
      } else
#endif
      {
        backend = source_backend::make_backend(options);
      }
      auto retained = std::shared_ptr<source_backend::recovery_context_t> {new source_backend::recovery_context_t(options, std::move(backend), state_->inspection->owned.bytes, observed.owned_generation, state_->proof)};
      state_->recovery_verifier = options.authority;
      state_->recovery = std::move(retained);
      recovery = state_->recovery;
      if (!recovery->begin_coordinator_operation()) {
        return {};
      }
    }
    // Checked inspection deliberately denies writer sharing. Close those handles before B's
    // transaction opens; its expected-byte comparison refuses a change in this narrow window.
    state_->inspection.reset();
    std::ignore = state_->recovery->reconstruct();
    return state_->recovery;
  }

#ifdef SUNSHINE_TESTS
  std::unique_ptr<coordinator_t> coordinator_t::test_make(paths_t paths, std::function<test_storage_t()> read, source_backend::test_dependencies_t dependencies) {
    auto result = std::make_unique<coordinator_t>(std::move(paths));
    result->state_->proof->test_read = std::move(read);
    result->state_->test_dependencies = std::move(dependencies);
    return result;
  }
#endif
}  // namespace platf::source_startup
