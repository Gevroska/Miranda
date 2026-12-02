/**
 * @file src/platform/windows/sudovda_inventory.h
 * @brief Passive inventory of the installed SudoVDA controller interface.
 */
#pragma once

// standard includes
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

namespace platf::sudovda::inventory {
  /** @brief Failure categories for a passive inventory attempt. */
  enum class errc_e {
    unavailable,  ///< The initial snapshot had no present interface.
    ambiguous,  ///< A snapshot contained more than one interface.
    query_failed,  ///< A Windows query failed.
    missing,  ///< Required identity metadata was absent.
    malformed,  ///< A result did not have the expected type or layout.
    unexpected_identity,  ///< The observed interface or devnode did not match the supported identity.
    changed  ///< A repeat observation differed or the interface disappeared.
  };

  /** @brief Location of an inventory failure without host-specific identifiers. */
  enum class field_e {
    device_interface,
    device_instance,
    hardware_ids,
    matching_device_id,
    driver_inf,
    driver_provider,
    exclusive,
    security,
    snapshot
  };

  /** @brief Structured diagnostics for inventory callers. */
  struct failure_t {
    errc_e code;  ///< Failure category.
    field_e field;  ///< Where the failure was observed.
    std::uint32_t system_error {};  ///< Win32 status when a query failed, or zero for local validation.
  };

  /** @brief PnP identity and configuration observed on the bound device instance. */
  struct observation_t {
    std::wstring interface_path;  ///< Opaque interface path returned by SetupAPI.
    std::wstring instance_id;  ///< Instance ID returned for that exact interface's devnode.
    std::vector<std::wstring> hardware_ids;  ///< Hardware IDs in the order reported by Windows.
    std::wstring matching_device_id;  ///< Hardware ID used by Windows to install the device.
    std::wstring driver_inf;  ///< Published OEM INF name reported by the devnode.
    std::wstring driver_provider;  ///< Provider reported by the devnode.
    std::optional<bool> exclusive;  ///< Per-instance Exclusive setting, if present.
    std::optional<std::wstring> security_sddl;  ///< Per-instance security descriptor string, if present.

    bool operator==(const observation_t &) const = default;
  };

  /**
   * @brief Read the same single supported SudoVDA interface in two independent SetupAPI snapshots.
   * The returned PnP properties are observations. Package authenticity and controller custody
   * require separate evidence. The two snapshots provide point-in-time consistency only.
   */
  std::expected<observation_t, failure_t> inspect();
}  // namespace platf::sudovda::inventory
