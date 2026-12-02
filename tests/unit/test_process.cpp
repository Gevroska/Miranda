/**
 * @file tests/unit/test_process.cpp
 * @brief Test src/process.* functions.
 */
// test includes
#include "../certificate_test_utils.h"
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <future>
#include <optional>
#include <stdexcept>
#include <thread>

// lib imports
#include <boost/algorithm/string.hpp>
#include <boost/process/v1.hpp>

// local includes
#include <src/app_catalog.h>
#include <src/crypto.h>
#include <src/display_device.h>
#include <src/httpcommon.h>
#include <src/logging.h>
#include <src/nvhttp.h>
#include <src/process.h>
#include <src/stream.h>
#include <src/utility.h>

#ifdef _WIN32
  #include <Windows.h>
#else
  #include <cerrno>
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace proc {
  /**
   * @brief Resolve a command's working directory, returning an empty path for URLs.
   *
   * @param cmd Command line to inspect.
   * @param env Environment used for executable lookup.
   * @return Working directory, or an empty path when the command is a URL.
   */
  boost::filesystem::path find_working_directory(const std::string &cmd, boost::process::v1::environment &env);

  /**
   * @brief Expand environment references while preserving Windows variable-name casing.
   *
   * @param env Environment whose variables are expanded.
   * @param val_raw Text containing variable references.
   * @return Text with environment references expanded.
   */
  std::string parse_env_val(boost::process::v1::environment &env, const std::string_view &val_raw);

  /**
   * @brief Assign configured values with the same platform semantics as both preparation paths.
   */
  void assign_environment(boost::process::v1::environment &env, const std::string &name, const std::string &value);
}  // namespace proc

#ifdef _WIN32
TEST(ProcessTest, ExpandsEnvironmentNamesWithoutChangingTheirCase) {
  boost::process::v1::environment env {boost::this_process::environment()};
  const std::string key = "SUNSHINE_RANGE_SEARCH_REGRESSION";
  env[key] = "case-preserved";

  EXPECT_EQ(proc::parse_env_val(env, "before-$(sunshine_range_search_regression)-after"), "before-case-preserved-after");
  EXPECT_EQ(proc::parse_env_val(env, "$(SUNSHINE_RANGE_SEARCH_REGRESSION)"), "case-preserved");
}
#endif

TEST(ProcessTest, UrlCommandsDoNotResolveAnExecutableWorkingDirectory) {
  boost::process::v1::environment env;
  EXPECT_TRUE(proc::find_working_directory("https://example.com", env).empty());
  EXPECT_TRUE(proc::find_working_directory("steam://run/123", env).empty());
  EXPECT_TRUE(proc::find_working_directory("custom+scheme://host/path", env).empty());
}

TEST(ProcessTest, PrepareCommand) {
#ifdef SUNSHINE_BUILD_FLATPAK
  EXPECT_EQ(proc::prepare_command("steam"), "flatpak-spawn --host steam");
  EXPECT_EQ(proc::prepare_command("flatpak-spawn --host steam"), "flatpak-spawn --host steam");
  EXPECT_EQ(proc::prepare_command("  flatpak-spawn --host steam  "), "flatpak-spawn --host steam");
  EXPECT_EQ(proc::prepare_command("  steam  "), "flatpak-spawn --host steam");
  EXPECT_EQ(proc::prepare_command(""), "");
  EXPECT_EQ(proc::prepare_command("  \t"), "");
#else
  EXPECT_EQ(proc::prepare_command("steam"), "steam");
  EXPECT_EQ(proc::prepare_command("  steam  "), "  steam  ");
  EXPECT_EQ(proc::prepare_command("flatpak-spawn --host steam"), "flatpak-spawn --host steam");
  EXPECT_EQ(proc::prepare_command(""), "");
#endif
}

TEST(ProcessTest, LocalCommandScopeRestoresNestedPreparationModes) {
  const std::string command = "/bin/sh \"fixture script.sh\"";
#ifdef SUNSHINE_BUILD_FLATPAK
  const auto default_command = "flatpak-spawn --host " + command;
#else
  const auto default_command = command;
#endif
  EXPECT_EQ(proc::prepare_command(command), default_command);
  {
    proc::test_support::scoped_local_commands_t local;
    EXPECT_EQ(proc::prepare_command(command), command);
    {
      proc::test_support::scoped_local_commands_t nested;
      EXPECT_EQ(proc::prepare_command(command), command);
    }
    EXPECT_EQ(proc::prepare_command(command), command);
    {
      proc::test_support::scoped_local_commands_t host {false};
      EXPECT_EQ(proc::prepare_command(command), default_command);
    }
    EXPECT_EQ(proc::prepare_command(command), command);
  }
  EXPECT_EQ(proc::prepare_command(command), default_command);
}

TEST(ProcessTest, LocalCommandScopeRestoresPreparationAfterException) {
  const auto default_command = proc::prepare_command("fixture");
  EXPECT_THROW(
    {
      proc::test_support::scoped_local_commands_t local;
      EXPECT_EQ(proc::prepare_command("fixture"), "fixture");
      throw std::runtime_error {"fixture failure"};
    },
    std::runtime_error
  );
  EXPECT_EQ(proc::prepare_command("fixture"), default_command);
}

class ProcessPNGTest: public BaseTest {  // NOSONAR(cpp:S3656): protected members are intentional for test fixture subclassing
protected:
  void SetUp() override {
    BaseTest::SetUp();
    // Create test directory
    test_dir = fs::temp_directory_path() / "sunshine_process_png_test";  // NOSONAR(cpp:S5443): safe for tests
    fs::create_directories(test_dir);
  }

  void TearDown() override {
    // Clean up test directory
    if (fs::exists(test_dir)) {
      fs::remove_all(test_dir);
    }
    BaseTest::TearDown();
  }

  // Helper function to create a file with specific content
  void createTestFile(const fs::path &path, const std::vector<unsigned char> &content) const {
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char *>(content.data()), content.size());
    file.close();
  }

  fs::path test_dir;
};

// Tests for check_valid_png function
TEST_F(ProcessPNGTest, CheckValidPNG_ValidSignature) {
  // Valid PNG signature
  const std::vector<unsigned char> valid_png_data = {
    0x89,
    0x50,
    0x4E,
    0x47,
    0x0D,
    0x0A,
    0x1A,
    0x0A,  // PNG signature
    // Add some dummy data to make it more realistic
    0x00,
    0x00,
    0x00,
    0x0D,
    0x49,
    0x48,
    0x44,
    0x52
  };

  const fs::path test_file = test_dir / "valid.png";
  createTestFile(test_file, valid_png_data);

  EXPECT_TRUE(proc::check_valid_png(test_file));
}

TEST_F(ProcessPNGTest, CheckValidPNG_WrongSignature) {
  // Invalid PNG signature (wrong magic bytes)
  const std::vector<unsigned char> invalid_png_data = {
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00
  };

  const fs::path test_file = test_dir / "invalid.png";
  createTestFile(test_file, invalid_png_data);

  EXPECT_FALSE(proc::check_valid_png(test_file));
}

TEST_F(ProcessPNGTest, CheckValidPNG_TooShort) {
  // File too short (less than 8 bytes)
  const std::vector<unsigned char> short_data = {
    0x89,
    0x50,
    0x4E,
    0x47
  };

  const fs::path test_file = test_dir / "short.png";
  createTestFile(test_file, short_data);

  EXPECT_FALSE(proc::check_valid_png(test_file));
}

TEST_F(ProcessPNGTest, CheckValidPNG_EmptyFile) {
  // Empty file
  const std::vector<unsigned char> empty_data = {};

  const fs::path test_file = test_dir / "empty.png";
  createTestFile(test_file, empty_data);

  EXPECT_FALSE(proc::check_valid_png(test_file));
}

TEST_F(ProcessPNGTest, CheckValidPNG_NonExistentFile) {
  // File doesn't exist
  const fs::path test_file = test_dir / "nonexistent.png";

  EXPECT_FALSE(proc::check_valid_png(test_file));
}

TEST_F(ProcessPNGTest, CheckValidPNG_RealFile) {
  // Test with the actual sunshine.png from the project root

  // Only run this test if the file exists
  if (const fs::path sunshine_png = fs::path(SUNSHINE_SOURCE_DIR) / "sunshine.png"; fs::exists(sunshine_png)) {
    EXPECT_TRUE(proc::check_valid_png(sunshine_png));
  } else {
    GTEST_SKIP() << "sunshine.png not found in project root";
  }
}

TEST_F(ProcessPNGTest, CheckValidPNG_JPEGFile) {
  // JPEG signature (not PNG)
  const std::vector<unsigned char> jpeg_data = {
    0xFF,
    0xD8,
    0xFF,
    0xE0,
    0x00,
    0x10,
    0x4A,
    0x46
  };

  const fs::path test_file = test_dir / "fake.png";
  createTestFile(test_file, jpeg_data);

  EXPECT_FALSE(proc::check_valid_png(test_file));
}

TEST_F(ProcessPNGTest, CheckValidPNG_PartialSignature) {
  // Partial PNG signature (first 4 bytes correct, rest wrong)
  const std::vector<unsigned char> partial_png_data = {
    0x89,
    0x50,
    0x4E,
    0x47,
    0x00,
    0x00,
    0x00,
    0x00
  };

  const fs::path test_file = test_dir / "partial.png";
  createTestFile(test_file, partial_png_data);

  EXPECT_FALSE(proc::check_valid_png(test_file));
}

// Tests for validate_app_image_path function
TEST_F(ProcessPNGTest, ValidateAppImagePath_EmptyPath) {
  // Empty path should return default
  const std::string result = proc::validate_app_image_path("");
  EXPECT_EQ(result, DEFAULT_APP_IMAGE_PATH);
}

TEST_F(ProcessPNGTest, ValidateAppImagePath_NonPNGExtension) {
  // Non-PNG extension should return default
  const std::string result = proc::validate_app_image_path("image.jpg");
  EXPECT_EQ(result, DEFAULT_APP_IMAGE_PATH);
}

TEST_F(ProcessPNGTest, ValidateAppImagePath_CaseInsensitiveExtension) {
  // Test that .PNG (uppercase) is recognized
  // Create a valid PNG file
  const std::vector<unsigned char> valid_png_data = {
    0x89,
    0x50,
    0x4E,
    0x47,
    0x0D,
    0x0A,
    0x1A,
    0x0A,
    0x00,
    0x00,
    0x00,
    0x0D,
    0x49,
    0x48,
    0x44,
    0x52
  };

  const fs::path test_file = test_dir / "test.PNG";
  createTestFile(test_file, valid_png_data);

  const std::string result = proc::validate_app_image_path(test_file.string());
  // Should accept uppercase .PNG extension
  EXPECT_NE(result, DEFAULT_APP_IMAGE_PATH);
}

TEST_F(ProcessPNGTest, ValidateAppImagePath_NonExistentFile) {
  // Non-existent PNG file should return default
  const std::string result = proc::validate_app_image_path("/nonexistent/path/image.png");
  EXPECT_EQ(result, DEFAULT_APP_IMAGE_PATH);
}

TEST_F(ProcessPNGTest, ValidateAppImagePath_InvalidPNGSignature) {
  // File with .png extension but invalid signature should return default
  const std::vector<unsigned char> invalid_data = {
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00
  };

  const fs::path test_file = test_dir / "invalid.png";
  createTestFile(test_file, invalid_data);

  const std::string result = proc::validate_app_image_path(test_file.string());
  EXPECT_EQ(result, DEFAULT_APP_IMAGE_PATH);
}

TEST_F(ProcessPNGTest, ValidateAppImagePath_ValidPNG) {
  // Valid PNG file should return the path
  const std::vector<unsigned char> valid_png_data = {
    0x89,
    0x50,
    0x4E,
    0x47,
    0x0D,
    0x0A,
    0x1A,
    0x0A,
    0x00,
    0x00,
    0x00,
    0x0D,
    0x49,
    0x48,
    0x44,
    0x52
  };

  const fs::path test_file = test_dir / "valid.png";
  createTestFile(test_file, valid_png_data);

  const std::string result = proc::validate_app_image_path(test_file.string());
  EXPECT_EQ(result, test_file.string());
}

TEST_F(ProcessPNGTest, ValidateAppImagePath_OldSteamDefault) {
  // Test the special case for old steam image path
  const std::string result = proc::validate_app_image_path("./assets/steam.png");
  EXPECT_EQ(result, SUNSHINE_ASSETS_DIR "/steam.png");
}

/**
 * @brief Test fixture for proc_t::update_apps_and_env and proc::refresh.
 */
class ProcessRefreshTest: public BaseTest {  // NOSONAR(cpp:S3656): protected members are intentional for test fixture subclassing
protected:
  void SetUp() override {
    BaseTest::SetUp();
    test_dir = fs::temp_directory_path() / "sunshine_process_refresh_test";  // NOSONAR(cpp:S5443): safe for tests
    fs::create_directories(test_dir);
  }

  void TearDown() override {
    std::error_code error;
    fs::remove_all(test_dir, error);
    BaseTest::TearDown();
    EXPECT_FALSE(error) << "Could not remove the process test directory: " << error.message();
  }

  /**
   * @brief Write a minimal valid apps.json file.
   *
   * @param path Target path for the JSON file.
   * @param app_names List of application names to include.
   */
  void writeAppsJson(const fs::path &path, const std::vector<std::string> &app_names) const {
    std::ofstream file(path);
    file << "{\n  \"env\": {},\n  \"apps\": [\n";
    for (size_t i = 0; i < app_names.size(); ++i) {
      file << R"(    { "name": ")" << app_names[i] << R"(" })";
      if (i + 1 < app_names.size()) {
        file << ",";
      }
      file << "\n";
    }
    file << "  ]\n}\n";
    file.close();

    // Artificially advance the modification time to guarantee strict monotonicity
    // across tests. This prevents the static last_apps_file_update in refresh()
    // from skipping parses when tests execute rapidly in the same clock tick.
    static int test_time_offset = 1;
    auto new_time = fs::file_time_type::clock::now() + std::chrono::seconds(test_time_offset++);
    fs::last_write_time(path, new_time);
  }

  fs::path test_dir;
};

/** @brief Real successful launcher exits observed at deterministic publication boundaries, without a source backend. */
class ProcessPublicationTest: public ProcessRefreshTest {
protected:
  proc::test_support::scoped_local_commands_t local_commands;

  void SetUp() override {
    ProcessRefreshTest::SetUp();
    saved_proc = std::move(proc::proc);
    proc::proc = proc::proc_t {};
    proc::test_support::set_legacy_restore_hook([this]() {
      ++legacy_restores;
    });
    gate = test_dir / "publication.release";
    ASSERT_FALSE(rtsp_stream::has_source_backend());
  }

  void TearDown() override {
    proc::test_support::set_refresh_published_hook({});
    std::ofstream {gate} << "release";
    proc::proc.terminate();
    proc::test_support::set_legacy_restore_hook({});
    proc::proc = std::move(saved_proc);
    ProcessRefreshTest::TearDown();
  }

  std::string launcher_command(bool gated) const {
#ifdef _WIN32
    const auto script = test_dir / "publication.cmd";
    if (gated) {
      std::ofstream {script} << "@echo off\r\n:wait\r\nif exist \"%P3C_PUBLICATION_GATE%\" exit /b 0\r\nping -n 2 127.0.0.1 >nul\r\ngoto wait\r\n";
      return "cmd.exe /D /C \"" + script.string() + "\"";
    }
    return "cmd.exe /D /C exit 0";
#else
    const auto script = test_dir / "publication.sh";
    if (gated) {
      std::ofstream {script} << "while [ ! -e \"$P3C_PUBLICATION_GATE\" ]; do sleep 0.01; done\nexit 0\n";
    } else {
      std::ofstream {script} << "exit 0\n";
    }
    return "/bin/sh \"" + script.string() + "\"";
#endif
  }

  void configure_launcher(bool gated) {
    boost::process::v1::environment env = boost::this_process::environment();
    env["P3C_PUBLICATION_GATE"] = gate.string();
    proc::ctx_t app {};
    app.id = "43";
    app.uuid = "33333333-3333-4333-8333-333333333333";
    app.name = "Short launcher";
    app.auto_detach = true;
    app.wait_all = false;
    app.cmd = launcher_command(gated);
    std::vector<proc::ctx_t> apps;
    apps.emplace_back(std::move(app));
    proc::proc = proc::proc_t {std::move(env), std::move(apps)};
  }

  void expect_placeholder_before_another_refresh() {
    const auto published = proc::proc.published_snapshot();
    ASSERT_EQ(published->lifetime.appid, 43);
    EXPECT_EQ(published->lifetime.app_uuid, "33333333-3333-4333-8333-333333333333");
    EXPECT_TRUE(published->lifetime.placeholder);
    EXPECT_FALSE(published->lifetime.tracked);
    EXPECT_FALSE(stream::test_support::control_would_terminate(false));
    EXPECT_FALSE(stream::test_support::control_would_terminate(true));
    EXPECT_FALSE(stream::test_support::last_session_would_revert(false));
    EXPECT_TRUE(stream::test_support::last_session_would_revert(true));
    EXPECT_EQ(proc::proc.published_snapshot(), published);
    EXPECT_EQ(legacy_restores, 0);
  }

  proc::proc_t saved_proc;
  fs::path gate;
  int legacy_restores = 0;
};

TEST_F(ProcessPublicationTest, SuccessfulExitBeforeInitialPublicationPreservesLogicalLauncher) {
  configure_launcher(false);
  int observations = 0;
  bool exited_before_publication = false;
  proc::test_support::set_refresh_published_hook([&]() {
    ++observations;
    exited_before_publication = proc::proc.wait_for_exit_for_testing(std::chrono::seconds {2});
  });
  ASSERT_EQ(proc::proc.execute(43, std::make_shared<rtsp_stream::launch_session_t>()), 0);
  ASSERT_EQ(observations, 1);
  ASSERT_TRUE(exited_before_publication);
  expect_placeholder_before_another_refresh();
  EXPECT_EQ(observations, 1);
}

TEST_F(ProcessPublicationTest, SuccessfulExitAfterLiveObservationBeforePublicationPreservesLogicalLauncher) {
  configure_launcher(true);
  ASSERT_EQ(proc::proc.execute(43, std::make_shared<rtsp_stream::launch_session_t>()), 0);
  ASSERT_EQ(proc::proc.running(), 43);
  ASSERT_TRUE(proc::proc.published_snapshot()->lifetime.tracked);
  int observations = 0;
  bool exited_before_publication = false;
  proc::test_support::set_refresh_published_hook([&]() {
    ++observations;
    std::ofstream {gate} << "release";
    exited_before_publication = proc::proc.wait_for_exit_for_testing(std::chrono::seconds {2});
  });
  proc::proc.refresh_published();
  ASSERT_EQ(observations, 1);
  ASSERT_TRUE(exited_before_publication);
  expect_placeholder_before_another_refresh();
  EXPECT_EQ(observations, 1);
}

TEST_F(ProcessPublicationTest, ReorderOwnerJobsLeaveLauncherLifetimeToIndependentObservation) {
  using proc::catalog::json;
  const auto file = (test_dir / "launcher_catalog.json").string();
  auto tree = proc::catalog::parse(R"({"env":{},"apps":[{"name":"Launcher","auto-detach":true,"wait-all":false},{"name":"Other"}]})");
  tree["env"]["P3C_PUBLICATION_GATE"] = gate.string();
  tree["apps"][0]["cmd"] = launcher_command(true);
  std::ofstream {file} << tree.dump();
  const auto loaded = proc::read_catalog(file);
  ASSERT_EQ(loaded.status, 200) << loaded.body;
  const auto initial = proc::catalog::parse(loaded.body);
  const auto revision = initial["revision"].get<std::string>();
  const auto first = initial["apps"][0];
  const auto second = initial["apps"][1];
  auto session = std::make_shared<rtsp_stream::launch_session_t>();
  session->surround_info = 2;
  ASSERT_EQ(proc::proc.execute(std::stoi(first["id"].get<std::string>()), session), 0);
  const auto before = proc::proc.published_snapshot();
  ASSERT_TRUE(before->lifetime.tracked);
  std::ofstream {gate} << "release";
  ASSERT_TRUE(proc::proc.wait_for_exit_for_testing(std::chrono::seconds {2}));
  auto owner = rtsp_stream::test_support::start_owner();
  const auto current = json {{"order", json::array({first["uuid"], second["uuid"]})}}.dump();
  const auto reversed = json {{"order", json::array({second["uuid"], first["uuid"]})}}.dump();
  const auto expect_lifetime_undisturbed = [&]() {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {2};
    auto published = proc::proc.published_snapshot();
    while (published->operation_in_progress && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds {1});
      published = proc::proc.published_snapshot();
    }
    EXPECT_FALSE(published->operation_in_progress);
    EXPECT_EQ(published->lifetime.instance, before->lifetime.instance);
    EXPECT_TRUE(published->lifetime.tracked);
    EXPECT_FALSE(published->lifetime.placeholder);
  };
  EXPECT_EQ(proc::reorder_catalog_apps(file, "stale", reversed).status, 409);
  expect_lifetime_undisturbed();
  EXPECT_EQ(proc::reorder_catalog_apps(file, revision, current).status, 200);
  expect_lifetime_undisturbed();
  const auto moved = proc::reorder_catalog_apps(file, revision, reversed);
  ASSERT_EQ(moved.status, 200) << moved.body;
  expect_lifetime_undisturbed();
  ASSERT_EQ(proc::proc.published_snapshot()->apps->front().uuid, second["uuid"].get<std::string>());
  owner.reset();
  proc::proc.refresh_published();
  EXPECT_FALSE(proc::proc.published_snapshot()->lifetime.tracked);
}

/**
 * @brief Test fixture for testing updates to process apps and environment.
 */
class ProcessUpdateTest: public ProcessRefreshTest {  // NOSONAR(cpp:S3656): protected members are intentional for test fixture subclassing
protected:
  proc::proc_t saved_global_proc;

  void SetUp() override {
    ProcessRefreshTest::SetUp();

    saved_global_proc = std::move(proc::proc);

    boost::process::v1::environment env = boost::this_process::environment();
    std::vector<proc::ctx_t> apps_initial;
    proc::ctx_t ctx;
    ctx.name = "Desktop";
    ctx.id = "42";
    apps_initial.push_back(std::move(ctx));

    proc::proc_t target(std::move(env), std::move(apps_initial));
    proc::proc = std::move(target);

    auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();
    launch_session->width = 1920;
    launch_session->height = 1080;
    launch_session->fps = 60;
    launch_session->gcmap = 0;
    launch_session->enable_hdr = false;
    launch_session->host_audio = false;
    launch_session->enable_sops = false;
    launch_session->surround_info = 2;
    int rc = proc::proc.execute(42, launch_session);
    ASSERT_EQ(rc, 0);
  }

  void TearDown() override {
    proc::proc.terminate();
    proc::proc = std::move(saved_global_proc);
    ProcessRefreshTest::TearDown();
  }

  /**
   * @brief Build a simulated source environment and app list for the update.
   *
   * @return A constructed proc_t containing the new applications and environment.
   */
  proc::proc_t buildNewSource() const {
    boost::process::v1::environment env2 = boost::this_process::environment();
    std::vector<proc::ctx_t> apps_new;
    proc::ctx_t ctx_new;
    ctx_new.name = "NewApp";
    ctx_new.id = "99";
    apps_new.push_back(std::move(ctx_new));
    return proc::proc_t(std::move(env2), std::move(apps_new));
  }
};

TEST_F(ProcessRefreshTest, UpdateAppsAndEnv_UpdatesAppsList) {
  // Build an initial proc_t with one app
  boost::process::v1::environment env = boost::this_process::environment();
  std::vector<proc::ctx_t> apps_initial;
  proc::ctx_t ctx_a;
  ctx_a.name = "AppA";
  ctx_a.id = "100";
  apps_initial.push_back(std::move(ctx_a));

  proc::proc_t target(std::move(env), std::move(apps_initial));
  ASSERT_EQ(target.get_apps().size(), 1u);
  EXPECT_EQ(target.get_apps()[0].name, "AppA");

  // Build a replacement proc_t with two apps
  boost::process::v1::environment env2 = boost::this_process::environment();
  std::vector<proc::ctx_t> apps_new;
  proc::ctx_t ctx_b;
  ctx_b.name = "AppB";
  ctx_b.id = "200";
  apps_new.push_back(std::move(ctx_b));
  proc::ctx_t ctx_c;
  ctx_c.name = "AppC";
  ctx_c.id = "300";
  apps_new.push_back(std::move(ctx_c));

  proc::proc_t source(std::move(env2), std::move(apps_new));

  // Act
  target.update_apps_and_env(std::move(source));

  // Assert — apps list must now contain the new apps
  ASSERT_EQ(target.get_apps().size(), 2u);
  EXPECT_EQ(target.get_apps()[0].name, "AppB");
  EXPECT_EQ(target.get_apps()[1].name, "AppC");
}

TEST_F(ProcessUpdateTest, UpdateAppsAndEnv_PreservesRunningState) {
  proc::proc.update_apps_and_env(buildNewSource());

  ASSERT_EQ(proc::proc.get_apps().size(), 1u);
  EXPECT_EQ(proc::proc.get_apps()[0].name, "NewApp");
  EXPECT_EQ(proc::proc.running(), 42) << "update_apps_and_env must not reset _app_id or placebo";
}

TEST_F(ProcessUpdateTest, LifetimeSnapshotExcludesPlaceboAndDistinguishesApplicationInstances) {
  const auto first = proc::proc.lifetime_snapshot();
  EXPECT_EQ(first.appid, 42);
  EXPECT_NE(first.instance, 0U);
  EXPECT_TRUE(first.placeholder);
  EXPECT_FALSE(first.tracked);
  auto launch = std::make_shared<rtsp_stream::launch_session_t>();
  ASSERT_EQ(proc::proc.execute(42, launch), 0);
  const auto second = proc::proc.lifetime_snapshot();
  EXPECT_GT(second.instance, first.instance);
  EXPECT_TRUE(second.placeholder);
  EXPECT_FALSE(second.tracked);
}

TEST_F(ProcessUpdateTest, PublishedObservationAndBusyUpdatesRemainIndependentOfProcessState) {
  using observation_t = std::shared_ptr<const proc::published_snapshot_t>;
  const auto original = proc::proc.published_snapshot();
  auto prepared = std::make_shared<proc::published_snapshot_t>(*original);
  prepared->app_name = "Published replacement";
  const observation_t replacement = std::move(prepared);
  std::future<std::array<observation_t, 3>> observer;
  bool ready = false;
  {
    const auto process_state = proc::proc.lock_state();
    observer = std::async(std::launch::async, [replacement]() {
      const auto initial = proc::proc.published_snapshot();
      proc::proc.publish_operation(true);
      const auto busy = proc::proc.published_snapshot();
      proc::proc.publish_snapshot(replacement);
      proc::proc.publish_operation(false);
      return std::array<observation_t, 3> {initial, busy, proc::proc.published_snapshot()};
    });
    ready = observer.wait_for(std::chrono::seconds {2}) == std::future_status::ready;
  }
  ASSERT_TRUE(ready) << "Pointer publication waited for the process-state guard";
  const auto observations = observer.get();
  EXPECT_EQ(observations[0], original);
  EXPECT_TRUE(observations[1]->operation_in_progress);
  EXPECT_EQ(observations[1]->app_name, original->app_name);
  EXPECT_FALSE(observations[2]->operation_in_progress);
  EXPECT_EQ(observations[2]->app_name, replacement->app_name);
  EXPECT_EQ(observations[2]->lifetime.instance, original->lifetime.instance);
  EXPECT_EQ(observations[2]->apps, original->apps);
  EXPECT_FALSE(original->operation_in_progress);
}

TEST_F(ProcessUpdateTest, AttemptOutputAndExactRollbackDoNotOwnAnEarlierIncarnation) {
  const auto original = proc::proc.lifetime_snapshot().instance;
  auto rejected = std::make_shared<rtsp_stream::launch_session_t>();
  rejected->source_generation = 100;
  rejected->source_cancel = std::make_shared<std::atomic_bool>(true);
  std::uint64_t created = 123;
  EXPECT_EQ(proc::proc.execute(99, rejected, &created), 403);
  EXPECT_EQ(created, 0U);
  EXPECT_EQ(proc::proc.lifetime_snapshot().instance, original);
  EXPECT_FALSE(proc::proc.terminate_instance(original + 1));
  EXPECT_EQ(proc::proc.running(), 42);
}

TEST_F(ProcessUpdateTest, OldManagementClaimCannotUnmarkReplacementOrLaterClaimant) {
  const auto original = proc::proc.lifetime_snapshot().instance;
  const auto old = proc::proc.claim_source(original, 100);
  ASSERT_TRUE(old);
  const auto newer = proc::proc.claim_source(original, 101);
  ASSERT_TRUE(newer);
  EXPECT_FALSE(proc::proc.restore_source_claim(*old));
  EXPECT_TRUE(proc::proc.restore_source_claim(*newer));
  EXPECT_TRUE(proc::proc.restore_source_claim(*old));
  auto launch = std::make_shared<rtsp_stream::launch_session_t>();
  ASSERT_EQ(proc::proc.execute(42, launch), 0);
  EXPECT_FALSE(proc::proc.restore_source_claim(*old));
}

TEST_F(ProcessUpdateTest, PublishesExactClaimsAcrossRollbackCatalogAndOperationSnapshots) {
  const auto instance = proc::proc.lifetime_snapshot().instance;
  const auto claim = proc::proc.claim_source(instance, 901);
  ASSERT_TRUE(claim);
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_instance, instance);
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_generation, 901u);
  proc::proc.publish_operation(true);
  proc::proc.update_apps_and_env(buildNewSource());
  proc::proc.refresh_published();
  EXPECT_TRUE(proc::proc.published_snapshot()->operation_in_progress);
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_generation, 901u);
  proc::proc.publish_operation(false);
  const auto newer = proc::proc.claim_source(instance, 902);
  ASSERT_TRUE(newer);
  EXPECT_FALSE(proc::proc.restore_source_claim(*claim));
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_generation, 902u);
  ASSERT_TRUE(proc::proc.restore_source_claim(*newer));
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_generation, 901u);
  ASSERT_TRUE(proc::proc.restore_source_claim(*claim));
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_instance, 0u);
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_generation, 0u);
  ASSERT_TRUE(proc::proc.claim_source(instance, 903));
  proc::proc.terminate();
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_instance, 0u);
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_generation, 0u);
}

TEST_F(ProcessUpdateTest, UpdateAppsAndEnv_PreservesSessionEnvironment) {
  proc::proc.update_apps_and_env(buildNewSource());

  const auto &active_env = proc::proc.get_env();
  EXPECT_TRUE(active_env.count("SUNSHINE_APP_NAME") > 0)
    << "SUNSHINE_APP_NAME was wiped from the environment during update_apps_and_env";

  if (active_env.count("SUNSHINE_APP_NAME") > 0) {
    EXPECT_EQ(active_env.at("SUNSHINE_APP_NAME").to_string(), "Desktop");
  }
}

TEST_F(ProcessRefreshTest, Refresh_ParsesFileOnFirstCall) {
  // The first call to refresh() must always parse the file, regardless
  // of what file_time_type{} compares to relative to the file timestamp.
  //
  // NOTE: Because refresh() uses static local variables (has_parsed, last_apps_file_update),
  // this test exercises the very first call in this test process.  Subsequent
  // tests that call refresh() share the same static state.
  const fs::path apps_file = test_dir / "apps_initial.json";
  writeAppsJson(apps_file, {"TestApp1", "TestApp2"});

  // Save and clear global proc
  auto saved = std::move(proc::proc);
  proc::proc = proc::proc_t {};

  ASSERT_TRUE(proc::proc.get_apps().empty());

  // Act
  proc::refresh(apps_file.string());

  // Assert — must have been parsed
  ASSERT_EQ(proc::proc.get_apps().size(), 2u);
  EXPECT_EQ(proc::proc.get_apps()[0].name, "TestApp1");
  EXPECT_EQ(proc::proc.get_apps()[1].name, "TestApp2");

  // Cleanup
  proc::proc = std::move(saved);
}

TEST_F(ProcessRefreshTest, Refresh_SkipsUnchangedFile) {
  const fs::path apps_file = test_dir / "apps_skip.json";
  writeAppsJson(apps_file, {"OriginalApp"});

  auto saved = std::move(proc::proc);
  proc::proc = proc::proc_t {};

  // First refresh — should parse
  proc::refresh(apps_file.string());
  ASSERT_EQ(proc::proc.get_apps().size(), 1u);

  // Mutate apps in-memory to detect whether the second refresh re-parses
  proc::proc.get_apps()[0].name = "Mutated";

  // Second refresh with unchanged file — should be skipped
  proc::refresh(apps_file.string());
  EXPECT_EQ(proc::proc.get_apps()[0].name, "Mutated")
    << "refresh() should skip re-parse when the file timestamp has not changed";

  // Cleanup
  proc::proc = std::move(saved);
}

TEST_F(ProcessRefreshTest, Refresh_ReparseAfterFileModified) {
  const fs::path apps_file = test_dir / "apps_modified.json";
  writeAppsJson(apps_file, {"BeforeEdit"});

  auto saved = std::move(proc::proc);
  proc::proc = proc::proc_t {};

  proc::refresh(apps_file.string());
  ASSERT_EQ(proc::proc.get_apps().size(), 1u);
  EXPECT_EQ(proc::proc.get_apps()[0].name, "BeforeEdit");

  // Rewrite to ensure a new timestamp
  writeAppsJson(apps_file, {"AfterEdit"});

  proc::refresh(apps_file.string());
  ASSERT_EQ(proc::proc.get_apps().size(), 1u);
  EXPECT_EQ(proc::proc.get_apps()[0].name, "AfterEdit");

  // Cleanup
  proc::proc = std::move(saved);
}

TEST_F(ProcessRefreshTest, Refresh_ReparseAfterFileMtimeDecreased) {
  const fs::path apps_file = test_dir / "apps_reverted.json";
  writeAppsJson(apps_file, {"Initial"});

  auto saved = std::move(proc::proc);
  proc::proc = proc::proc_t {};

  proc::refresh(apps_file.string());
  ASSERT_EQ(proc::proc.get_apps().size(), 1u);
  EXPECT_EQ(proc::proc.get_apps()[0].name, "Initial");

  // Write a new file but artificially set its timestamp to the PAST
  // simulating a backup restoration or git checkout
  writeAppsJson(apps_file, {"OlderBackup"});
  auto past_time = fs::file_time_type::clock::now() - std::chrono::hours(1);
  fs::last_write_time(apps_file, past_time);

  proc::refresh(apps_file.string());
  ASSERT_EQ(proc::proc.get_apps().size(), 1u);
  EXPECT_EQ(proc::proc.get_apps()[0].name, "OlderBackup")
    << "refresh() must re-parse if the modification time differs, even if it is strictly earlier";

  proc::proc = std::move(saved);
}

TEST_F(ProcessRefreshTest, Refresh_PreservesRunningAppDuringReparse) {
  // This is the critical regression test: refreshing the app list while an
  // app is running must not lose the active process state.
  const fs::path apps_file = test_dir / "apps_running.json";
  writeAppsJson(apps_file, {"Desktop"});

  auto saved = std::move(proc::proc);
  proc::proc = proc::proc_t {};

  // Initial parse
  proc::refresh(apps_file.string());
  ASSERT_FALSE(proc::proc.get_apps().empty());

  // Find the ID of "Desktop" as assigned by parse
  auto desktop_id = std::stoi(proc::proc.get_apps()[0].id);

  // Execute it in placebo mode (empty cmd)
  auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();
  launch_session->width = 1920;
  launch_session->height = 1080;
  launch_session->fps = 60;
  launch_session->gcmap = 0;
  launch_session->enable_hdr = false;
  launch_session->host_audio = false;
  launch_session->enable_sops = false;
  launch_session->surround_info = 2;
  int rc = proc::proc.execute(desktop_id, launch_session);
  ASSERT_EQ(rc, 0);
  ASSERT_EQ(proc::proc.running(), desktop_id);

  // Simulate an external edit to the apps file
  writeAppsJson(apps_file, {"Desktop", "NewApp"});

  // Act — refresh while the app is "running"
  proc::refresh(apps_file.string());

  // Assert — app list is updated but the running state is preserved
  ASSERT_EQ(proc::proc.get_apps().size(), 2u);
  EXPECT_EQ(proc::proc.running(), desktop_id)
    << "refresh() during a running session must preserve active process state";

  // Cleanup — terminate before restoring
  proc::proc.terminate();
  proc::proc = std::move(saved);
}

TEST_F(ProcessRefreshTest, FileTimeType_DefaultValueComparison) {
  // This test documents the behavior that triggered the timestamp guard
  // regression. On some toolchains (MSYS2 UCRT64 GCC 16.2), file timestamps
  // and clock::now() can compare less-or-equal to file_time_type{}.
  //
  // The fix uses std::optional<file_time_type> instead of relying on
  // file_time_type{} as a "never parsed" indicator.
  const auto default_time = std::filesystem::file_time_type {};
  const auto now_time = std::filesystem::file_time_type::clock::now();

  // We cannot assert the comparison direction since it is platform-dependent.
  // Instead, just log and document both cases.
  if (now_time <= default_time) {
    BOOST_LOG(info) << "file_time_type::clock::now() <= file_time_type{} is TRUE on this platform "
                    << "(this is the UCRT64 case that requires the optional sentinel)";
  } else {
    BOOST_LOG(info) << "file_time_type::clock::now() > file_time_type{} on this platform "
                    << "(default-init guard would have worked, but optional is still safer)";
  }

  // The actual correctness is verified by Refresh_ParsesFileOnFirstCall above —
  // if that test passes, the optional fix works regardless of platform behavior.
  SUCCEED();
}

namespace {
  const std::string APP_UUID_A = "11111111-1111-1111-1111-111111111111";
  const std::string APP_UUID_B = "22222222-2222-2222-2222-222222222222";
  const std::string APP_UUID_C = "33333333-3333-3333-3333-333333333333";

  /**
   * @brief Deterministic pure allocation inputs avoid image I/O and random collision searches.
   */
  proc::catalog::allocation catalog_inputs(std::vector<int> legacy = {}) {
    auto next = std::make_shared<unsigned>(0);
    return {
      [next]() {
        return std::vector {APP_UUID_A, APP_UUID_B, APP_UUID_C}.at((*next)++);
      },
      [](const std::string &) {
        return 0U;
      },
      std::move(legacy),
      INT32_MAX,
      std::nullopt
    };
  }
}  // namespace

TEST(AppCatalogTest, TypedUnknownValuesSurviveNormalizationAndRestart) {
  auto tree = proc::catalog::parse(R"({"env":{},"apps":[{"name":"A","foreign":{"array":[null,true,5,2.5,{},[]]}}],"version":17,"foreign":false})");
  const auto foreign = tree["apps"][0]["foreign"];
  proc::catalog::normalize(tree, catalog_inputs({42}));
  const auto once = tree;
  proc::catalog::normalize(tree, catalog_inputs({99}));
  EXPECT_EQ(tree, once);
  EXPECT_EQ(tree["apps"][0]["foreign"], foreign);
  EXPECT_EQ(tree["apps"][0]["id"], "42");
  EXPECT_EQ(tree["version"], 17);
  EXPECT_EQ(tree["foreign"], false);
}

TEST(AppCatalogTest, EveryUnambiguousLegacyTargetIsReservedBeforeFallback) {
  auto tree = proc::catalog::parse(R"({"env":{},"apps":[{"name":"new"},{"name":"legacy"}]})");
  proc::catalog::normalize(tree, catalog_inputs({0, 1}));
  EXPECT_EQ(tree["apps"][0]["id"], "2");
  EXPECT_EQ(tree["apps"][1]["id"], "1");
}

TEST(AppCatalogTest, CollisionProbingExhaustionAndRetiredTargetsAreDeterministic) {
  auto tree = proc::catalog::parse(R"({"env":{},"apps":[{"name":"A"},{"name":"B"}]})");
  auto inputs = catalog_inputs();
  inputs.maximum = 2;
  proc::catalog::normalize(tree, inputs);
  EXPECT_EQ(tree["apps"][0]["id"], "1");
  EXPECT_EQ(tree["apps"][1]["id"], "2");
  tree["apps"].erase(0);
  tree["apps"].push_back({{"name", "C"}, {"uuid", APP_UUID_C}});
  EXPECT_THROW(proc::catalog::normalize(tree, inputs), proc::catalog::error);
  EXPECT_EQ(tree["miranda-app-identity"]["allocated-ids"].size(), 2);
}

TEST(AppCatalogTest, InputOnlyKeepsExistingLiveRetiredAndActiveTargetsAndReservesItsOwnId) {
  auto tree = proc::catalog::parse(R"({"env":{},"apps":[{"name":"Legacy"}],"miranda-app-identity":{"version":1,"allocated-ids":{"1":"aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa"}}})");
  auto inputs = catalog_inputs({3});
  inputs.active = std::pair {2, APP_UUID_B};
  inputs.reserve_input_only = true;
  proc::catalog::normalize(tree, inputs);
  auto &metadata = tree.at("miranda-app-identity");
  EXPECT_EQ(tree.at("apps")[0].at("id"), "3");
  EXPECT_EQ(metadata.at("input-only-id"), 4);
  EXPECT_EQ(metadata.at("allocated-ids").size(), 3U);

  tree.at("apps").clear();
  proc::catalog::normalize(tree, inputs);
  EXPECT_EQ(metadata.at("input-only-id"), 4);
  EXPECT_THROW(proc::catalog::normalize(tree, [&] {
                 auto conflicting = inputs;
                 conflicting.active = std::pair {4, APP_UUID_B};
                 return conflicting;
               }()),
               proc::catalog::error);
  tree.at("apps").push_back({{"name", "Editable"}, {"uuid", proc::catalog::input_only_uuid}});
  EXPECT_THROW(proc::catalog::normalize(tree, inputs), proc::catalog::error);
}

TEST(AppCatalogTest, InputOnlySelectorsRequireAnExplicitMatchingLaunchTarget) {
  using proc::catalog::select_input_only;
  constexpr auto id = 42;
  EXPECT_TRUE(select_input_only("42", std::nullopt, id, false));
  EXPECT_TRUE(select_input_only("42", "", id, false));
  EXPECT_TRUE(select_input_only("42", proc::catalog::input_only_uuid, id, false));
  EXPECT_TRUE(select_input_only("-1", proc::catalog::input_only_uuid, id, false));
  EXPECT_TRUE(select_input_only(std::nullopt, proc::catalog::input_only_uuid_canonical, id, false));
  EXPECT_FALSE(select_input_only("43", APP_UUID_A, id, false));
  EXPECT_THROW(select_input_only("43", proc::catalog::input_only_uuid, id, false), proc::catalog::error);
  EXPECT_THROW(select_input_only("42", APP_UUID_A, id, false), proc::catalog::error);
  EXPECT_THROW(select_input_only("-1", proc::catalog::input_only_uuid, id, true), proc::catalog::error);
  EXPECT_THROW(select_input_only(std::nullopt, proc::catalog::input_only_uuid, 0, false), proc::catalog::error);
}

TEST(AppCatalogTest, LedgerMustBeBijectiveIncludingCapturedActiveIdentity) {
  auto tree = proc::catalog::parse(R"({"env":{},"apps":[],"miranda-app-identity":{"version":1,"allocated-ids":{"1":"11111111-1111-1111-1111-111111111111","2":"11111111-1111-1111-1111-111111111111"}}})");
  EXPECT_THROW(proc::catalog::normalize(tree, catalog_inputs()), proc::catalog::error);
  tree["miranda-app-identity"]["allocated-ids"].erase("2");
  auto inputs = catalog_inputs();
  inputs.active = std::pair {2, APP_UUID_A};
  EXPECT_THROW(proc::catalog::normalize(tree, inputs), proc::catalog::error);
}

TEST(AppCatalogTest, ExplicitReservationsCannotBeStolenByGeneratedIdentities) {
  auto tree = proc::catalog::parse(R"({"env":{},"apps":[{"name":"new"},{"name":"explicit","uuid":"11111111-1111-1111-1111-111111111111","id":1}]})");
  proc::catalog::normalize(tree, catalog_inputs());
  EXPECT_EQ(tree["apps"][0]["uuid"], APP_UUID_B);
  EXPECT_EQ(tree["apps"][0]["id"], "2");
  EXPECT_EQ(tree["apps"][1]["id"], "1");
}

TEST(AppCatalogTest, RejectsDuplicateKeysOverflowAndUnsupportedSchemaWithoutLoss) {
  for (const std::string bytes : {
         R"({"env":{},"apps":[],"env":{}})",
         R"({"env":{},"apps":[{"name":"A","foreign":{"x":0,"x":1}}]})",
         R"({"env":{},"apps":[],"unknown":18446744073709551616})",
         R"({"env":{},"apps":[],"unknown":-9223372036854775809})"
       }) {
    EXPECT_THROW(proc::catalog::parse(bytes), proc::catalog::error);
  }
  EXPECT_THROW(proc::catalog::parse(std::string {R"({"env":{},"apps":[]})"} + '\0' + "{}"), proc::catalog::error);
  auto tree = proc::catalog::parse(R"({"env":{},"apps":[],"miranda-app-identity":{"version":2,"allocated-ids":{}}})");
  const auto before = tree;
  EXPECT_THROW(proc::catalog::normalize(tree, catalog_inputs()), proc::catalog::error);
  EXPECT_EQ(tree, before);
}

TEST(AppCatalogTest, RejectsWrongTypesDuplicateAndReservedIdentities) {
  for (const std::string identity : {"0", "-1", "2147483648", "true", "1.0", "null", R"("01")", R"("+1")"}) {
    EXPECT_THROW(proc::catalog::positive_id(proc::catalog::parse(identity)), proc::catalog::error) << identity;
  }
  for (const auto *uuid : {"00000000-0000-0000-0000-000000000000", "8CB5C136-DA67-4F99-B4A1-F9CD35005CF4", "malformed"}) {
    EXPECT_FALSE(proc::catalog::canonical_uuid(uuid));
  }
  auto tree = proc::catalog::parse(R"({"env":{},"apps":[{"name":"A","id":7,"uuid":"11111111-1111-1111-1111-111111111111"},{"name":"B","id":7,"uuid":"22222222-2222-2222-2222-222222222222"}]})");
  EXPECT_THROW(proc::catalog::normalize(tree, catalog_inputs()), proc::catalog::error);
  tree["apps"][1]["id"] = "8";
  tree["apps"][1]["uuid"] = APP_UUID_A;
  EXPECT_THROW(proc::catalog::normalize(tree, catalog_inputs()), proc::catalog::error);
}

TEST(AppCatalogTest, LegacyCrcBoundaryHasDefinedPositiveResults) {
  EXPECT_EQ(proc::catalog::legacy_crc_id(0), 0);
  EXPECT_EQ(proc::catalog::legacy_crc_id(0x80000000U), 0);
  EXPECT_EQ(proc::catalog::legacy_crc_id(0xffffffffU), 1);
  EXPECT_EQ(proc::catalog::legacy_crc_id(0x80000001U), INT32_MAX);
}

TEST(AppCatalogTest, EditorRetainsNestedMetadataAndRefusesAmbiguousLoss) {
  auto retained = proc::catalog::parse(R"({"name":"A","prep-cmd":[{"do":"one","undo":"undo","foreign":{"flags":[false,null]}}],"foreign":{}})");
  auto edit = proc::catalog::parse(R"({"name":"renamed","prep-cmd":[{"do":"one","undo":"undo","elevated":true}]})");
  proc::catalog::merge_edit(retained, edit);
  EXPECT_EQ(retained["prep-cmd"][0]["foreign"]["flags"], proc::catalog::json::array({false, nullptr}));
  EXPECT_TRUE(retained["foreign"].is_object());
  auto reordered = proc::catalog::parse(R"({"prep-cmd":[{"do":"added","undo":""},{"do":"one","undo":"undo"}]})");
  proc::catalog::merge_edit(retained, reordered);
  EXPECT_EQ(retained["prep-cmd"][1]["foreign"]["flags"], proc::catalog::json::array({false, nullptr}));
  // Return to one retained foreign command before exercising an ambiguous replacement.
  retained["prep-cmd"].erase(0);
  edit["prep-cmd"][0]["do"] = "changed";
  EXPECT_THROW(proc::catalog::merge_edit(retained, edit), proc::catalog::error);
  edit["prep-cmd"] = proc::catalog::json::array();
  proc::catalog::merge_edit(retained, edit);
  EXPECT_TRUE(retained["prep-cmd"].empty());
}

/**
 * @brief Exercise complete serialized disk/runtime transactions using synthetic empty-command apps.
 */
class AppCatalogTransactionTest: public ProcessRefreshTest {
protected:
  std::optional<proc::test_support::scoped_local_commands_t> local_commands;
  proc::proc_t saved;
  fs::path file;

  void SetUp() override {
    ProcessRefreshTest::SetUp();
    saved = std::move(proc::proc);
    proc::proc = proc::proc_t {};
    file = test_dir / "identity_catalog.json";
    writeAppsJson(file, {"Desktop", "Other"});
  }

  void TearDown() override {
    http::test_support::set_state_security_hook({});
    http::test_support::set_state_replace_hook({});
    http::test_support::set_state_attributes_hook({});
    http::test_support::set_state_update_hook({});
    proc::test_support::set_undo_environment_hook({});
    proc::test_support::set_execute_entry_hook({});
    proc::test_support::set_legacy_restore_hook({});
    rtsp_stream::test_support::set_owner_hook({});
    proc::proc.terminate();
    proc::proc = std::move(saved);
    ProcessRefreshTest::TearDown();
    local_commands.reset();
  }

  std::string bytes() const {
    std::ifstream in {file, std::ios::binary};
    return {std::istreambuf_iterator<char> {in}, std::istreambuf_iterator<char> {}};
  }

  static std::string exact_revision(const std::string &bytes) {
    return util::hex(crypto::hash(bytes)).to_string();
  }

  proc::catalog_response reorder(const std::string &revision, const proc::catalog::json &order) const {
    return proc::reorder_catalog_apps(file.string(), revision, proc::catalog::json {{"order", order}}.dump());
  }

  proc::catalog::json read() const {
    const auto result = proc::read_catalog(file.string());
    EXPECT_EQ(result.status, 200) << result.body;
    return proc::catalog::parse(result.body);
  }
};

TEST_F(AppCatalogTransactionTest, ReorderRenameArtworkAppendAndDeleteRetainOrderAndIdentitiesThroughRestart) {
  using proc::catalog::json;
  std::ofstream {file} << R"json({
    "env":{"ZZ_ORDER_ROOT":"configured","AA_ORDER_ALIAS":"$(ZZ_ORDER_ROOT)"},
    "apps":[
      {"name":"Same","id":"7","uuid":"11111111-1111-1111-1111-111111111111","image-path":"first.png","force-virtual-display":true,
       "prep-cmd":[{"do":"","undo":"","foreign":{"z":[null,{},[]],"a":false}}]},
      {"name":"Same","id":"42","uuid":"22222222-2222-2222-2222-222222222222","image-path":"second.png"},
      {"name":"Middle","id":"8","uuid":"33333333-3333-3333-3333-333333333333","foreign":3.5}
    ],
    "foreign":{"z":[],"a":true},
    "miranda-app-identity":{"version":1,"allocated-ids":{"9":"aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa"},"foreign":null}
  })json";
  const auto initial = read();
  const auto original = proc::catalog::parse(bytes());
  const auto moved = reorder(initial["revision"], json::array({APP_UUID_B, APP_UUID_C, APP_UUID_A}));
  ASSERT_EQ(moved.status, 200) << moved.body;
  const auto committed = proc::catalog::parse(moved.body);
  EXPECT_NE(committed["revision"], initial["revision"]);
  auto expected = original;
  expected["apps"] = json::array({original["apps"][1], original["apps"][2], original["apps"][0]});
  EXPECT_EQ(bytes(), expected.dump(4) + "\n");
  EXPECT_EQ(committed["revision"], exact_revision(bytes()));
  const auto published = proc::proc.published_snapshot();
  ASSERT_EQ(published->apps->size(), 3);
  EXPECT_EQ(published->apps->at(0).uuid, APP_UUID_B);
  EXPECT_EQ(published->apps->at(1).uuid, APP_UUID_C);
  EXPECT_EQ(published->apps->at(2).uuid, APP_UUID_A);
  EXPECT_TRUE(published->apps->at(2).force_virtual_display);

  auto edit = committed["apps"][2];
  edit["name"] = "AAA renamed";
  edit["image-path"] = "synthetic.png";
  const auto edited = proc::save_catalog_app(file.string(), committed["revision"], edit.dump());
  ASSERT_EQ(edited.status, 200) << edited.body;
  const auto edited_catalog = proc::catalog::parse(edited.body);
  EXPECT_EQ(edited_catalog["apps"][2], edit);
  const auto appended = proc::save_catalog_app(file.string(), edited_catalog["revision"], R"({"name":"000 New","index":-1})");
  ASSERT_EQ(appended.status, 200) << appended.body;
  const auto appended_catalog = proc::catalog::parse(appended.body);
  ASSERT_EQ(appended_catalog["apps"].size(), 4);
  const auto new_app = appended_catalog["apps"][3];
  EXPECT_EQ(new_app["name"], "000 New");
  const auto deleted = proc::delete_catalog_app(file.string(), appended_catalog["revision"], APP_UUID_C);
  ASSERT_EQ(deleted.status, 200) << deleted.body;
  const auto before_restart = bytes();
  proc::proc = proc::proc_t {};
  const auto restarted = read();
  EXPECT_EQ(restarted["apps"], json::array({original["apps"][1], edit, new_app}));
  const auto runtime = proc::proc.apps_snapshot();
  ASSERT_EQ(runtime.size(), restarted["apps"].size());
  for (std::size_t i = 0; i < runtime.size(); ++i) {
    EXPECT_EQ(runtime[i].uuid, restarted["apps"][i]["uuid"].get<std::string>());
    EXPECT_EQ(runtime[i].id, restarted["apps"][i]["id"].get<std::string>());
  }
  EXPECT_EQ(restarted["miranda-app-identity"], appended_catalog["miranda-app-identity"]);
  EXPECT_EQ(restarted["miranda-app-identity"]["allocated-ids"]["8"], APP_UUID_C);
  EXPECT_EQ(restarted["miranda-app-identity"]["allocated-ids"]["9"], "aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa");
  EXPECT_EQ(restarted["env"], initial["env"]);
  EXPECT_EQ(restarted["foreign"], initial["foreign"]);
  EXPECT_EQ(proc::proc.get_env().at("AA_ORDER_ALIAS").to_string(), "configured");
  EXPECT_EQ(bytes(), before_restart);
}

TEST_F(AppCatalogTransactionTest, CurrentOrderIsAnExactByteAndRuntimeNoOpForEveryCatalogSize) {
  using proc::catalog::json;
  for (const auto &names : std::vector<std::vector<std::string>> {{"Second", "First"}, {"Only"}, {}}) {
    SCOPED_TRACE(names.size());
    writeAppsJson(file, names);
    const auto current = read();
    auto order = json::array();
    for (const auto &app : current["apps"]) {
      order.push_back(app.at("uuid"));
    }
    const auto original = "\n" + bytes() + " \n";
    std::ofstream {file, std::ios::binary} << original;
    const auto previous = proc::proc.published_snapshot();
    const auto revision = exact_revision(original);
    ASSERT_NE(revision, previous->catalog_revision);
    const auto result = reorder(revision, order);
    ASSERT_EQ(result.status, 200) << result.body;
    const auto unchanged = proc::catalog::parse(result.body);
    EXPECT_EQ(unchanged["revision"], revision);
    EXPECT_EQ(unchanged["apps"], current["apps"]);
    EXPECT_EQ(bytes(), original);
    EXPECT_EQ(proc::proc.published_snapshot(), previous);
  }
}

TEST_F(AppCatalogTransactionTest, RejectsIncompleteInvalidOrAmbiguousOrderWithoutPublication) {
  using proc::catalog::json;
  const std::string lowercase = "aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa";
  const std::string uppercase = "AAAAAAAA-AAAA-AAAA-AAAA-AAAAAAAAAAAA";
  auto tree = proc::catalog::parse(bytes());
  tree["apps"][0]["uuid"] = lowercase;
  tree["apps"][1]["uuid"] = APP_UUID_B;
  std::ofstream {file} << tree.dump();
  const auto current = read();
  const auto original = bytes();
  const auto revision = current["revision"].get<std::string>();
  const auto previous = proc::proc.published_snapshot();
  const auto expect_bad_request = [&](const std::string &body) {
    SCOPED_TRACE(body);
    const auto rejected = proc::reorder_catalog_apps(file.string(), revision, body);
    EXPECT_EQ(rejected.status, 400) << rejected.body;
    const auto error = proc::catalog::parse(rejected.body);
    EXPECT_EQ(error["status"], false);
    EXPECT_FALSE(error.contains("apps"));
    EXPECT_FALSE(error.contains("revision"));
    EXPECT_EQ(bytes(), original);
    EXPECT_EQ(proc::proc.published_snapshot(), previous);
  };
  for (const auto &invalid : {
         json::array(),
         json::array({APP_UUID_B}),
         json::array({lowercase, APP_UUID_B, APP_UUID_C}),
         json::array({lowercase, lowercase}),
         json::array({lowercase, uppercase}),
         json::array({lowercase, APP_UUID_C}),
         json::array({lowercase, proc::catalog::desktop_uuid}),
         json::array({lowercase, "malformed"}),
         json::array({lowercase, 7})
       }) {
    expect_bad_request(json {{"order", invalid}}.dump());
  }
  for (const auto *invalid : {"{}", "[]", R"({"order":"text"})", R"({"order":[],"extra":false})", R"({"order":[],"order":[]})", R"({"order":[})"}) {
    expect_bad_request(invalid);
  }
  const auto valid = json {{"order", json::array({APP_UUID_B, uppercase})}}.dump();
  expect_bad_request(valid + '\0' + "{}");
  EXPECT_EQ(proc::reorder_catalog_apps(file.string(), "", valid).status, 428);
  const auto accepted = proc::reorder_catalog_apps(file.string(), revision, valid);
  ASSERT_EQ(accepted.status, 200) << accepted.body;
  EXPECT_EQ(proc::catalog::parse(accepted.body)["apps"][1]["uuid"], lowercase);
}

TEST_F(AppCatalogTransactionTest, RequiresDurableNormalizedIdentitiesBeforeReordering) {
  using proc::catalog::json;
  const auto legacy = bytes();
  const auto previous = proc::proc.published_snapshot();
  const auto conflict = reorder(exact_revision(legacy), json::array());
  EXPECT_EQ(conflict.status, 409) << conflict.body;
  EXPECT_NE(conflict.body.find("reload"), std::string::npos);
  EXPECT_FALSE(proc::catalog::parse(conflict.body).contains("apps"));
  EXPECT_EQ(bytes(), legacy);
  EXPECT_EQ(proc::proc.published_snapshot(), previous);

  const auto normalized = read();
  const auto order = json::array({normalized["apps"][1]["uuid"], normalized["apps"][0]["uuid"]});
  auto incomplete = proc::catalog::parse(bytes());
  incomplete.erase("miranda-app-identity");
  const auto incomplete_bytes = incomplete.dump();
  std::ofstream {file, std::ios::binary} << incomplete_bytes;
  const auto before = proc::proc.published_snapshot();
  EXPECT_EQ(reorder(exact_revision(incomplete_bytes), order).status, 409);
  EXPECT_EQ(bytes(), incomplete_bytes);
  EXPECT_EQ(proc::proc.published_snapshot(), before);
  const auto restored = read();
  ASSERT_EQ(restored["apps"], normalized["apps"]);
  const auto reordered = reorder(restored["revision"], order);
  ASSERT_EQ(reordered.status, 200) << reordered.body;
  EXPECT_EQ(proc::catalog::parse(reordered.body)["apps"], json::array({normalized["apps"][1], normalized["apps"][0]}));
}

TEST_F(AppCatalogTransactionTest, ExternalCatalogRequiresReloadBeforeAChangedOrderButAllowsAnExactNoOp) {
  using proc::catalog::json;
  const auto initial = read();
  auto external = proc::catalog::parse(bytes());
  external["apps"][0]["name"] = "Externally updated";
  const auto external_bytes = external.dump();
  std::ofstream {file, std::ios::binary} << external_bytes;
  const auto previous = proc::proc.published_snapshot();
  EXPECT_EQ(reorder(initial["revision"], json::array()).status, 409);
  const auto revision = exact_revision(external_bytes);
  const auto current = json::array({initial["apps"][0]["uuid"], initial["apps"][1]["uuid"]});
  const auto unchanged = reorder(revision, current);
  ASSERT_EQ(unchanged.status, 200) << unchanged.body;
  EXPECT_EQ(proc::catalog::parse(unchanged.body)["revision"], revision);
  const auto reversed = json::array({initial["apps"][1]["uuid"], initial["apps"][0]["uuid"]});
  const auto rejected = reorder(revision, reversed);
  EXPECT_EQ(rejected.status, 409);
  EXPECT_NE(rejected.body.find("reload"), std::string::npos);
  EXPECT_EQ(bytes(), external_bytes);
  EXPECT_EQ(proc::proc.published_snapshot(), previous);
  const auto reloaded = read();
  ASSERT_EQ(reloaded["revision"], revision);
  const auto changed = reorder(revision, reversed);
  ASSERT_EQ(changed.status, 200) << changed.body;
  ASSERT_EQ(proc::proc.apps_snapshot().at(1).name, "Externally updated");
}

TEST_F(AppCatalogTransactionTest, ReorderRacesWithOtherCatalogMutationsAtTheSameRevision) {
  using proc::catalog::json;
  enum class mutation_e {
    reorder,
    edit,
    erase
  };
  auto owner = rtsp_stream::test_support::start_owner();
  for (const auto mutation : {mutation_e::reorder, mutation_e::edit, mutation_e::erase}) {
    SCOPED_TRACE(static_cast<int>(mutation));
    writeAppsJson(file, {"One", "Two", "Three"});
    const auto initial = read();
    const auto &apps = initial["apps"];
    const auto revision = initial["revision"].get<std::string>();
    const auto first_order = json::array({apps[1]["uuid"], apps[2]["uuid"], apps[0]["uuid"]});
    const auto other_order = json::array({apps[2]["uuid"], apps[0]["uuid"], apps[1]["uuid"]});
    auto renamed = apps[0];
    renamed["name"] = "Edited";
    std::promise<void> start;
    auto ready = start.get_future().share();
    proc::catalog_response first, other;
    std::jthread first_tab {[&]() {
      ready.wait();
      first = reorder(revision, first_order);
    }};
    std::jthread other_tab {[&]() {
      ready.wait();
      switch (mutation) {
        case mutation_e::reorder:
          other = reorder(revision, other_order);
          break;
        case mutation_e::edit:
          other = proc::save_catalog_app(file.string(), revision, renamed.dump());
          break;
        case mutation_e::erase:
          other = proc::delete_catalog_app(file.string(), revision, apps[1]["uuid"]);
          break;
      }
    }};
    start.set_value();
    first_tab.join();
    other_tab.join();
    ASSERT_TRUE((first.status == 200 && other.status == 409) || (first.status == 409 && other.status == 200)) << first.body << other.body;
    auto expected = json::array({apps[1], apps[2], apps[0]});
    if (other.status == 200) {
      switch (mutation) {
        case mutation_e::reorder:
          expected = json::array({apps[2], apps[0], apps[1]});
          break;
        case mutation_e::edit:
          expected = json::array({renamed, apps[1], apps[2]});
          break;
        case mutation_e::erase:
          expected = json::array({apps[0], apps[2]});
          break;
      }
    }
    const auto committed = proc::catalog::parse(first.status == 200 ? first.body : other.body);
    EXPECT_EQ(committed["apps"], expected);
    const auto saved_bytes = bytes();
    EXPECT_EQ(proc::catalog::parse(saved_bytes)["apps"], expected);
    EXPECT_EQ(committed["revision"], exact_revision(saved_bytes));
    const auto published = proc::proc.published_snapshot();
    EXPECT_EQ(published->catalog_revision, committed["revision"].get<std::string>());
    ASSERT_EQ(published->apps->size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(published->apps->at(i).uuid, expected[i]["uuid"].get<std::string>());
    }
  }
}

TEST_F(AppCatalogTransactionTest, VirtualDisplayPreferenceRetainsIdentityAndRejectsInvalidEditsAtomically) {
  const auto initial = read();
  auto edit = initial["apps"][0];
  const auto uuid = edit["uuid"];
  edit["force-virtual-display"] = true;
  ASSERT_EQ(proc::save_catalog_app(file.string(), initial["revision"], edit.dump()).status, 200);
  EXPECT_TRUE(proc::proc.apps_snapshot()[0].force_virtual_display);
  proc::proc = proc::proc_t {};
  auto current = read();
  EXPECT_EQ(current["apps"][0]["uuid"], uuid);
  EXPECT_TRUE(current["apps"][0]["force-virtual-display"].get<bool>());
  EXPECT_TRUE(proc::proc.apps_snapshot()[0].force_virtual_display);
  const auto original = bytes();
  edit["force-virtual-display"] = "yes";
  EXPECT_EQ(proc::save_catalog_app(file.string(), current["revision"], edit.dump()).status, 400);
  EXPECT_EQ(bytes(), original);
  EXPECT_TRUE(proc::proc.apps_snapshot()[0].force_virtual_display);
  edit["force-virtual-display"] = false;
  ASSERT_EQ(proc::save_catalog_app(file.string(), current["revision"], edit.dump()).status, 200);
  EXPECT_FALSE(proc::proc.apps_snapshot()[0].force_virtual_display);
}

TEST_F(AppCatalogTransactionTest, StaleSaveAndDeleteAreRejectedAgainstExactBytes) {
  const auto first_tab = read();
  const auto second_tab = first_tab;
  auto edit = first_tab["apps"][0];
  edit["name"] = "Changed";
  ASSERT_EQ(proc::save_catalog_app(file.string(), first_tab["revision"], edit.dump()).status, 200);
  const auto committed = bytes();
  EXPECT_EQ(proc::save_catalog_app(file.string(), second_tab["revision"], edit.dump()).status, 409);
  EXPECT_EQ(proc::delete_catalog_app(file.string(), second_tab["revision"], second_tab["apps"][0]["uuid"]).status, 409);
  EXPECT_EQ(proc::save_catalog_app(file.string(), "", edit.dump()).status, 428);
  EXPECT_EQ(proc::delete_catalog_app(file.string(), "", second_tab["apps"][0]["uuid"]).status, 428);
  EXPECT_EQ(bytes(), committed);
}

TEST_F(AppCatalogTransactionTest, MalformedCreateIsAClientErrorAndRetainsBytesAndRuntime) {
  const auto initial = read();
  const auto original = bytes();
  const auto previous = proc::proc.published_snapshot();
  for (const auto *edit : {R"({"index":-1})", R"({"index":-1,"name":12})", R"({"index":-1,"name":"New","image-path":12})"}) {
    SCOPED_TRACE(edit);
    const auto result = proc::save_catalog_app(file.string(), initial["revision"], edit);
    EXPECT_EQ(result.status, 400) << result.body;
    EXPECT_EQ(bytes(), original);
    EXPECT_EQ(proc::proc.published_snapshot(), previous);
  }
}

TEST_F(AppCatalogTransactionTest, SameMtimeAndDifferentPathsDoNotSuppressChangedContent) {
  const auto initial = read();
  const auto time = fs::last_write_time(file);
  auto changed = proc::catalog::parse(bytes());
  changed["apps"][0]["name"] = "Same timestamp";
  std::ofstream {file} << changed.dump();
  fs::last_write_time(file, time);
  proc::refresh(file.string());
  EXPECT_EQ(proc::proc.apps_snapshot()[0].name, "Same timestamp");
  const auto other = test_dir / "other_catalog.json";
  writeAppsJson(other, {"Different path"});
  fs::last_write_time(other, time);
  proc::refresh(other.string());
  EXPECT_EQ(proc::proc.apps_snapshot()[0].name, "Different path");
}

TEST_F(AppCatalogTransactionTest, InvalidExternalInputRetainsLastGoodBytesAndRuntime) {
  read();
  const auto original_apps = proc::proc.apps_snapshot();
  const std::string invalid = R"({"env":{},"apps":[{"name":"bad","id":0}]})";
  std::ofstream {file} << invalid;
  EXPECT_EQ(proc::read_catalog(file.string()).status, 400);
  EXPECT_EQ(bytes(), invalid);
  EXPECT_EQ(proc::proc.apps_snapshot()[0].uuid, original_apps[0].uuid);
}

TEST_F(AppCatalogTransactionTest, ActiveEditDeletionAndEnvironmentPublicationPreserveCapturedContext) {
  const auto initial = read();
  const auto target = initial["apps"][0];
  const auto id = std::stoi(target["id"].get<std::string>());
  auto session = std::make_shared<rtsp_stream::launch_session_t>();
  session->surround_info = 2;
  ASSERT_EQ(proc::proc.execute(id, session), 0);
  const auto captured = proc::proc.active_identity();
  auto edit = target;
  edit["name"] = "After launch";
  const auto saved_result = proc::save_catalog_app(file.string(), initial["revision"], edit.dump());
  ASSERT_EQ(saved_result.status, 200) << saved_result.body;
  EXPECT_EQ(proc::proc.active_identity(), captured);
  EXPECT_EQ(proc::proc.get_env().at("SUNSHINE_APP_NAME").to_string(), "Desktop");
  const auto current = proc::catalog::parse(saved_result.body);
  ASSERT_EQ(proc::delete_catalog_app(file.string(), current["revision"], target["uuid"]).status, 200);
  EXPECT_EQ(proc::proc.active_identity(), captured);
  const std::vector<std::pair<int, std::string>> no_live_apps;
  EXPECT_EQ(proc::catalog::resolve("-1", captured.second, no_live_apps, captured, true), captured);
  proc::proc.terminate();
  EXPECT_THROW(proc::catalog::resolve("-1", captured.second, no_live_apps, proc::proc.active_identity(), false), proc::catalog::error);
}

TEST_F(AppCatalogTransactionTest, PreallocatedCatalogPublicationPreservesTheActualSourceClaim) {
  const auto initial = read();
  auto session = std::make_shared<rtsp_stream::launch_session_t>();
  session->surround_info = 2;
  const auto target = initial["apps"][0];
  ASSERT_EQ(proc::proc.execute(std::stoi(target["id"].get<std::string>()), session), 0);
  const auto instance = proc::proc.lifetime_snapshot().instance;
  const auto claim = proc::proc.claim_source(instance, 701);
  ASSERT_TRUE(claim);
  const auto previous = proc::proc.published_snapshot();
  const auto active = proc::proc.active_identity();
  const auto app_name = proc::proc.get_env().at("SUNSHINE_APP_NAME").to_string();
  const auto app_id = proc::proc.get_env().at("SUNSHINE_APP_ID").to_string();
  proc::test_support::set_execute_entry_hook([]() {
    ADD_FAILURE() << "Catalog mutation entered application execution";
  });
  proc::test_support::set_legacy_restore_hook([]() {
    ADD_FAILURE() << "Catalog mutation entered display restoration";
  });
  const auto assert_claim = [&]() {
    const auto published = proc::proc.published_snapshot();
    EXPECT_EQ(published->managed_source_instance, instance);
    EXPECT_EQ(published->managed_source_generation, 701u);
    EXPECT_EQ(published->lifetime.instance, instance);
    EXPECT_EQ(published->lifetime.tracked, previous->lifetime.tracked);
    EXPECT_EQ(published->lifetime.placeholder, previous->lifetime.placeholder);
    EXPECT_EQ(published->app_name, previous->app_name);
    EXPECT_EQ(proc::proc.active_identity(), active);
    EXPECT_EQ(proc::proc.get_env().at("SUNSHINE_APP_NAME").to_string(), app_name);
    EXPECT_EQ(proc::proc.get_env().at("SUNSHINE_APP_ID").to_string(), app_id);
  };
  const auto moved = reorder(initial["revision"], proc::catalog::json::array({initial["apps"][1]["uuid"], target["uuid"]}));
  ASSERT_EQ(moved.status, 200) << moved.body;
  const auto reordered = proc::catalog::parse(moved.body);
  EXPECT_EQ(proc::proc.apps_snapshot().at(1).uuid, active.second);
  assert_claim();
  auto edit = target;
  edit["name"] = "Changed while claimed";
  const auto result = proc::save_catalog_app(file.string(), reordered["revision"], edit.dump());
  ASSERT_EQ(result.status, 200) << result.body;
  assert_claim();
  ASSERT_TRUE(proc::proc.restore_source_claim(*claim));
  EXPECT_EQ(proc::proc.published_snapshot()->managed_source_generation, 0u);
}

#ifdef _WIN32
TEST_F(AppCatalogTransactionTest, NativeSecurityAndReplacementFailuresRetainBytesAndRuntime) {
  const auto initial = read();
  const auto original = bytes();
  const auto identity = proc::proc.apps_snapshot()[0].uuid;
  const auto previous = proc::proc.published_snapshot();
  const auto order = proc::catalog::json::array({initial["apps"][1]["uuid"], initial["apps"][0]["uuid"]});
  auto edit = initial["apps"][0];
  edit["name"] = "Must not publish";
  for (const auto stage : {http::test_support::state_security_stage_e::restore, http::test_support::state_security_stage_e::verify}) {
    http::test_support::set_state_security_hook([&](auto current, const auto &temporary) {
      EXPECT_EQ(fs::file_size(temporary), 0);
      if (current == stage) {
        throw std::runtime_error {"fixture security failure"};
      }
    });
    EXPECT_EQ(proc::save_catalog_app(file.string(), initial["revision"], edit.dump()).status, 500);
    EXPECT_EQ(reorder(initial["revision"], order).status, 500);
    EXPECT_EQ(bytes(), original);
    EXPECT_EQ(proc::proc.apps_snapshot()[0].uuid, identity);
    EXPECT_EQ(proc::proc.published_snapshot(), previous);
    http::test_support::set_state_security_hook({});
  }
  http::test_support::set_state_replace_hook([](const auto &, const auto &, const auto &) {
    return std::optional<std::uint32_t> {5};
  });
  EXPECT_EQ(proc::save_catalog_app(file.string(), initial["revision"], edit.dump()).status, 500);
  EXPECT_EQ(reorder(initial["revision"], order).status, 500);
  EXPECT_EQ(bytes(), original);
  EXPECT_EQ(proc::proc.apps_snapshot()[0].name, "Desktop");
  EXPECT_EQ(proc::proc.published_snapshot(), previous);
}

TEST_F(AppCatalogTransactionTest, UnwritableLegacyInputNeverAdvertisesTransientIdentity) {
  const auto original = bytes();
  http::test_support::set_state_attributes_hook([](const auto &) {
    return std::optional<std::uint32_t> {0x4000};
  });
  EXPECT_EQ(proc::read_catalog(file.string()).status, 500);
  EXPECT_EQ(bytes(), original);
  EXPECT_TRUE(proc::proc.apps_snapshot().empty());
  http::test_support::set_state_attributes_hook({});
  const auto reorder_attempt = reorder(exact_revision(original), proc::catalog::json::array());
  EXPECT_EQ(reorder_attempt.status, 409);
  EXPECT_FALSE(proc::catalog::parse(reorder_attempt.body).contains("apps"));
  EXPECT_EQ(bytes(), original);
  EXPECT_TRUE(proc::proc.apps_snapshot().empty());
}
#endif

TEST(AppSelectorTest, NumericUuidSentinelAndResumeMatrix) {
  const std::vector<std::pair<int, std::string>> apps {{7, APP_UUID_A}, {8, APP_UUID_B}};
  const std::pair<int, std::string> active {7, APP_UUID_A};
  EXPECT_EQ(proc::catalog::resolve("7", std::nullopt, apps, active, false), active);
  EXPECT_EQ(proc::catalog::resolve("7", "", apps, active, false), active);
  EXPECT_EQ(proc::catalog::resolve(std::nullopt, APP_UUID_A, apps, active, false), active);
  EXPECT_EQ(proc::catalog::resolve("-1", APP_UUID_A, apps, active, false), active);
  EXPECT_EQ(proc::catalog::resolve("-1", APP_UUID_A, apps, active, true), active);
  EXPECT_EQ(proc::catalog::resolve(std::nullopt, std::nullopt, apps, active, true), active);
  EXPECT_EQ(proc::catalog::resolve("7", APP_UUID_A, apps, active, true), active);
  for (const auto &id : {"0", "8", "99", "-2", "2147483648", "-01", "", "7x"}) {
    EXPECT_THROW(proc::catalog::resolve(id, APP_UUID_A, apps, active, true), proc::catalog::error) << id;
  }
  for (const auto &uuid : {"", "invalid", "33333333-3333-3333-3333-333333333333"}) {
    EXPECT_THROW(proc::catalog::resolve("-1", uuid, apps, active, false), proc::catalog::error) << uuid;
  }
  EXPECT_THROW(proc::catalog::resolve("-1", APP_UUID_B, apps, active, true), proc::catalog::error);
  EXPECT_THROW(proc::catalog::resolve("7", APP_UUID_B, apps, active, false), proc::catalog::error);
  EXPECT_THROW(proc::catalog::resolve(std::nullopt, std::nullopt, apps, active, false), proc::catalog::error);
}

TEST_F(AppCatalogTransactionTest, ConcurrentTabsCannotBothCommitTheSameRevision) {
  const auto initial = read();
  auto first = initial["apps"][0];
  auto second = first;
  first["name"] = "First writer";
  second["name"] = "Second writer";
  std::promise<void> start;
  auto ready = start.get_future().share();
  proc::catalog_response left, right;
  std::jthread first_tab {[&]() {
    ready.wait();
    left = proc::save_catalog_app(file.string(), initial["revision"], first.dump());
  }};
  std::jthread second_tab {[&]() {
    ready.wait();
    right = proc::save_catalog_app(file.string(), initial["revision"], second.dump());
  }};
  start.set_value();
  first_tab.join();
  second_tab.join();
  EXPECT_TRUE((left.status == 200 && right.status == 409) || (left.status == 409 && right.status == 200));
  const auto committed = read();
  const auto it = std::find_if(committed["apps"].begin(), committed["apps"].end(), [&](const auto &app) {
    return app["uuid"] == initial["apps"][0]["uuid"];
  });
  ASSERT_NE(it, committed["apps"].end());
  EXPECT_EQ((*it)["id"], initial["apps"][0]["id"]);
  EXPECT_TRUE((*it)["name"] == "First writer" || (*it)["name"] == "Second writer");
}

namespace {
  /**
   * @brief Seed a fixture environment override and restore its value/spelling even after an assertion failure.
   */
  class native_variable_scope {
    std::string name;
    std::optional<std::string> previous;

  public:
    native_variable_scope(std::string name, const std::optional<std::string> &value):
        name(std::move(name)) {
      logging::log_flush();
      auto parent = boost::this_process::environment();
#ifdef _WIN32
      const auto found = std::find_if(parent.begin(), parent.end(), [&](const auto &entry) {
        return boost::iequals(entry.get_name(), this->name);
      });
#else
      const auto found = parent.find(this->name);
#endif
      if (found != parent.end()) {
        this->name = found->get_name();
        previous = found->to_string();
      }
      if (value) {
        parent[this->name] = *value;
      } else {
        parent[this->name].clear();
      }
    }

    ~native_variable_scope() {
      logging::log_flush();
      auto parent = boost::this_process::environment();
      if (previous) {
        parent[name] = *previous;
      } else {
        parent[name].clear();
      }
    }

    static std::optional<std::string> read(const std::string &name) {
      const auto parent = boost::this_process::environment();
#ifdef _WIN32
      const auto found = std::find_if(parent.begin(), parent.end(), [&](const auto &entry) {
        return boost::iequals(entry.get_name(), name);
      });
#else
      const auto found = parent.find(name);
#endif
      return found == parent.end() ? std::nullopt : std::optional {found->to_string()};
    }
  };
}  // namespace

TEST_F(AppCatalogTransactionTest, ReorderPreservesThePublishedEnvironmentAndEvaluatedContexts) {
  using proc::catalog::json;
  native_variable_scope initial_base {"P4C_ORDER_BASE", "published"};
  writeAppsJson(file, {"Active placeholder", "$(P4C_ORDER_BASE)"});
  const auto initial = read();
  auto session = std::make_shared<rtsp_stream::launch_session_t>();
  session->surround_info = 2;
  const auto id = std::stoi(initial["apps"][0]["id"].get<std::string>());
  ASSERT_EQ(proc::proc.execute(id, session), 0);
  ASSERT_EQ(proc::proc.get_env().at("P4C_ORDER_BASE").to_string(), "published");
  ASSERT_EQ(proc::proc.apps_snapshot().at(1).name, "published");
  const auto active = proc::proc.active_identity();
  native_variable_scope updated_base {"P4C_ORDER_BASE", "later"};
  const auto result = reorder(initial["revision"], json::array({initial["apps"][1]["uuid"], initial["apps"][0]["uuid"]}));
  ASSERT_EQ(result.status, 200) << result.body;
  EXPECT_EQ(native_variable_scope::read("P4C_ORDER_BASE"), "later");
  EXPECT_EQ(proc::proc.get_env().at("P4C_ORDER_BASE").to_string(), "published");
  EXPECT_EQ(proc::proc.get_env().at("SUNSHINE_APP_NAME").to_string(), "Active placeholder");
  EXPECT_EQ(proc::proc.apps_snapshot().at(0).name, "published");
  EXPECT_EQ(proc::proc.published_snapshot()->apps->at(0).name, "published");
  EXPECT_EQ(proc::proc.active_identity(), active);
}

TEST_F(AppCatalogTransactionTest, OwnedPreparationNeverMutatesParentEnvironmentOnRejectedOrSuccessfulInput) {
  native_variable_scope marker {"P1C_REVIEW_MARKER", "parent"};
  native_variable_scope path {"P1C_REVIEW_PATH", "base"};
  read();
  const auto runtime_before = proc::proc.get_env();
  const auto apps_before = proc::proc.apps_snapshot();
  const std::string malformed = R"({"env":{"P1C_REVIEW_MARKER":"candidate","P1C_REVIEW_PATH":"$(P1C_REVIEW_PATH):once"},"apps":[{"name":"A","uuid":"invalid"}]})";
  std::ofstream {file} << malformed;
  EXPECT_EQ(proc::read_catalog(file.string()).status, 400);
  EXPECT_EQ(bytes(), malformed);
  EXPECT_EQ(native_variable_scope::read("P1C_REVIEW_MARKER"), "parent");
  EXPECT_EQ(native_variable_scope::read("P1C_REVIEW_PATH"), "base");
  EXPECT_EQ(proc::proc.get_env().at("P1C_REVIEW_MARKER").to_string(), runtime_before.at("P1C_REVIEW_MARKER").to_string());
  EXPECT_EQ(proc::proc.apps_snapshot()[0].uuid, apps_before[0].uuid);

  const std::string valid = R"({"env":{"P1C_REVIEW_MARKER":"candidate","P1C_REVIEW_PATH":"$(P1C_REVIEW_PATH):once"},"apps":[{"name":"A"}]})";
  std::ofstream {file} << valid;
  http::test_support::set_state_update_hook([&]() {
    // Observe the prebytes interval as well as postchecks: owned evaluation never exposes a transient native assignment.
    EXPECT_EQ(native_variable_scope::read("P1C_REVIEW_MARKER"), "parent");
    EXPECT_EQ(native_variable_scope::read("P1C_REVIEW_PATH"), "base");
  });
#ifdef _WIN32
  http::test_support::set_state_replace_hook([](const auto &, const auto &, const auto &) {
    return std::optional<std::uint32_t> {5};
  });
  EXPECT_EQ(proc::read_catalog(file.string()).status, 500);
  EXPECT_EQ(bytes(), valid);
  EXPECT_EQ(proc::proc.apps_snapshot()[0].uuid, apps_before[0].uuid);
  EXPECT_EQ(proc::proc.get_env().at("P1C_REVIEW_MARKER").to_string(), "parent");
  EXPECT_EQ(native_variable_scope::read("P1C_REVIEW_MARKER"), "parent");
  EXPECT_EQ(native_variable_scope::read("P1C_REVIEW_PATH"), "base");
  http::test_support::set_state_replace_hook({});
#endif
  const auto committed = read();
  EXPECT_EQ(proc::proc.get_env().at("P1C_REVIEW_MARKER").to_string(), "candidate");
  EXPECT_EQ(proc::proc.get_env().at("P1C_REVIEW_PATH").to_string(), "base:once");
  EXPECT_EQ(native_variable_scope::read("P1C_REVIEW_MARKER"), "parent");
  EXPECT_EQ(native_variable_scope::read("P1C_REVIEW_PATH"), "base");
  const auto committed_bytes = bytes();
  const auto unchanged = read();
  EXPECT_EQ(unchanged["revision"], committed["revision"]);
  EXPECT_EQ(bytes(), committed_bytes);
  auto edit = committed["apps"][0];
  edit["output"] = "";
  EXPECT_EQ(proc::save_catalog_app(file.string(), committed["revision"], edit.dump()).status, 200);
  EXPECT_EQ(proc::proc.get_env().at("P1C_REVIEW_PATH").to_string(), "base:once");
  EXPECT_EQ(native_variable_scope::read("P1C_REVIEW_PATH"), "base");
}

TEST_F(AppCatalogTransactionTest, OrderedDependentEnvironmentSurvivesNormalizationSaveAndCleanRestart) {
  native_variable_scope root {"ZZ_P1C_ROOT", std::nullopt};
  native_variable_scope alias {"AA_P1C_ALIAS", std::nullopt};
  const std::string legacy = R"json({"env":{"ZZ_P1C_ROOT":"desired","AA_P1C_ALIAS":"$(ZZ_P1C_ROOT)"
}

, "apps": [{"name": "$(AA_P1C_ALIAS)", "cmd": "$(AA_P1C_ALIAS)", "foreign": {"array": [null, false, {}, []]}}]
})json";
  std::ofstream {file} << legacy;
  const auto before = proc::parse(file.string());
  ASSERT_TRUE(before);
  const auto expected_id = before->apps_snapshot()[0].id;
  ASSERT_EQ(before->apps_snapshot()[0].name, "desired");
  ASSERT_EQ(before->apps_snapshot()[0].cmd, "desired");
  const auto normalized = read();
  EXPECT_EQ(proc::proc.apps_snapshot()[0].id, expected_id);
  EXPECT_EQ(proc::proc.apps_snapshot()[0].name, "desired");
  EXPECT_EQ(proc::proc.apps_snapshot()[0].cmd, "desired");
  EXPECT_EQ(proc::proc.get_env().at("AA_P1C_ALIAS").to_string(), "desired");
  EXPECT_LT(bytes().find("ZZ_P1C_ROOT"), bytes().find("AA_P1C_ALIAS"));
  EXPECT_FALSE(native_variable_scope::read("ZZ_P1C_ROOT"));
  EXPECT_FALSE(native_variable_scope::read("AA_P1C_ALIAS"));
  auto edit = normalized["apps"][0];
  edit["wait-all"] = false;
  ASSERT_EQ(proc::save_catalog_app(file.string(), normalized["revision"], edit.dump()).status, 200);
  proc::proc = proc::proc_t {};
  const auto restarted = read();
  EXPECT_EQ(proc::proc.apps_snapshot()[0].id, expected_id);
  EXPECT_EQ(proc::proc.apps_snapshot()[0].name, "desired");
  EXPECT_EQ(proc::proc.apps_snapshot()[0].cmd, "desired");
  EXPECT_EQ(proc::proc.get_env().at("AA_P1C_ALIAS").to_string(), "desired");
  EXPECT_EQ(restarted["apps"][0]["foreign"], normalized["apps"][0]["foreign"]);
  EXPECT_LT(bytes().find("ZZ_P1C_ROOT"), bytes().find("AA_P1C_ALIAS"));
  EXPECT_FALSE(native_variable_scope::read("ZZ_P1C_ROOT"));
  EXPECT_FALSE(native_variable_scope::read("AA_P1C_ALIAS"));
}

TEST_F(AppCatalogTransactionTest, RealExitedChildCleanupSerializesWithProcessLanePublicationAndRunsUndoOnce) {
  local_commands.emplace();
  // No settings manager is installed: real process cleanup must not configure host displays.
  display_device::test_reset_display_device();
  native_variable_scope parent_marker {"P1C_UNDO_ENVIRONMENT", "parent"};
  auto tree = proc::catalog::parse(R"({"env":{"P1C_UNDO_ENVIRONMENT":"captured"},"apps":[{"name":"Owned child","auto-detach":false,"wait-all":false,"exit-timeout":0,"prep-cmd":[{"do":"","undo":""}]}]})");
  const auto output = test_dir / "owned_child_undo.txt";
#ifdef _WIN32
  tree["apps"][0]["cmd"] = "cmd.exe /D /C exit 0";
  tree["apps"][0]["prep-cmd"][0]["undo"] = "cmd.exe /D /C echo %P1C_UNDO_ENVIRONMENT%";
#else
  std::ofstream {test_dir / "p1c-exit.sh"} << "exit 0\n";
  std::ofstream {test_dir / "p1c-undo.sh"} << "printf '%s\\n' \"$P1C_UNDO_ENVIRONMENT\"\n";
  tree["apps"][0]["cmd"] = "/bin/sh p1c-exit.sh";
  tree["apps"][0]["prep-cmd"][0]["undo"] = "/bin/sh p1c-undo.sh";
  tree["apps"][0]["working-dir"] = test_dir.string();
#endif
  tree["apps"][0]["output"] = output.string();
  std::ofstream {file} << tree.dump();
  const auto initial = read();
  const auto id = std::stoi(initial["apps"][0]["id"].get<std::string>());
  auto session = std::make_shared<rtsp_stream::launch_session_t>();
  session->surround_info = 2;
  ASSERT_EQ(proc::proc.execute(id, session), 0);
  ASSERT_TRUE(proc::proc.wait_for_exit_for_testing(std::chrono::seconds {2}));
  const auto before_reorder = proc::proc.published_snapshot();
  proc::test_support::set_undo_environment_hook([](const auto &) {
    ADD_FAILURE() << "Reorder ran the exited application's undo command";
  });
  const auto order = proc::catalog::json::array({initial["apps"][0]["uuid"]});
  EXPECT_EQ(reorder("stale", order).status, 409);
  EXPECT_EQ(reorder(initial["revision"], order).status, 200);
  EXPECT_EQ(proc::proc.published_snapshot(), before_reorder);
  proc::test_support::set_undo_environment_hook({});
  auto owner = rtsp_stream::test_support::start_owner();
  std::promise<void> consuming;
  std::promise<void> release;
  const auto released = release.get_future().share();
  std::promise<void> posted;
  std::atomic_bool observed_post {false};
  std::atomic_int undos {0};
  proc::test_support::set_undo_environment_hook([&](const auto &environment) {
    EXPECT_EQ(environment.at("P1C_UNDO_ENVIRONMENT").to_string(), "captured");
    EXPECT_EQ(environment.at("SUNSHINE_APP_ID").to_string(), std::to_string(id));
    if (++undos == 1) {
      consuming.set_value();
    }
    released.wait();
    EXPECT_EQ(environment.at("P1C_UNDO_ENVIRONMENT").to_string(), "captured");
  });
  rtsp_stream::test_support::set_owner_hook([&](std::string_view event) {
    if (event == "process_operation_queued" && !observed_post.exchange(true)) {
      EXPECT_TRUE(rtsp_stream::on_owner_thread());
      posted.set_value();
    }
  });
  int running = -1;
  proc::catalog_response saved_result;
  std::promise<void> saved;
  auto published = saved.get_future();
  std::jthread cleanup {[&]() {
    running = proc::proc.running();
  }};
  std::jthread writer;
  bool signalled = false;
  auto unblock = util::fail_guard([&]() {
    if (!signalled) {
      release.set_value();
    }
  });
  EXPECT_EQ(consuming.get_future().wait_for(std::chrono::seconds {2}), std::future_status::ready);
  auto edit = initial["apps"][0];
  edit["name"] = "Committed after cleanup";
  writer = std::jthread {[&]() {
    saved_result = proc::save_catalog_app(file.string(), initial["revision"], edit.dump());
    saved.set_value();
  }};
  EXPECT_EQ(posted.get_future().wait_for(std::chrono::seconds {2}), std::future_status::ready);
  EXPECT_EQ(published.wait_for(std::chrono::milliseconds {100}), std::future_status::timeout);
  release.set_value();
  signalled = true;
  cleanup.join();
  writer.join();
  proc::test_support::set_undo_environment_hook({});
  rtsp_stream::test_support::set_owner_hook({});
  EXPECT_EQ(running, 0);
  EXPECT_EQ(undos, 1);
  EXPECT_EQ(saved_result.status, 200) << saved_result.body;
  EXPECT_EQ(proc::proc.apps_snapshot()[0].name, "Committed after cleanup");
  EXPECT_EQ(proc::proc.running(), 0);
  std::ifstream undo_output {output};
  std::string first, extra;
  std::getline(undo_output, first);
  std::getline(undo_output, extra);
  if (!first.empty() && first.back() == '\r') {
    first.pop_back();
  }
  EXPECT_EQ(first, "captured");
  EXPECT_TRUE(extra.empty());
  EXPECT_EQ(native_variable_scope::read("P1C_UNDO_ENVIRONMENT"), "parent");
  auto stopped = std::async(std::launch::async, [&]() {
    owner.reset();
  });
  EXPECT_EQ(stopped.wait_for(std::chrono::seconds {2}), std::future_status::ready);
  stopped.get();
}

/** @brief Exercise the host API with the real owner, private catalog and real local child commands. */
class HostLaunchProcessTest: public AppCatalogTransactionTest {
protected:
  using result_e = rtsp_stream::host_launch_result_e;
  using child_e = proc::test_support::host_child_e;

  void SetUp() override {
    AppCatalogTransactionTest::SetUp();
    local_commands.emplace();
    previous_display = config::video.dd;
    config::video.dd.configuration_option = config::video_t::dd_t::config_option_e::disabled;
    config::video.dd.force_virtual = false;
    previous_state_file = std::exchange(config::nvhttp.file_state, (test_dir / "host-launch-pairings.json").string());
    nvhttp::test_support::reset_client_state();
#ifdef _WIN32
    proc::test_support::set_host_desktop_available(true);
#endif
    proc::test_support::set_legacy_restore_hook([this]() {
      ++restores;
    });
    owner = rtsp_stream::test_support::start_owner();
  }

  void TearDown() override {
    std::ofstream {test_dir / "host-detached-release"} << "release";
    rtsp_stream::test_support::set_owner_hook({});
    owner.reset();
    proc::test_support::set_refresh_published_hook({});
    proc::test_support::set_host_child_spawn_hook({});
    if (detached_child) {
      std::error_code error;
      if (detached_child->running(error)) {
#ifdef _WIN32
        if (TerminateProcess(detached_child->native_handle(), EXIT_FAILURE)) {
          detached_child->wait(error);
        }
#else
        detached_child->terminate(error);
#endif
      }
      EXPECT_FALSE(error);
      EXPECT_FALSE(detached_child->running(error));
      EXPECT_FALSE(error);
      detached_child.reset();
    }
#ifdef _WIN32
    proc::test_support::set_host_desktop_available(std::nullopt);
#endif
    config::video.dd = previous_display;
    config::nvhttp.file_state = previous_state_file;
    nvhttp::test_support::reset_client_state();
    AppCatalogTransactionTest::TearDown();
  }

  proc::catalog::json configure_child(bool placeholder = false, bool fail_prep = false, bool detached = false) {
    auto catalog = proc::catalog::parse(R"json({
      "env": {
        "SUNSHINE_CLIENT_NAME": "old client",
        "SUNSHINE_CLIENT_WIDTH": "3840",
        "SUNSHINE_CLIENT_HEIGHT": "2160",
        "SUNSHINE_CLIENT_FPS": "120",
        "SUNSHINE_CLIENT_HDR": "true",
        "SUNSHINE_CLIENT_GCMAP": "15",
        "SUNSHINE_CLIENT_HOST_AUDIO": "true",
        "SUNSHINE_CLIENT_ENABLE_SOPS": "true",
        "SUNSHINE_CLIENT_AUDIO_CONFIGURATION": "7.1",
        "SUNSHINE_CLIENT_AUDIO_SURROUND_PARAMS": "old surround settings"
      },
      "apps": [{"name":"Desktop","auto-detach":false,"wait-all":false,"exit-timeout":0},
               {"name":"Desktop","auto-detach":false,"wait-all":false,"exit-timeout":0}]
    })json");
    auto &app = catalog["apps"][0];
    app["working-dir"] = test_dir.string();
    output = test_dir / "host-launch-output.txt";
    app["output"] = output.string();
#ifdef _WIN32
    const auto launcher = "cmd.exe /D /C host-launch.cmd";
    const auto undo = "cmd.exe /D /C echo undo";
    const auto fails = "cmd.exe /D /C exit 7";
    // Wait inside cmd.exe so a separate command cannot inherit the fixture's output file.
    std::ofstream {test_dir / "host-launch.cmd"}
      << "@echo off\n"
         "echo name=[%SUNSHINE_CLIENT_NAME%]\n"
         "echo mode=[%SUNSHINE_CLIENT_WIDTH%x%SUNSHINE_CLIENT_HEIGHT%@%SUNSHINE_CLIENT_FPS%]\n"
         "echo flags=[%SUNSHINE_CLIENT_HDR%,%SUNSHINE_CLIENT_GCMAP%,%SUNSHINE_CLIENT_HOST_AUDIO%,%SUNSHINE_CLIENT_ENABLE_SOPS%]\n"
         "echo audio=[%SUNSHINE_CLIENT_AUDIO_CONFIGURATION%,%SUNSHINE_CLIENT_AUDIO_SURROUND_PARAMS%]\n"
         ":wait\n"
         "if not exist host-launch-release goto wait\n"
         "exit /b 0\n";
#else
    const auto launcher = "/bin/sh host-launch.sh";
    const auto undo = "/bin/echo undo";
    const auto fails = "/bin/sh host-prep-failure.sh";
    std::ofstream {test_dir / "host-prep-failure.sh"} << "exit 7\n";
    std::ofstream {test_dir / "host-launch.sh"}
      << "printf 'name=[%s]\\n' \"$SUNSHINE_CLIENT_NAME\"\n"
         "printf 'mode=[%sx%s@%s]\\n' \"$SUNSHINE_CLIENT_WIDTH\" \"$SUNSHINE_CLIENT_HEIGHT\" \"$SUNSHINE_CLIENT_FPS\"\n"
         "printf 'flags=[%s,%s,%s,%s]\\n' \"$SUNSHINE_CLIENT_HDR\" \"$SUNSHINE_CLIENT_GCMAP\" \"$SUNSHINE_CLIENT_HOST_AUDIO\" \"$SUNSHINE_CLIENT_ENABLE_SOPS\"\n"
         "printf 'audio=[%s,%s]\\n' \"$SUNSHINE_CLIENT_AUDIO_CONFIGURATION\" \"$SUNSHINE_CLIENT_AUDIO_SURROUND_PARAMS\"\n"
         "while [ ! -e host-launch-release ]; do sleep 0.01; done\n";
#endif
    if (detached) {
#ifdef _WIN32
      app["detached"] = {"cmd.exe /D /C host-detached.cmd"};
      std::ofstream {test_dir / "host-detached.cmd"}
        << "@echo off\n"
           ":wait\n"
           "if not exist host-detached-release goto wait\n"
           "exit /b 0\n";
#else
      app["detached"] = {"/bin/sh host-detached.sh"};
      std::ofstream {test_dir / "host-detached.sh"} << "while [ ! -e host-detached-release ]; do sleep 0.01; done\n";
#endif
    }
    app["cmd"] = placeholder ? "" : launcher;
    app["prep-cmd"] = proc::catalog::json::array({{{"do", ""}, {"undo", undo}}});
    if (fail_prep) {
      app["prep-cmd"].push_back({{"do", fails}, {"undo", ""}});
    }
    std::ofstream {file} << catalog.dump();
    return read();
  }

  result_e launch(std::string uuid) const {
    return rtsp_stream::launch_host_app(file.string(), std::move(uuid));
  }

  std::string child_output() const {
    std::ifstream stream {output};
    return {std::istreambuf_iterator<char> {stream}, std::istreambuf_iterator<char> {}};
  }

  static bool until(const std::function<bool()> &complete) {
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    do {
      if (complete()) {
        return true;
      }
      std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
  }

  static void observe_child(std::optional<boost::process::v1::child> &copy, boost::process::v1::pid_t pid) {
    copy.emplace(pid);
    copy->detach();
  }

  void expect_cancelled_real_prep(bool shutdown);

  std::unique_ptr<platf::deinit_t> owner;
  std::optional<boost::process::v1::child> detached_child;
  std::atomic_int restores {0};
  fs::path output;
  decltype(config::video.dd) previous_display;
  std::string previous_state_file;
};

TEST_F(HostLaunchProcessTest, CatalogReceiptFinishesBeforeHostAdmissionAndSurvivesOwnerShutdown) {
  using namespace std::chrono_literals;
  const auto catalog = configure_child(true);
  const auto uuid = catalog["apps"][0]["uuid"].get<std::string>();
  EXPECT_FALSE(rtsp_stream::test_support::pending_owner_work());
  ASSERT_EQ(launch(uuid), result_e::launched);

  EXPECT_THROW(rtsp_stream::catalog_operation([]() {
                 throw std::runtime_error {"catalog operation failed"};
               }),
               std::runtime_error);
  EXPECT_FALSE(proc::proc.published_snapshot()->operation_in_progress);
  EXPECT_FALSE(rtsp_stream::test_support::pending_owner_work());

  const auto publication = std::make_shared<std::promise<void>>();
  const auto shutdown = std::make_shared<std::promise<void>>();
  std::promise<void> release;
  const auto gate = release.get_future().share();
  proc::test_support::set_refresh_published_hook([publication, gate]() {
    publication->set_value();
    gate.wait();
  });
  rtsp_stream::test_support::set_owner_hook([shutdown](std::string_view event) {
    if (event == "stop_begin") {
      shutdown->set_value();
    }
  });
  auto reading = std::async(std::launch::async, [&]() {
    return proc::read_catalog(file.string());
  });
  std::future<void> stopping;
  auto unblock = util::fail_guard([&]() {
    release.set_value();
  });
  ASSERT_EQ(publication->get_future().wait_for(2s), std::future_status::ready);
  EXPECT_EQ(reading.wait_for(0ms), std::future_status::timeout);
  EXPECT_EQ(launch(uuid), result_e::busy);
  stopping = std::async(std::launch::async, []() {
    rtsp_stream::test_support::stop_owner();
  });
  ASSERT_EQ(shutdown->get_future().wait_for(2s), std::future_status::ready);
  EXPECT_EQ(stopping.wait_for(0ms), std::future_status::timeout);
  EXPECT_EQ(reading.wait_for(0ms), std::future_status::timeout);
  release.set_value();
  unblock.disable();
  ASSERT_EQ(reading.wait_for(2s), std::future_status::ready);
  EXPECT_EQ(reading.get().status, 200);
  ASSERT_EQ(stopping.wait_for(2s), std::future_status::ready);
  stopping.get();
  EXPECT_FALSE(proc::proc.published_snapshot()->operation_in_progress);
  EXPECT_THROW(rtsp_stream::catalog_operation([]() {
               }),
               std::runtime_error);
  owner.reset();
  proc::test_support::set_refresh_published_hook({});
  EXPECT_EQ(proc::read_catalog(file.string()).status, 200);
}

TEST_F(HostLaunchProcessTest, StandaloneCatalogReceiptDrainsWhenTimerCannotBeRegistered) {
  using namespace std::chrono_literals;
  const auto entered = std::make_shared<std::promise<void>>();
  const auto injected = std::make_shared<std::promise<void>>();
  const auto injected_once = std::make_shared<std::atomic_bool>(false);
  std::promise<void> release;
  const auto gate = release.get_future().share();
  rtsp_stream::test_support::set_owner_hook([injected, injected_once](std::string_view event) {
    if (event == "standalone_catalog_timer_before_registration") {
      if (!injected_once->exchange(true)) {
        injected->set_value();
      }
      throw std::runtime_error {"Catalog timer registration blocked by fixture"};
    }
  });
  auto reading = std::async(std::launch::async, [entered, gate]() {
    rtsp_stream::catalog_operation([entered, gate]() {
      entered->set_value();
      gate.wait();
    });
  });
  bool released = false;
  auto recover_failed_fixture = util::fail_guard([&]() {
    if (!released) {
      release.set_value();
    }
    rtsp_stream::test_support::set_owner_hook({});
    rtsp_stream::test_support::stop_owner();
  });
  ASSERT_EQ(entered->get_future().wait_for(2s), std::future_status::ready);
  ASSERT_EQ(injected->get_future().wait_for(2s), std::future_status::ready);
  EXPECT_EQ(reading.wait_for(0ms), std::future_status::timeout);
  release.set_value();
  released = true;
  ASSERT_EQ(reading.wait_for(2s), std::future_status::ready);
  EXPECT_NO_THROW(reading.get());
  EXPECT_FALSE(proc::proc.published_snapshot()->operation_in_progress);
  EXPECT_FALSE(rtsp_stream::test_support::pending_owner_work());
  rtsp_stream::test_support::set_owner_hook({});
  recover_failed_fixture.disable();
}

TEST_F(HostLaunchProcessTest, LaunchesRealChildWithoutPairingsAndPreservesExactApplication) {
  const auto catalog = configure_child();
  const auto uuid = catalog["apps"][0]["uuid"].get<std::string>();
  const auto other_uuid = catalog["apps"][1]["uuid"].get<std::string>();
  ASSERT_TRUE(nvhttp::get_all_clients().empty());
  ASSERT_EQ(launch(uuid), result_e::launched);
  ASSERT_TRUE(until([&]() {
    return child_output().find("audio=[2.0,]") != std::string::npos;
  }));
  const auto child = child_output();
  EXPECT_NE(child.find("name=[]"), std::string::npos);
  EXPECT_NE(child.find("mode=[1920x1080@60]"), std::string::npos);
  EXPECT_NE(child.find("flags=[false,0,false,false]"), std::string::npos);
  const auto active = proc::proc.published_snapshot();
  EXPECT_TRUE(active->lifetime.tracked);
  EXPECT_EQ(active->lifetime.app_uuid, uuid);
  EXPECT_NE(active->lifetime.instance, 0U);
  EXPECT_EQ(launch(uuid), result_e::already_running);
  EXPECT_EQ(launch(other_uuid), result_e::conflict);
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.instance, active->lifetime.instance);
  EXPECT_EQ(child_output(), child);
  EXPECT_TRUE(nvhttp::get_all_clients().empty());
  EXPECT_FALSE(fs::exists(config::nvhttp.file_state));
  EXPECT_FALSE(rtsp_stream::test_support::pending_launch());
  EXPECT_EQ(rtsp_stream::session_count(), 0);
  EXPECT_FALSE(rtsp_stream::source_snapshot().managed);
  EXPECT_TRUE(rtsp_stream::stop_process_application());
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.appid, 0);
  EXPECT_EQ(restores, 0);
  EXPECT_NE(child_output().find("undo"), std::string::npos);
}

TEST_F(HostLaunchProcessTest, UsesLiveUuidAndLeavesUntouchedPlaceholderRunningOnDeletion) {
  const auto catalog = configure_child(true);
  const auto uuid = catalog["apps"][0]["uuid"].get<std::string>();
  const auto other_uuid = catalog["apps"][1]["uuid"].get<std::string>();
  const auto order = proc::catalog::json::array({other_uuid, uuid});
  ASSERT_EQ(reorder(catalog["revision"], order).status, 200);
  EXPECT_EQ(launch(proc::catalog::desktop_uuid), result_e::invalid_selector);
  EXPECT_EQ(launch("7"), result_e::invalid_selector);
  EXPECT_EQ(launch("88888888-8888-4888-8888-888888888888"), result_e::not_found);
  ASSERT_EQ(launch(uuid), result_e::launched);
  ASSERT_TRUE(proc::proc.published_snapshot()->lifetime.placeholder);
  ASSERT_EQ(proc::proc.published_snapshot()->lifetime.app_uuid, uuid);
  const auto before = proc::proc.published_snapshot();
  const auto reordered = read();
  ASSERT_EQ(proc::delete_catalog_app(file.string(), reordered["revision"], uuid).status, 200);
  EXPECT_EQ(launch(uuid), result_e::not_found);
  EXPECT_EQ(launch(other_uuid), result_e::conflict);
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.instance, before->lifetime.instance);
  EXPECT_TRUE(rtsp_stream::stop_process_application());
  EXPECT_EQ(restores, 0);
}

TEST_F(HostLaunchProcessTest, RejectsAllRequiredDisplayPreparationBeforeExecutingCommands) {
  const auto catalog = configure_child(true);
  const auto uuid = catalog["apps"][0]["uuid"].get<std::string>();
  using preparation_e = config::video_t::dd_t::config_option_e;
  config::video.dd.configuration_option = preparation_e::ensure_only_display;
  EXPECT_EQ(launch(uuid), result_e::display_unavailable);
  config::video.dd.configuration_option = preparation_e::disabled;
  config::video.dd.force_virtual = true;
  EXPECT_EQ(launch(uuid), result_e::display_unavailable);
  config::video.dd.force_virtual = false;
#ifdef _WIN32
  proc::test_support::set_host_desktop_available(false);
  EXPECT_EQ(launch(uuid), result_e::display_unavailable);
  proc::test_support::set_host_desktop_available(true);
#endif
  auto forced = catalog["apps"][0];
  forced["force-virtual-display"] = true;
  ASSERT_EQ(proc::save_catalog_app(file.string(), catalog["revision"], forced.dump()).status, 200);
  EXPECT_EQ(launch(uuid), result_e::display_unavailable);
  EXPECT_FALSE(fs::exists(output));
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.instance, 0U);
  EXPECT_EQ(restores, 0);
}

TEST_F(HostLaunchProcessTest, AuthorizedLegacyPreparationTakesCustodyOfTheSameHostApplication) {
  const auto catalog = configure_child(true);
  ASSERT_EQ(launch(catalog["apps"][0]["uuid"]), result_e::launched);
  const auto active = proc::proc.published_snapshot();
  const auto credential = test_utils::certificates::generate_ca_credentials("host application viewer");
  const auto uuid = nvhttp::test_support::add_client("viewer", credential.x509, true);
  ASSERT_TRUE(nvhttp::update_client(uuid, std::nullopt, permissions::view));
  const auto client = nvhttp::current_client(uuid, credential.x509);
  ASSERT_TRUE(client);
  const SimpleWeb::CaseInsensitiveMultimap args {
    {"rikey", "00112233445566778899aabbccddeeff"},
    {"rikeyid", "1"}
  };
  auto request = nvhttp::test_support::make_launch_session(*client, args);
  request->appid = active->lifetime.appid;
  request->app_uuid = active->lifetime.app_uuid;
  EXPECT_EQ(rtsp_stream::prepare_launch(request, []() {
              return 503;
            }),
            503);
  EXPECT_EQ(proc::proc.published_snapshot()->display_cleanup, proc::display_cleanup_e::untouched_host);
  request = nvhttp::test_support::make_launch_session(*client, args);
  request->appid = active->lifetime.appid;
  request->app_uuid = active->lifetime.app_uuid;
  ASSERT_EQ(rtsp_stream::prepare_launch(request, []() {
              return 200;
            }),
            200);
  const auto prepared = proc::proc.published_snapshot();
  EXPECT_EQ(prepared->display_cleanup, proc::display_cleanup_e::prepared_host);
  EXPECT_EQ(prepared->lifetime.instance, active->lifetime.instance);
  EXPECT_EQ(rtsp_stream::test_support::pending_launch(), request);
  EXPECT_TRUE(rtsp_stream::stop_process_application());
  EXPECT_GT(restores, 0);
}

TEST_F(HostLaunchProcessTest, OwnerObservesNaturalExitAndRunsUndoWithoutDisplayRestore) {
  const auto catalog = configure_child();
  ASSERT_EQ(launch(catalog["apps"][0]["uuid"]), result_e::launched);
  ASSERT_TRUE(proc::proc.published_snapshot()->lifetime.tracked);
  std::ofstream {test_dir / "host-launch-release"} << "release";
  ASSERT_TRUE(until([&]() {
    return proc::proc.published_snapshot()->display_cleanup == proc::display_cleanup_e::legacy;
  }));
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.appid, 0);
  EXPECT_EQ(restores, 0);
  const auto text = child_output();
  const auto undo = text.find("undo");
  ASSERT_NE(undo, std::string::npos);
  EXPECT_EQ(text.find("undo", undo + 4), std::string::npos);
}

TEST_F(HostLaunchProcessTest, AutoDetachedLauncherKeepsItsLogicalApplicationUntilStop) {
  const auto catalog = configure_child();
  auto app = catalog["apps"][0];
  app["auto-detach"] = true;
  ASSERT_EQ(proc::save_catalog_app(file.string(), catalog["revision"], app.dump()).status, 200);
  ASSERT_EQ(launch(app["uuid"]), result_e::launched);
  const auto instance = proc::proc.published_snapshot()->lifetime.instance;
  std::ofstream {test_dir / "host-launch-release"} << "release";
  ASSERT_TRUE(until([]() {
    return proc::proc.published_snapshot()->lifetime.placeholder;
  }));
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.instance, instance);
  EXPECT_EQ(launch(app["uuid"]), result_e::already_running);
  EXPECT_TRUE(rtsp_stream::stop_process_application());
  EXPECT_EQ(restores, 0);
}

TEST_F(HostLaunchProcessTest, FailedPrepRunsCompletedUndoAndLeavesNoReservation) {
  const auto catalog = configure_child(false, true);
  EXPECT_EQ(launch(catalog["apps"][0]["uuid"]), result_e::failed);
  EXPECT_NE(child_output().find("undo"), std::string::npos);
  EXPECT_EQ(child_output().find("mode="), std::string::npos);
  EXPECT_EQ(restores, 0);
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.appid, 0);
  EXPECT_FALSE(rtsp_stream::test_support::pending_launch());
}

TEST_F(HostLaunchProcessTest, CommittedDetachedChildKeepsItsIndependentLifetime) {
  const auto catalog = configure_child(true, false, true);
  proc::test_support::set_host_child_spawn_hook([&](auto kind, auto pid) {
    if (kind == child_e::detached) {
      observe_child(detached_child, pid);
    }
  });
  ASSERT_EQ(launch(catalog["apps"][0]["uuid"]), result_e::launched);
  ASSERT_TRUE(detached_child.has_value());
  EXPECT_TRUE(rtsp_stream::stop_process_application());
  std::error_code error;
  EXPECT_TRUE(detached_child->running(error));
  EXPECT_FALSE(error);
  std::ofstream {test_dir / "host-detached-release"} << "release";
  EXPECT_TRUE(until([&]() {
    return !detached_child->running(error);
  }));
  EXPECT_FALSE(error);
  EXPECT_EQ(restores, 0);
}

TEST_F(HostLaunchProcessTest, StopBeforeSpawnCancelsWithoutCreatingAnApplication) {
  using namespace std::chrono_literals;
  const auto catalog = configure_child();
  const auto uuid = catalog["apps"][0]["uuid"].get<std::string>();
  std::promise<void> entered, release, stop_queued;
  const auto gate = release.get_future().share();
  proc::test_support::set_execute_entry_hook([&]() {
    entered.set_value();
    gate.wait();
  });
  rtsp_stream::test_support::set_owner_hook([&](std::string_view event) {
    if (event == "application_stop_queued") {
      stop_queued.set_value();
    }
  });
  auto first = std::async(std::launch::async, [&]() {
    return launch(uuid);
  });
  std::future<bool> stopped;
  auto unblock = util::fail_guard([&]() {
    release.set_value();
  });
  ASSERT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);
  EXPECT_EQ(launch(uuid), result_e::busy);
  EXPECT_FALSE(rtsp_stream::test_support::pending_launch());
  EXPECT_FALSE(rtsp_stream::set_source_backend([]() {
    return nullptr;
  }));
  stopped = std::async(std::launch::async, []() {
    return rtsp_stream::stop_process_application();
  });
  ASSERT_EQ(stop_queued.get_future().wait_for(2s), std::future_status::ready);
  release.set_value();
  unblock.disable();
  EXPECT_EQ(first.get(), result_e::cancelled);
  EXPECT_TRUE(stopped.get());
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.instance, 0U);
  EXPECT_FALSE(fs::exists(output));
  EXPECT_EQ(restores, 0);
}

void HostLaunchProcessTest::expect_cancelled_real_prep(bool shutdown) {
  using namespace std::chrono_literals;
  const auto catalog = configure_child();
  auto app = catalog["apps"][0];
  const auto uuid = app["uuid"].get<std::string>();
  const auto other_uuid = catalog["apps"][1]["uuid"].get<std::string>();
  const auto entered = test_dir / "host-prep-entered";
  const auto release = test_dir / "host-prep-release";
#ifdef _WIN32
  const std::string echo = "cmd.exe /D /C echo ";
  const auto blocked_command = "cmd.exe /D /C host-prep-blocked.cmd";
  // Cancellation targets this shell. The gate leaves no descendant holding the log.
  std::ofstream {test_dir / "host-prep-blocked.cmd"}
    << "@echo off\n"
       "echo ready >host-prep-entered\n"
       ":wait\n"
       "if not exist host-prep-release goto wait\n"
       "exit /b 0\n";
#else
  const std::string echo = "/bin/echo ";
  const auto blocked_command = "/bin/sh host-prep-blocked.sh";
  std::ofstream {test_dir / "host-prep-blocked.sh"}
    << "echo ready >host-prep-entered\n"
       "while [ ! -e host-prep-release ]; do sleep 0.01; done\n";
#endif
  app["prep-cmd"] = proc::catalog::json::array({{{"do", echo + "do-first"}, {"undo", echo + "undo-first"}}, {{"do", echo + "do-second"}, {"undo", echo + "undo-second"}}, {{"do", blocked_command}, {"undo", echo + "undo-unfinished"}}, {{"do", echo + "do-late"}, {"undo", echo + "undo-late"}}});
  ASSERT_EQ(proc::save_catalog_app(file.string(), catalog["revision"], app.dump()).status, 200);
  std::promise<boost::process::v1::child> waiting_child;
  auto exact_child = waiting_child.get_future();
  unsigned int prep_count = 0;
  proc::test_support::set_host_child_spawn_hook([&](auto kind, auto pid) {
    if (kind == child_e::prep && ++prep_count == 3) {
      boost::process::v1::child observed {pid};
      observed.detach();
      waiting_child.set_value(std::move(observed));
    }
  });
  auto starting = std::async(std::launch::async, [&]() {
    return launch(uuid);
  });
  std::future<bool> stopping;
  auto unblock = util::fail_guard([&]() {
    std::ofstream {release} << "release";
  });
  ASSERT_EQ(exact_child.wait_for(3s), std::future_status::ready);
  auto child = exact_child.get();
  ASSERT_TRUE(until([&]() {
    return fs::exists(entered);
  }));
  std::error_code error;
  ASSERT_TRUE(child.running(error));
  ASSERT_FALSE(error);
  EXPECT_EQ(launch(other_uuid), result_e::busy);
  stopping = std::async(std::launch::async, [shutdown]() {
    if (shutdown) {
      rtsp_stream::test_support::stop_owner();
      return true;
    }
    return rtsp_stream::stop_process_application();
  });
  ASSERT_EQ(starting.wait_for(3s), std::future_status::ready);
  EXPECT_EQ(starting.get(), result_e::cancelled);
  ASSERT_EQ(stopping.wait_for(3s), std::future_status::ready);
  EXPECT_TRUE(stopping.get());
  EXPECT_FALSE(fs::exists(release));
  EXPECT_FALSE(child.running(error));
  EXPECT_FALSE(error);
  const auto commands = child_output();
  const auto first = commands.find("undo-first");
  const auto second = commands.find("undo-second");
  ASSERT_NE(first, std::string::npos);
  ASSERT_NE(second, std::string::npos);
  EXPECT_LT(second, first);
  EXPECT_EQ(commands.find("undo-unfinished"), std::string::npos);
  EXPECT_EQ(commands.find("do-late"), std::string::npos);
  EXPECT_EQ(commands.find("mode="), std::string::npos);
  EXPECT_EQ(restores, 0);
  if (shutdown) {
    owner.reset();
    owner = rtsp_stream::test_support::start_owner();
  }
  ASSERT_TRUE(until([]() {
    return !rtsp_stream::test_support::pending_owner_work();
  }));
  EXPECT_EQ(launch(other_uuid), result_e::launched);
}

TEST_F(HostLaunchProcessTest, StopDuringRealPrepDrainsItsChildBeforeUndoAndFurtherAdmission) {
  expect_cancelled_real_prep(false);
}

TEST_F(HostLaunchProcessTest, ShutdownDuringRealPrepDrainsItsChildBeforeUndoAndOwnerRestart) {
  expect_cancelled_real_prep(true);
}

TEST_F(HostLaunchProcessTest, StopAfterSpawnKeepsAdmissionsBlockedThroughExactRollback) {
  using namespace std::chrono_literals;
  const auto catalog = configure_child(false, false, true);
  std::optional<boost::process::v1::child> main_child;
  proc::test_support::set_host_child_spawn_hook([&](auto kind, auto pid) {
    if (kind == child_e::detached) {
      observe_child(detached_child, pid);
    } else if (kind == child_e::application) {
      observe_child(main_child, pid);
    }
  });
  const auto uuid = catalog["apps"][0]["uuid"].get<std::string>();
  const auto other_uuid = catalog["apps"][1]["uuid"].get<std::string>();
  std::promise<void> spawned, release_spawn, stop_queued, catalog_queued, undo_started, release_undo;
  const auto spawn_gate = release_spawn.get_future().share();
  const auto undo_gate = release_undo.get_future().share();
  std::atomic_bool first_publication {true};
  proc::test_support::set_refresh_published_hook([&]() {
    if (first_publication.exchange(false)) {
      spawned.set_value();
      spawn_gate.wait();
    }
  });
  proc::test_support::set_undo_environment_hook([&](const auto &) {
    undo_started.set_value();
    undo_gate.wait();
  });
  rtsp_stream::test_support::set_owner_hook([&](std::string_view event) {
    if (event == "application_stop_queued") {
      stop_queued.set_value();
    } else if (event == "process_operation_queued") {
      catalog_queued.set_value();
    }
  });
  auto starting = std::async(std::launch::async, [&]() {
    return launch(uuid);
  });
  std::future<bool> stopping;
  std::future<proc::catalog_response> deleting;
  auto unblock_spawn = util::fail_guard([&]() {
    release_spawn.set_value();
  });
  auto unblock_undo = util::fail_guard([&]() {
    release_undo.set_value();
  });
  ASSERT_EQ(spawned.get_future().wait_for(2s), std::future_status::ready);
  ASSERT_TRUE(main_child.has_value());
  std::error_code error;
  EXPECT_TRUE(main_child->running(error));
  EXPECT_FALSE(error);
  deleting = std::async(std::launch::async, [&]() {
    return proc::delete_catalog_app(file.string(), catalog["revision"], uuid);
  });
  ASSERT_EQ(catalog_queued.get_future().wait_for(2s), std::future_status::ready);
  stopping = std::async(std::launch::async, []() {
    return rtsp_stream::stop_process_application();
  });
  ASSERT_EQ(stop_queued.get_future().wait_for(2s), std::future_status::ready);
  release_spawn.set_value();
  unblock_spawn.disable();
  ASSERT_EQ(undo_started.get_future().wait_for(3s), std::future_status::ready);
  EXPECT_EQ(starting.wait_for(0ms), std::future_status::timeout);
  EXPECT_EQ(deleting.wait_for(0ms), std::future_status::timeout);
  ASSERT_TRUE(detached_child.has_value());
  EXPECT_FALSE(detached_child->running(error));
  EXPECT_FALSE(error);
  EXPECT_FALSE(main_child->running(error));
  EXPECT_FALSE(error);
  EXPECT_EQ(launch(other_uuid), result_e::busy);
  EXPECT_FALSE(rtsp_stream::test_support::pending_launch());
  release_undo.set_value();
  unblock_undo.disable();
  EXPECT_EQ(starting.get(), result_e::cancelled);
  EXPECT_TRUE(stopping.get());
  EXPECT_EQ(deleting.get().status, 200);
  const auto after = proc::proc.published_snapshot();
  EXPECT_NE(after->lifetime.instance, 0U);
  EXPECT_EQ(after->lifetime.appid, 0);
  EXPECT_EQ(restores, 0);
  ASSERT_TRUE(until([]() {
    return !rtsp_stream::test_support::pending_owner_work();
  }));
  EXPECT_EQ(launch(other_uuid), result_e::launched);
  EXPECT_NE(proc::proc.published_snapshot()->lifetime.instance, after->lifetime.instance);
}

#ifndef _WIN32
TEST_F(HostLaunchProcessTest, RollbackStopsOriginalGroupAndThePrimaryThatMovedOutOfIt) {
  using namespace std::chrono_literals;
  const auto python = boost::process::v1::search_path("python3");
  if (python.empty()) {
    GTEST_SKIP() << "python3 is required for the POSIX process group fixture";
  }
  // An inherited process group can have no visible ID in a PID namespace.
  // Keep a separate group alive in the same session for the primary to join.
  boost::process::v1::group alternate_group;
  std::error_code group_error;
  boost::process::v1::child group_keeper("/bin/sleep 30", alternate_group, group_error);
  alternate_group.detach();
  ASSERT_FALSE(group_error) << group_error.message();
  const auto alternate_pgid = group_keeper.id();
  ASSERT_GT(alternate_pgid, 1);
  ASSERT_EQ(getpgid(alternate_pgid), alternate_pgid);

  const auto catalog = configure_child();
  auto app = catalog["apps"][0];
  const auto uuid = app["uuid"].get<std::string>();
  app["cmd"] = "\"" + python.string() + "\" host-pending-group.py " + std::to_string(alternate_pgid);
  ASSERT_EQ(proc::save_catalog_app(file.string(), catalog["revision"], app.dump()).status, 200);

  const auto gate_path = test_dir / "group-release";
  const auto ready_path = test_dir / "group-ready";
  const auto timeout_path = test_dir / "group-timeout";
  const auto channel_path = test_dir / "group-survivor";
  ASSERT_EQ(mkfifo(channel_path.c_str(), 0600), 0);
  const int channel = open(channel_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  ASSERT_GE(channel, 0);
  auto close_channel = util::fail_guard([channel]() {
    close(channel);
  });
  std::ofstream {test_dir / "host-pending-group.py"} << R"py(
import os
from pathlib import Path
import sys
import time

release = Path("group-release")
deadline = time.monotonic() + 15

def await_release():
    while not release.exists():
        if time.monotonic() >= deadline:
            Path("group-timeout").touch()
            return
        time.sleep(0.01)

original = os.getpgrp()
assert original == os.getpid(), f"expected initial group {os.getpid()}, got {original}"
survivor = os.fork()
if survivor == 0:
    with open("group-survivor", "wb", buffering=0) as channel:
        channel.write(b"R")
        await_release()
    os._exit(0)

# The direct child stays in Miranda's session but leaves its original process
# group. Its child stays in the original group and keeps the FIFO open.
alternate = int(sys.argv[1])
os.setpgid(0, alternate)
assert os.getpgrp() == alternate, f"expected alternate group {alternate}, got {os.getpgrp()}"
Path("group-ready").touch()
await_release()
)py";
  bool survivor_ready = false;
  const auto read_survivor = [&]() {
    char marker {};
    ssize_t received;
    do {
      received = ::read(channel, &marker, sizeof(marker));
    } while (received == -1 && errno == EINTR);
    if (received == 1) {
      EXPECT_EQ(marker, 'R');
      survivor_ready = true;
    }
    return received;
  };
  const auto survivor_closed = [&]() {
    // EOF can also occur before the writer opens the FIFO.
    return read_survivor() == 0 && survivor_ready;
  };
  std::optional<boost::process::v1::child> primary;
  proc::test_support::set_host_child_spawn_hook([&](auto kind, auto pid) {
    if (kind == child_e::application) {
      observe_child(primary, pid);
    }
  });
  std::promise<void> spawned, release_publication, stop_queued;
  const auto publication_gate = release_publication.get_future().share();
  proc::test_support::set_refresh_published_hook([&]() {
    spawned.set_value();
    publication_gate.wait();
  });
  rtsp_stream::test_support::set_owner_hook([&](std::string_view event) {
    if (event == "application_stop_queued") {
      stop_queued.set_value();
    }
  });
  auto starting = std::async(std::launch::async, [&]() {
    return launch(uuid);
  });
  std::future<bool> stopping;
  auto release_scripts = util::fail_guard([&]() {
    std::ofstream {gate_path} << "release";
    std::error_code error;
    if (survivor_ready || fs::exists(ready_path, error)) {
      EXPECT_TRUE(until(survivor_closed));
    }
  });
  auto unblock_publication = util::fail_guard([&]() {
    release_publication.set_value();
  });
  ASSERT_EQ(spawned.get_future().wait_for(2s), std::future_status::ready) << child_output();
  const auto children_ready = until([&]() {
    if (!survivor_ready) {
      read_survivor();
    }
    return survivor_ready && fs::exists(ready_path);
  });
  ASSERT_TRUE(children_ready) << "Descendant startup marker received: " << survivor_ready << '\n'
                              << child_output();
  ASSERT_TRUE(primary.has_value());
  EXPECT_EQ(getpgid(primary->id()), alternate_pgid);
  std::error_code error;
  ASSERT_TRUE(primary->running(error));
  ASSERT_FALSE(error);
  const auto survivor_read = read_survivor();
  const auto survivor_error = errno;
  ASSERT_EQ(survivor_read, -1);
  ASSERT_EQ(survivor_error, EAGAIN);

  stopping = std::async(std::launch::async, []() {
    return rtsp_stream::stop_process_application();
  });
  ASSERT_EQ(stop_queued.get_future().wait_for(2s), std::future_status::ready);
  release_publication.set_value();
  unblock_publication.disable();
  ASSERT_EQ(starting.wait_for(3s), std::future_status::ready);
  EXPECT_EQ(starting.get(), result_e::cancelled);
  ASSERT_EQ(stopping.wait_for(3s), std::future_status::ready);
  EXPECT_TRUE(stopping.get());
  EXPECT_FALSE(fs::exists(gate_path));
  EXPECT_FALSE(primary->running(error));
  EXPECT_FALSE(error);
  EXPECT_TRUE(until(survivor_closed));
  EXPECT_FALSE(fs::exists(timeout_path));
  EXPECT_TRUE(group_keeper.running(error));
  EXPECT_FALSE(error);
  EXPECT_EQ(restores, 0);
}
#endif

TEST_F(HostLaunchProcessTest, ShutdownDrainsUnpublishedStartAndOfflineLaunchCannotStart) {
  using namespace std::chrono_literals;
  const auto catalog = configure_child(true);
  const auto uuid = catalog["apps"][0]["uuid"].get<std::string>();
  const auto before_publication = std::make_shared<std::promise<void>>();
  const auto shutdown_started = std::make_shared<std::promise<void>>();
  std::promise<void> release;
  const auto gate = release.get_future().share();
  proc::test_support::set_refresh_published_hook([before_publication, gate]() {
    before_publication->set_value();
    gate.wait();
  });
  rtsp_stream::test_support::set_owner_hook([shutdown_started](std::string_view event) {
    if (event == "stop_begin") {
      shutdown_started->set_value();
    }
  });
  auto starting = std::async(std::launch::async, [&]() {
    return launch(uuid);
  });
  std::future<void> stopping;
  auto unblock = util::fail_guard([&]() {
    release.set_value();
  });
  ASSERT_EQ(before_publication->get_future().wait_for(2s), std::future_status::ready);
  stopping = std::async(std::launch::async, []() {
    rtsp_stream::test_support::stop_owner();
  });
  ASSERT_EQ(shutdown_started->get_future().wait_for(2s), std::future_status::ready);
  EXPECT_EQ(stopping.wait_for(0ms), std::future_status::timeout);
  release.set_value();
  unblock.disable();
  EXPECT_EQ(starting.get(), result_e::cancelled);
  stopping.get();
  EXPECT_EQ(launch(uuid), result_e::busy);
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.appid, 0);
  EXPECT_EQ(restores, 0);
}

#ifdef _WIN32
TEST(ProcessEnvironmentTest, WindowsUserProfileRespectsOnlyExplicitHostLaunchEnvironmentKeys) {
  boost::process::v1::environment prepared;
  prepared["SUNSHINE_CLIENT_FPS"] = "60";
  prepared["sunshine_client_name"] = "";
  prepared["PATH"] = "configured";
  prepared["PROFILE_VALUE"] = "configured";
  constexpr auto entries = L"sUnShInE_CliEnt_Fps=144\0SUNSHINE_CLIENT_NAME=profile\0Path=user\0profile_value=user\0";
  auto paired = prepared;
  platf::test_support::merge_user_environment_entries(paired, entries);
  EXPECT_EQ(paired["SUNSHINE_CLIENT_FPS"].to_string(), "144");
  EXPECT_EQ(paired["sunshine_client_name"].to_string(), "profile");

  constexpr std::array<std::string_view, 2> launch_keys {"SUNSHINE_CLIENT_FPS", "SUNSHINE_CLIENT_NAME"};
  platf::test_support::merge_user_environment_entries(prepared, entries, launch_keys);
  EXPECT_EQ(prepared["SUNSHINE_CLIENT_FPS"].to_string(), "60");
  EXPECT_TRUE(prepared["sunshine_client_name"].to_string().empty());
  EXPECT_EQ(prepared["PATH"].to_string(), "user;configured");
  EXPECT_EQ(prepared["PROFILE_VALUE"].to_string(), "user");
}
#endif

TEST(ProcessStateTest, GuardRetainsMutexStorageAcrossQuiescentProcessMoves) {
  std::optional<proc::state_guard_t> retained;
  {
    proc::proc_t original;
    retained.emplace(original.lock_state());
    proc::proc_t moved {std::move(original)};
    const auto nested = moved.lock_state();
    EXPECT_EQ(retained->lifetime, nested.lifetime);
    EXPECT_TRUE(retained->lock.owns_lock());
  }
  EXPECT_TRUE(retained->lock.owns_lock());
  retained.reset();
}

TEST(ProcessEnvironmentTest, OwnedReplacementPreservesWindowsSpellingAndPosixDistinctNames) {
  const auto parent = native_variable_scope::read("PATH");
  boost::process::v1::environment owned;
  owned["Path"] = "base";
  proc::assign_environment(owned, "PATH", proc::parse_env_val(owned, "$(Path);extra"));
  proc::assign_environment(owned, "path", "last");
  std::size_t case_matches = 0;
  for (const auto &entry : owned) {
    if (boost::iequals(entry.get_name(), "PATH")) {
      ++case_matches;
    }
  }
#ifdef _WIN32
  EXPECT_EQ(case_matches, 1);
  EXPECT_EQ(owned.at("Path").to_string(), "last");
  EXPECT_EQ(proc::parse_env_val(owned, "$(PATH)"), "last");
#else
  EXPECT_EQ(case_matches, 3);
  EXPECT_EQ(owned.at("Path").to_string(), "base");
  EXPECT_EQ(owned.at("PATH").to_string(), "base;extra");
  EXPECT_EQ(owned.at("path").to_string(), "last");
#endif
  EXPECT_EQ(native_variable_scope::read("PATH"), parent);
}

TEST_F(AppCatalogTransactionTest, CaseVariantOverridesAndDependentLegacyIdentityUseOneWindowsEntry) {
  native_variable_scope parent_path {"PATH", "parent"};
#ifndef _WIN32
  native_variable_scope other_path {"path", std::nullopt};
  native_variable_scope mixed_path {"Path", std::nullopt};
#endif
  const std::string legacy = R"json({"env":{"PATH":"first","path":"last","P1C_PATH_ALIAS":"$(PATH)"
}

, "apps": [{"name": "$(P1C_PATH_ALIAS)", "cmd": "$(P1C_PATH_ALIAS)"}]
})json";
  std::ofstream {file} << legacy;
#ifdef _WIN32
  const std::string expected = "last";
  const std::size_t expected_entries = 1;
#else
  const std::string expected = "first";
  const std::size_t expected_entries = 2;
#endif
  const auto original_id = std::get<0>(proc::calculate_app_id(expected, "", 0));
  const auto normalized = read();
  EXPECT_EQ(proc::proc.apps_snapshot()[0].name, expected);
  EXPECT_EQ(proc::proc.apps_snapshot()[0].cmd, expected);
  EXPECT_EQ(proc::proc.apps_snapshot()[0].id, original_id);
  auto owned = proc::proc.get_env();
  std::size_t entries = 0;
  for (const auto &entry : owned) {
    if (boost::iequals(entry.get_name(), "PATH")) {
      ++entries;
    }
  }
  EXPECT_EQ(entries, expected_entries);
  EXPECT_EQ(proc::parse_env_val(owned, "$(PATH)"), expected);
  EXPECT_EQ(native_variable_scope::read("PATH"), "parent");
  proc::proc = proc::proc_t {};
  const auto restarted = read();
  EXPECT_EQ(restarted["apps"][0]["uuid"], normalized["apps"][0]["uuid"]);
  EXPECT_EQ(proc::proc.apps_snapshot()[0].id, original_id);
  EXPECT_EQ(proc::proc.apps_snapshot()[0].cmd, expected);
  EXPECT_EQ(native_variable_scope::read("PATH"), "parent");
}

TEST_F(AppCatalogTransactionTest, ConfiguredPathSelectsTheExecutableWithInferredAndExplicitWorkingDirectories) {
  local_commands.emplace();
  display_device::test_reset_display_device();
  const auto configured = fs::absolute(test_dir / "configured bin");
  const auto native = fs::absolute(test_dir / "native-bin");
  const auto unrelated = fs::absolute(test_dir / "unrelated working");
  const auto empty = fs::absolute(test_dir / "empty-bin");
  for (const auto &directory : {configured, native, unrelated, empty}) {
    fs::create_directories(directory);
  }
#ifdef _WIN32
  const std::string name = "p1c_lookup_helper.exe";
  const auto configured_binary = boost::process::v1::search_path("cmd.exe");
  const auto native_binary = boost::process::v1::search_path("where.exe");
  ASSERT_FALSE(configured_binary.empty());
  ASSERT_FALSE(native_binary.empty());
  fs::copy_file(configured_binary.string(), configured / name);
  fs::copy_file(native_binary.string(), native / name);
  const auto command = name + " /D /C echo configured";
  const std::string expected = "configured";
#else
  const std::string name = "p1c_lookup_helper";
  std::ofstream {configured / name} << "#!/bin/sh\nprintf 'configured:%s:%s\\n' \"$1\" \"$2\"\n";
  std::ofstream {native / name} << "#!/bin/sh\nprintf 'native\\n'\n";
  fs::permissions(configured / name, fs::perms::owner_exec, fs::perm_options::add);
  fs::permissions(native / name, fs::perms::owner_exec, fs::perm_options::add);
  const auto command = "\"" + name + "\" \"two words\" suffix";
  const std::string expected = "configured:two words:suffix";
#endif
  native_variable_scope native_path {"PATH", native.string()};
  const auto output = fs::absolute(test_dir / "configured_execution.txt");
  auto catalog = proc::catalog::parse(R"({"env":{},"apps":[{"name":"PATH fixture","auto-detach":false,"wait-all":false,"exit-timeout":0}]})");
  catalog["env"]["PATH"] = configured.string();
  catalog["apps"][0]["cmd"] = command;
  catalog["apps"][0]["output"] = output.string();
  {
    native_variable_scope configured_only {"PATH", empty.string()};
    std::ofstream {file} << catalog.dump();
    const auto loaded = read();
    auto owned = proc::proc.get_env();
    EXPECT_EQ(proc::find_working_directory(command, owned), boost::filesystem::path(configured.string()));
    EXPECT_EQ(native_variable_scope::read("PATH"), empty.string());
    std::ofstream {output};
    auto session = std::make_shared<rtsp_stream::launch_session_t>();
    session->surround_info = 2;
    ASSERT_EQ(proc::proc.execute(std::stoi(loaded["apps"][0]["id"].get<std::string>()), session), 0);
    ASSERT_TRUE(proc::proc.wait_for_exit_for_testing(std::chrono::seconds {2}));
    EXPECT_EQ(proc::proc.running(), 0);
    std::ifstream result {output};
    std::string line;
    std::getline(result, line);
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    EXPECT_EQ(line, expected);
    EXPECT_EQ(native_variable_scope::read("PATH"), empty.string());
    catalog = proc::catalog::parse(bytes());
  }
  for (const bool explicit_directory : {false, true}) {
    catalog["apps"][0]["working-dir"] = explicit_directory ? unrelated.string() : "";
    std::ofstream {file} << catalog.dump();
    const auto loaded = read();
    auto owned = proc::proc.get_env();
    EXPECT_EQ(proc::find_working_directory(command, owned), boost::filesystem::path(configured.string()));
    EXPECT_EQ(native_variable_scope::read("PATH"), native.string());
    std::ofstream {output};
    auto session = std::make_shared<rtsp_stream::launch_session_t>();
    session->surround_info = 2;
    ASSERT_EQ(proc::proc.execute(std::stoi(loaded["apps"][0]["id"].get<std::string>()), session), 0);
    ASSERT_TRUE(proc::proc.wait_for_exit_for_testing(std::chrono::seconds {2}));
    EXPECT_EQ(proc::proc.running(), 0);
    std::ifstream result {output};
    std::string line;
    std::getline(result, line);
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    EXPECT_EQ(line, expected);
    EXPECT_EQ(native_variable_scope::read("PATH"), native.string());
    catalog = proc::catalog::parse(bytes());
  }
#ifndef _WIN32
  // Preserve existing absolute/relative executable syntax and the original quoted argument suffix.
  for (const auto &syntax : {"\"" + (configured / name).string() + "\" \"two words\" suffix", "./" + name + " \"two words\" suffix"}) {
    catalog["apps"][0]["cmd"] = syntax;
    catalog["apps"][0]["working-dir"] = configured.string();
    std::ofstream {file} << catalog.dump();
    const auto loaded = read();
    std::ofstream {output};
    auto session = std::make_shared<rtsp_stream::launch_session_t>();
    session->surround_info = 2;
    ASSERT_EQ(proc::proc.execute(std::stoi(loaded["apps"][0]["id"].get<std::string>()), session), 0);
    ASSERT_TRUE(proc::proc.wait_for_exit_for_testing(std::chrono::seconds {2}));
    EXPECT_EQ(proc::proc.running(), 0);
    std::ifstream result {output};
    std::string line;
    std::getline(result, line);
    EXPECT_EQ(line, expected);
    EXPECT_EQ(native_variable_scope::read("PATH"), native.string());
    catalog = proc::catalog::parse(bytes());
  }
#endif
  catalog["apps"][0]["cmd"] = command;
  catalog["env"]["PATH"] = empty.string();
  catalog["apps"][0]["working-dir"] = unrelated.string();
  std::ofstream {file} << catalog.dump();
  const auto missing = read();
  auto owned = proc::proc.get_env();
  EXPECT_TRUE(proc::find_working_directory(command, owned).empty());
  std::ofstream {output};
  auto session = std::make_shared<rtsp_stream::launch_session_t>();
  session->surround_info = 2;
  EXPECT_NE(proc::proc.execute(std::stoi(missing["apps"][0]["id"].get<std::string>()), session), 0);
  EXPECT_EQ(proc::proc.running(), 0);
  EXPECT_EQ(fs::file_size(output), 0);
  EXPECT_EQ(native_variable_scope::read("PATH"), native.string());
}
