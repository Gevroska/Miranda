/**
 * @file tools/sunshinesvc_paths.h
 * @brief Resolve executable and working directory paths for the Windows service.
 */
#pragma once

// standard includes
#include <string>
#include <string_view>

// platform includes
#include <Windows.h>

namespace sunshinesvc {
  /**
   * @brief Fully qualified paths for the service's child processes.
   */
  struct launch_paths_t {
    std::wstring service_image;  ///< Full path to the running launcher.
    std::wstring application;  ///< Full path to the packaged Sunshine executable.
    std::wstring working_directory;  ///< Installation root for both child processes.
  };

  /**
   * @brief Resolve the package root from an absolute launcher image in its tools directory.
   * @param image The fully qualified launcher image path.
   * @param paths Resolved paths, updated only on success.
   * @return ERROR_SUCCESS or ERROR_BAD_PATHNAME if the package layout cannot be resolved.
   */
  inline DWORD resolve_launch_paths(std::wstring_view image, launch_paths_t &paths) {
    constexpr std::wstring_view separators = L"\\/";
    const auto service_separator = image.find_last_of(separators);
    if (service_separator == std::wstring_view::npos || service_separator == 0 || service_separator + 1 == image.size()) {
      return ERROR_BAD_PATHNAME;
    }

    const auto root_separator = image.find_last_of(separators, service_separator - 1);
    if (root_separator == std::wstring_view::npos) {
      return ERROR_BAD_PATHNAME;
    }

    const bool drive_absolute = root_separator >= 2 && image[1] == L':' && separators.contains(image[2]);
    if (!drive_absolute && !image.starts_with(LR"(\\)")) {
      return ERROR_BAD_PATHNAME;
    }

    constexpr std::wstring_view extended_prefix = LR"(\\?\)";
    constexpr std::wstring_view extended_unc_component = LR"(UNC\)";
    constexpr auto extended_unc_prefix_size = extended_prefix.size() + extended_unc_component.size();
    const bool extended = image.starts_with(extended_prefix) || image.starts_with(LR"(\\.\)");
    const bool extended_unc = extended && image.size() >= extended_unc_prefix_size &&
                              CompareStringOrdinal(image.data() + extended_prefix.size(), extended_unc_component.size(), extended_unc_component.data(), extended_unc_component.size(), TRUE) == CSTR_EQUAL;
    if ((!drive_absolute && !extended) || extended_unc) {
      // The tools directory must follow both the server and share components.
      const auto server_start = extended_unc ? extended_unc_prefix_size : 2;
      const auto server_end = image.find_first_of(separators, server_start);
      if (server_end == std::wstring_view::npos || server_end == server_start || server_end + 1 >= root_separator || separators.contains(image[server_end + 1])) {
        return ERROR_BAD_PATHNAME;
      }
    }

    constexpr std::wstring_view tools_directory = L"tools";
    const auto directory = image.substr(root_separator + 1, service_separator - root_separator - 1);
    if (directory.size() != tools_directory.size() || CompareStringOrdinal(directory.data(), tools_directory.size(), tools_directory.data(), tools_directory.size(), TRUE) != CSTR_EQUAL) {
      return ERROR_BAD_PATHNAME;
    }

    // Keep the separator so drive roots and extended Win32 paths retain their syntax.
    const std::wstring root {image.substr(0, root_separator + 1)};
    paths = {std::wstring {image}, root + L"sunshine.exe", root};
    return ERROR_SUCCESS;
  }

  /**
   * @brief Read the current service image and resolve its package paths.
   * @param paths Resolved paths, updated only on success.
   * @param read_image Win32 module path reader.
   * @return ERROR_SUCCESS or a Win32 error if the full path is unavailable.
   */
  inline DWORD read_launch_paths(launch_paths_t &paths, decltype(&GetModuleFileNameW) read_image = GetModuleFileNameW) {
    // Allow a full extended-length Windows path plus its terminating null.
    std::wstring image(32'768, L'\0');
    const auto length = read_image(nullptr, image.data(), image.size());
    if (length == 0) {
      return GetLastError();
    }
    if (length >= image.size()) {
      return ERROR_INSUFFICIENT_BUFFER;
    }
    return resolve_launch_paths(std::wstring_view {image}.substr(0, length), paths);
  }
}  // namespace sunshinesvc
