/**
 * @file src/platform/windows/sudovda_inventory.cpp
 * @brief Read-only SetupAPI inspection of the bound SudoVDA devnode.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>

// local includes
#include "sudovda_inventory_detail.h"

// platform includes
#include <cfgmgr32.h>
#include <sddl.h>
// Define the device property keys in this translation unit.
// clang-format off
#include <initguid.h>
#include <devpkey.h>
// clang-format on

// local includes
#include "sudovda.h"

namespace platf::sudovda::inventory {
  namespace {
    // Pinned SudoVDA public header and INF at a4b09fa2aa731a964d0cb5d139cb1e6240e4da12.
    constexpr GUID display_class {0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
    constexpr std::wstring_view hardware_id {L"ROOT\\SUDOMAKER\\SUDOVDA"};
    constexpr std::wstring_view provider {L"SudoMaker"};
    constexpr DWORD max_query_bytes {65536};

    std::unexpected<failure_t> fail(errc_e code, field_e field, DWORD system_error = ERROR_SUCCESS) {
      return std::unexpected(failure_t {code, field, system_error});
    }

    bool ordinal_equal(std::wstring_view first, std::wstring_view second) {
      return first.size() == second.size() && CompareStringOrdinal(first.data(), static_cast<int>(first.size()), second.data(), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
    }

    bool published_oem_inf(std::wstring_view name) {
      return name.size() >= 8 && name.size() <= 11 && ordinal_equal(name.substr(0, 3), L"oem") &&
             ordinal_equal(name.substr(name.size() - 4), L".inf") && std::ranges::all_of(name.substr(3, name.size() - 7), [](wchar_t character) {
               return character >= L'0' && character <= L'9';
             });
    }

    std::expected<std::wstring, failure_t> decode_wide_bytes(std::span<const std::byte> bytes, field_e field) {
      if (bytes.empty() || bytes.size() % sizeof(wchar_t) != 0) {
        return fail(errc_e::malformed, field);
      }
      std::wstring value(bytes.size() / sizeof(wchar_t), L'\0');
      std::memcpy(value.data(), bytes.data(), bytes.size());
      return value;
    }

    std::expected<std::wstring, failure_t> decode_property_string(std::span<const std::byte> bytes, field_e field) {
      auto value = decode_wide_bytes(bytes, field);
      if (!value) {
        return value;
      }
      if (value->size() < 2 || value->find(L'\0') != value->size() - 1) {
        return fail(errc_e::malformed, field);
      }
      value->pop_back();
      return value;
    }

    std::expected<std::vector<std::wstring>, failure_t> decode_hardware_ids(std::span<const std::byte> bytes) {
      constexpr auto field = field_e::hardware_ids;
      auto value = decode_wide_bytes(bytes, field);
      if (!value) {
        return std::unexpected(value.error());
      }
      std::vector<std::wstring> ids;
      std::wstring_view remaining {*value};
      while (remaining.size() > 1) {
        const auto end = remaining.find(L'\0');
        if (end == 0 || end >= MAX_DEVICE_ID_LEN) {
          return fail(errc_e::malformed, field);
        }
        ids.emplace_back(remaining.substr(0, end));
        remaining.remove_prefix(end + 1);
      }
      if (ids.empty() || remaining.size() != 1 || remaining.front() != L'\0') {
        return fail(errc_e::malformed, field);
      }
      return ids;
    }

    struct device_set_t {
      HDEVINFO handle;
      const detail::setupapi_t &api;

      ~device_set_t() {
        if (handle != INVALID_HANDLE_VALUE) {
          api.destroy_devices(handle);
        }
      }
    };

    template<typename T>
    std::expected<std::optional<T>, failure_t> observe_property(std::expected<T, failure_t> value) {
      if (value) {
        return std::move(*value);
      }
      if (value.error().code == errc_e::missing) {
        return std::nullopt;
      }
      return std::unexpected(value.error());
    }

    class device_properties_t {
    public:
      device_properties_t(const device_set_t &devices, SP_DEVINFO_DATA &device):
          devices_ {devices},
          device_ {device} {}

      std::expected<std::vector<std::byte>, failure_t> read(const DEVPROPKEY &key, DEVPROPTYPE expected, field_e field) const {
        DEVPROPTYPE type {};
        DWORD bytes {};
        if (devices_.api.get_property(devices_.handle, &device_, &key, &type, nullptr, 0, &bytes, 0)) {
          return fail(errc_e::malformed, field);
        }
        const auto error = GetLastError();
        if (error == ERROR_NOT_FOUND) {
          return fail(errc_e::missing, field, error);
        }
        if (error != ERROR_INSUFFICIENT_BUFFER) {
          return fail(errc_e::query_failed, field, error);
        }
        if (!bytes || bytes > max_query_bytes) {
          return fail(errc_e::malformed, field);
        }

        std::vector<std::byte> storage(bytes, std::byte {0x7f});
        DWORD returned {};
        if (!devices_.api.get_property(devices_.handle, &device_, &key, &type, reinterpret_cast<PBYTE>(storage.data()), bytes, &returned, 0)) {
          const auto read_error = GetLastError();
          const auto code = (read_error == ERROR_NOT_FOUND || read_error == ERROR_INSUFFICIENT_BUFFER) ? errc_e::changed : errc_e::query_failed;
          return fail(code, field, read_error);
        }
        if (returned != bytes || type != expected) {
          return fail(errc_e::malformed, field);
        }
        return storage;
      }

      std::expected<std::wstring, failure_t> text(const DEVPROPKEY &key, DEVPROPTYPE type, field_e field) const {
        return read(key, type, field).and_then([field](const auto &bytes) {
          return decode_property_string(bytes, field);
        });
      }

      std::expected<std::vector<std::wstring>, failure_t> hardware_ids() const {
        return read(DEVPKEY_Device_HardwareIds, DEVPROP_TYPE_STRING_LIST, field_e::hardware_ids).and_then(decode_hardware_ids);
      }

      std::expected<bool, failure_t> exclusive() const {
        constexpr auto field = field_e::exclusive;
        return read(DEVPKEY_Device_Exclusive, DEVPROP_TYPE_BOOLEAN, field).and_then([](const auto &bytes) -> std::expected<bool, failure_t> {
          if (bytes.size() != sizeof(DEVPROP_BOOLEAN) || (bytes.front() != static_cast<std::byte>(DEVPROP_TRUE) && bytes.front() != static_cast<std::byte>(DEVPROP_FALSE))) {
            return fail(errc_e::malformed, field);
          }
          return bytes.front() == static_cast<std::byte>(DEVPROP_TRUE);
        });
      }

      std::expected<std::wstring, failure_t> security_sddl() const {
        constexpr auto field = field_e::security;
        auto sddl = text(DEVPKEY_Device_SecuritySDS, DEVPROP_TYPE_SECURITY_DESCRIPTOR_STRING, field);
        if (!sddl) {
          return sddl;
        }
        PSECURITY_DESCRIPTOR descriptor {};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl->c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
          return fail(errc_e::malformed, field, GetLastError());
        }
        LocalFree(descriptor);
        return sddl;
      }

    private:
      const device_set_t &devices_;
      SP_DEVINFO_DATA &device_;
    };

    std::expected<std::wstring, failure_t> interface_detail(const device_set_t &devices, SP_DEVICE_INTERFACE_DATA &interface_data, SP_DEVINFO_DATA &device) {
      constexpr auto field = field_e::device_interface;
      constexpr auto path_offset = offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath);
      DWORD bytes {};
      if (devices.api.get_detail(devices.handle, &interface_data, nullptr, 0, &bytes, nullptr)) {
        return fail(errc_e::malformed, field);
      }
      const auto error = GetLastError();
      if (error != ERROR_INSUFFICIENT_BUFFER) {
        return fail(errc_e::query_failed, field, error);
      }
      if (bytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) || bytes > max_query_bytes) {
        return fail(errc_e::malformed, field);
      }
      std::vector<std::byte> storage(bytes, std::byte {0xff});
      auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(storage.data());
      detail->cbSize = sizeof(*detail);
      DWORD returned {};
      if (!devices.api.get_detail(devices.handle, &interface_data, detail, bytes, &returned, &device)) {
        return fail(errc_e::query_failed, field, GetLastError());
      }
      if (returned != bytes) {
        return fail(errc_e::changed, field);
      }

      // The path is opaque. The API can reserve structure padding after its terminator.
      auto path = decode_wide_bytes(std::span {storage}.subspan(path_offset), field);
      if (!path) {
        return path;
      }
      const auto end = path->find(L'\0');
      if (end == 0 || end == std::wstring::npos) {
        return fail(errc_e::malformed, field);
      }
      path->resize(end);
      return path;
    }

    std::expected<std::wstring, failure_t> instance_id(const device_set_t &devices, SP_DEVINFO_DATA &device) {
      constexpr auto field = field_e::device_instance;
      std::array<wchar_t, MAX_DEVICE_ID_LEN> id;
      id.fill(L'\uffff');
      DWORD returned {};
      if (!devices.api.get_instance_id(devices.handle, &device, id.data(), static_cast<DWORD>(id.size()), &returned)) {
        return fail(errc_e::query_failed, field, GetLastError());
      }
      if (returned < 2 || returned > id.size()) {
        return fail(errc_e::malformed, field);
      }
      const std::wstring_view value {id.data(), returned};
      if (value.find(L'\0') != returned - 1) {
        return fail(errc_e::malformed, field);
      }
      return std::wstring {value.substr(0, returned - 1)};
    }

    std::expected<observation_t, failure_t> read_snapshot(const detail::setupapi_t &api) {
      constexpr auto field = field_e::device_interface;
      const device_set_t devices {api.get_devices(&wire::interface_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE), api};
      if (devices.handle == INVALID_HANDLE_VALUE) {
        return fail(errc_e::query_failed, field, GetLastError());
      }
      SP_DEVICE_INTERFACE_DATA interface_data {};
      interface_data.cbSize = sizeof(interface_data);
      if (!api.enum_interfaces(devices.handle, nullptr, &wire::interface_guid, 0, &interface_data)) {
        const auto error = GetLastError();
        return fail(error == ERROR_NO_MORE_ITEMS ? errc_e::unavailable : errc_e::query_failed, field, error);
      }
      SP_DEVICE_INTERFACE_DATA next {};
      next.cbSize = sizeof(next);
      if (api.enum_interfaces(devices.handle, nullptr, &wire::interface_guid, 1, &next)) {
        return fail(errc_e::ambiguous, field);
      }
      if (const auto error = GetLastError(); error != ERROR_NO_MORE_ITEMS) {
        return fail(errc_e::query_failed, field, error);
      }
      if (!IsEqualGUID(interface_data.InterfaceClassGuid, wire::interface_guid) || !(interface_data.Flags & SPINT_ACTIVE) || (interface_data.Flags & SPINT_REMOVED)) {
        return fail(errc_e::unexpected_identity, field);
      }

      SP_DEVINFO_DATA device {};
      device.cbSize = sizeof(device);
      auto path = interface_detail(devices, interface_data, device);
      if (!path) {
        return std::unexpected(path.error());
      }
      if (!IsEqualGUID(device.ClassGuid, display_class)) {
        return fail(errc_e::unexpected_identity, field_e::device_instance);
      }
      auto id = instance_id(devices, device);
      if (!id) {
        return std::unexpected(id.error());
      }

      const device_properties_t properties {devices, device};
      auto ids = properties.hardware_ids();
      if (!ids) {
        return std::unexpected(ids.error());
      }
      if (!std::ranges::any_of(*ids, [](const auto &entry) {
            return ordinal_equal(entry, hardware_id);
          })) {
        return fail(errc_e::unexpected_identity, field_e::hardware_ids);
      }
      auto matching_id = properties.text(DEVPKEY_Device_MatchingDeviceId, DEVPROP_TYPE_STRING, field_e::matching_device_id);
      if (!matching_id) {
        return std::unexpected(matching_id.error());
      }
      if (!ordinal_equal(*matching_id, hardware_id)) {
        return fail(errc_e::unexpected_identity, field_e::matching_device_id);
      }
      auto inf = properties.text(DEVPKEY_Device_DriverInfPath, DEVPROP_TYPE_STRING, field_e::driver_inf);
      if (!inf) {
        return std::unexpected(inf.error());
      }
      if (!published_oem_inf(*inf)) {
        return fail(errc_e::unexpected_identity, field_e::driver_inf);
      }
      auto owner = properties.text(DEVPKEY_Device_DriverProvider, DEVPROP_TYPE_STRING, field_e::driver_provider);
      if (!owner) {
        return std::unexpected(owner.error());
      }
      if (!ordinal_equal(*owner, provider)) {
        return fail(errc_e::unexpected_identity, field_e::driver_provider);
      }

      auto exclusive = observe_property(properties.exclusive());
      if (!exclusive) {
        return std::unexpected(exclusive.error());
      }
      auto security = observe_property(properties.security_sddl());
      if (!security) {
        return std::unexpected(security.error());
      }
      return observation_t {std::move(*path), std::move(*id), std::move(*ids), std::move(*matching_id), std::move(*inf), std::move(*owner), std::move(*exclusive), std::move(*security)};
    }

    std::expected<observation_t, failure_t> inspect_with(const detail::setupapi_t &api) {
      auto first = read_snapshot(api);
      if (!first) {
        return first;
      }
      auto second = read_snapshot(api);
      if (!second) {
        if (second.error().code == errc_e::unavailable) {
          return fail(errc_e::changed, field_e::snapshot, second.error().system_error);
        }
        return second;
      }
      if (*first != *second) {
        return fail(errc_e::changed, field_e::snapshot);
      }
      return second;
    }
  }  // namespace

  std::expected<observation_t, failure_t> inspect() {
    return inspect_with({SetupDiGetClassDevsW, SetupDiDestroyDeviceInfoList, SetupDiEnumDeviceInterfaces, SetupDiGetDeviceInterfaceDetailW, SetupDiGetDeviceInstanceIdW, SetupDiGetDevicePropertyW});
  }

#ifdef SUNSHINE_TESTS
  std::expected<observation_t, failure_t> detail::test_inspect(const setupapi_t &api) {
    return inspect_with(api);
  }
#endif
}  // namespace platf::sudovda::inventory
