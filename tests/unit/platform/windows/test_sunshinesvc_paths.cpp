/**
 * @file tests/unit/platform/windows/test_sunshinesvc_paths.cpp
 * @brief Verify the Windows service's image-derived child launch paths.
 */
// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <algorithm>
  #include <string>

  // local includes
  #include "tools/sunshinesvc_paths.h"

namespace {
  using namespace sunshinesvc;

  TEST(ServiceLaunchPaths, ResolvesPackagedExecutableAndDirectoryFromImageWithSpaces) {
    const std::wstring image = L"C:\\Program Files\\Miranda \u00C9dition\\TOOLS\\sunshinesvc.exe";
    launch_paths_t paths;
    ASSERT_EQ(resolve_launch_paths(image, paths), ERROR_SUCCESS);
    EXPECT_EQ(paths.service_image, image);
    EXPECT_EQ(paths.application, L"C:\\Program Files\\Miranda \u00C9dition\\sunshine.exe");
    EXPECT_EQ(paths.working_directory, L"C:\\Program Files\\Miranda \u00C9dition\\");
  }

  TEST(ServiceLaunchPaths, RetainsExtendedPathAndDriveRootSyntax) {
    const std::wstring image = LR"(\\?\C:\tools\sunshinesvc.exe)";
    launch_paths_t paths;
    ASSERT_EQ(resolve_launch_paths(image, paths), ERROR_SUCCESS);
    EXPECT_EQ(paths.service_image, image);
    EXPECT_EQ(paths.application, LR"(\\?\C:\sunshine.exe)");
    EXPECT_EQ(paths.working_directory, LR"(\\?\C:\)");
  }

  TEST(ServiceLaunchPaths, RetainsUncShareRootSyntax) {
    const std::wstring image = LR"(\\server\share\tools\sunshinesvc.exe)";
    launch_paths_t paths;
    ASSERT_EQ(resolve_launch_paths(image, paths), ERROR_SUCCESS);
    EXPECT_EQ(paths.service_image, image);
    EXPECT_EQ(paths.application, LR"(\\server\share\sunshine.exe)");
    EXPECT_EQ(paths.working_directory, LR"(\\server\share\)");
  }

  TEST(ServiceLaunchPaths, RetainsExtendedUncShareRootSyntax) {
    const std::wstring image = LR"(\\?\UNC\server\share\tools\sunshinesvc.exe)";
    launch_paths_t paths;
    ASSERT_EQ(resolve_launch_paths(image, paths), ERROR_SUCCESS);
    EXPECT_EQ(paths.service_image, image);
    EXPECT_EQ(paths.application, LR"(\\?\UNC\server\share\sunshine.exe)");
    EXPECT_EQ(paths.working_directory, LR"(\\?\UNC\server\share\)");
  }

  TEST(ServiceLaunchPaths, RejectsUncShareNamedToolsAsPackageDirectory) {
    launch_paths_t paths;
    EXPECT_EQ(resolve_launch_paths(LR"(\\server\tools\sunshinesvc.exe)", paths), ERROR_BAD_PATHNAME);
    EXPECT_EQ(resolve_launch_paths(LR"(\\?\UNC\server\tools\sunshinesvc.exe)", paths), ERROR_BAD_PATHNAME);
    EXPECT_EQ(resolve_launch_paths(LR"(\\?\unc\server\tools\sunshinesvc.exe)", paths), ERROR_BAD_PATHNAME);
    EXPECT_TRUE(paths.service_image.empty());
    EXPECT_TRUE(paths.application.empty());
    EXPECT_TRUE(paths.working_directory.empty());
  }

  TEST(ServiceLaunchPaths, RejectsRelativeOrMisplacedServiceImages) {
    launch_paths_t paths;
    EXPECT_EQ(resolve_launch_paths(LR"(tools\sunshinesvc.exe)", paths), ERROR_BAD_PATHNAME);
    EXPECT_EQ(resolve_launch_paths(LR"(C:Miranda\tools\sunshinesvc.exe)", paths), ERROR_BAD_PATHNAME);
    EXPECT_EQ(resolve_launch_paths(LR"(\Miranda\tools\sunshinesvc.exe)", paths), ERROR_BAD_PATHNAME);
    EXPECT_EQ(resolve_launch_paths(LR"(C:\Miranda\sunshinesvc.exe)", paths), ERROR_BAD_PATHNAME);
    EXPECT_EQ(resolve_launch_paths(LR"(C:\Miranda\tools\)", paths), ERROR_BAD_PATHNAME);
    EXPECT_TRUE(paths.service_image.empty());
    EXPECT_TRUE(paths.application.empty());
    EXPECT_TRUE(paths.working_directory.empty());
  }

  TEST(ServiceLaunchPaths, ReadsCompleteImageBeyondMaxPath) {
    launch_paths_t paths;
    const auto read_image = [](HMODULE, LPWSTR destination, DWORD size) -> DWORD {
      const auto image = LR"(\\?\C:\)" + std::wstring(240, L'a') + L'\\' + std::wstring(80, L'b') + LR"(\tools\sunshinesvc.exe)";
      if (image.size() >= size) {
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return size;
      }
      std::copy_n(image.c_str(), image.size() + 1, destination);
      return static_cast<DWORD>(image.size());
    };
    ASSERT_EQ(read_launch_paths(paths, read_image), ERROR_SUCCESS);
    EXPECT_GT(paths.service_image.size(), MAX_PATH);
    EXPECT_EQ(paths.application, paths.working_directory + L"sunshine.exe");
    EXPECT_EQ(paths.service_image, paths.working_directory + LR"(tools\sunshinesvc.exe)");
  }

  TEST(ServiceLaunchPaths, ReportsModulePathReadFailure) {
    launch_paths_t paths;
    const auto read_image = [](HMODULE, LPWSTR, DWORD) -> DWORD {
      SetLastError(ERROR_ACCESS_DENIED);
      return 0;
    };
    EXPECT_EQ(read_launch_paths(paths, read_image), ERROR_ACCESS_DENIED);
    EXPECT_TRUE(paths.application.empty());
  }

  TEST(ServiceLaunchPaths, RefusesTruncatedModulePath) {
    launch_paths_t paths;
    const auto read_image = [](HMODULE, LPWSTR, DWORD size) -> DWORD {
      return size;
    };
    EXPECT_EQ(read_launch_paths(paths, read_image), ERROR_INSUFFICIENT_BUFFER);
    EXPECT_TRUE(paths.application.empty());
  }
}  // namespace
#endif
