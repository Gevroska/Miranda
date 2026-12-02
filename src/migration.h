/**
 * @file src/migration.h
 * @brief Read-only preview of settings and applications from a predecessor installation.
 */
#pragma once

// standard includes
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace migration {
  enum class source_format {
    apollo,
    sunshine
  };

  enum class document {
    input,
    settings,
    applications
  };

  enum class issue_code {
    missing_input,
    read_failed,
    size_limit,
    malformed_document,
    duplicate_setting,
    invalid_value,
    unsupported_field,
    installation_setting,
    security_setting,
    external_asset,
    predecessor_environment,
    predecessor_fps,
    predecessor_dimensions,
  };

  /**
   * @brief Report a source field or structural issue without exposing original values or file paths.
   */
  struct issue {
    document source;  ///< Input document that contains the issue.
    issue_code code;  ///< Stable reason suitable for translating in a consumer.
    std::optional<std::size_t> position;  ///< One-based settings line or application number, when known.
    std::string field;  ///< Field name or nested field path, when known.

    bool operator==(const issue &) const = default;
  };

  /**
   * @brief Candidate configuration bytes and their conversion report.
   */
  struct preview_result {
    bool ready = false;  ///< All supplied documents were successfully read and structurally convertible.
    std::optional<std::string> settings;  ///< Converted sunshine.conf bytes, potentially containing commands.
    std::optional<std::string> applications;  ///< Converted apps.json bytes, potentially containing commands.
    std::vector<issue> issues;  ///< Omitted fields, compatibility notes and blocking failures.
  };

  /**
   * @brief Convert the supplied source bytes without resolving paths, running commands or applying settings.
   * @details An absent document is skipped. A blocking failure withholds both candidate documents.
   * Existing valid app identities are retained; missing identities are allocated by the destination catalog.
   */
  preview_result preview(source_format format, std::optional<std::string_view> settings, std::optional<std::string_view> applications);

  /**
   * @brief Read explicitly selected source files and preview their conversion without modifying them.
   * @details Supply at least one path. The caller selects the source files, including any custom catalog.
   * Only the selected documents are read. File paths and configuration values are excluded from diagnostics.
   */
  preview_result read_preview(
    source_format format,
    const std::optional<std::filesystem::path> &settings,
    const std::optional<std::filesystem::path> &applications
  );
}  // namespace migration
