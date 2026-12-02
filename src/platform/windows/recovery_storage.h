/**
 * @file src/platform/windows/recovery_storage.h
 * @brief Observe and provision the machine recovery installation and its bound storage.
 */
#pragma once

#ifdef SUNSHINE_TESTS
  // WinSock2.h must precede headers that can include Windows.h.
  #include <WinSock2.h>
#endif

// standard includes
#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>

#ifdef SUNSHINE_TESTS
  #include <functional>
  #include <string>
  #include <utility>
  #include <Windows.h>
#endif

namespace platf::recovery_storage {
  /** @brief Mode declared in the installed manifest. */
  enum class mode_e : std::uint8_t {
    native_only = 1,
    recovery_managed = 2
  };

  /** @brief Reasons a positive installation observation could not be made. */
  enum class error_e {
    no_install_record,  ///< The product registry branch is absent; deployment history is unknown.
    incomplete,  ///< A required part of the installation record or directory chain is missing.
    unsafe,  ///< The manifest, object binding, namespace or protection policy was rejected.
    changed,  ///< A retained observation and fresh observations did not agree.
    unreadable  ///< A required read or platform facility failed.
  };

  /** @brief NTFS object identity as reported by FileIdInfo. */
  struct file_id_t {
    std::uint64_t volume_serial {};  ///< Full volume serial from FileIdInfo.
    std::array<std::uint8_t, 16> file_id {};  ///< FileIdInfo identifier in byte order returned by Windows.
    bool operator==(const file_id_t &) const = default;
  };

  using directory_id_t = file_id_t;  ///< Identity recorded for the bound recovery directory.

  /** @brief Fields read from the validated version-one installation manifest. */
  struct installation_t {
    mode_e mode;  ///< Installer-declared deployment mode.
    std::array<std::uint8_t, 16> deployment_id;  ///< Nonzero opaque UUID bytes.
    directory_id_t directory;  ///< Binding to the actual recovery directory.
    bool operator==(const installation_t &) const = default;
  };

  /** @brief Values observed from a protected installation and its provisioned journal leaf. */
  struct provisioned_leaf_t {
    installation_t installation;  ///< Checked manifest and directory binding.
    std::filesystem::path journal_path;  ///< Fixed journal path within the bound directory.
    file_id_t journal_id;  ///< Identity of the existing leaf during this observation.
  };

  /** @brief Successful outcomes of a provisioning request. */
  enum class provision_disposition_e {
    created,  ///< This call created and published a new installation.
    already_provisioned  ///< A checked installation already existed and was observed read-only.
  };

  /** @brief Reasons a provisioning request could not return a checked installation. */
  enum class provision_error_e {
    invalid_mode,  ///< The requested mode is outside the manifest format.
    existing_unverified,  ///< A fixed name is occupied or the prior recovery state cannot be established.
    unavailable,  ///< A required trusted origin or platform facility was unavailable before reservation.
    incompatible_storage,  ///< The ProgramData directory would pass unsupported NTFS attributes to new journal storage.
    incomplete,  ///< Provisioning owns the reservation but stopped before publishing a manifest.
    publication_uncertain  ///< Publication was attempted and its result or durability could not be verified.
  };

  /** @brief A checked installation resulting from a provisioning request. */
  struct provision_result_t {
    provision_disposition_e disposition;  ///< Whether this call created the installation.
    provisioned_leaf_t leaf;  ///< Observed installation and journal, including the actual deployment mode.
  };

  /**
   * @brief Move-only evidence from checked registry and directory handles.
   * @details The journal path is derived from the checked directory. The observation does not
   * inspect the journal, serialize an installer, grant writes or authorize startup or driver use.
   */
  class observation_t {
  public:
    ~observation_t();
    observation_t(observation_t &&) noexcept;
    observation_t &operator=(observation_t &&) noexcept;
    observation_t(const observation_t &) = delete;
    observation_t &operator=(const observation_t &) = delete;

    /** @brief Return the observed manifest fields. Requires a live, non-moved-from observation. */
    const installation_t &installation() const;

    /** @brief Return the derived journal path. Requires a live, non-moved-from observation. */
    const std::filesystem::path &journal_path() const;

    /**
     * @brief Reopen the fixed origins and compare the fresh and retained objects and state.
     * @details A failed recheck yields changed. The checks are bounded observations of mutable
     * state, so a later consumer must establish installer serialization when it requires it.
     */
    std::expected<void, error_e> recheck() const;

#ifdef SUNSHINE_TESTS
    /** @brief Borrow the checked terminal registry key and directory for native assertions. */
    std::pair<HKEY, HANDLE> test_handles() const;
#endif

  private:
    friend struct inspector_t;
    struct state_t;
    explicit observation_t(std::unique_ptr<state_t> state);
    std::unique_ptr<state_t> state_;
  };

  /** @brief Inspect the fixed machine installation using only read and security-query access. */
  std::expected<observation_t, error_e> inspect_machine_storage();

  /**
   * @brief Verify the fixed machine installation and its existing protected journal leaf.
   * @details Checks the file's path, type, link count, ownership and DACL. Journal contents and
   * neighboring files are untouched. All handles are closed before return. Each call checks a
   * fresh identity, and its result is bounded to this observation of mutable state.
   */
  std::expected<provisioned_leaf_t, error_e> inspect_machine_provisioned_leaf();

  /**
   * @brief Distinguish a checked installation, a legacy runtime candidate, and uncertain storage.
   * @details An empty successful result means neither fixed product origin was found under checked
   * ancestors. That observation supplies no erased-history proof or installer serialization.
   */
  std::expected<std::optional<provisioned_leaf_t>, error_e> inspect_machine_startup_storage();

  /**
   * @brief Provision a fresh fixed machine installation or observe an existing one.
   * @details Requires installer access to the verified machine origins. The zero-length journal
   * and its directory are checked before the manifest is written. Prior or partial storage is
   * preserved. On uncertain publication, inspect the machine before deciding how to proceed.
   */
  std::expected<provision_result_t, provision_error_e> provision_machine_storage(mode_e mode);

#ifdef SUNSHINE_TESTS
  namespace test {
    /** @brief Substitute private fixture roots and, when required, the fixture owner's SID. */
    struct roots_t {
      std::wstring registry_anchor;  ///< Single existing component directly under HKCU.
      std::filesystem::path program_data;  ///< Real fixture directory on a local fixed NTFS drive.
      std::wstring fixture_owner_sid;  ///< Optional fixture SID replacing SYSTEM in product ACLs.
    };

    /** @brief Run the real reader on private roots with an optional between-scan race hook. */
    std::expected<observation_t, error_e> inspect(const roots_t &roots, const std::function<void()> &between_scans = {});

    /** @brief Inspect the provisioned leaf on private roots with an optional between-scan race hook. */
    std::expected<provisioned_leaf_t, error_e> inspect_provisioned_leaf(const roots_t &roots, const std::function<void()> &between_scans = {});

    /** @brief Apply the runtime footprint check to private test origins. */
    std::expected<std::optional<provisioned_leaf_t>, error_e> inspect_startup_storage(const roots_t &roots);

    /** @brief Checkpoints for testing concurrent fixture changes during provisioning. */
    struct provision_hooks_t {
      std::function<void()> after_reservation;  ///< A persistent product key is reserved, before directory creation.
      std::function<void()> before_publication_checks;  ///< The journal is created, before final identity and idle-state checks.
    };

    /** @brief Provision from private origins with optional fixture checkpoints. */
    std::expected<provision_result_t, provision_error_e> provision(const roots_t &roots, mode_e mode, const provision_hooks_t &hooks = {});
  }  // namespace test
#endif
}  // namespace platf::recovery_storage
