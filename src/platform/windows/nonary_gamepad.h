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
#include <thread>

// lib includes
#include <libvirtualgamepad/client.h>

// local includes
#include "src/platform/common.h"

namespace platf::nonary {
  /**
   * @brief Translate Sunshine's normalized state into a bounded Xbox Series report.
   * @param index Driver slot to update.
   * @param state Button, axis, and trigger state.
   * @return Input report with the driver ABI version and supported button bits.
   */
  lvg::input_state_request xbox_series_report(std::uint32_t index, const gamepad_state_t &state);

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
    /** @brief Query whether the connected driver provides the Xbox Series profile. */
    static bool supports_xbox_series();

    /**
     * @brief Create an Xbox Series controller and attach its feedback destination.
     * @param id Global slot and client-relative controller index.
     * @param feedback Destination queue for this client's feedback.
     * @return True when the driver created the controller.
     */
    bool allocate(const gamepad_id_t &id, feedback_queue_t feedback);

    /** @brief Change the feedback destination of a retained controller, if present. */
    bool rebind(const gamepad_id_t &id, feedback_queue_t feedback);

    /** @brief Release the controller if this backend owns the slot. */
    bool release(int nr);

    /** @brief Submit gamepad state if this backend owns the slot. */
    bool update(int nr, const gamepad_state_t &state);

  private:
    struct slot_t {
      /** @brief Recreate this slot on the original connection if Windows removed its child. */
      bool restore_controller(std::uint32_t index);

      lvg::client device;  ///< Exclusive client-side ownership handle for this virtual controller.
      std::uint8_t client_index {};  ///< Index understood by the current feedback recipient.
      feedback_queue_t feedback;  ///< Feedback queue for the current client.
      removal_recovery_t recovery;  ///< Bounded re-creation while the logical controller is retained.
    };

    /** @brief Poll active slots until the input context is stopping. */
    void poll_feedback(std::stop_token stop);

    std::mutex _mutex;  ///< Serializes operations on Nonary's synchronous client handles.
    std::array<std::unique_ptr<slot_t>, lvg::k_max_controllers> _slots;  ///< Indexed by Sunshine's global gamepad index.
    std::condition_variable_any _feedback_available;  ///< Wakes the worker when a feedback destination is assigned.
    std::jthread _feedback_worker;  ///< Joined before the slots and mutex are destroyed.
  };
}  // namespace platf::nonary
