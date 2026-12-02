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

  // lib includes
  #include <openssl/evp.h>

  // platform includes
  // clang-format off
  #include <WinSock2.h>
  #include <Windows.h>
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
}  // namespace
#endif
