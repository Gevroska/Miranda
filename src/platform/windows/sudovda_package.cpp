/**
 * @file src/platform/windows/sudovda_package.cpp
 * @brief Read-only SudoVDA Driver Store identity and catalog verification.
 */
#include "sudovda_package.h"

// standard includes
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <openssl/evp.h>

// platform includes
// WinSock2.h must be included before Windows.h, and WinTrust before MSCat.
// clang-format off
#include <WinSock2.h>
#include <Windows.h>
#include <wintrust.h>
#include <mscat.h>
// clang-format on
#include <setupapi.h>
#include <softpub.h>

#if defined(__MINGW32__)
// MinGW's SetupAPI import library exports these documented entry points, but its header omits them.
extern "C" {
  WINSETUPAPI BOOL WINAPI SetupGetInfDriverStoreLocationW(PCWSTR, PSP_ALTPLATFORM_INFO, PCWSTR, PWSTR, DWORD, PDWORD);
  WINSETUPAPI BOOL WINAPI SetupGetInfPublishedNameW(PCWSTR, PWSTR, DWORD, PDWORD);
}
#endif

namespace platf::sudovda::inventory {
  namespace {
    template<typename T>
    using result_t = std::expected<T, package_failure_t>;

    using field = package_field_e;
    using errc = package_errc_e;
    using file_handle_t = std::unique_ptr<void, decltype(&CloseHandle)>;

    // Pinned SudoVDA INF has one adjacent catalog and one source DLL.
    constexpr wchar_t inf_name[] = L"SudoVDA.inf";
    constexpr wchar_t catalog_name[] = L"sudovda.cat";
    constexpr wchar_t driver_name[] = L"SudoVDA.dll";
    constexpr std::uint64_t max_file_size = 64 * 1024 * 1024;

    std::unexpected<package_failure_t> fail(errc code, field location, DWORD system_error = ERROR_SUCCESS) {
      return std::unexpected(package_failure_t {code, location, system_error});
    }

    bool equal_name(std::wstring_view first, std::wstring_view second) {
      return first.size() == second.size() && CompareStringOrdinal(first.data(), static_cast<int>(first.size()), second.data(), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
    }

    template<std::size_t n>
    std::wstring_view terminated_text(const wchar_t (&buffer)[n]) {
      const auto end = std::find(buffer, buffer + n, L'\0');
      if (end == buffer + n) {
        return {};
      }
      return {buffer, end};
    }

    bool valid_pin(const package_pin_t &pin) {
      const auto populated = [](const sha256_t &hash) {
        return std::ranges::any_of(hash, [](std::uint8_t byte) {
          return byte != 0;
        });
      };
      return populated(pin.inf) && populated(pin.catalog) && populated(pin.driver);
    }

    struct package_paths_t {
      std::filesystem::path published_inf;
      std::filesystem::path store_inf;
    };

    result_t<package_paths_t> resolve_paths(const observation_t &device) {
      wchar_t windows[MAX_PATH] {};
      wchar_t system[MAX_PATH] {};
      const auto windows_size = GetSystemWindowsDirectoryW(windows, MAX_PATH);
      if (!windows_size || windows_size >= MAX_PATH) {
        return fail(errc::query_failed, field::driver_store, windows_size ? ERROR_INSUFFICIENT_BUFFER : GetLastError());
      }
      const auto system_size = GetSystemDirectoryW(system, MAX_PATH);
      if (!system_size || system_size >= MAX_PATH) {
        return fail(errc::query_failed, field::driver_store, system_size ? ERROR_INSUFFICIENT_BUFFER : GetLastError());
      }

      const auto published = std::filesystem::path {windows} / L"INF" / device.driver_inf;
      const auto repository = std::filesystem::path {system} / L"DriverStore" / L"FileRepository";
      wchar_t store_path[MAX_PATH] {};
      if (!SetupGetInfDriverStoreLocationW(published.c_str(), nullptr, nullptr, store_path, MAX_PATH, nullptr)) {
        return fail(errc::query_failed, field::driver_store, GetLastError());
      }
      const std::filesystem::path store {terminated_text(store_path)};
      const auto folder = store.parent_path();
      if (!store.is_absolute() || store != store.lexically_normal() || !equal_name(store.filename().native(), inf_name) || !equal_name(folder.parent_path().native(), repository.native())) {
        return fail(errc::unexpected_path, field::driver_store);
      }

      wchar_t reverse[MAX_PATH] {};
      if (!SetupGetInfPublishedNameW(store.c_str(), reverse, MAX_PATH, nullptr)) {
        return fail(errc::query_failed, field::published_inf, GetLastError());
      }
      // Some SetupAPI versions return only the published basename. It must still match
      // the observed OEM name exactly. File access uses the independently anchored path.
      const auto resolved_published = terminated_text(reverse);
      if (!equal_name(resolved_published, published.native()) && !equal_name(resolved_published, device.driver_inf)) {
        return fail(errc::unexpected_path, field::published_inf);
      }
      return package_paths_t {published, store};
    }

    result_t<std::wstring> query_catalog_name(const std::filesystem::path &published_inf) {
      DWORD required {};
      if (!SetupGetInfInformationW(published_inf.c_str(), INFINFO_INF_NAME_IS_ABSOLUTE, nullptr, 0, &required)) {
        return fail(errc::query_failed, field::published_inf, GetLastError());
      }
      if (required < sizeof(SP_INF_INFORMATION) || required > 1024 * 1024) {
        return fail(errc::wrong_inf_metadata, field::published_inf);
      }
      std::vector<std::byte> storage(required);
      auto *info = reinterpret_cast<SP_INF_INFORMATION *>(storage.data());
      if (!SetupGetInfInformationW(published_inf.c_str(), INFINFO_INF_NAME_IS_ABSOLUTE, info, required, nullptr)) {
        return fail(errc::query_failed, field::published_inf, GetLastError());
      }
      SP_ORIGINAL_FILE_INFO_W names {};
      names.cbSize = sizeof(names);
      if (info->InfCount != 1) {
        return fail(errc::wrong_inf_metadata, field::published_inf);
      }
      if (!SetupQueryInfOriginalFileInformationW(info, 0, nullptr, &names)) {
        return fail(errc::query_failed, field::published_inf, GetLastError());
      }
      const auto original_catalog = terminated_text(names.OriginalCatalogName);
      if (!equal_name(terminated_text(names.OriginalInfName), inf_name) || !equal_name(original_catalog, catalog_name)) {
        return fail(errc::wrong_inf_metadata, field::published_inf);
      }
      return std::wstring {original_catalog};
    }

    result_t<file_handle_t> hold_path(const std::filesystem::path &path, field location, bool directory) {
      const DWORD access = directory ? FILE_READ_ATTRIBUTES : GENERIC_READ;
      const DWORD share = directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ;
      const DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_FLAG_SEQUENTIAL_SCAN);
      const auto native_handle = CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING, flags, nullptr);
      if (native_handle == INVALID_HANDLE_VALUE) {
        return fail(errc::unreadable_file, location, GetLastError());
      }
      file_handle_t handle {native_handle, CloseHandle};
      FILE_ATTRIBUTE_TAG_INFO attributes {};
      if (!GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &attributes, sizeof(attributes))) {
        return fail(errc::unreadable_file, location, GetLastError());
      }
      if ((attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !!(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory || GetFileType(handle.get()) != FILE_TYPE_DISK) {
        return fail(errc::unexpected_path, location);
      }

      // Check the resolved full path from the retained handle before any consumer opens by name.
      constexpr std::wstring_view local_prefix {LR"(\\?\)"};
      wchar_t resolved[MAX_PATH + local_prefix.size()] {};
      const DWORD size = GetFinalPathNameByHandleW(handle.get(), resolved, std::size(resolved), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
      if (!size || size >= std::size(resolved)) {
        return fail(errc::query_failed, location, size ? ERROR_INSUFFICIENT_BUFFER : GetLastError());
      }
      const std::wstring_view actual {resolved, size};
      if (!actual.starts_with(local_prefix) || !equal_name(actual.substr(local_prefix.size()), path.native())) {
        return fail(errc::unexpected_path, location);
      }
      return handle;
    }

    result_t<void> hold_directories(const std::filesystem::path &directory, field location, std::vector<file_handle_t> &directories) {
      if (!directory.is_absolute() || directory != directory.lexically_normal() || directory.root_name().native().size() != 2 || directory.root_name().native().back() != L':') {
        return fail(errc::unexpected_path, location);
      }
      auto path = directory.root_path();
      for (const auto &component : directory.relative_path()) {
        path /= component;
        auto handle = hold_path(path, location, true);
        if (!handle) {
          return std::unexpected(handle.error());
        }
        directories.push_back(std::move(*handle));
      }
      return {};
    }

    result_t<sha256_t> raw_hash(HANDLE file, field location) {
      LARGE_INTEGER size {};
      if (!GetFileSizeEx(file, &size)) {
        return fail(errc::unreadable_file, location, GetLastError());
      }
      if (size.QuadPart <= 0 || static_cast<std::uint64_t>(size.QuadPart) > max_file_size) {
        return fail(errc::unreadable_file, location);
      }
      std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest {EVP_MD_CTX_new(), EVP_MD_CTX_free};
      if (!digest || EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1) {
        return fail(errc::query_failed, location);
      }
      std::array<std::uint8_t, 16384> bytes;
      auto remaining = static_cast<std::uint64_t>(size.QuadPart);
      while (remaining) {
        DWORD read {};
        const auto limit = static_cast<DWORD>(std::min<std::uint64_t>(remaining, bytes.size()));
        if (!ReadFile(file, bytes.data(), limit, &read, nullptr)) {
          return fail(errc::unreadable_file, location, GetLastError());
        }
        if (!read || read > limit || EVP_DigestUpdate(digest.get(), bytes.data(), read) != 1) {
          return fail(errc::unreadable_file, location);
        }
        remaining -= read;
      }
      sha256_t hash;
      unsigned int written {};
      if (EVP_DigestFinal_ex(digest.get(), hash.data(), &written) != 1 || written != hash.size()) {
        return fail(errc::query_failed, location);
      }
      if (!SetFilePointerEx(file, LARGE_INTEGER {}, nullptr, FILE_BEGIN)) {
        return fail(errc::unreadable_file, location, GetLastError());
      }
      return hash;
    }

    result_t<file_handle_t> hold_pinned_file(const std::filesystem::path &path, const sha256_t &expected, field location) {
      auto handle = hold_path(path, location, false);
      if (!handle) {
        return handle;
      }
      const auto hash = raw_hash(handle->get(), location);
      if (!hash) {
        return std::unexpected(hash.error());
      }
      if (*hash != expected) {
        return fail(errc::hash_mismatch, location);
      }
      return handle;
    }

    template<typename F>
    F wintrust_function(HMODULE module, const char *name) {
      return std::bit_cast<F>(GetProcAddress(module, name));
    }

    struct catalog_functions_t {
      decltype(&CryptCATAdminAcquireContext2) acquire;
      decltype(&CryptCATAdminReleaseContext) release;
      decltype(&CryptCATAdminCalcHashFromFileHandle2) hash;
      decltype(&CryptCATOpen) open;
      decltype(&CryptCATClose) close;
      decltype(&CryptCATGetMemberInfo) member;
    };

    struct catalog_member_t {
      sha256_t hash;
      std::wstring tag;
    };

    result_t<catalog_member_t> find_member(const catalog_functions_t &api, HANDLE catalog, HCATADMIN context, HANDLE file, field location) {
      catalog_member_t result;
      DWORD size = result.hash.size();
      if (!api.hash(context, file, &size, result.hash.data(), 0)) {
        return fail(errc::query_failed, location, GetLastError());
      }
      if (size != result.hash.size()) {
        return fail(errc::invalid_catalog, location);
      }
      constexpr wchar_t hex[] {L"0123456789ABCDEF"};
      result.tag.reserve(result.hash.size() * 2);
      for (const auto byte : result.hash) {
        result.tag.push_back(hex[byte >> 4]);
        result.tag.push_back(hex[byte & 15]);
      }
      const auto *member = api.member(catalog, result.tag.data());
      if (!member) {
        return fail(errc::missing_catalog_member, location);
      }
      const auto *data = member->pIndirectData;
      if (!data || !data->DigestAlgorithm.pszObjId || std::strcmp(data->DigestAlgorithm.pszObjId, szOID_NIST_sha256) != 0 || data->Digest.cbData != result.hash.size() || !data->Digest.pbData || !std::equal(result.hash.begin(), result.hash.end(), data->Digest.pbData)) {
        return fail(errc::invalid_catalog, location);
      }
      return result;
    }

    result_t<void> verify_member(const std::filesystem::path &catalog_path, HCATADMIN context, const std::filesystem::path &path, HANDLE file, catalog_member_t &member, field location) {
      WINTRUST_CATALOG_INFO source {};
      source.cbStruct = sizeof(source);
      source.pcwszCatalogFilePath = catalog_path.c_str();
      source.pcwszMemberTag = member.tag.c_str();
      source.pcwszMemberFilePath = path.c_str();
      source.hMemberFile = file;
      source.pbCalculatedFileHash = member.hash.data();
      source.cbCalculatedFileHash = member.hash.size();
      source.hCatAdmin = context;

      WINTRUST_DATA data {};
      data.cbStruct = sizeof(data);
      data.dwUIChoice = WTD_UI_NONE;
      data.fdwRevocationChecks = WTD_REVOKE_NONE;
      data.dwUnionChoice = WTD_CHOICE_CATALOG;
      data.pCatalog = &source;
      data.dwStateAction = WTD_STATEACTION_VERIFY;
      data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE | WTD_DISABLE_MD2_MD4;

      GUID action = DRIVER_ACTION_VERIFY;
      const auto window = static_cast<HWND>(INVALID_HANDLE_VALUE);
      const LONG status = WinVerifyTrust(window, &action, &data);
      data.dwStateAction = WTD_STATEACTION_CLOSE;
      WinVerifyTrust(window, &action, &data);
      if (status != ERROR_SUCCESS) {
        return fail(errc::untrusted_catalog, location, static_cast<DWORD>(status));
      }
      return {};
    }

    result_t<void> verify_catalog(const std::filesystem::path &catalog_path, const std::filesystem::path &inf_path, HANDLE inf, const std::filesystem::path &driver_path, HANDLE driver) {
      // The catalog APIs with no documented static import are resolved from System32.
      const std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> module {LoadLibraryExW(L"wintrust.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), FreeLibrary};
      if (!module) {
        return fail(errc::query_failed, field::catalog, GetLastError());
      }
      const catalog_functions_t api {
        wintrust_function<decltype(api.acquire)>(module.get(), "CryptCATAdminAcquireContext2"),
        wintrust_function<decltype(api.release)>(module.get(), "CryptCATAdminReleaseContext"),
        wintrust_function<decltype(api.hash)>(module.get(), "CryptCATAdminCalcHashFromFileHandle2"),
        wintrust_function<decltype(api.open)>(module.get(), "CryptCATOpen"),
        wintrust_function<decltype(api.close)>(module.get(), "CryptCATClose"),
        wintrust_function<decltype(api.member)>(module.get(), "CryptCATGetMemberInfo")
      };
      if (!api.acquire || !api.release || !api.hash || !api.open || !api.close || !api.member) {
        return fail(errc::query_failed, field::catalog, ERROR_PROC_NOT_FOUND);
      }

      const GUID driver_policy = DRIVER_ACTION_VERIFY;
      HCATADMIN native_context {};
      if (!api.acquire(&native_context, &driver_policy, L"SHA256", nullptr, 0)) {
        return fail(errc::query_failed, field::catalog, GetLastError());
      }
      const auto release = [&api](HCATADMIN handle) {
        api.release(handle, 0);
      };
      const std::unique_ptr<std::remove_pointer_t<HCATADMIN>, decltype(release)> context {native_context, release};
      auto path = catalog_path.native();
      const HANDLE native_catalog = api.open(path.data(), CRYPTCAT_OPEN_EXISTING, 0, 0, 0);
      if (!native_catalog || native_catalog == INVALID_HANDLE_VALUE) {
        return fail(errc::invalid_catalog, field::catalog, GetLastError());
      }
      const std::unique_ptr<void, decltype(api.close)> catalog {native_catalog, api.close};

      auto inf_member = find_member(api, catalog.get(), context.get(), inf, field::store_inf);
      if (!inf_member) {
        return std::unexpected(inf_member.error());
      }
      auto driver_member = find_member(api, catalog.get(), context.get(), driver, field::driver_dll);
      if (!driver_member) {
        return std::unexpected(driver_member.error());
      }
      auto trusted_inf = verify_member(catalog_path, context.get(), inf_path, inf, *inf_member, field::store_inf);
      if (!trusted_inf) {
        return trusted_inf;
      }
      return verify_member(catalog_path, context.get(), driver_path, driver, *driver_member, field::driver_dll);
    }

    struct held_package_t {
      file_handle_t inf;
      file_handle_t catalog;
      file_handle_t driver;
    };

    result_t<held_package_t> verify_files(const std::filesystem::path &inf_path, const std::filesystem::path &catalog_path, const package_pin_t &pin) {
      auto inf = hold_pinned_file(inf_path, pin.inf, field::store_inf);
      if (!inf) {
        return std::unexpected(inf.error());
      }
      auto catalog = hold_pinned_file(catalog_path, pin.catalog, field::catalog);
      if (!catalog) {
        return std::unexpected(catalog.error());
      }
      const auto driver_path = inf_path.parent_path() / driver_name;
      auto driver = hold_pinned_file(driver_path, pin.driver, field::driver_dll);
      if (!driver) {
        return std::unexpected(driver.error());
      }
      if (const auto trusted = verify_catalog(catalog_path, inf_path, inf->get(), driver_path, driver->get()); !trusted) {
        return std::unexpected(trusted.error());
      }
      return held_package_t {std::move(*inf), std::move(*catalog), std::move(*driver)};
    }
  }  // namespace

  result_t<package_observation_t> verify_installed_package(const package_pin_t &pin) {
    if (!valid_pin(pin)) {
      return fail(errc::invalid_pin, field::driver_store);
    }
    const auto first = inspect();
    if (!first) {
      return std::unexpected(package_failure_t {errc::inventory_failed, field::inventory, 0, first.error()});
    }
    const auto paths = resolve_paths(*first);
    if (!paths) {
      return std::unexpected(paths.error());
    }

    std::vector<file_handle_t> directories;
    if (const auto held = hold_directories(paths->published_inf.parent_path(), field::published_inf, directories); !held) {
      return std::unexpected(held.error());
    }
    const auto store = paths->store_inf.parent_path();
    if (const auto held = hold_directories(store, field::driver_store, directories); !held) {
      return std::unexpected(held.error());
    }
    const auto published = hold_pinned_file(paths->published_inf, pin.inf, field::published_inf);
    if (!published) {
      return std::unexpected(published.error());
    }
    const auto selected_catalog = query_catalog_name(paths->published_inf);
    if (!selected_catalog) {
      return std::unexpected(selected_catalog.error());
    }
    const auto package = verify_files(paths->store_inf, store / *selected_catalog, pin);
    if (!package) {
      return std::unexpected(package.error());
    }

    auto last = inspect();
    if (!last) {
      return std::unexpected(package_failure_t {errc::changed, field::inventory, 0, last.error()});
    }
    if (*first != *last) {
      return fail(errc::changed, field::inventory);
    }
    const auto repeated_paths = resolve_paths(*last);
    if (!repeated_paths) {
      return std::unexpected(repeated_paths.error());
    }
    if (paths->store_inf.native() != repeated_paths->store_inf.native() || paths->published_inf.native() != repeated_paths->published_inf.native()) {
      return fail(errc::changed, field::driver_store);
    }
    return package_observation_t {std::move(*last), pin};
  }

#ifdef SUNSHINE_TESTS
  result_t<void> test_verify_package_files(const std::filesystem::path &directory, const package_pin_t &pin) {
    if (!valid_pin(pin)) {
      return fail(errc::invalid_pin, field::driver_store);
    }
    std::vector<file_handle_t> directories;
    if (const auto held = hold_directories(directory, field::driver_store, directories); !held) {
      return std::unexpected(held.error());
    }
    if (const auto verified = verify_files(directory / inf_name, directory / catalog_name, pin); !verified) {
      return std::unexpected(verified.error());
    }
    return {};
  }
#endif
}  // namespace platf::sudovda::inventory
