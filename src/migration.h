/**
 * @file src/migration.h
 * @brief Read-only preview of settings and applications from a predecessor installation.
 */
#pragma once

// standard includes
#include <cstddef>
#include <filesystem>
#include <memory>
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
    asset_path_omitted,
    candidate_size_limit,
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
    std::vector<std::size_t> blocking_issues;  ///< Indices into issues identifying the reason each selected document was rejected.
  };

  /**
   * @brief Convert the supplied source bytes without resolving paths, running commands or applying settings.
   * @details An absent document is skipped. A blocking failure withholds both candidate documents.
   * Each source document is limited to 4 MiB and each converted candidate to 16 MiB.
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

  namespace detail {
    /** @brief Revalidate serialized candidates against the same conversion and candidate size bound. */
    preview_result revalidate_preview(std::string_view settings, std::string_view applications);
  }  // namespace detail

  enum class import_status {
    staged,
    committed,
    abandoned,
    inactive,
    invalid_preview,
    unsupported_storage,
    destination_exists,
    prepare_failed,
    stage_changed,
    publish_failed,
    cleanup_failed,
  };

  struct stage_result;

  /**
   * @brief Own a staged two-file import until its directory is published or abandoned.
   * @details The installer owns the trusted parent throughout this object's lifetime. Operations
   * on one instance require caller serialization. Also serialize trusted staging maintenance and
   * orphan cleanup with publication. After interruption an uncommitted sibling is inert.
   */
  class staged_import {
    struct storage;
    std::unique_ptr<storage> data;

    explicit staged_import(std::unique_ptr<storage> data);
    friend stage_result stage_import(const preview_result &, const std::filesystem::path &);

  public:
    ~staged_import();
    staged_import(const staged_import &) = delete;
    staged_import &operator=(const staged_import &) = delete;

    /** @brief Publish both flushed files as one new directory, without replacing an existing entry. */
    import_status commit();

    /** @brief Remove owned staging entries only. Retain unexpected entries for inspection. */
    import_status abandon() noexcept;
  };

  /** @brief Staging result, including preview diagnostics and any additional qualification findings. */
  struct stage_result {
    import_status status = import_status::invalid_preview;  ///< A staged result owns the uncommitted transaction.
    std::unique_ptr<staged_import> transaction;  ///< Ownership of a successfully staged transaction.
    std::vector<issue> issues;  ///< Original preview diagnostics and any staged omissions.
  };

  /**
   * @brief Stage reviewed settings and applications for a fresh local NTFS Miranda config directory.
   * @details The destination must be absent under an absolute, trusted, installer-owned existing parent.
   * Both candidate documents are required. Staged data remains outside the final name until commit.
   * An installer treats only a successful commit as a completed import. Abandonment after a process
   * interruption requires later inspection of the inactive staging directory by the installer.
   */
  stage_result stage_import(const preview_result &source, const std::filesystem::path &destination);

#if defined(_WIN32) && defined(SUNSHINE_TESTS)
  namespace test_support {
    /** @brief Override second-file preparation on the current thread for failure tests. */
    void set_apps_write_hook(bool (*hook)(const std::filesystem::path &));

    /** @brief Observe the final no-replace rename boundary on the current thread. */
    void set_import_publish_hook(void (*hook)(const std::filesystem::path &));
  }  // namespace test_support
#endif
}  // namespace migration
