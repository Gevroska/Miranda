/**
 * @file src/platform/windows/sudovda_package.h
 * @brief Offline verification of the package selected by the SudoVDA devnode.
 */
#pragma once

// standard includes
#include <array>
#include <cstdint>
#include <expected>
#ifdef SUNSHINE_TESTS
  #include <filesystem>
  #include <functional>
#endif
#include <optional>

// local includes
#include "sudovda_inventory.h"

namespace platf::sudovda::inventory {
  using sha256_t = std::array<std::uint8_t, 32>;

  /**
   * @brief Raw file SHA-256 identities supplied by an independently trusted package policy.
   * Each field covers every file byte. A caller must obtain these pins independently of the
   * machine and files being inspected. The verifier has no built-in trusted package pins.
   */
  struct package_pin_t {
    sha256_t inf {};  ///< SudoVDA.inf, including the identical published OEM copy.
    sha256_t catalog {};  ///< sudovda.cat.
    sha256_t driver {};  ///< SudoVDA.dll.
  };

  /** @brief The stable device and exact package identity observed during verification. */
  struct package_observation_t {
    observation_t device;  ///< Device on which Windows selected this package.
    package_pin_t package;  ///< Independently supplied file identities confirmed by the verifier.
  };

  /** @brief Location of a package verification failure without local paths. */
  enum class package_field_e {
    inventory,
    driver_store,
    published_inf,
    store_inf,
    catalog,
    driver_dll
  };

  /** @brief Refusal categories for Windows package provenance. */
  enum class package_errc_e {
    invalid_pin,
    inventory_failed,
    query_failed,
    unexpected_path,
    wrong_inf_metadata,
    unreadable_file,
    hash_mismatch,
    invalid_catalog,
    missing_catalog_member,
    untrusted_catalog,
    changed
  };

  /** @brief Structured diagnostics with Win32 or WinTrust status, where applicable. */
  struct package_failure_t {
    package_errc_e code;  ///< Failure category.
    package_field_e field;  ///< Refused input or failed operation.
    std::uint32_t system_error {};  ///< Native status, when available.
    std::optional<failure_t> inventory_failure;  ///< Detailed inventory failure, when applicable.
  };

  /**
   * @brief Verify a stable device observation and the pinned files of its selected package.
   * Uses local Windows driver trust policy with cache-only retrieval. This result is point-in-time
   * package provenance. Driver control, custody and the loaded image require separate evidence.
   */
  std::expected<package_observation_t, package_failure_t> verify_installed_package(const package_pin_t &pin);

#ifdef SUNSHINE_TESTS
  /** @brief Run the same package file and catalog verifier on an unopened, private test package. */
  std::expected<void, package_failure_t> test_verify_package_files(const std::filesystem::path &directory, const package_pin_t &pin);

  /** @brief Synthetic result from one Windows driver policy invocation. */
  struct test_trust_result_t {
    std::uint32_t status {};  ///< WinTrust result.
    std::optional<std::uint32_t> chain_errors;  ///< Signer and timestamp chain errors, if available.
  };

  /** @brief Supply inventory, package mapping and trust results while retaining real NTFS file holds. */
  struct test_package_binding_t {
    std::array<observation_t, 2> observations;
    std::array<std::filesystem::path, 2> store_infs;
    std::filesystem::path published_inf;
    std::function<test_trust_result_t(const std::filesystem::path &member, const std::filesystem::path &catalog, std::uint32_t revocation, std::uint32_t flags)> verify_trust;
  };

  /** @brief Exercise production binding and member trust orchestration with scripted native results. */
  std::expected<package_observation_t, package_failure_t> test_verify_package_binding(const test_package_binding_t &binding, const package_pin_t &pin);
#endif
}  // namespace platf::sudovda::inventory
