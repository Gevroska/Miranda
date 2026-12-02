/**
 * @file src/platform/windows/nonary_gamepad.h
 * @brief Windows gamepad sessions backed by the Nonary virtual gamepad driver.
 */
#pragma once

// standard includes
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

// lib includes
#include <libvirtualgamepad/client.h>

// local includes
#include "src/platform/common.h"

namespace platf::nonary {
  /**
   * @brief Translate Sunshine's normalized state into a bounded gamepad report.
   * @param index Driver slot to update.
   * @param state Button, axis, and trigger state.
   * @return Input report with the driver ABI version and supported button bits.
   */
  lvg::input_state_request input_report(std::uint32_t index, const gamepad_state_t &state);

  /** @brief Select an implemented profile that the connected driver reported as available. */
  std::optional<lvg::profile> choose_profile(std::string_view configured, std::uint8_t client_type, lvg::profile_mask_t available, bool prefer_playstation = false);

  /** @brief Translate a known motion kind to the Nonary ABI's signed milli-units. */
  std::optional<lvg::motion_state_request> motion_report(std::uint32_t index, const gamepad_motion_t &motion);

  /** @brief Translate Moonlight's battery state and percentage to the driver ABI. */
  lvg::battery_state_request battery_report(std::uint32_t index, const gamepad_battery_t &battery);

  /** @brief Translate client pointer identities to the two contact indices on a PlayStation pad. */
  class touch_contacts_t {
  public:
    /** @brief Build a report for a valid contact transition and update the logical indices. */
    std::optional<lvg::touch_state_request> update(std::uint32_t index, const gamepad_touch_t &touch);

    /** @brief Check whether the emulated pad may still have active contacts. */
    bool active() const;

  private:
    std::array<std::optional<std::uint32_t>, 2> _pointers;  ///< Active client identity at each driver contact index.
  };

  /** @brief Bound retries while the driver removes the old child after host resume. */
  class removal_recovery_t {
  public:
    using clock_t = std::chrono::steady_clock;

    /** @brief Record loss of the virtual child while retaining its authorized owner. */
    void child_removed() noexcept {
      _pending = true;
    }

    /**
     * @brief Restore a removed child when another attempt is due.
     * @param now Current monotonic time.
     * @param recreate Recreate the exact owned slot and return true on success.
     * @return True when the caller can submit input or poll feedback.
     */
    template<class Recreate>
    bool ready(clock_t::time_point now, Recreate recreate) {
      if (!_pending) {
        return true;
      }
      if (now < _retry_at) {
        return false;
      }
      _pending = !recreate();
      _retry_at = _pending ? now + std::chrono::milliseconds {100} : clock_t::time_point {};
      return !_pending;
    }

  private:
    bool _pending = false;  ///< The original child is absent.
    clock_t::time_point _retry_at {};  ///< Earliest next retry while PnP removes the old child.
  };

  /** @brief Own the exact driver connection and feedback destination for each controller. */
  class gamepads_t {
  public:
    /** @brief Query the connected driver's supported profile availability. */
    static std::vector<supported_gamepad_t> supported_gamepads();

    /** @brief Check whether the selected policy can use the protocol's controller extensions. */
    static bool supports_extensions(std::string_view configured);

    /**
     * @brief Create the selected controller and attach its feedback destination.
     * @param id Global slot and client-relative controller index.
     * @param configured Selected host profile or automatic selection.
     * @param metadata Client type and input capabilities.
     * @param prefer_playstation Whether the configured heuristics prefer PlayStation emulation for this client.
     * @param feedback Destination queue for this client's feedback.
     * @return True when the driver created the controller.
     */
    bool allocate(const gamepad_id_t &id, std::string_view configured, const gamepad_arrival_t &metadata, bool prefer_playstation, feedback_queue_t feedback);

    /** @brief Change the feedback destination or refresh capabilities of a retained controller. */
    bool rebind(const gamepad_id_t &id, feedback_queue_t feedback, const gamepad_arrival_t *arrival);

    /** @brief Release the controller if this backend owns the slot. */
    bool release(int nr);

    /** @brief Submit gamepad state if this backend owns the slot. */
    bool update(int nr, const gamepad_state_t &state, bool back_as_touchpad_click);

    /** @brief Submit touch to a supported controller if the backend owns the addressed slot. */
    bool touch(const gamepad_touch_t &touch);

    /** @brief Submit motion to a supported controller if the backend owns the addressed slot. */
    bool motion(const gamepad_motion_t &motion);

    /** @brief Submit battery state to a supported controller if the backend owns the addressed slot. */
    bool battery(const gamepad_battery_t &battery);

  private:
    struct slot_t {
      /** @brief Recreate this slot on the original connection if Windows removed its child. */
      bool restore_controller(std::uint32_t index);

      /** @brief Request motion events reported as available by the connected client. */
      void request_motion() const;

      /** @brief Clear any old touch state before accepting contact events from a rebound client. */
      bool clear_rebound_touches(std::uint32_t index);

      lvg::client device;  ///< Exclusive client-side ownership handle for this virtual controller.
      lvg::profile selected_profile {};  ///< Profile that belongs to this slot across rebind and resume.
      std::uint8_t client_index {};  ///< Index understood by the current feedback recipient.
      std::uint16_t client_capabilities {};  ///< Client motion capabilities for feedback.
      feedback_queue_t feedback;  ///< Feedback queue for the current client.
      removal_recovery_t recovery;  ///< Bounded re-creation while the logical controller is retained.
      touch_contacts_t touches;  ///< Contact ownership for the current transport.
      bool cancel_previous_touches = false;  ///< Require a neutral touch report after feedback rebind.
    };

    /** @brief Poll active slots until the input context is stopping. */
    void poll_feedback(std::stop_token stop);

    std::mutex _mutex;  ///< Serializes operations on Nonary's synchronous client handles.
    std::array<std::unique_ptr<slot_t>, lvg::k_max_controllers> _slots;  ///< Indexed by Sunshine's global gamepad index.
    std::condition_variable_any _feedback_available;  ///< Wakes the worker when a feedback destination is assigned.
    std::jthread _feedback_worker;  ///< Joined before the slots and mutex are destroyed.
  };
}  // namespace platf::nonary
