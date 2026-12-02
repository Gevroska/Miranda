/**
 * @file src/platform/windows/sudovda_inventory_detail.h
 * @brief Internal SetupAPI call boundary for passive inventory tests.
 */
#pragma once

// platform includes
// WinSock2.h must be included before Windows.h.
// clang-format off
#include <WinSock2.h>
#include <Windows.h>
// clang-format on
#include <setupapi.h>

// local includes
#include "sudovda_inventory.h"

namespace platf::sudovda::inventory::detail {
  /** @brief Only the SetupAPI functions required for a passive inspection. */
  struct setupapi_t {
    decltype(&SetupDiGetClassDevsW) get_devices;
    decltype(&SetupDiDestroyDeviceInfoList) destroy_devices;
    decltype(&SetupDiEnumDeviceInterfaces) enum_interfaces;
    decltype(&SetupDiGetDeviceInterfaceDetailW) get_detail;
    decltype(&SetupDiGetDeviceInstanceIdW) get_instance_id;
    decltype(&SetupDiGetDevicePropertyW) get_property;
  };

#ifdef SUNSHINE_TESTS
  /** @brief Inspect through injected SetupAPI functions using the production control flow. */
  std::expected<observation_t, failure_t> test_inspect(const setupapi_t &api);
#endif
}  // namespace platf::sudovda::inventory::detail
