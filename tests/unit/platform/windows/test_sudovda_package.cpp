/**
 * @file tests/unit/platform/windows/test_sudovda_package.cpp
 * @brief SudoVDA package provenance regressions using private disk fixtures.
 */
// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <array>
  #include <filesystem>
  #include <fstream>
  #include <string_view>
  #include <vector>

  // lib includes
  #include <openssl/evp.h>

  // platform includes
  // clang-format off
  #include <WinSock2.h>
  #include <Windows.h>
  #include <wintrust.h>
  // clang-format on

  // local includes
  #include <src/platform/windows/sudovda_package.h>

namespace {
  namespace package = platf::sudovda::inventory;
  namespace fs = std::filesystem;

  class package_fixture_t {
  public:
    package_fixture_t() {
      wchar_t path[MAX_PATH] {};
      const auto parent = fs::temp_directory_path();
      if (GetTempFileNameW(parent.c_str(), L"mvd", 0, path) && DeleteFileW(path) && CreateDirectoryW(path, nullptr)) {
        directory = path;
      }
    }

    ~package_fixture_t() {
      if (!directory.empty()) {
        std::error_code error;
        fs::remove_all(directory, error);
        EXPECT_FALSE(error);
      }
    }

    fs::path directory;
  };

  struct contents_t {
    std::wstring_view name;
    std::string_view contents;
    package::sha256_t package::package_pin_t::*pin;
    package::package_field_e field;
  };

  constexpr std::array sample_files {
    contents_t {L"SudoVDA.inf", "Synthetic INF", &package::package_pin_t::inf, package::package_field_e::store_inf},
    contents_t {L"sudovda.cat", "Deliberately invalid catalog", &package::package_pin_t::catalog, package::package_field_e::catalog},
    contents_t {L"SudoVDA.dll", "Synthetic driver", &package::package_pin_t::driver, package::package_field_e::driver_dll}
  };

  void write_file(const fs::path &path, std::string_view contents) {
    std::ofstream output {path, std::ios::binary};
    output << contents;
    output.close();
    ASSERT_TRUE(output);
  }

  void prepare_package(const fs::path &directory, package::package_pin_t &pin) {
    for (const auto &file : sample_files) {
      write_file(directory / file.name, file.contents);
      auto &hash = pin.*file.pin;
      unsigned int written {};
      ASSERT_EQ(EVP_Digest(file.contents.data(), file.contents.size(), hash.data(), &written, EVP_sha256(), nullptr), 1);
      ASSERT_EQ(written, hash.size());
    }
  }

  void expect_error(const fs::path &directory, const package::package_pin_t &pin, package::package_errc_e code, package::package_field_e field) {
    const auto result = package::test_verify_package_files(directory, pin);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, code);
    EXPECT_EQ(result.error().field, field);
  }

  TEST(SudoVdaPackage, RefusesAnUnpopulatedExternalPin) {
    const auto result = package::verify_installed_package({});
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code, package::package_errc_e::invalid_pin);
  }

  TEST(SudoVdaPackage, RequiresACompleteLocalDirectory) {
    package_fixture_t fixture;
    ASSERT_FALSE(fixture.directory.empty());
    package::package_pin_t pin {};
    prepare_package(fixture.directory, pin);
    expect_error(L"relative", pin, package::package_errc_e::unexpected_path, package::package_field_e::driver_store);
    ASSERT_TRUE(fs::remove(fixture.directory / L"SudoVDA.dll"));
    expect_error(fixture.directory, pin, package::package_errc_e::unreadable_file, package::package_field_e::driver_dll);
  }

  TEST(SudoVdaPackage, RefusesChangedBytesInEachIndependentlyPinnedMember) {
    package_fixture_t fixture;
    ASSERT_FALSE(fixture.directory.empty());
    for (const auto &file : sample_files) {
      package::package_pin_t pin {};
      prepare_package(fixture.directory, pin);
      write_file(fixture.directory / file.name, "Changed content");
      expect_error(fixture.directory, pin, package::package_errc_e::hash_mismatch, file.field);
    }
  }

  TEST(SudoVdaPackage, MatchingRawPinsStillRequireAValidCatalog) {
    package_fixture_t fixture;
    ASSERT_FALSE(fixture.directory.empty());
    package::package_pin_t pin {};
    prepare_package(fixture.directory, pin);
    expect_error(fixture.directory, pin, package::package_errc_e::invalid_catalog, package::package_field_e::catalog);
  }

  void prepare_binding(const fs::path &directory, package::test_package_binding_t &binding, package::package_pin_t &pin) {
    const auto selected = directory / L"selected";
    const auto published = directory / L"published";
    ASSERT_TRUE(fs::create_directory(selected));
    ASSERT_TRUE(fs::create_directory(published));
    prepare_package(selected, pin);
    binding.published_inf = published / L"oem27.inf";
    write_file(binding.published_inf, sample_files[0].contents);
    binding.store_infs.fill(selected / L"SudoVDA.inf");
    package::observation_t device {};
    device.instance_id = L"ROOT\\DISPLAY\\0001";
    device.driver_inf = L"oem27.inf";
    binding.observations.fill(device);
  }

  TEST(SudoVdaPackage, RequiresIndependentTrustForBothMembers) {
    package_fixture_t fixture;
    ASSERT_FALSE(fixture.directory.empty());
    package::package_pin_t pin {};
    package::test_package_binding_t binding;
    prepare_binding(fixture.directory, binding, pin);

    const std::vector expected_members {binding.store_infs[0], binding.store_infs[0].parent_path() / L"SudoVDA.dll"};
    std::vector<fs::path> members;
    bool reject_dll = true;
    binding.verify_trust = [&](const fs::path &member, const fs::path &catalog, std::uint32_t revocation, std::uint32_t flags) -> package::test_trust_result_t {
      members.push_back(member);
      EXPECT_EQ(catalog, binding.store_infs[0].parent_path() / L"sudovda.cat");
      EXPECT_EQ(revocation, WTD_REVOKE_WHOLECHAIN);
      EXPECT_NE(flags & WTD_CACHE_ONLY_URL_RETRIEVAL, 0u);
      EXPECT_NE(flags & WTD_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT, 0u);
      EXPECT_EQ(flags & WTD_REVOCATION_CHECK_NONE, 0u);
      if (reject_dll && member == expected_members[1]) {
        return {static_cast<std::uint32_t>(TRUST_E_SUBJECT_NOT_TRUSTED), std::nullopt};
      }
      return {0, 0};
    };

    const auto rejected = package::test_verify_package_binding(binding, pin);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error().code, package::package_errc_e::untrusted_catalog);
    EXPECT_EQ(rejected.error().field, package::package_field_e::driver_dll);
    EXPECT_EQ(members, expected_members);

    reject_dll = false;
    members.clear();
    const auto verified = package::test_verify_package_binding(binding, pin);
    ASSERT_TRUE(verified);
    EXPECT_EQ(members, expected_members);
    EXPECT_EQ(verified->device, binding.observations[0]);
    EXPECT_EQ(verified->package.inf, pin.inf);
    EXPECT_EQ(verified->package.catalog, pin.catalog);
    EXPECT_EQ(verified->package.driver, pin.driver);
  }

  TEST(SudoVdaPackage, RefusesRevokedOrUnavailableCachedRevocationEvidence) {
    package_fixture_t fixture;
    ASSERT_FALSE(fixture.directory.empty());
    package::package_pin_t pin {};
    package::test_package_binding_t binding;
    prepare_binding(fixture.directory, binding, pin);

    struct refusal_t {
      std::optional<std::uint32_t> errors;
      std::uint32_t status;
    };

    constexpr std::array refusals {
      refusal_t {CERT_TRUST_IS_REVOKED, static_cast<std::uint32_t>(CERT_E_REVOKED)},
      refusal_t {CERT_TRUST_IS_OFFLINE_REVOCATION | CERT_TRUST_REVOCATION_STATUS_UNKNOWN, static_cast<std::uint32_t>(CRYPT_E_REVOCATION_OFFLINE)},
      refusal_t {CERT_TRUST_REVOCATION_STATUS_UNKNOWN, static_cast<std::uint32_t>(CERT_E_REVOCATION_FAILURE)},
      refusal_t {std::nullopt, static_cast<std::uint32_t>(CERT_E_REVOCATION_FAILURE)}
    };
    for (const auto &refusal : refusals) {
      binding.verify_trust = [&](const auto &, const auto &, std::uint32_t, std::uint32_t) -> package::test_trust_result_t {
        return {0, refusal.errors};
      };
      const auto rejected = package::test_verify_package_binding(binding, pin);
      ASSERT_FALSE(rejected);
      EXPECT_EQ(rejected.error().code, package::package_errc_e::untrusted_catalog);
      EXPECT_EQ(rejected.error().field, package::package_field_e::store_inf);
      EXPECT_EQ(rejected.error().system_error, refusal.status);
    }
  }

  TEST(SudoVdaPackage, RechecksExactDeviceAndStoreAfterBothMemberTrustCalls) {
    package_fixture_t fixture;
    ASSERT_FALSE(fixture.directory.empty());
    package::package_pin_t pin {};
    package::test_package_binding_t binding;
    prepare_binding(fixture.directory, binding, pin);
    unsigned int trust_checks = 0;
    binding.verify_trust = [&](const auto &, const auto &, std::uint32_t, std::uint32_t) -> package::test_trust_result_t {
      ++trust_checks;
      return {0, 0};
    };

    binding.observations[1].instance_id = L"ROOT\\DISPLAY\\0002";
    const auto device_drift = package::test_verify_package_binding(binding, pin);
    ASSERT_FALSE(device_drift);
    EXPECT_EQ(device_drift.error().code, package::package_errc_e::changed);
    EXPECT_EQ(device_drift.error().field, package::package_field_e::inventory);
    EXPECT_EQ(trust_checks, 2u);

    binding.observations[1] = binding.observations[0];
    binding.store_infs[1] = binding.store_infs[0].parent_path() / L"sudovda.inf";
    trust_checks = 0;
    const auto store_drift = package::test_verify_package_binding(binding, pin);
    ASSERT_FALSE(store_drift);
    EXPECT_EQ(store_drift.error().code, package::package_errc_e::changed);
    EXPECT_EQ(store_drift.error().field, package::package_field_e::driver_store);
    EXPECT_EQ(trust_checks, 2u);
  }

  DWORD try_directory_delete_access(const fs::path &directory) {
    const auto handle = CreateFileW(directory.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      return GetLastError();
    }
    CloseHandle(handle);
    return ERROR_SUCCESS;
  }

  TEST(SudoVdaPackage, RetainedDirectoryChainDeniesConcurrentDeleteAccess) {
    package_fixture_t fixture;
    ASSERT_FALSE(fixture.directory.empty());
    wchar_t file_system[MAX_PATH] {};
    ASSERT_TRUE(GetVolumeInformationW(fixture.directory.root_path().c_str(), nullptr, 0, nullptr, nullptr, nullptr, file_system, MAX_PATH));
    if (std::wstring_view {file_system} != L"NTFS") {
      GTEST_SKIP() << "Directory sharing regression requires an NTFS fixture";
    }

    package::package_pin_t pin {};
    package::test_package_binding_t binding;
    prepare_binding(fixture.directory, binding, pin);
    const std::array directories {fixture.directory, binding.published_inf.parent_path(), binding.store_infs[0].parent_path()};
    for (const auto &directory : directories) {
      ASSERT_EQ(try_directory_delete_access(directory), ERROR_SUCCESS);
    }
    unsigned int trust_checks = 0;
    binding.verify_trust = [&](const auto &, const auto &, std::uint32_t, std::uint32_t) -> package::test_trust_result_t {
      ++trust_checks;
      for (const auto &directory : directories) {
        EXPECT_EQ(try_directory_delete_access(directory), ERROR_SHARING_VIOLATION);
      }
      return {0, 0};
    };
    const auto verified = package::test_verify_package_binding(binding, pin);
    ASSERT_TRUE(verified);
    EXPECT_EQ(trust_checks, 2u);
    for (const auto &directory : directories) {
      EXPECT_EQ(try_directory_delete_access(directory), ERROR_SUCCESS);
    }
  }
}  // namespace
#endif
