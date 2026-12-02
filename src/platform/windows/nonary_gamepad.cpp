/**
 * @file src/platform/windows/nonary_gamepad.cpp
 * @brief Windows gamepad sessions backed by the Nonary virtual gamepad driver.
 */

// standard includes
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

// local includes
#include "nonary_gamepad.h"
#include "src/logging.h"

namespace platf::nonary {
  using namespace std::chrono_literals;
  using namespace std::string_view_literals;

  namespace {
    constexpr auto xbox_series = lvg::profile_bit(lvg::profile::xbox_series);
    constexpr auto switch_pro = lvg::profile_bit(lvg::profile::switch_pro);
    constexpr auto gamepad_buttons = lvg::dpad_up | lvg::dpad_down | lvg::dpad_left | lvg::dpad_right |
                                     lvg::start | lvg::back | lvg::left_stick | lvg::right_stick |
                                     lvg::left_shoulder | lvg::right_shoulder | lvg::home |
                                     lvg::south | lvg::east | lvg::west | lvg::north | lvg::touchpad | lvg::misc;

    static_assert(DPAD_UP == lvg::dpad_up && DPAD_DOWN == lvg::dpad_down && DPAD_LEFT == lvg::dpad_left && DPAD_RIGHT == lvg::dpad_right && START == lvg::start && BACK == lvg::back && LEFT_STICK == lvg::left_stick && RIGHT_STICK == lvg::right_stick && LEFT_BUTTON == lvg::left_shoulder && RIGHT_BUTTON == lvg::right_shoulder && HOME == lvg::home && A == lvg::south && B == lvg::east && X == lvg::west && Y == lvg::north && TOUCHPAD_BUTTON == lvg::touchpad && MISC_BUTTON == lvg::misc);

    bool valid_slot(int nr) {
      return nr >= 0 && static_cast<std::uint32_t>(nr) < lvg::k_max_controllers;
    }

    DWORD open_backend(lvg::client &device) {
      const auto status = device.connect();
      if (status != ERROR_SUCCESS) {
        return status;
      }
      return (device.available_profiles() & (xbox_series | switch_pro)) && (device.available_features() & lvg::feature_input_state) ?
               ERROR_SUCCESS :
               ERROR_NOT_SUPPORTED;
    }

    std::int32_t milli_units(float input) {
      if (!std::isfinite(input)) {
        return 0;
      }
      const auto rounded = std::round(static_cast<double>(input) * 1000.0);
      return static_cast<std::int32_t>(std::clamp(
        rounded,
        static_cast<double>(std::numeric_limits<std::int32_t>::min()),
        static_cast<double>(std::numeric_limits<std::int32_t>::max())
      ));
    }

    lvg::battery_state battery_state_for(std::uint8_t state) {
      switch (state) {
        case LI_BATTERY_STATE_NOT_PRESENT:
          return lvg::battery_state::not_present;
        case LI_BATTERY_STATE_DISCHARGING:
          return lvg::battery_state::discharging;
        case LI_BATTERY_STATE_CHARGING:
          return lvg::battery_state::charging;
        case LI_BATTERY_STATE_NOT_CHARGING:
          return lvg::battery_state::not_charging;
        case LI_BATTERY_STATE_FULL:
          return lvg::battery_state::full;
        default:
          return lvg::battery_state::unknown;
      }
    }
  }  // namespace

  lvg::input_state_request input_report(std::uint32_t index, const gamepad_state_t &state) {
    return {
      .header = {sizeof(lvg::input_state_request), lvg::k_protocol_version, 0},
      .controller_id = index,
      .buttons = state.buttonFlags & gamepad_buttons,
      .left_x = state.lsX,
      .left_y = state.lsY,
      .right_x = state.rsX,
      .right_y = state.rsY,
      .left_trigger = state.lt,
      .right_trigger = state.rt,
      .reserved = 0,
    };
  }

  std::optional<lvg::profile> choose_profile(std::string_view configured, std::uint8_t client_type, lvg::profile_mask_t available) {
    if ((configured == "switch"sv || (configured == "auto"sv && client_type == LI_CTYPE_NINTENDO)) && (available & switch_pro)) {
      return lvg::profile::switch_pro;
    }
    if ((configured == "auto"sv || configured == "xseries"sv) && (available & xbox_series)) {
      return lvg::profile::xbox_series;
    }
    if (configured == "auto"sv && (available & switch_pro)) {
      return lvg::profile::switch_pro;
    }
    return std::nullopt;
  }

  std::optional<lvg::motion_state_request> motion_report(std::uint32_t index, const gamepad_motion_t &motion) {
    static_assert(LI_MOTION_TYPE_ACCEL == static_cast<std::uint8_t>(lvg::motion_kind::accelerometer));
    static_assert(LI_MOTION_TYPE_GYRO == static_cast<std::uint8_t>(lvg::motion_kind::gyroscope));
    if (motion.motionType != LI_MOTION_TYPE_ACCEL && motion.motionType != LI_MOTION_TYPE_GYRO) {
      return std::nullopt;
    }
    return lvg::motion_state_request {
      .header = {sizeof(lvg::motion_state_request), lvg::k_protocol_version, 0},
      .controller_id = index,
      .motion_type = motion.motionType,
      .reserved0 = {},
      .x_milli = milli_units(motion.x),
      .y_milli = milli_units(motion.y),
      .z_milli = milli_units(motion.z),
    };
  }

  lvg::battery_state_request battery_report(std::uint32_t index, const gamepad_battery_t &battery) {
    return {
      .header = {sizeof(lvg::battery_state_request), lvg::k_protocol_version, 0},
      .controller_id = index,
      .percent = battery.percentage <= 100 ? battery.percentage : std::uint8_t {LI_BATTERY_PERCENTAGE_UNKNOWN},
      .flags = static_cast<std::uint8_t>(battery_state_for(battery.state)),
      .reserved = 0,
    };
  }

  std::vector<supported_gamepad_t> gamepads_t::supported_gamepads() {
    lvg::client device;
    const auto available = open_backend(device) == ERROR_SUCCESS ? device.available_profiles() : 0;
    const auto option = [](const char *name, bool enabled) -> supported_gamepad_t {
      return {name, enabled, enabled ? "" : "gamepads.nonary-not-available"};
    };
    return {
      option("auto", available & (xbox_series | switch_pro)),
      option("xseries", available & xbox_series),
      option("switch", available & switch_pro),
    };
  }

  bool gamepads_t::supports_motion(std::string_view configured) {
    if (configured != "auto"sv && configured != "switch"sv) {
      return false;
    }
    lvg::client device;
    return open_backend(device) == ERROR_SUCCESS && (device.available_profiles() & switch_pro) &&
           (device.available_features() & lvg::feature_motion);
  }

  bool gamepads_t::slot_t::restore_controller(std::uint32_t index) {
    return recovery.ready(removal_recovery_t::clock_t::now(), [&] {
      // Re-create in place to retain the driver's reservation while the old child is removed.
      return device.create_controller(index, selected_profile) == ERROR_SUCCESS;
    });
  }

  void gamepads_t::slot_t::request_motion() const {
    if (!feedback || selected_profile != lvg::profile::switch_pro || !(device.available_features() & lvg::feature_motion)) {
      return;
    }
    if (client_capabilities & LI_CCAP_ACCEL) {
      feedback->raise(gamepad_feedback_msg_t::make_motion_event_state(client_index, LI_MOTION_TYPE_ACCEL, 100));
    }
    if (client_capabilities & LI_CCAP_GYRO) {
      feedback->raise(gamepad_feedback_msg_t::make_motion_event_state(client_index, LI_MOTION_TYPE_GYRO, 100));
    }
  }

  bool gamepads_t::allocate(const gamepad_id_t &id, std::string_view configured, const gamepad_arrival_t &metadata, feedback_queue_t feedback) {
    if (!valid_slot(id.globalIndex)) {
      return false;
    }

    std::lock_guard lock {_mutex};
    auto &active = _slots[id.globalIndex];
    if (active) {
      return false;
    }

    auto slot = std::make_unique<slot_t>();
    const auto index = static_cast<std::uint32_t>(id.globalIndex);
    const auto status = open_backend(slot->device);
    if (status != ERROR_SUCCESS) {
      BOOST_LOG(warning) << "Nonary gamepad backend is unavailable: "sv << status;
      return false;
    }
    const auto selected = choose_profile(configured, metadata.type, slot->device.available_profiles());
    if (!selected || index >= slot->device.maximum_controllers()) {
      return false;
    }

    const auto result = slot->device.create_controller(index, *selected);
    if (result != ERROR_SUCCESS) {
      BOOST_LOG(warning) << "Nonary failed to create controller "sv << id.globalIndex << ": "sv << result;
      return false;
    }

    if ((slot->device.available_features() & lvg::feature_feedback) && !_feedback_worker.joinable()) {
      _feedback_worker = std::jthread {[this](std::stop_token stop) {
        poll_feedback(stop);
      }};
    }
    slot->selected_profile = *selected;
    slot->client_index = id.clientRelativeIndex;
    slot->client_capabilities = metadata.capabilities;
    slot->feedback = std::move(feedback);
    slot->request_motion();
    active = std::move(slot);
    _feedback_available.notify_one();
    return true;
  }

  bool gamepads_t::rebind(const gamepad_id_t &id, feedback_queue_t feedback, const gamepad_arrival_t *arrival) {
    if (!valid_slot(id.globalIndex)) {
      return false;
    }
    std::lock_guard lock {_mutex};
    const auto &slot = _slots[id.globalIndex];
    if (!slot) {
      return false;
    }
    if (arrival) {
      slot->client_capabilities = arrival->capabilities;
    }
    if (slot->client_index == id.clientRelativeIndex && slot->feedback == feedback) {
      if (arrival) {
        slot->request_motion();
      }
      return true;
    }
    const auto index = static_cast<std::uint32_t>(id.globalIndex);
    if (slot->restore_controller(index) && (slot->device.available_features() & lvg::feature_feedback)) {
      lvg::feedback_event prior {};
      if (slot->device.poll_feedback(index, &prior) == ERROR_DEVICE_REMOVED) {
        slot->recovery.child_removed();
      }
    }
    slot->client_index = id.clientRelativeIndex;
    slot->feedback = std::move(feedback);
    slot->request_motion();
    _feedback_available.notify_one();
    return true;
  }

  bool gamepads_t::release(int nr) {
    if (!valid_slot(nr)) {
      return false;
    }
    std::lock_guard lock {_mutex};
    const auto slot = std::move(_slots[nr]);
    if (!slot) {
      return false;
    }
    // Closing this connection releases its controller even if explicit removal fails.
    static_cast<void>(slot->device.destroy_controller(static_cast<std::uint32_t>(nr)));
    return true;
  }

  bool gamepads_t::update(int nr, const gamepad_state_t &state) {
    if (!valid_slot(nr)) {
      return false;
    }
    std::lock_guard lock {_mutex};
    const auto &slot = _slots[nr];
    if (!slot) {
      return false;
    }
    const auto index = static_cast<std::uint32_t>(nr);
    if (slot->restore_controller(index) && slot->device.submit_input_state(input_report(index, state)) == ERROR_DEVICE_REMOVED) {
      slot->recovery.child_removed();
    }
    return true;
  }

  bool gamepads_t::motion(const gamepad_motion_t &motion) {
    const auto nr = motion.id.globalIndex;
    if (!valid_slot(nr)) {
      return false;
    }
    std::lock_guard lock {_mutex};
    const auto &slot = _slots[nr];
    if (!slot) {
      return false;
    }
    const auto report = motion_report(static_cast<std::uint32_t>(nr), motion);
    if (report && slot->selected_profile == lvg::profile::switch_pro && (slot->device.available_features() & lvg::feature_motion) && slot->restore_controller(report->controller_id)) {
      if (slot->device.submit_motion_state(*report) == ERROR_DEVICE_REMOVED) {
        slot->recovery.child_removed();
      }
    }
    return true;
  }

  bool gamepads_t::battery(const gamepad_battery_t &battery) {
    const auto nr = battery.id.globalIndex;
    if (!valid_slot(nr)) {
      return false;
    }
    std::lock_guard lock {_mutex};
    const auto &slot = _slots[nr];
    if (!slot) {
      return false;
    }
    const auto index = static_cast<std::uint32_t>(nr);
    if (slot->selected_profile == lvg::profile::switch_pro && (slot->device.available_features() & lvg::feature_battery) && slot->restore_controller(index)) {
      if (slot->device.submit_battery_state(battery_report(index, battery)) == ERROR_DEVICE_REMOVED) {
        slot->recovery.child_removed();
      }
    }
    return true;
  }

  void gamepads_t::poll_feedback(std::stop_token stop) {
    const auto has_feedback_destination = [](const auto &slot) {
      return slot && slot->feedback && (slot->device.available_features() & lvg::feature_feedback);
    };
    std::unique_lock lock {_mutex};
    while (_feedback_available.wait(lock, stop, [&] {
      return std::ranges::any_of(_slots, has_feedback_destination);
    }) && !stop.stop_requested()) {
      for (std::uint32_t index = 0; index < _slots.size(); ++index) {
        const auto &slot = _slots[index];
        if (!has_feedback_destination(slot) || !slot->restore_controller(index)) {
          continue;
        }
        lvg::feedback_event event {};
        const auto result = slot->device.poll_feedback(index, &event);
        if (result == ERROR_DEVICE_REMOVED) {
          slot->recovery.child_removed();
        }
        if (result != ERROR_SUCCESS) {
          continue;
        }
        if (event.type == lvg::feedback_type::xbox_rumble && event.payload_size == sizeof(lvg::xbox_rumble_feedback)) {
          lvg::xbox_rumble_feedback data;
          std::memcpy(&data, event.payload, sizeof(data));
          slot->feedback->raise(gamepad_feedback_msg_t::make_rumble(slot->client_index, data.low_frequency, data.high_frequency));
          slot->feedback->raise(gamepad_feedback_msg_t::make_rumble_triggers(slot->client_index, data.left_trigger, data.right_trigger));
        } else if (slot->selected_profile == lvg::profile::switch_pro && event.type == lvg::feedback_type::playstation_output && event.payload_size == sizeof(lvg::playstation_output_feedback)) {
          lvg::playstation_output_feedback data;
          std::memcpy(&data, event.payload, sizeof(data));
          slot->feedback->raise(gamepad_feedback_msg_t::make_rumble(slot->client_index, data.low_frequency, data.high_frequency));
        }
      }
      _feedback_available.wait_for(lock, stop, 8ms, [] {
        return false;
      });
    }
  }
}  // namespace platf::nonary
