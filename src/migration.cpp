/**
 * @file src/migration.cpp
 * @brief Conversion of supported predecessor settings and application fields.
 */

// standard includes
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>
#include <locale>
#include <set>
#include <sstream>
#include <utility>

// local includes
#include "app_catalog.h"
#include "migration.h"

namespace migration {
  namespace {
    using namespace std::literals;
    using proc::catalog::json;

    constexpr std::size_t max_source_bytes = 4 * 1024 * 1024;
    constexpr std::size_t max_candidate_bytes = 16 * 1024 * 1024;

    struct report_context {
      std::vector<issue> &issues;
      document source;
      std::optional<std::size_t> position = std::nullopt;

      void add(issue_code code, std::string_view field = {}) const {
        // Field names are input, too. Bound their display length and remove control bytes.
        std::string label {field.substr(0, 128)};
        std::ranges::replace_if(label, [](unsigned char ch) {
          return ch < 0x20 || ch > 0x7e;
        },
                                '?');
        issues.push_back({source, code, position, std::move(label)});
      }
    };

    std::string_view without_bom(std::string_view bytes) {
      if (bytes.starts_with("\xef\xbb\xbf"sv)) {
        bytes.remove_prefix(3);
      }
      return bytes;
    }

    std::string_view trim(std::string_view value) {
      constexpr auto whitespace = " \t\r\n"sv;
      const auto begin = value.find_first_not_of(whitespace);
      return begin == value.npos ? ""sv : value.substr(begin, value.find_last_not_of(whitespace) - begin + 1);
    }

    char lower_ascii(char ch) {
      return ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch;
    }

    bool plain_text(const json &value) {
      return value.is_string() && value.get_ref<const std::string &>().find('\0') == std::string::npos;
    }

    std::optional<bool> legacy_boolean(const json &value, bool apollo_legacy) {
      if (value.is_boolean()) {
        return value.get<bool>();
      }
      if (apollo_legacy && value.is_array() && !value.empty() && value.front().is_string()) {
        return legacy_boolean(value.front(), true);
      }
      if (value == "true" || value == "false") {
        return value == "true";
      }
      if (apollo_legacy && value.is_number()) {
        return value.get<double>() != 0;
      }
      if (apollo_legacy && value.is_string()) {
        auto text = value.get<std::string>();
        std::ranges::transform(text, text.begin(), lower_ascii);
        if (text == "true" || text == "on" || text == "yes") {
          return true;
        }
        if (text == "false" || text == "off" || text == "no") {
          return false;
        }
      }
      // Boost.PropertyTree also accepts the documented numeric forms.
      if (!apollo_legacy && (value == "1" || value == "0" || value == 1 || value == 0)) {
        return value == "1" || value == 1;
      }
      return std::nullopt;
    }

    struct apollo_environment {
      bool enabled;
      bool scaled_dimensions = false;
    };

    bool references_variable(std::string_view text, std::string_view name, bool prefix) {
      const auto identifier = [](char ch) {
        const auto lower = lower_ascii(ch);
        return (lower >= 'a' && lower <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
      };
      for (std::size_t next = 0; next < text.size();) {
        const auto match = std::ranges::search(text.substr(next), name, {}, lower_ascii);
        if (match.empty()) {
          return false;
        }
        const auto start = static_cast<std::size_t>(match.begin() - text.begin());
        const auto end = start + name.size();
        if ((start == 0 || !identifier(text[start - 1])) && (prefix || end == text.size() || !identifier(text[end]))) {
          return true;
        }
        next = end;
      }
      return false;
    }

    void note_apollo_environment(const json &value, std::string_view field, apollo_environment environment, const report_context &report) {
      if (!environment.enabled) {
        return;
      }
      const auto has_variable = [&](std::string_view name, bool prefix = false) {
        const auto matches = [&](const json &entry) {
          return entry.is_string() && references_variable(entry.get_ref<const std::string &>(), name, prefix);
        };
        return matches(value) || (value.is_array() && std::ranges::any_of(value, matches));
      };
      if (has_variable("apollo_", true)) {
        report.add(issue_code::predecessor_environment, field);
      }
      if (has_variable("sunshine_client_fps")) {
        report.add(issue_code::predecessor_fps, field);
      }
      if (environment.scaled_dimensions && (has_variable("sunshine_client_width") || has_variable("sunshine_client_height"))) {
        report.add(issue_code::predecessor_dimensions, field);
      }
    }

    enum class prep_booleans {
      property_tree,
      legacy_apollo,
      typed_json
    };

    bool convert_prep(json &commands, apollo_environment environment, prep_booleans booleans, const report_context &report, const std::string &field) {
      if (!commands.is_array()) {
        report.add(issue_code::invalid_value, field);
        return false;
      }
      for (std::size_t index = 0; index < commands.size(); ++index) {
        auto &command = commands[index];
        const auto indexed_field = field + '[' + std::to_string(index + 1) + ']';
        if (!command.is_object()) {
          report.add(issue_code::invalid_value, indexed_field);
          return false;
        }
        for (auto item = command.begin(); item != command.end();) {
          const auto &key = item.key();
          const auto item_field = indexed_field + '.' + key;
          if (key == "elevated") {
            std::optional<bool> value;
            if (item->is_boolean()) {
              value = item->get<bool>();
            } else if (booleans == prep_booleans::legacy_apollo && item->is_string()) {
              value = *item == "true";
            } else if (booleans == prep_booleans::property_tree) {
              value = legacy_boolean(*item, false);
            }
            if (!value) {
              report.add(issue_code::invalid_value, item_field);
              return false;
            }
            *item = *value;
          } else if (key == "do" || key == "undo") {
            if (!plain_text(*item)) {
              report.add(issue_code::invalid_value, item_field);
              return false;
            }
            note_apollo_environment(*item, item_field, environment, report);
          } else {
            report.add(issue_code::unsupported_field, item_field);
            item = command.erase(item);
            continue;
          }
          ++item;
        }
      }
      return true;
    }

    bool convert_app(json &app, apollo_environment environment, bool apollo_legacy, const report_context &report) {
      const bool apollo = environment.enabled;
      if (!app.is_object() || !app.contains("name") || !plain_text(app["name"])) {
        report.add(issue_code::invalid_value, "name");
        return false;
      }
      for (auto item = app.begin(); item != app.end();) {
        const auto &key = item.key();
        if (key == "name" || key == "cmd" || key == "output" || key == "working-dir" || key == "image-path" || key == "detached") {
          if (key == "detached" && (!apollo || apollo_legacy) && *item == "") {
            *item = json::array();
          }
          if (key == "detached" ? !item->is_array() || !std::ranges::all_of(*item, plain_text) : !plain_text(*item)) {
            report.add(issue_code::invalid_value, key);
            return false;
          }
          note_apollo_environment(*item, key, environment, report);
          if (key == "image-path" && item->is_string() && *item != "" && *item != "desktop.png" && *item != "steam.png" && *item != "./assets/steam.png") {
            report.add(issue_code::external_asset, key);
          }
        } else if (key == "elevated" || key == "exclude-global-prep-cmd" || key == "auto-detach" || key == "wait-all" || key == (apollo ? "virtual-display" : "force-virtual-display")) {
          const auto value = apollo && !apollo_legacy && !item->is_boolean() ? std::nullopt : legacy_boolean(*item, apollo_legacy);
          if (!value) {
            report.add(issue_code::invalid_value, key);
            return false;
          }
          *item = *value;
        } else if (key == "prep-cmd") {
          if ((!apollo || apollo_legacy) && *item == "") {
            *item = json::array();
          }
          const auto booleans = !apollo ? prep_booleans::property_tree : apollo_legacy ? prep_booleans::legacy_apollo :
                                                                                         prep_booleans::typed_json;
          if (!convert_prep(*item, environment, booleans, report, key)) {
            return false;
          }
        } else if (key != "exit-timeout" && key != "uuid" && (key != "id" || apollo)) {
          report.add(issue_code::unsupported_field, key);
          item = app.erase(item);
          continue;
        }
        ++item;
      }
      if (apollo && app.contains("virtual-display")) {
        const auto force = app["virtual-display"].get<bool>();
        app.erase("virtual-display");
        app["force-virtual-display"] = force;
      }
      return true;
    }

    std::optional<std::string> convert_catalog(std::string_view bytes, bool apollo, report_context report, bool &scaled_apps) {
      try {
        auto tree = proc::catalog::parse(std::string {bytes});
        if (!tree.is_object() || !tree.contains("apps")) {
          report.add(issue_code::malformed_document, "apps");
          return std::nullopt;
        }
        const auto version = tree.find("version");
        const bool apollo_legacy = apollo && (version == tree.end() || *version == 0 || *version == 1);
        if (apollo && version != tree.end() && (!version->is_number_integer() || (!apollo_legacy && *version != 2))) {
          report.add(issue_code::invalid_value, "version");
          return std::nullopt;
        }
        auto &apps = tree["apps"];
        if ((!apollo || apollo_legacy) && apps == "") {
          apps = json::array();
        }
        if (!apps.is_array()) {
          report.add(issue_code::malformed_document, "apps");
          return std::nullopt;
        }
        if (!tree.contains("env") || ((!apollo || apollo_legacy) && tree["env"] == "")) {
          tree["env"] = json::object();
        }
        auto &environment = tree["env"];
        if (!environment.is_object() || !std::ranges::all_of(environment, plain_text)) {
          report.add(issue_code::invalid_value, "env");
          return std::nullopt;
        }
        for (const auto &[key, value] : environment.items()) {
          if (key.empty() || key.find('\0') != std::string::npos || key.find('=') != std::string::npos) {
            report.add(issue_code::invalid_value, "env");
            return std::nullopt;
          }
        }
        if (apollo) {
          // Apollo evaluates environment entries in sorted key order using nlohmann::json.
          environment = nlohmann::json(environment);
        }
        for (auto item = tree.begin(); item != tree.end();) {
          const auto &key = item.key();
          if (key == "apps" || key == "env") {
            ++item;
            continue;
          }
          if (!apollo || key != "version") {
            report.add(issue_code::unsupported_field, key);
          }
          item = tree.erase(item);
        }
        std::set<std::string> uuids;
        std::set<int> ids;
        auto &filtered_apps = tree["apps"];
        const auto uses_scaling = [apollo](const json &app) {
          const auto scale = app.find("scale-factor");
          return apollo && scale != app.end() && *scale != 100 && *scale != "100";
        };
        scaled_apps = std::ranges::any_of(filtered_apps, uses_scaling);
        if (apollo) {
          for (const auto &value : tree["env"]) {
            note_apollo_environment(value, "env", {true, scaled_apps}, report);
          }
        }
        for (std::size_t index = 0; index < filtered_apps.size(); ++index) {
          report.position = index + 1;
          auto &app = filtered_apps[index];
          if (!convert_app(app, {apollo, uses_scaling(app)}, apollo_legacy, report)) {
            return std::nullopt;
          }
          if (auto uuid = app.find("uuid"); uuid != app.end() && *uuid != "") {
            const auto canonical = uuid->is_string() ? proc::catalog::canonical_uuid(uuid->get<std::string>()) : std::nullopt;
            if (!canonical || !uuids.insert(*canonical).second) {
              report.add(issue_code::invalid_value, "uuid");
              return std::nullopt;
            }
            *uuid = *canonical;
          }
          if (auto id = app.find("id"); id != app.end()) {
            const auto positive = proc::catalog::positive_id(*id);
            if (!ids.insert(positive).second) {
              report.add(issue_code::invalid_value, "id");
              return std::nullopt;
            }
            *id = std::to_string(positive);
          }
        }
        report.position.reset();
        proc::catalog::validate(tree);
        return tree.dump(2) + '\n';
      } catch (const proc::catalog::error &error) {
        auto field = std::string_view {error.what()};
        field = field.substr(0, field.find(':'));
        report.add(field == "catalog" ? issue_code::malformed_document : issue_code::invalid_value, field);
        return std::nullopt;
      }
    }

    std::optional<int> integer(std::string_view value) {
      if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
      }
      const auto base = value.starts_with("0x") ? 16 : 10;
      if (base == 16) {
        value.remove_prefix(2);
      }
      if (value.empty()) {
        return std::nullopt;
      }
      int number;
      const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), number, base);
      return ec == std::errc {} && end == value.data() + value.size() ? std::optional {number} : std::nullopt;
    }

    bool in(std::string_view list, std::string_view value) {
      while (!list.empty()) {
        const auto end = list.find(' ');
        if (list.substr(0, end) == value) {
          return true;
        }
        if (end == list.npos) {
          break;
        }
        list.remove_prefix(end + 1);
      }
      return false;
    }

    std::optional<std::string> convert_keybindings(std::string_view value) {
      if (value.size() < 2 || value.front() != '[' || value.back() != ']') {
        return std::nullopt;
      }
      value = trim(value.substr(1, value.size() - 2));
      std::string output = "[";
      std::size_t entries = 0;
      while (!value.empty()) {
        const auto comma = value.find(',');
        const auto number = integer(trim(value.substr(0, comma)));
        if (!number) {
          return std::nullopt;
        }
        if (entries++) {
          output += ", ";
        }
        output += std::to_string(*number);
        if (comma == value.npos) {
          break;
        }
        value = trim(value.substr(comma + 1));
      }
      return entries % 2 == 0 ? std::optional {output + ']'} : std::nullopt;
    }

    std::optional<std::string> convert_global_prep(std::string_view value, apollo_environment environment, const report_context &report) {
      try {
        auto commands = proc::catalog::parse(std::string {value});
        if (!convert_prep(commands, environment, prep_booleans::property_tree, report, "global_prep_cmd")) {
          return std::nullopt;
        }
        // The runtime config lexer treats brackets and '#' literally, even inside JSON strings.
        // Encode those bytes inside commands without changing the strings parsed by the launch path.
        auto result = commands.dump();
        auto text = std::string {};
        text.reserve(result.size());
        bool quoted = false;
        bool escaped = false;
        for (auto ch : result) {
          if (quoted && ch == '[') {
            text += "\\u005b";
          } else if (quoted && ch == ']') {
            text += "\\u005d";
          } else if (quoted && ch == '#') {
            text += "\\u0023";
          } else {
            text += ch;
          }
          if (ch == '"' && !escaped) {
            quoted = !quoted;
          }
          escaped = ch == '\\' && !escaped;
        }
        return text;
      } catch (const proc::catalog::error &) {
        return std::nullopt;
      }
    }

    std::optional<std::string> convert_mode_remapping(std::string_view value, const report_context &report) {
      try {
        const auto rules = proc::catalog::parse(std::string {value});
        if (!rules.is_object()) {
          return std::nullopt;
        }
        auto output = json::object();
        for (auto category : {"mixed", "resolution_only", "refresh_rate_only"}) {
          if (!rules.contains(category) || !rules[category].is_array()) {
            return std::nullopt;
          }
          auto &entries = output[category] = json::array();
          for (const auto &entry : rules[category]) {
            if (!entry.is_object()) {
              return std::nullopt;
            }
            auto filtered = json::object();
            for (const auto &[key, item] : entry.items()) {
              const auto field = "dd_mode_remapping."s + category + '.' + key;
              if (!in("requested_resolution requested_fps final_resolution final_refresh_rate", key)) {
                report.add(issue_code::unsupported_field, field);
                continue;
              }
              if (!plain_text(item) || item.get_ref<const std::string &>().find('#') != std::string::npos) {
                return std::nullopt;
              }
              filtered[key] = item;
            }
            entries.push_back(std::move(filtered));
          }
        }
        for (const auto &[key, _] : rules.items()) {
          if (!output.contains(key)) {
            report.add(issue_code::unsupported_field, "dd_mode_remapping."s + key);
          }
        }
        return output.dump();
      } catch (const proc::catalog::error &) {
        return std::nullopt;
      }
    }

    bool is_scalar_setting_value(std::string_view value) {
      if (value.find_first_of("\r\n#") != value.npos) {
        return false;
      }
      if (!value.starts_with('[')) {
        return true;
      }
      // The runtime treats brackets inside quotes as delimiters, too.
      std::size_t depth = 1;
      for (std::size_t i = 1; i < value.size(); ++i) {
        if (value[i] == '[') {
          ++depth;
        } else if (value[i] == ']' && --depth == 0) {
          return i + 1 == value.size();
        }
      }
      return false;
    }

    std::optional<std::string> convert_setting(std::string_view field, std::string_view value, apollo_environment environment, const report_context &report) {
      const bool apollo = environment.enabled;
      if (in("pkey cert file_state credentials_file origin_web_ui_allowed csrf_allowed_origins upnp bind_address flags enable_pairing", field)) {
        report.add(issue_code::security_setting, field);
        return std::nullopt;
      }
      if (in("file_apps log_path gamepad_driver install_steam_audio_drivers port", field)) {
        report.add(issue_code::installation_setting, field);
        return std::nullopt;
      }

      if (field == "global_prep_cmd") {
        if (auto commands = convert_global_prep(value, environment, report)) {
          return commands;
        }
      } else if (field == "keybindings") {
        if (auto bindings = convert_keybindings(value)) {
          return bindings;
        }
      } else if (field == "dd_mode_remapping") {
        if (auto modes = convert_mode_remapping(value, report)) {
          return modes;
        }
      } else if (in("adapter_name audio_sink capture dd_manual_refresh_rate dd_manual_resolution encoder external_ip output_name sunshine_name sw_preset sw_tune virtual_sink", field)) {
        if (is_scalar_setting_value(value)) {
          return std::string {value};
        }
      } else if (in("always_send_scancodes amd_enforce_hrd amd_preanalysis amd_vbaq controller dd_config_revert_on_disconnect ds4_back_as_touchpad_click high_resolution_scrolling key_rightalt_to_key_win keyboard motion_as_ds4 mouse native_pen_touch notify_pre_releases nvenc_h264_cavlc nvenc_latency_over_power nvenc_opengl_vulkan_on_dxgi nvenc_realtime_hags nvenc_spatial_aq qsv_slow_hevc stream_audio system_tray touchpad_as_ds4 vaapi_strict_rc_buffer", field) || (!apollo && in("external_audio force_virtual_display fp16_sdr_gamma_encoded vaapi_blbrc virtualhid_randomize_mac", field))) {
        if (!value.empty() && is_scalar_setting_value(value)) {
          // Both predecessors recognize exact true tokens, or any value containing '1'.
          return in("true yes enable enabled on", value) || value.find('1') != value.npos ? "true" : "false";
        }
      } else if (field == "minimum_fps_target" || field == "key_repeat_frequency") {
        std::istringstream input {std::string {value}};
        input.imbue(std::locale::classic());
        double number;
        if (input >> std::noskipws >> number && input.eof() && std::isfinite(number) && number >= 0 && (field != "minimum_fps_target" || number <= 1000)) {
          return std::string {value};
        }
      } else {
        constexpr auto int_min = std::numeric_limits<int>::min();
        constexpr auto int_max = std::numeric_limits<int>::max();

        static constexpr struct {
          std::string_view field;
          int min;
          int max;
        } numeric[] {
          {"av1_mode", 0, 3},
          {"back_button_timeout", int_min + 1, int_max},
          {"dd_config_revert_delay", 0, int_max},
          {"dd_wa_hdr_toggle_delay", 0, 3000},
          {"fec_percentage", 0, 100},
          {"hevc_mode", 0, 3},
          {"key_repeat_delay", 0, int_max},
          {"lan_encryption_mode", 0, 2},
          {"max_bitrate", int_min, int_max},
          {"min_threads", int_min, int_max},
          {"nvenc_preset", 1, 7},
          {"nvenc_vbv_increase", 0, 400},
          {"ping_timeout", -1, int_max},
          {"qp", int_min, int_max},
          {"wan_encryption_mode", 0, 2},
        };

        if (const auto entry = std::ranges::find(numeric, field, [](const auto &item) {
              return item.field;
            });
            entry != std::end(numeric)) {
          if (const auto number = integer(value); number && *number >= entry->min && *number <= entry->max && (!apollo || field != "fec_percentage" || *number > 0)) {
            return std::to_string(*number);
          }
        } else {
          static constexpr std::pair<std::string_view, std::string_view> choices[] {
            {"address_family", "ipv4 both"},
            {"dd_configuration_option", "disabled verify_only ensure_active ensure_primary ensure_only_display"},
            {"dd_resolution_option", "disabled auto manual"},
            {"dd_refresh_rate_option", "disabled auto manual"},
            {"dd_hdr_option", "disabled auto"},
            {"gamepad", "auto x360 ds4"},
            {"locale", "bg cs de en en_GB en_US es fr hu it ja ko pl pt pt_BR ru sv tr uk vi zh zh_TW"},
            {"min_log_level", "verbose debug info warning error fatal none 0 1 2 3 4 5 6"},
            {"nvenc_twopass", "disabled quarter_res full_res"},
            {"nvenc_split_encode", "disabled driver_decides enabled"},
            {"virtual_display_identity", "client application client_application"},
          };
          const auto choice = std::ranges::find(choices, field, &std::pair<std::string_view, std::string_view>::first);
          if (choice == std::end(choices) || (apollo && (field == "virtual_display_identity" || field == "nvenc_split_encode"))) {
            report.add(issue_code::unsupported_field, field);
            return std::nullopt;
          }
          if (in(choice->second, value)) {
            return std::string {value};
          }
          if (!value.empty() && in("dd_resolution_option dd_refresh_rate_option dd_hdr_option", field)) {
            // Both runtime converters disable these options for unknown nonempty values.
            report.add(issue_code::invalid_value, field);
            return "disabled";
          }
        }
      }
      report.add(issue_code::invalid_value, field);
      return std::nullopt;
    }

    struct setting_value {
      std::string text;
      std::size_t consumed;
      bool assigned = true;
    };

    std::optional<setting_value> read_setting_value(std::string_view bytes, bool allow_object) {
      const auto end_of_line = [](std::string_view text) {
        return std::min(text.find_first_of("\r\n"), text.size());
      };
      const auto first_line = end_of_line(bytes);
      const auto option = bytes.substr(0, first_line);
      const auto uncommented = option.substr(0, option.find('#'));
      const auto last_non_space = uncommented.find_last_not_of(" \t");
      const auto end_of_value = last_non_space == uncommented.npos ? 0 : last_non_space + 1;
      const auto first_value_byte = std::min(uncommented.find_first_not_of(" \t"), end_of_value);
      if (first_value_byte == first_line) {
        return setting_value {{}, first_line, false};
      }
      const auto first_value = uncommented.substr(first_value_byte);
      if (!first_value.starts_with('[') && !(allow_object && first_value.starts_with('{'))) {
        // The predecessor uses the trimmed line to locate the value. It then copies
        // the original scalar bytes up to the comment or line ending.
        return setting_value {std::string {first_value}, first_line};
      }

      const auto open = first_value.front();
      const auto close = open == '[' ? ']' : '}';
      std::string value;
      std::size_t depth = 0;
      bool quoted = false;
      bool escaped = false;
      for (auto i = first_value_byte; i < bytes.size(); ++i) {
        const auto ch = bytes[i];
        if (!quoted && ch == '#') {
          i += end_of_line(bytes.substr(i)) - 1;
          continue;
        }
        value.push_back(ch);
        if (quoted) {
          if (ch == '"' && !escaped) {
            quoted = false;
          }
          escaped = ch == '\\' && !escaped;
        } else if (ch == '"') {
          quoted = true;
        } else if (ch == open) {
          ++depth;
        } else if (ch == close && --depth == 0) {
          const auto remainder = bytes.substr(i + 1);
          const auto tail = end_of_line(remainder);
          const auto content = trim(remainder.substr(0, tail));
          if (!content.empty() && !content.starts_with('#')) {
            return std::nullopt;
          }
          return setting_value {std::move(value), i + 1 + tail};
        }
      }
      return std::nullopt;
    }

    std::optional<std::string> convert_settings(std::string_view bytes, apollo_environment environment, report_context report) {
      std::string output;
      std::set<std::string_view> seen;
      std::size_t line = 1;
      while (!bytes.empty()) {
        report.position = line;
        const auto eol = std::min(bytes.find_first_of("\r\n"), bytes.size());
        const auto text = trim(bytes.substr(0, eol));
        auto consumed = eol;
        if (!text.empty() && !text.starts_with('#')) {
          const auto equal = text.find('=');
          if (equal == text.npos || equal == 0 || text.find('#') < equal) {
            report.add(issue_code::malformed_document);
            return std::nullopt;
          }
          const auto field = trim(text.substr(0, equal));
          if (field.empty() || !std::ranges::all_of(field, [](char ch) {
                return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
              })) {
            report.add(issue_code::malformed_document);
            return std::nullopt;
          }
          const auto offset = static_cast<std::size_t>(text.data() - bytes.data()) + equal + 1;
          const auto value = read_setting_value(bytes.substr(offset), field == "dd_mode_remapping");
          if (!value) {
            report.add(issue_code::malformed_document, field);
            return std::nullopt;
          }
          consumed = offset + value->consumed;
          if (value->assigned) {
            // Both predecessors use the first assignment their lexer recognizes.
            if (!seen.insert(field).second) {
              report.add(issue_code::duplicate_setting, field);
            } else if (auto converted = convert_setting(field, value->text, environment, report)) {
              output.append(field).append(" =");
              // An immediate comment records an empty string in the destination lexer.
              if (converted->empty()) {
                output.push_back('#');
              } else {
                if (converted->find_first_not_of(" \t") != converted->npos) {
                  output.push_back(' ');
                }
                output.append(*converted);
              }
              output.push_back('\n');
            }
          }
        }
        const auto content = bytes.substr(0, consumed);
        line += std::ranges::count(content, '\n') + 1;
        bytes.remove_prefix(consumed);
        if (bytes.starts_with('\r')) {
          bytes.remove_prefix(1);
        }
        if (bytes.starts_with('\n')) {
          bytes.remove_prefix(1);
        }
      }
      return output;
    }

    std::optional<std::string> read_document(const std::filesystem::path &path, const report_context &report) {
      std::error_code ec;
      if (!std::filesystem::is_regular_file(path, ec)) {
        report.add(issue_code::read_failed);
        return std::nullopt;
      }
      std::ifstream input {path, std::ios::binary};
      std::string bytes;
      std::array<char, 8192> buffer;
      while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
        bytes.append(buffer.data(), input.gcount());
        if (bytes.size() > max_source_bytes) {
          report.add(issue_code::size_limit);
          return std::nullopt;
        }
      }
      if (input.bad() || !input.eof()) {
        report.add(issue_code::read_failed);
        return std::nullopt;
      }
      return bytes;
    }

    preview_result make_preview(source_format format, std::optional<std::string_view> settings, std::optional<std::string_view> applications, bool canonical_input, preview_result result = {}) {
      if (!settings && !applications) {
        if (result.blocking_issues.empty()) {
          report_context {result.issues, document::input}.add(issue_code::missing_input);
          result.blocking_issues.push_back(result.issues.size() - 1);
        }
        return result;
      }
      const bool apollo = format == source_format::apollo;
      bool scaled_apps = false;
      const auto convert = [&](const auto bytes, auto &output, document source, auto converter) {
        if (!bytes) {
          return;
        }
        const report_context report {result.issues, source};
        const auto initial_issues = result.issues.size();
        const auto input_limit = canonical_input ? max_candidate_bytes : max_source_bytes;
        if (bytes->size() > input_limit) {
          report.add(canonical_input ? issue_code::candidate_size_limit : issue_code::size_limit);
        } else if (bytes->find('\0') != bytes->npos) {
          report.add(issue_code::malformed_document);
        } else {
          output = converter(without_bom(*bytes), report);
          if (output && output->size() > max_candidate_bytes) {
            report.add(issue_code::candidate_size_limit);
            output.reset();
          }
        }
        if (!output) {
          // A converter ends a rejected document with its blocking diagnostic.
          if (result.issues.size() == initial_issues) {
            report.add(issue_code::malformed_document);
          }
          result.blocking_issues.push_back(result.issues.size() - 1);
        }
      };
      convert(applications, result.applications, document::applications, [&](auto bytes, auto report) {
        return convert_catalog(bytes, apollo, report, scaled_apps);
      });
      convert(settings, result.settings, document::settings, [&](auto bytes, auto report) {
        return convert_settings(bytes, {apollo, scaled_apps}, report);
      });
      result.ready = result.blocking_issues.empty();
      if (!result.ready) {
        result.settings.reset();
        result.applications.reset();
      }
      return result;
    }
  }  // namespace

  preview_result preview(source_format format, std::optional<std::string_view> settings, std::optional<std::string_view> applications) {
    return make_preview(format, settings, applications, false);
  }

  preview_result detail::revalidate_preview(std::string_view settings, std::string_view applications) {
    return make_preview(source_format::sunshine, settings, applications, true);
  }

  preview_result read_preview(
    source_format format,
    const std::optional<std::filesystem::path> &settings,
    const std::optional<std::filesystem::path> &applications
  ) {
    preview_result result;
    const auto read_selected = [&](const auto &path, document source) -> std::optional<std::string> {
      if (!path) {
        return std::nullopt;
      }
      auto bytes = read_document(*path, {result.issues, source});
      if (!bytes) {
        result.blocking_issues.push_back(result.issues.size() - 1);
      }
      return bytes;
    };
    const auto settings_bytes = read_selected(settings, document::settings);
    const auto app_bytes = read_selected(applications, document::applications);
    return make_preview(format, settings_bytes, app_bytes, false, std::move(result));
  }
}  // namespace migration
