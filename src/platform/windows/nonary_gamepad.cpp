/**
 * @file src/platform/windows/nonary_gamepad.cpp
 * @brief Windows gamepad sessions backed by the Nonary virtual gamepad driver.
 */

// standard includes
#include <algorithm>
#include <chrono>
#include <cstring>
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
    constexpr auto xbox_buttons = lvg::dpad_up | lvg::dpad_down | lvg::dpad_left | lvg::dpad_right |
                                  lvg::start | lvg::back | lvg::left_stick | lvg::right_stick |
                                  lvg::left_shoulder | lvg::right_shoulder | lvg::home |
                                  lvg::south | lvg::east | lvg::west | lvg::north |
                                  lvg::paddle_1 | lvg::paddle_2 | lvg::paddle_3 | lvg::paddle_4 | lvg::misc;

    static_assert(DPAD_UP == lvg::dpad_up && DPAD_DOWN == lvg::dpad_down && DPAD_LEFT == lvg::dpad_left && DPAD_RIGHT == lvg::dpad_right && START == lvg::start && BACK == lvg::back && LEFT_STICK == lvg::left_stick && RIGHT_STICK == lvg::right_stick && LEFT_BUTTON == lvg::left_shoulder && RIGHT_BUTTON == lvg::right_shoulder && HOME == lvg::home && A == lvg::south && B == lvg::east && X == lvg::west && Y == lvg::north && MISC_BUTTON == lvg::misc && PADDLE1 == lvg::paddle_1 && PADDLE2 == lvg::paddle_2 && PADDLE3 == lvg::paddle_3 && PADDLE4 == lvg::paddle_4);

    bool valid_slot(int nr) {
      return nr >= 0 && static_cast<std::uint32_t>(nr) < lvg::k_max_controllers;
    }

    bool xbox_series_available(lvg::client &device) {
      return device.connect() == ERROR_SUCCESS && (device.available_profiles() & xbox_series) &&
             (device.available_features() & lvg::feature_input_state);
    }
  }  // namespace

  lvg::input_state_request xbox_series_report(std::uint32_t index, const gamepad_state_t &state) {
    return {
      .header = {sizeof(lvg::input_state_request), lvg::k_protocol_version, 0},
      .controller_id = index,
      .buttons = state.buttonFlags & xbox_buttons,
      .left_x = state.lsX,
      .left_y = state.lsY,
      .right_x = state.rsX,
      .right_y = state.rsY,
      .left_trigger = state.lt,
      .right_trigger = state.rt,
      .reserved = 0,
    };
  }

  bool gamepads_t::supports_xbox_series() {
    lvg::client device;
    return xbox_series_available(device);
  }

  bool gamepads_t::allocate(const gamepad_id_t &id, feedback_queue_t feedback) {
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
    if (!xbox_series_available(slot->device) || index >= slot->device.maximum_controllers()) {
      return false;
    }

    const auto result = slot->device.create_controller(index, lvg::profile::xbox_series);
    if (result != ERROR_SUCCESS) {
      BOOST_LOG(warning) << "Nonary failed to create the Xbox Series controller: "sv << result;
      return false;
    }

    if ((slot->device.available_features() & lvg::feature_feedback) && !_feedback_worker.joinable()) {
      _feedback_worker = std::jthread {[this](std::stop_token stop) {
        poll_feedback(stop);
      }};
    }
    slot->client_index = id.clientRelativeIndex;
    slot->feedback = std::move(feedback);
    active = std::move(slot);
    _feedback_available.notify_one();
    return true;
  }

  bool gamepads_t::rebind(const gamepad_id_t &id, feedback_queue_t feedback) {
    if (!valid_slot(id.globalIndex)) {
      return false;
    }
    std::lock_guard lock {_mutex};
    const auto &slot = _slots[id.globalIndex];
    if (!slot) {
      return false;
    }
    if (slot->device.available_features() & lvg::feature_feedback) {
      lvg::feedback_event prior {};
      static_cast<void>(slot->device.poll_feedback(static_cast<std::uint32_t>(id.globalIndex), &prior));
    }
    slot->client_index = id.clientRelativeIndex;
    slot->feedback = std::move(feedback);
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
    const auto report = xbox_series_report(static_cast<std::uint32_t>(nr), state);
    static_cast<void>(slot->device.submit_input_state(report));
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
        if (!has_feedback_destination(slot)) {
          continue;
        }
        lvg::feedback_event event {};
        if (slot->device.poll_feedback(index, &event) != ERROR_SUCCESS) {
          continue;
        }
        if (event.type == lvg::feedback_type::xbox_rumble && event.payload_size == sizeof(lvg::xbox_rumble_feedback)) {
          lvg::xbox_rumble_feedback data;
          std::memcpy(&data, event.payload, sizeof(data));
          slot->feedback->raise(gamepad_feedback_msg_t::make_rumble(slot->client_index, data.low_frequency, data.high_frequency));
          slot->feedback->raise(gamepad_feedback_msg_t::make_rumble_triggers(slot->client_index, data.left_trigger, data.right_trigger));
        }
      }
      _feedback_available.wait_for(lock, stop, 8ms, [] {
        return false;
      });
    }
  }
}  // namespace platf::nonary
