/**
 * @file tools/miranda_setup.cpp
 * @brief Preview and publish an explicitly selected migration.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

// lib includes
#include <nlohmann/json.hpp>

// platform includes
// clang-format off
#include <Windows.h>
#include <bcrypt.h>
// clang-format on

// local includes
#include "src/migration.h"

namespace {
  namespace fs = std::filesystem;
  using json = nlohmann::json;

  enum class exit_code : int {
    ready = 0,
    invalid_arguments = 2,
    source_rejected = 3,
    candidate_changed = 4,
    destination_rejected = 5,
    publication_failed = 6,
    internal_error = 70,
  };

  struct selection {
    std::optional<migration::source_format> format;
    std::optional<fs::path> settings;
    std::optional<fs::path> apps;
    std::optional<fs::path> destination;
    std::optional<std::string> approved;
  };

  std::string candidate_sha256(std::string_view settings, std::string_view apps) {
    struct handles_t {
      BCRYPT_ALG_HANDLE algorithm = nullptr;
      BCRYPT_HASH_HANDLE hash = nullptr;

      ~handles_t() {
        if (hash) {
          BCryptDestroyHash(hash);
        }
        if (algorithm) {
          BCryptCloseAlgorithmProvider(algorithm, 0);
        }
      }
    } handles;

    if (BCryptOpenAlgorithmProvider(&handles.algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 || BCryptCreateHash(handles.algorithm, &handles.hash, nullptr, 0, nullptr, 0, 0) < 0) {
      throw std::runtime_error {"Could not initialize migration SHA-256"};
    }

    const auto append = [&](const void *bytes, std::size_t count) {
      if (count > (std::numeric_limits<ULONG>::max)() || (count != 0 && BCryptHashData(handles.hash, static_cast<PUCHAR>(const_cast<void *>(bytes)), static_cast<ULONG>(count), 0) < 0)) {
        throw std::runtime_error {"Could not hash migration data"};
      }
    };
    constexpr std::string_view domain {"Miranda migration candidate v1"};
    append(domain.data(), domain.size());
    for (auto document : {settings, apps}) {
      std::array<std::uint8_t, sizeof(std::uint64_t)> length {};
      auto remaining = static_cast<std::uint64_t>(document.size());
      for (auto &byte : length) {
        byte = static_cast<std::uint8_t>(remaining);
        remaining >>= 8;
      }
      append(length.data(), length.size());
      append(document.data(), document.size());
    }

    std::array<UCHAR, 32> digest {};
    if (BCryptFinishHash(handles.hash, digest.data(), digest.size(), 0) < 0) {
      throw std::runtime_error {"Could not finalize migration SHA-256"};
    }
    constexpr std::string_view hex {"0123456789abcdef"};
    std::string result;
    result.reserve(digest.size() * 2);
    for (auto byte : digest) {
      result += hex[byte >> 4];
      result += hex[byte & 0x0F];
    }
    return result;
  }

  std::optional<fs::path> local_path(std::wstring_view input, bool source) {
    constexpr std::size_t max_path_units = 32000;
    constexpr auto letters = std::wstring_view {L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"};
    if (input.size() < 4 || input.size() > max_path_units || letters.find(input[0]) == letters.npos || input[1] != L':' || (input[2] != L'\\' && input[2] != L'/')) {
      return std::nullopt;
    }
    auto native = std::wstring {input};
    std::ranges::replace(native, L'/', L'\\');
    if (native.back() == L'\\' || native.find_first_of(L"<>:\"|?*", 2) != native.npos || std::ranges::any_of(native, [](wchar_t ch) {
          return ch < 0x20;
        })) {
      return std::nullopt;
    }
    const auto relative = fs::path {native}.relative_path();
    for (const auto &component : relative) {
      if (component.empty() || component.native().back() == L'.' || component.native().back() == L' ') {
        return std::nullopt;
      }
    }
    // Sources use the extended drive form. Staging binds the ordinary destination itself.
    return fs::path {source ? L"\\\\?\\" + native : std::move(native)};
  }

  std::optional<std::string> approved_digest(std::wstring_view value) {
    constexpr std::wstring_view hex {L"0123456789abcdef"};
    if (value.size() != 64 || value.find_first_not_of(hex) != value.npos) {
      return std::nullopt;
    }
    return std::string {value.begin(), value.end()};
  }

  std::optional<selection> parse_arguments(int count, wchar_t *arguments[], bool apply) {
    if (apply ? count != 12 : ((count != 6 && count != 8) || std::wstring_view {arguments[1]} != L"migration-preview")) {
      return std::nullopt;
    }
    selection result;
    for (int i = 2; i < count; i += 2) {
      const auto option = std::wstring_view {arguments[i]};
      const auto value = std::wstring_view {arguments[i + 1]};
      if (option == L"--format" && !result.format) {
        if (value == L"apollo") {
          result.format = migration::source_format::apollo;
        } else if (value == L"sunshine") {
          result.format = migration::source_format::sunshine;
        } else {
          return std::nullopt;
        }
      } else if (option == L"--settings" && !result.settings) {
        result.settings = local_path(value, true);
        if (!result.settings) {
          return std::nullopt;
        }
      } else if (option == L"--apps" && !result.apps) {
        result.apps = local_path(value, true);
        if (!result.apps) {
          return std::nullopt;
        }
      } else if (apply && option == L"--destination" && !result.destination) {
        result.destination = local_path(value, false);
        if (!result.destination) {
          return std::nullopt;
        }
      } else if (apply && option == L"--candidate" && !result.approved) {
        result.approved = approved_digest(value);
        if (!result.approved) {
          return std::nullopt;
        }
      } else {
        return std::nullopt;
      }
    }
    if (!result.format || (apply ? (!result.settings || !result.apps || !result.destination || !result.approved) : (!result.settings && !result.apps))) {
      return std::nullopt;
    }
    return result;
  }

  std::string_view document_name(migration::document source) {
    switch (source) {
      case migration::document::settings:
        return "settings";
      case migration::document::applications:
        return "applications";
      case migration::document::input:
        return "input";
    }
    return "input";
  }

  std::string_view diagnostic_code(migration::issue_code code) {
    using enum migration::issue_code;
    switch (code) {
      case missing_input:
        return "missing_input";
      case read_failed:
        return "read_failed";
      case size_limit:
        return "size_limit";
      case malformed_document:
        return "malformed_document";
      case duplicate_setting:
        return "duplicate_setting";
      case invalid_value:
        return "invalid_value";
      case unsupported_field:
        return "unsupported_field";
      case installation_setting:
        return "installation_setting";
      case security_setting:
        return "security_setting";
      case external_asset:
        return "external_asset";
      case predecessor_environment:
        return "predecessor_environment";
      case predecessor_fps:
        return "predecessor_fps";
      case predecessor_dimensions:
        return "predecessor_dimensions";
      case asset_path_omitted:
        return "asset_path_omitted";
      case candidate_size_limit:
        return "candidate_size_limit";
    }
    return "unknown_diagnostic";
  }

  std::string_view safe_field(std::string_view field) {
    // Unsupported keys and nested labels can contain arbitrary source text.
    // Only export fixed labels, never send unknown field names to stdout.
    static constexpr std::string_view names[] {
      "allow-client-commands",
      "apps",
      "apps.exit-timeout",
      "apps.id",
      "apps.name",
      "apps.uuid",
      "audio_sink",
      "bind_address",
      "catalog",
      "cert",
      "cmd",
      "credentials_file",
      "csrf_allowed_origins",
      "dd_configuration_option",
      "dd_hdr_option",
      "dd_mode_remapping",
      "dd_refresh_rate_option",
      "dd_resolution_option",
      "detached",
      "elevated",
      "enable_input_only_mode",
      "enable_pairing",
      "env",
      "file_apps",
      "file_state",
      "flags",
      "force-virtual-display",
      "gamepad",
      "gamepad_driver",
      "global_prep_cmd",
      "global_state_cmd",
      "id",
      "image-path",
      "install_steam_audio_drivers",
      "keybindings",
      "keyboard",
      "locale",
      "log_path",
      "name",
      "nvenc_preset",
      "origin_web_ui_allowed",
      "pkey",
      "port",
      "prep-cmd",
      "scale-factor",
      "server_cmd",
      "state-cmd",
      "sunshine_name",
      "terminate-on-pause",
      "upnp",
      "use-app-identity",
      "uuid",
      "version",
      "virtual-display",
    };
    if (const auto known = std::ranges::find(names, field); known != std::end(names)) {
      return *known;
    }
    for (auto prefix : {std::string_view {"prep-cmd"}, std::string_view {"global_prep_cmd"}, std::string_view {"dd_mode_remapping"}}) {
      if (field.starts_with(prefix) && field.size() > prefix.size() && (field[prefix.size()] == '[' || field[prefix.size()] == '.')) {
        return prefix;
      }
    }
    return {};
  }

  json response(std::string_view operation, std::string_view status, const selection &inputs) {
    auto selected = json::array();
    if (inputs.settings) {
      selected.push_back("settings");
    }
    if (inputs.apps) {
      selected.push_back("applications");
    }
    const auto coverage = selected.size() == 2 ? "complete" : selected.empty() ? "none" :
                                                                                 "partial";
    return {
      {"schema", 1},
      {"operation", operation},
      {"status", status},
      {"coverage", coverage},
      {"selected", std::move(selected)},
      {"diagnostics", json::array()},
      {"diagnostics_truncated", false},
    };
  }

  void append_diagnostics(json &output, const migration::preview_result &preview) {
    constexpr std::size_t max_diagnostics = 100;
    const auto count = std::min(max_diagnostics, preview.issues.size());
    output["diagnostics_truncated"] = count < preview.issues.size();
    auto &diagnostics = output["diagnostics"];
    const auto append = [&](const migration::issue &issue, bool blocking) {
      json item {{"document", document_name(issue.source)}, {"code", diagnostic_code(issue.code)}};
      if (blocking) {
        item["blocking"] = true;
      }
      if (issue.position) {
        item["position"] = *issue.position;
      }
      if (const auto field = safe_field(issue.field); !field.empty()) {
        item["field"] = field;
      }
      diagnostics.push_back(std::move(item));
    };
    for (const auto index : preview.blocking_issues) {
      append(preview.issues.at(index), true);
    }
    for (std::size_t i = 0; i < preview.issues.size() && diagnostics.size() < count; ++i) {
      if (std::ranges::find(preview.blocking_issues, i) == preview.blocking_issues.end()) {
        append(preview.issues[i], false);
      }
    }
  }

  int write_response(std::string_view serialized, exit_code desired) noexcept {
    try {
      std::cout << serialized << '\n'
                << std::flush;
      return static_cast<int>(std::cout ? desired : exit_code::internal_error);
    } catch (...) {
      return static_cast<int>(exit_code::internal_error);
    }
  }

  std::pair<std::string_view, exit_code> publication_outcome(migration::import_status status) {
    using enum migration::import_status;
    switch (status) {
      case committed:
        return {"applied", exit_code::ready};
      case destination_exists:
        return {"destination_exists", exit_code::destination_rejected};
      case unsupported_storage:
        return {"unsupported_storage", exit_code::destination_rejected};
      case stage_changed:
        return {"stage_changed", exit_code::publication_failed};
      case cleanup_failed:
        return {"reconciliation_required", exit_code::publication_failed};
      default:
        return {"publication_failed", exit_code::publication_failed};
    }
  }

  int apply_migration(const selection &input, migration::preview_result preview, std::string_view operation) {
    std::pair<std::string_view, exit_code> outcome {"source_rejected", exit_code::source_rejected};
    if (preview.ready && preview.settings && preview.applications) {
      if (candidate_sha256(*preview.settings, *preview.applications) != *input.approved) {
        outcome = {"candidate_changed", exit_code::candidate_changed};
      } else {
        auto stage = migration::stage_import(preview, *input.destination);
        auto status = stage.status;
        if (stage.transaction) {
          status = stage.transaction->commit();
          if (status != migration::import_status::committed && stage.transaction->abandon() == migration::import_status::cleanup_failed) {
            status = migration::import_status::cleanup_failed;
          }
        }
        outcome = publication_outcome(status);
        preview.issues = std::move(stage.issues);
      }
    }
    auto output = response(operation, outcome.first, input);
    append_diagnostics(output, preview);
    return write_response(output.dump(), outcome.second);
  }
}  // namespace

int wmain(int argc, wchar_t *argv[]) {
  const bool apply = argc > 1 && std::wstring_view {argv[1]} == L"migration-apply";
  const std::string_view operation = apply ? "migration-apply" : "migration-preview";
  try {
    const auto input = parse_arguments(argc, argv, apply);
    if (!input) {
      return write_response(response(operation, "invalid_arguments", {}).dump(), exit_code::invalid_arguments);
    }
    auto preview = migration::read_preview(*input->format, input->settings, input->apps);
    if (apply) {
      return apply_migration(*input, std::move(preview), operation);
    }
    auto output = response(operation, preview.ready ? "preview_ready" : "source_rejected", *input);
    append_diagnostics(output, preview);
    if (preview.ready && preview.settings && preview.applications) {
      output["candidate_sha256"] = candidate_sha256(*preview.settings, *preview.applications);
    }
    return write_response(output.dump(), preview.ready ? exit_code::ready : exit_code::source_rejected);
  } catch (const std::exception &) {
    // Keep exception text out of redirected installer diagnostics.
    return write_response(
      apply ? R"({"schema":1,"operation":"migration-apply","status":"internal_error","coverage":"none","selected":[],"diagnostics":[],"diagnostics_truncated":false})" :
              R"({"schema":1,"operation":"migration-preview","status":"internal_error","coverage":"none","selected":[],"diagnostics":[],"diagnostics_truncated":false})",
      exit_code::internal_error
    );
  }
}
