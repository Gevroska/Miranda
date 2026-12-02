/**
 * @file tests/unit/test_migration.cpp
 * @brief Regression tests for source-preserving predecessor import previews.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

// local includes
#include "src/app_catalog.h"
#include "src/config.h"
#include "src/migration.h"

namespace {
  using namespace std::literals;
  using namespace migration;

  bool has_issue(const preview_result &result, document source, issue_code code, std::optional<std::size_t> position = std::nullopt, std::string_view field = {}) {
    return std::ranges::find(result.issues, issue {source, code, position, std::string {field}}) != result.issues.end();
  }

  std::string file_bytes(const std::filesystem::path &path) {
    std::ifstream input {path, std::ios::binary};
    return {std::istreambuf_iterator<char> {input}, std::istreambuf_iterator<char> {}};
  }
}  // namespace

TEST(MigrationPreview, ConvertsApolloV2ApplicationsInSourceOrder) {
  constexpr auto source = R"json({
    "version": 2,
    "env": {"Z_PATH":"$(A_PATH)/games","A_PATH":"C:/Example"},
    "apps": [
      {"name":"Game", "uuid":"4B0095B4-8C70-401A-B14F-407FB9CCCDC8", "cmd":"launcher.exe --game",
       "output":"game.log", "working-dir":"C:/Example", "image-path":"./config/covers/game.png",
       "prep-cmd":[{"do":"echo %APOLLO_APP_NAME%", "undo":"restore", "elevated":true, "extra":{"private":"omitted"}}],
       "detached":["steam://open/bigpicture"], "auto-detach":false, "wait-all":false, "elevated":true,
       "exclude-global-prep-cmd":true, "exit-timeout":8, "virtual-display":true, "use-app-identity":true, "gamepad":"x360"},
      {"name":"Desktop", "uuid":"55140170-f36d-4c08-b31f-74bd554c786c", "image-path":"desktop.png", "allow-client-commands":false}
    ],
    "unrecognized-root":"private fixture text"
  })json"sv;
  const auto result = preview(source_format::apollo, std::nullopt, source);
  ASSERT_TRUE(result.ready);
  ASSERT_TRUE(result.applications);
  EXPECT_FALSE(result.settings);

  auto tree = proc::catalog::parse(*result.applications);
  EXPECT_NO_THROW(proc::catalog::validate(tree));
  EXPECT_EQ(tree["env"].begin().key(), "A_PATH");
  EXPECT_EQ(tree["env"]["Z_PATH"], "$(A_PATH)/games");
  ASSERT_EQ(tree["apps"].size(), 2);
  const auto &game = tree["apps"][0];
  EXPECT_EQ(game["name"], "Game");
  EXPECT_EQ(game["uuid"], "4b0095b4-8c70-401a-b14f-407fb9cccdc8");
  EXPECT_EQ(game["cmd"], "launcher.exe --game");
  EXPECT_EQ(game["output"], "game.log");
  EXPECT_EQ(game["working-dir"], "C:/Example");
  EXPECT_EQ(game["image-path"], "./config/covers/game.png");
  EXPECT_EQ(game["prep-cmd"][0]["do"], "echo %APOLLO_APP_NAME%");
  EXPECT_EQ(game["prep-cmd"][0]["undo"], "restore");
  EXPECT_EQ(game["prep-cmd"][0]["elevated"], true);
  EXPECT_EQ(game["detached"][0], "steam://open/bigpicture");
  EXPECT_EQ(game["force-virtual-display"], true);
  EXPECT_EQ(game["exit-timeout"], 8);
  EXPECT_EQ(game["elevated"], true);
  EXPECT_EQ(game["wait-all"], false);
  EXPECT_EQ(game["auto-detach"], false);
  EXPECT_EQ(game["exclude-global-prep-cmd"], true);
  EXPECT_EQ(tree["apps"][1]["name"], "Desktop");
  EXPECT_FALSE(game.contains("virtual-display"));
  EXPECT_FALSE(game.contains("use-app-identity"));
  EXPECT_FALSE(game.contains("gamepad"));
  EXPECT_FALSE(game["prep-cmd"][0].contains("extra"));
  EXPECT_FALSE(tree.contains("version"));
  EXPECT_FALSE(tree.contains("unrecognized-root"));

  EXPECT_TRUE(has_issue(result, document::applications, issue_code::external_asset, 1, "image-path"));
  EXPECT_TRUE(has_issue(result, document::applications, issue_code::predecessor_environment, 1, "prep-cmd[1].do"));
  EXPECT_TRUE(has_issue(result, document::applications, issue_code::unsupported_field, 1, "prep-cmd[1].extra"));
  EXPECT_TRUE(has_issue(result, document::applications, issue_code::unsupported_field, 1, "gamepad"));
  EXPECT_TRUE(has_issue(result, document::applications, issue_code::unsupported_field, 2, "allow-client-commands"));
  EXPECT_TRUE(has_issue(result, document::applications, issue_code::unsupported_field, std::nullopt, "unrecognized-root"));
  const auto repeated = preview(source_format::apollo, std::nullopt, source);
  EXPECT_EQ(result.applications, repeated.applications);
  EXPECT_EQ(result.issues, repeated.issues);
}

TEST(MigrationPreview, SupportsApolloLegacyAndSunshineCatalogRepresentations) {
  const auto apollo = preview(source_format::apollo, std::nullopt, R"json({"env":"","apps":[
    {"name":"One","auto-detach":"Off","virtual-display":["on"],"elevated":0,"exit-timeout":"5","detached":"",
     "prep-cmd":[{"do":"example-one","elevated":"1"},{"do":"example-two","elevated":"true"}]},
    {"name":"Two","force-virtual-display":true}]
  })json"sv);
  ASSERT_TRUE(apollo.ready);
  ASSERT_TRUE(apollo.applications);
  auto tree = proc::catalog::parse(*apollo.applications);
  EXPECT_TRUE(tree["env"].is_object());
  EXPECT_EQ(tree["apps"][0]["auto-detach"], false);
  EXPECT_EQ(tree["apps"][0]["force-virtual-display"], true);
  EXPECT_EQ(tree["apps"][0]["elevated"], false);
  EXPECT_EQ(tree["apps"][0]["exit-timeout"], "5");
  EXPECT_TRUE(tree["apps"][0]["detached"].is_array());
  EXPECT_EQ(tree["apps"][0]["prep-cmd"][0]["elevated"], false);
  EXPECT_EQ(tree["apps"][0]["prep-cmd"][1]["elevated"], true);
  EXPECT_FALSE(tree["apps"][0].contains("uuid"));
  EXPECT_FALSE(tree["apps"][1].contains("force-virtual-display"));
  EXPECT_TRUE(has_issue(apollo, document::applications, issue_code::unsupported_field, 2, "force-virtual-display"));

  const auto sunshine = preview(source_format::sunshine, std::nullopt, R"json({"env":{"Z":"first", "A":"$(Z)/second"}, "apps":[{"name":"One","id":42,"elevated":"1","prep-cmd":"","detached":["sample"]}]})json"sv);
  ASSERT_TRUE(sunshine.ready);
  ASSERT_TRUE(sunshine.applications);
  tree = proc::catalog::parse(*sunshine.applications);
  EXPECT_EQ(tree["env"].begin().key(), "Z");
  EXPECT_EQ(tree["apps"][0]["id"], "42");
  EXPECT_EQ(tree["apps"][0]["elevated"], true);
  EXPECT_TRUE(tree["apps"][0]["prep-cmd"].is_array());
  EXPECT_EQ(tree["apps"][0]["detached"][0], "sample");
  EXPECT_TRUE(sunshine.issues.empty());
}

TEST(MigrationPreview, ConvertsSettingsAndReportsUnsupportedAndDuplicateFields) {
  constexpr auto settings =
    "\xef\xbb\xbf# Comment\r\n"
    "sunshine_name = My Host # note\r\n"
    "nvenc_preset = 0x4\r\n"
    "keyboard = off\r\n"
    "global_prep_cmd = [\r\n"
    "  {\"do\":\"echo \\\\%APOLLO_APP_NAME% # [ &\",\"undo\":\"restore\",\"elevated\":false}\r\n"
    "]\r\n"
    "keybindings = [0x10, 0xA0,\r\n"
    "  # comment\r\n"
    "  \"0x11\", 0xA2]\r\n"
    "minimum_fps_target = 29.97\r\n"
    "lan_encryption_mode = 2\r\n"
    "keyboard = yes\r\n"
    "nvenc_vbv_increase = 401\r\n"
    "file_apps = custom-apps.json\r\n"
    "file_state = predecessor-state.json\r\n"
    "credentials_file = predecessor-credentials.json\r\n"
    "global_state_cmd = [{\"do\":\"pause\"}]\r\n"
    "nvenc_intra_refresh = enabled"sv;
  const auto result = preview(source_format::apollo, settings, std::nullopt);
  ASSERT_TRUE(result.ready);
  ASSERT_TRUE(result.settings);
  EXPECT_FALSE(result.applications);
  const auto parsed = config::parse_config(*result.settings);
  EXPECT_EQ(parsed.size(), 7);
  EXPECT_EQ(parsed.at("sunshine_name"), "My Host ");
  EXPECT_EQ(parsed.at("nvenc_preset"), "4");
  EXPECT_EQ(parsed.at("keyboard"), "false");
  EXPECT_EQ(parsed.at("keybindings"), "[16, 160, 17, 162]");
  EXPECT_EQ(parsed.at("minimum_fps_target"), "29.97");
  EXPECT_EQ(parsed.at("lan_encryption_mode"), "2");
  const auto commands = proc::catalog::parse(parsed.at("global_prep_cmd"));
  EXPECT_EQ(commands[0]["do"], "echo \\%APOLLO_APP_NAME% # [ &");
  EXPECT_EQ(commands[0]["undo"], "restore");
  EXPECT_EQ(commands[0]["elevated"], false);
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::predecessor_environment, 5, "global_prep_cmd[1].do"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::duplicate_setting, 13, "keyboard"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::invalid_value, 14, "nvenc_vbv_increase"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::installation_setting, 15, "file_apps"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::security_setting, 16, "file_state"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::security_setting, 17, "credentials_file"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::unsupported_field, 18, "global_state_cmd"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::unsupported_field, 19, "nvenc_intra_refresh"));
}

TEST(MigrationPreview, PreservesPredecessorScalarLexingAndFirstEffectiveAssignment) {
  constexpr auto settings =
    "keyboard=\r\n"
    "keyboard = true # comment\r\n"
    "controller = yes\t\r\n"
    "mouse = 1 # comment\r\n"
    "locale = fr # comment\r\n"
    "locale = en\r\n"
    "dd_configuration_option = ensure_primary\t\r\n"
    "sunshine_name = [GameHost]\r\n"
    "audio_sink=#empty\r\n"
    "audio_sink = default\r\n"
    "virtual_sink= \r\n"
    "qsv_preset = fast\r\n"
    "amd_quality = balanced\r\n"sv;
  const auto original = config::parse_config(settings);
  ASSERT_EQ(original.at("keyboard"), "true ");
  ASSERT_EQ(original.at("controller"), "yes\t");
  ASSERT_EQ(original.at("locale"), "fr ");
  ASSERT_EQ(original.at("audio_sink"), "");
  ASSERT_EQ(original.at("virtual_sink"), " ");

  for (auto format : {source_format::apollo, source_format::sunshine}) {
    const auto result = preview(format, settings, std::nullopt);
    ASSERT_TRUE(result.ready);
    ASSERT_TRUE(result.settings);
    const auto parsed = config::parse_config(*result.settings);
    EXPECT_EQ(parsed.at("keyboard"), "false");
    EXPECT_EQ(parsed.at("controller"), "false");
    EXPECT_EQ(parsed.at("mouse"), "true");
    EXPECT_EQ(parsed.at("sunshine_name"), original.at("sunshine_name"));
    EXPECT_EQ(parsed.at("audio_sink"), original.at("audio_sink"));
    EXPECT_EQ(parsed.at("virtual_sink"), original.at("virtual_sink"));
    EXPECT_FALSE(parsed.contains("locale"));
    EXPECT_FALSE(parsed.contains("dd_configuration_option"));
    EXPECT_TRUE(has_issue(result, document::settings, issue_code::invalid_value, 5, "locale"));
    EXPECT_TRUE(has_issue(result, document::settings, issue_code::duplicate_setting, 6, "locale"));
    EXPECT_TRUE(has_issue(result, document::settings, issue_code::invalid_value, 7, "dd_configuration_option"));
    EXPECT_TRUE(has_issue(result, document::settings, issue_code::duplicate_setting, 10, "audio_sink"));
    EXPECT_TRUE(has_issue(result, document::settings, issue_code::unsupported_field, 12, "qsv_preset"));
    EXPECT_TRUE(has_issue(result, document::settings, issue_code::unsupported_field, 13, "amd_quality"));
  }

  const auto fallback = preview(source_format::sunshine, "keyboard=\nkeyboard=false\n"sv, std::nullopt);
  ASSERT_TRUE(fallback.ready);
  EXPECT_EQ(fallback.settings, "keyboard = false\n");
  EXPECT_TRUE(fallback.issues.empty());
}

TEST(MigrationPreview, ReportsApolloCommandEnvironmentDifferencesWithoutChangingCommands) {
  constexpr auto apps = R"json({"version":2,"apps":[
    {"name":"Scaled","scale-factor":80,"cmd":"echo %SUNSHINE_CLIENT_FPS% %SUNSHINE_CLIENT_WIDTH%",
     "prep-cmd":[{"do":"echo $env:sunshine_client_height"}],"detached":["echo ${SUNSHINE_CLIENT_FPS}"]},
    {"name":"Unscaled","scale-factor":100,"cmd":"echo %SUNSHINE_CLIENT_WIDTH% %SUNSHINE_CLIENT_FPS_EXTRA%"}
  ]})json"sv;
  constexpr auto settings = R"conf(global_prep_cmd = [{"do":"echo %SUNSHINE_CLIENT_WIDTH%","undo":"echo %SUNSHINE_CLIENT_FPS%"}])conf"sv;
  const auto result = preview(source_format::apollo, settings, apps);
  ASSERT_TRUE(result.ready);
  ASSERT_TRUE(result.applications);
  ASSERT_TRUE(result.settings);
  const auto catalog = proc::catalog::parse(*result.applications);
  EXPECT_EQ(catalog["apps"][0]["cmd"], "echo %SUNSHINE_CLIENT_FPS% %SUNSHINE_CLIENT_WIDTH%");
  EXPECT_EQ(catalog["apps"][0]["prep-cmd"][0]["do"], "echo $env:sunshine_client_height");
  EXPECT_EQ(catalog["apps"][0]["detached"][0], "echo ${SUNSHINE_CLIENT_FPS}");
  const auto parsed = config::parse_config(*result.settings);
  const auto commands = proc::catalog::parse(parsed.at("global_prep_cmd"));
  EXPECT_EQ(commands[0]["do"], "echo %SUNSHINE_CLIENT_WIDTH%");
  EXPECT_EQ(commands[0]["undo"], "echo %SUNSHINE_CLIENT_FPS%");
  EXPECT_TRUE(has_issue(result, document::applications, issue_code::predecessor_fps, 1, "cmd"));
  EXPECT_TRUE(has_issue(result, document::applications, issue_code::predecessor_dimensions, 1, "cmd"));
  EXPECT_TRUE(has_issue(result, document::applications, issue_code::predecessor_dimensions, 1, "prep-cmd[1].do"));
  EXPECT_TRUE(has_issue(result, document::applications, issue_code::predecessor_fps, 1, "detached"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::predecessor_dimensions, 1, "global_prep_cmd[1].do"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::predecessor_fps, 1, "global_prep_cmd[1].undo"));
  EXPECT_FALSE(has_issue(result, document::applications, issue_code::predecessor_fps, 2, "cmd"));
  EXPECT_FALSE(has_issue(result, document::applications, issue_code::predecessor_dimensions, 2, "cmd"));

  const auto sunshine = preview(source_format::sunshine, settings, apps);
  ASSERT_TRUE(sunshine.ready);
  EXPECT_FALSE(has_issue(sunshine, document::applications, issue_code::predecessor_fps, 1, "cmd"));
  EXPECT_FALSE(has_issue(sunshine, document::settings, issue_code::predecessor_dimensions, 1, "global_prep_cmd[1].do"));
}

TEST(MigrationPreview, PreservesDisplayFallbacksForUnknownNonemptyValues) {
  constexpr auto settings =
    "dd_resolution_option = auto # comment\n"
    "dd_refresh_rate_option = manual\t\n"
    "dd_hdr_option = unknown\n"sv;
  constexpr auto skipped_settings =
    "dd_resolution_option=\n"
    "dd_refresh_rate_option=\n"
    "dd_hdr_option=\n"sv;
  constexpr std::string_view fields[] {"dd_resolution_option", "dd_refresh_rate_option", "dd_hdr_option"};
  const auto original = config::parse_config(settings);
  ASSERT_EQ(original.at("dd_resolution_option"), "auto ");
  ASSERT_EQ(original.at("dd_refresh_rate_option"), "manual\t");

  for (auto format : {source_format::apollo, source_format::sunshine}) {
    const auto result = preview(format, settings, std::nullopt);
    ASSERT_TRUE(result.ready);
    ASSERT_TRUE(result.settings);
    const auto parsed = config::parse_config(*result.settings);
    for (std::size_t i = 0; i < std::size(fields); ++i) {
      EXPECT_EQ(parsed.at(std::string {fields[i]}), "disabled");
      EXPECT_TRUE(has_issue(result, document::settings, issue_code::invalid_value, i + 1, fields[i]));
    }

    const auto skipped = preview(format, skipped_settings, std::nullopt);
    ASSERT_TRUE(skipped.ready);
    EXPECT_EQ(skipped.settings, "");
    EXPECT_TRUE(skipped.issues.empty());
  }
}

TEST(MigrationPreview, SerializesModeRemappingForTheRuntimeSettingsParser) {
  constexpr auto settings = R"conf(dd_mode_remapping = {
    "mixed": [{"requested_fps":"59.94","final_refresh_rate":"119.88","vendor-option":"omitted"}],
    "resolution_only": [],
    "refresh_rate_only": [],
    "vendor-category": []
  }
  dd_configuration_option = ensure_primary
  output_name = {e4693c6b-3911-4193-a8ab-65e546f4e733}
)conf"sv;
  const auto result = preview(source_format::sunshine, settings, std::nullopt);
  ASSERT_TRUE(result.ready);
  ASSERT_TRUE(result.settings);
  const auto parsed = config::parse_config(*result.settings);
  ASSERT_EQ(parsed.size(), 3);
  const auto remapping = proc::catalog::parse(parsed.at("dd_mode_remapping"));
  EXPECT_EQ(remapping["mixed"][0]["requested_fps"], "59.94");
  EXPECT_EQ(remapping["mixed"][0]["final_refresh_rate"], "119.88");
  EXPECT_TRUE(remapping["resolution_only"].is_array());
  EXPECT_TRUE(remapping["refresh_rate_only"].is_array());
  EXPECT_EQ(parsed.at("dd_configuration_option"), "ensure_primary");
  EXPECT_EQ(parsed.at("output_name"), "{e4693c6b-3911-4193-a8ab-65e546f4e733}");
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::unsupported_field, 1, "dd_mode_remapping.mixed.vendor-option"));
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::unsupported_field, 1, "dd_mode_remapping.vendor-category"));
}

TEST(MigrationPreview, WithholdsBothCandidatesForMalformedInputAndIdentityCollisions) {
  for (auto apps : {
         R"json({"apps":[],"apps":[]})json"sv,
         R"json({"apps":[{"name":"First","uuid":"4b0095b4-8c70-401a-b14f-407fb9cccdc8"},{"name":"Second","uuid":"4B0095B4-8C70-401A-B14F-407FB9CCCDC8"}]})json"sv,
         R"json({"apps":[{"name":"First","id":1},{"name":"Second","id":"1"}]})json"sv,
         R"json({"apps":[{"name":"First","uuid":"3f0c2e18-d464-5c55-8f77-3d6103fefcc2"}]})json"sv,
         R"json({"apps":[{"name":"One","cmd":["invalid"]}]})json"sv,
         R"json({"apps":[{"name":"One","cmd":"with\u0000nul"}]})json"sv,
         R"json({"env":{"INVALID":false},"apps":[]})json"sv,
       }) {
    const auto result = preview(source_format::sunshine, "nvenc_preset = 4"sv, apps);
    EXPECT_FALSE(result.ready);
    EXPECT_FALSE(result.settings);
    EXPECT_FALSE(result.applications);
    EXPECT_FALSE(result.issues.empty());
  }
  const auto unsupported_version = preview(source_format::apollo, std::nullopt, R"json({"version":3,"env":{},"apps":[]})json"sv);
  EXPECT_FALSE(unsupported_version.ready);
  EXPECT_TRUE(has_issue(unsupported_version, document::applications, issue_code::invalid_value, std::nullopt, "version"));

  for (auto config : {"nvenc_preset = 4\r\ninvalid line"sv, "global_prep_cmd = [\n{\"do\":\"example\"}"sv, "keybindings = [1, 2] extra"sv}) {
    const auto result = preview(source_format::sunshine, config, R"json({"apps":[]})json"sv);
    EXPECT_FALSE(result.ready);
    EXPECT_FALSE(result.settings);
    EXPECT_FALSE(result.applications);
  }
}

TEST(MigrationPreview, ReadsOnlySelectedDocumentsAndLeavesSourceBytesUntouched) {
  const auto source = std::filesystem::path {SUNSHINE_TEST_BIN_DIR};
  const auto config_path = source / "migration preview fixture.conf";
  const auto apps_path = source / "migration preview custom catalog.json";
  const auto unavailable = source / "migration unavailable catalog.json";
  constexpr auto config = "file_apps = do-not-follow.json\nkeyboard = true\n"sv;
  constexpr auto apps = R"json({"env":{},"apps":[{"name":"Game","cmd":"example-command","elevated":true}]})json"sv;
  {
    std::ofstream settings {config_path, std::ios::binary};
    settings << config;
    ASSERT_TRUE(settings);
    std::ofstream catalog {apps_path, std::ios::binary};
    catalog << apps;
    ASSERT_TRUE(catalog);
  }

  const auto result = read_preview(source_format::sunshine, config_path, apps_path);
  EXPECT_TRUE(result.ready);
  EXPECT_EQ(result.settings, "keyboard = true\n");
  ASSERT_TRUE(result.applications);
  EXPECT_EQ(proc::catalog::parse(*result.applications)["apps"][0]["cmd"], "example-command");
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::installation_setting, 1, "file_apps"));
  EXPECT_EQ(file_bytes(config_path), config);
  EXPECT_EQ(file_bytes(apps_path), apps);

  const auto read_failed = read_preview(source_format::sunshine, config_path, unavailable);
  EXPECT_FALSE(read_failed.ready);
  EXPECT_FALSE(read_failed.settings);
  EXPECT_TRUE(has_issue(read_failed, document::applications, issue_code::read_failed));
  EXPECT_EQ(file_bytes(config_path), config);

  const auto directory = read_preview(source_format::sunshine, source, std::nullopt);
  EXPECT_FALSE(directory.ready);
  EXPECT_TRUE(has_issue(directory, document::settings, issue_code::read_failed));

  std::filesystem::remove(config_path);
  std::filesystem::remove(apps_path);
}

TEST(MigrationPreview, DistinguishesAbsentEmptyAndOversizedInputs) {
  const auto empty = preview(source_format::sunshine, ""sv, std::nullopt);
  EXPECT_TRUE(empty.ready);
  EXPECT_EQ(empty.settings, "");
  EXPECT_TRUE(empty.issues.empty());

  const auto missing = preview(source_format::sunshine, std::nullopt, std::nullopt);
  EXPECT_FALSE(missing.ready);
  EXPECT_TRUE(has_issue(missing, document::input, issue_code::missing_input));

  const std::string oversized(4 * 1024 * 1024 + 1, ' ');
  const auto too_large = preview(source_format::sunshine, oversized, std::nullopt);
  EXPECT_FALSE(too_large.ready);
  EXPECT_TRUE(has_issue(too_large, document::settings, issue_code::size_limit));
}

TEST(MigrationPreview, WithholdsBothCandidatesWhenSerializationExceedsTheCandidateLimit) {
  std::string settings = R"conf(global_prep_cmd = [{"do":")conf";
  settings.append(3 * 1024 * 1024, ']');
  settings += R"conf("}])conf";
  const auto result = preview(source_format::sunshine, settings, R"json({"env":{},"apps":[]})json"sv);
  EXPECT_FALSE(result.ready);
  EXPECT_FALSE(result.settings);
  EXPECT_FALSE(result.applications);
  EXPECT_TRUE(has_issue(result, document::settings, issue_code::candidate_size_limit, std::nullopt));
}
