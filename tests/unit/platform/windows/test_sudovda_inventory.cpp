/**
 * @file tests/unit/platform/windows/test_sudovda_inventory.cpp
 * @brief Passive SudoVDA inventory regressions through a synthetic SetupAPI boundary.
 */
// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <array>
  #include <cstddef>
  #include <cstring>
  #include <initializer_list>
  #include <string_view>

  // local includes
  #include <src/platform/windows/sudovda.h>
  #include <src/platform/windows/sudovda_inventory_detail.h>

  // platform includes
  #include <devpkey.h>

namespace {
  namespace inventory = platf::sudovda::inventory;
  using inventory::errc_e;
  using inventory::field_e;
  using platf::sudovda::wire::interface_guid;

  constexpr GUID display_class {0x4d36e968, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
  constexpr std::wstring_view hardware_id {L"root\\sudomaker\\sudovda"};
  constexpr std::wstring_view security_sddl {L"D:P(A;;GA;;;SY)(A;;GRGW;;;WD)"};

  enum property_index_e : std::size_t {
    hardware,
    matching,
    inf,
    provider,
    exclusive,
    security,
    property_count
  };

  struct property_t {
    DEVPROPTYPE type;
    std::vector<std::byte> bytes;
    DWORD probe_error {};
    DWORD read_error {};
    std::optional<DWORD> reported_size;
  };

  property_t raw_text(DEVPROPTYPE type, std::wstring_view encoded) {
    property_t result {type, std::vector<std::byte>(encoded.size() * sizeof(wchar_t))};
    std::memcpy(result.bytes.data(), encoded.data(), result.bytes.size());
    return result;
  }

  property_t text(std::wstring_view value, DEVPROPTYPE type = DEVPROP_TYPE_STRING) {
    std::wstring encoded {value};
    encoded.push_back(L'\0');
    return raw_text(type, encoded);
  }

  property_t ids(std::initializer_list<std::wstring_view> entries) {
    std::wstring encoded;
    for (const auto entry : entries) {
      encoded.append(entry);
      encoded.push_back(L'\0');
    }
    encoded.push_back(L'\0');
    return raw_text(DEVPROP_TYPE_STRING_LIST, encoded);
  }

  struct snapshot_t {
    DWORD interface_count {1};
    DWORD open_error {};
    DWORD second_enum_error {ERROR_NO_MORE_ITEMS};
    GUID interface_class {interface_guid};
    DWORD interface_flags {SPINT_ACTIVE};
    GUID device_class {display_class};
    std::wstring path {LR"(\\?\root#display#0001#{e5bcc234-1e0c-418a-a0d4-ef8b7501414d})"};
    std::wstring instance {LR"(ROOT\DISPLAY\0001)"};
    bool unterminated_path {};
    bool unterminated_instance {};
    std::array<property_t, property_count> properties {
      ids({hardware_id}),
      text(hardware_id),
      text(L"oem27.inf"),
      text(L"SudoMaker"),
      property_t {DEVPROP_TYPE_BOOLEAN, {static_cast<std::byte>(DEVPROP_TRUE)}},
      text(security_sddl, DEVPROP_TYPE_SECURITY_DESCRIPTOR_STRING)
    };
  };

  class scripted_setupapi_t {
  public:
    scripted_setupapi_t() {
      EXPECT_EQ(active_, nullptr);
      active_ = this;
    }

    ~scripted_setupapi_t() {
      EXPECT_EQ(opened, closed);
      active_ = nullptr;
    }

    auto inspect() {
      return inventory::detail::test_inspect({get_devices, destroy_devices, enum_interfaces, get_detail, get_instance_id, get_property});
    }

    std::array<snapshot_t, 2> snapshots;
    std::size_t opened {};
    std::size_t closed {};

  private:
    static constexpr ULONG_PTR interface_token {817};
    static constexpr DWORD devinst {372};
    static constexpr ULONG_PTR devnode_token {829};
    static thread_local scripted_setupapi_t *active_;

    static snapshot_t &snapshot(HDEVINFO handle) {
      EXPECT_LT(active_->closed, active_->opened);
      EXPECT_EQ(handle, &active_->snapshots[active_->closed]);
      return *static_cast<snapshot_t *>(handle);
    }

    static BOOL failed(DWORD error) {
      SetLastError(error);
      return FALSE;
    }

    static HDEVINFO WINAPI get_devices(const GUID *guid, PCWSTR enumerator, HWND parent, DWORD flags) {
      EXPECT_TRUE(IsEqualGUID(*guid, interface_guid));
      EXPECT_EQ(enumerator, nullptr);
      EXPECT_EQ(parent, nullptr);
      EXPECT_EQ(flags, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
      EXPECT_EQ(active_->opened, active_->closed);
      if (active_->opened >= active_->snapshots.size()) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
      }
      auto &current = active_->snapshots[active_->opened];
      if (current.open_error) {
        SetLastError(current.open_error);
        return INVALID_HANDLE_VALUE;
      }
      ++active_->opened;
      return &current;
    }

    static BOOL WINAPI destroy_devices(HDEVINFO handle) {
      snapshot(handle);
      ++active_->closed;
      return TRUE;
    }

    static BOOL WINAPI enum_interfaces(HDEVINFO handle, PSP_DEVINFO_DATA filter, const GUID *guid, DWORD index, PSP_DEVICE_INTERFACE_DATA data) {
      const auto &current = snapshot(handle);
      EXPECT_EQ(filter, nullptr);
      EXPECT_TRUE(IsEqualGUID(*guid, interface_guid));
      EXPECT_EQ(data->cbSize, sizeof(*data));
      EXPECT_LT(index, 2u);
      if (index >= current.interface_count) {
        return failed(index == 1 ? current.second_enum_error : ERROR_NO_MORE_ITEMS);
      }
      data->InterfaceClassGuid = current.interface_class;
      data->Flags = current.interface_flags;
      data->Reserved = interface_token + index;
      return TRUE;
    }

    static BOOL WINAPI get_detail(HDEVINFO handle, PSP_DEVICE_INTERFACE_DATA data, PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail, DWORD bytes, PDWORD required, PSP_DEVINFO_DATA node) {
      const auto &current = snapshot(handle);
      EXPECT_EQ(data->Reserved, interface_token);
      const auto path_bytes = (current.path.size() + 1) * sizeof(wchar_t);
      // Include padding to exercise bounds independently of the allocation size.
      *required = static_cast<DWORD>(sizeof(*detail) + path_bytes);
      if (!detail) {
        EXPECT_EQ(bytes, 0u);
        EXPECT_EQ(node, nullptr);
        return failed(ERROR_INSUFFICIENT_BUFFER);
      }
      EXPECT_EQ(bytes, *required);
      EXPECT_EQ(detail->cbSize, sizeof(*detail));
      EXPECT_EQ(node->cbSize, sizeof(*node));
      std::memcpy(reinterpret_cast<std::byte *>(detail) + offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath), current.path.c_str(), current.unterminated_path ? path_bytes - sizeof(wchar_t) : path_bytes);
      node->ClassGuid = current.device_class;
      node->DevInst = devinst;
      node->Reserved = devnode_token;
      return TRUE;
    }

    static void expect_bound_devnode(PSP_DEVINFO_DATA node) {
      EXPECT_EQ(node->cbSize, sizeof(*node));
      EXPECT_EQ(node->DevInst, devinst);
      EXPECT_EQ(node->Reserved, devnode_token);
    }

    static BOOL WINAPI get_instance_id(HDEVINFO handle, PSP_DEVINFO_DATA node, PWSTR value, DWORD chars, PDWORD required) {
      const auto &current = snapshot(handle);
      expect_bound_devnode(node);
      *required = static_cast<DWORD>(current.instance.size() + 1);
      if (chars < *required) {
        return failed(ERROR_INSUFFICIENT_BUFFER);
      }
      std::memcpy(value, current.instance.c_str(), (*required - current.unterminated_instance) * sizeof(wchar_t));
      return TRUE;
    }

    static BOOL WINAPI get_property(HDEVINFO handle, PSP_DEVINFO_DATA node, const DEVPROPKEY *key, DEVPROPTYPE *type, PBYTE value, DWORD bytes, PDWORD required, DWORD flags) {
      const auto &current = snapshot(handle);
      expect_bound_devnode(node);
      EXPECT_EQ(flags, 0u);
      const std::array<const DEVPROPKEY *, property_count> keys {
        &DEVPKEY_Device_HardwareIds,
        &DEVPKEY_Device_MatchingDeviceId,
        &DEVPKEY_Device_DriverInfPath,
        &DEVPKEY_Device_DriverProvider,
        &DEVPKEY_Device_Exclusive,
        &DEVPKEY_Device_SecuritySDS
      };
      for (std::size_t index = 0; index < keys.size(); ++index) {
        if (key->pid != keys[index]->pid || !IsEqualGUID(key->fmtid, keys[index]->fmtid)) {
          continue;
        }
        const auto &entry = current.properties[index];
        const auto size = static_cast<DWORD>(entry.bytes.size());
        if (!value) {
          EXPECT_EQ(bytes, 0u);
          *required = size;
          return failed(entry.probe_error ? entry.probe_error : ERROR_INSUFFICIENT_BUFFER);
        }
        EXPECT_EQ(bytes, size);
        if (entry.read_error) {
          return failed(entry.read_error);
        }
        *required = entry.reported_size.value_or(size);
        *type = entry.type;
        std::memcpy(value, entry.bytes.data(), size);
        return TRUE;
      }
      ADD_FAILURE() << "Unexpected device property query";
      return failed(ERROR_INVALID_PARAMETER);
    }
  };

  thread_local scripted_setupapi_t *scripted_setupapi_t::active_ {};

  void expect_failure(scripted_setupapi_t &api, errc_e code, field_e field, std::optional<DWORD> error = std::nullopt) {
    const auto result = api.inspect();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, code);
    EXPECT_EQ(result.error().field, field);
    if (error) {
      EXPECT_EQ(result.error().system_error, *error);
    }
  }

  TEST(SudoVdaInventory, ReportsOnlyTheMatchedDevnodeFromTwoFreshSnapshots) {
    scripted_setupapi_t api;
    const auto result = api.inspect();
    ASSERT_TRUE(result);
    EXPECT_EQ(api.opened, 2u);
    EXPECT_EQ(result->interface_path, api.snapshots[0].path);
    EXPECT_EQ(result->instance_id, api.snapshots[0].instance);
    EXPECT_EQ(result->hardware_ids, std::vector<std::wstring> {std::wstring {hardware_id}});
    EXPECT_EQ(result->matching_device_id, hardware_id);
    EXPECT_EQ(result->driver_inf, L"oem27.inf");
    EXPECT_EQ(result->driver_provider, L"SudoMaker");
    EXPECT_EQ(result->exclusive, std::optional {true});
    EXPECT_EQ(result->security_sddl, security_sddl);
  }

  TEST(SudoVdaInventory, DistinguishesAbsentFromFalsePolicyProperties) {
    {
      scripted_setupapi_t api;
      for (auto &current : api.snapshots) {
        current.properties[exclusive].probe_error = ERROR_NOT_FOUND;
        current.properties[security].probe_error = ERROR_NOT_FOUND;
      }
      const auto result = api.inspect();
      ASSERT_TRUE(result);
      EXPECT_EQ(result->exclusive, std::nullopt);
      EXPECT_EQ(result->security_sddl, std::nullopt);
    }
    {
      scripted_setupapi_t api;
      for (auto &current : api.snapshots) {
        current.properties[exclusive].bytes = {static_cast<std::byte>(DEVPROP_FALSE)};
      }
      const auto result = api.inspect();
      ASSERT_TRUE(result);
      EXPECT_EQ(result->exclusive, std::optional {false});
      EXPECT_EQ(result->security_sddl, security_sddl);
    }
  }

  TEST(SudoVdaInventory, RefusesAbsentAmbiguousOrFailedEnumeration) {
    {
      scripted_setupapi_t api;
      api.snapshots[0].interface_count = 0;
      expect_failure(api, errc_e::unavailable, field_e::device_interface, ERROR_NO_MORE_ITEMS);
      EXPECT_EQ(api.opened, 1u);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].interface_count = 2;
      expect_failure(api, errc_e::ambiguous, field_e::device_interface);
      EXPECT_EQ(api.opened, 1u);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].second_enum_error = ERROR_ACCESS_DENIED;
      expect_failure(api, errc_e::query_failed, field_e::device_interface, ERROR_ACCESS_DENIED);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].open_error = ERROR_ACCESS_DENIED;
      expect_failure(api, errc_e::query_failed, field_e::device_interface, ERROR_ACCESS_DENIED);
      EXPECT_EQ(api.opened, 0u);
    }
  }

  TEST(SudoVdaInventory, RefusesWrongOrInactiveInterfaceAndWrongDeviceClass) {
    {
      scripted_setupapi_t api;
      api.snapshots[0].interface_class = {};
      expect_failure(api, errc_e::unexpected_identity, field_e::device_interface);
    }
    for (const DWORD flags : {0, SPINT_ACTIVE | SPINT_REMOVED}) {
      scripted_setupapi_t api;
      api.snapshots[0].interface_flags = flags;
      expect_failure(api, errc_e::unexpected_identity, field_e::device_interface);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].device_class = {};
      expect_failure(api, errc_e::unexpected_identity, field_e::device_instance);
    }
  }

  TEST(SudoVdaInventory, RefusesUnterminatedInterfacePathOrInstanceId) {
    {
      scripted_setupapi_t api;
      api.snapshots[0].unterminated_path = true;
      expect_failure(api, errc_e::malformed, field_e::device_interface);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].unterminated_instance = true;
      expect_failure(api, errc_e::malformed, field_e::device_instance);
    }
  }

  TEST(SudoVdaInventory, RefusesUnsupportedHardwareMatchingIdProviderOrInf) {
    const std::array fields {field_e::hardware_ids, field_e::matching_device_id, field_e::driver_inf, field_e::driver_provider};
    const std::array inputs {ids({L"SudoVDA"}), text(L"SudoVDA"), text(LR"(C:\Windows\INF\oem27.inf)"), text(L"Unknown")};
    for (std::size_t index = 0; index < fields.size(); ++index) {
      scripted_setupapi_t api;
      api.snapshots[0].properties[index] = inputs[index];
      expect_failure(api, errc_e::unexpected_identity, fields[index]);
    }
  }

  TEST(SudoVdaInventory, RefusesMissingOrMalformedRequiredMetadata) {
    const std::array fields {field_e::hardware_ids, field_e::matching_device_id, field_e::driver_inf, field_e::driver_provider};
    for (std::size_t index = 0; index < fields.size(); ++index) {
      scripted_setupapi_t api;
      api.snapshots[0].properties[index].probe_error = ERROR_NOT_FOUND;
      expect_failure(api, errc_e::missing, fields[index], ERROR_NOT_FOUND);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].properties[hardware].bytes.resize(api.snapshots[0].properties[hardware].bytes.size() - sizeof(wchar_t));
      expect_failure(api, errc_e::malformed, field_e::hardware_ids);
    }
    {
      scripted_setupapi_t api;
      constexpr wchar_t embedded_nul[] {L"oem27.inf\0other"};
      api.snapshots[0].properties[inf] = raw_text(DEVPROP_TYPE_STRING, {embedded_nul, std::size(embedded_nul)});
      expect_failure(api, errc_e::malformed, field_e::driver_inf);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].properties[provider].type = DEVPROP_TYPE_STRING_LIST;
      expect_failure(api, errc_e::malformed, field_e::driver_provider);
    }
  }

  TEST(SudoVdaInventory, RefusesMalformedOrFailedPolicyQueries) {
    {
      scripted_setupapi_t api;
      api.snapshots[0].properties[exclusive].bytes = {std::byte {1}};
      expect_failure(api, errc_e::malformed, field_e::exclusive);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].properties[security] = text(L"D:(Unknown)", DEVPROP_TYPE_SECURITY_DESCRIPTOR_STRING);
      expect_failure(api, errc_e::malformed, field_e::security);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].properties[security].probe_error = ERROR_ACCESS_DENIED;
      expect_failure(api, errc_e::query_failed, field_e::security, ERROR_ACCESS_DENIED);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].properties[exclusive].read_error = ERROR_NOT_FOUND;
      expect_failure(api, errc_e::changed, field_e::exclusive, ERROR_NOT_FOUND);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[0].properties[security].reported_size = 1;
      expect_failure(api, errc_e::malformed, field_e::security);
    }
  }

  TEST(SudoVdaInventory, RefusesASecondSnapshotWithChangedIdentityOrPolicy) {
    {
      scripted_setupapi_t api;
      api.snapshots[1].interface_count = 0;
      expect_failure(api, errc_e::changed, field_e::snapshot, ERROR_NO_MORE_ITEMS);
    }
    {
      scripted_setupapi_t api;
      api.snapshots[1].interface_count = 2;
      expect_failure(api, errc_e::ambiguous, field_e::device_interface);
    }
    for (const auto change : std::array<void (*)(snapshot_t &), 6> {
           [](auto &current) {
             current.path += L"changed";
           },
           [](auto &current) {
             current.instance = LR"(ROOT\DISPLAY\0002)";
           },
           [](auto &current) {
             current.properties[hardware] = ids({hardware_id, L"SecondId"});
           },
           [](auto &current) {
             current.properties[inf] = text(L"oem28.inf");
           },
           [](auto &current) {
             current.properties[exclusive].probe_error = ERROR_NOT_FOUND;
           },
           [](auto &current) {
             current.properties[security] = text(L"D:P(A;;GA;;;SY)", DEVPROP_TYPE_SECURITY_DESCRIPTOR_STRING);
           }
         }) {
      scripted_setupapi_t api;
      change(api.snapshots[1]);
      expect_failure(api, errc_e::changed, field_e::snapshot);
      EXPECT_EQ(api.opened, 2u);
    }
  }
}  // namespace
#endif
