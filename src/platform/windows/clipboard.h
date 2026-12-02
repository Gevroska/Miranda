/**
 * @file src/platform/windows/clipboard.h
 * @brief Plain-text access to the Windows host clipboard.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace platf::clipboard {
  inline constexpr std::size_t max_utf8_bytes = 1024 * 1024;  ///< Maximum text size, excluding its Windows terminator.

  /**
   * @brief Outcome of a Windows clipboard operation.
   */
  enum class status_e {
    ok,  ///< Valid text, which may be empty.
    invalid_text,  ///< A write contains invalid UTF-8 or a NUL byte.
    too_large,  ///< Text exceeds the UTF-8 limit.
    no_text,  ///< The clipboard has no Unicode text format available.
    malformed_text,  ///< Clipboard text has invalid UTF-16 or lacks a terminator.
    busy,  ///< The clipboard could not be opened due to contention.
    unavailable,  ///< The host's interactive session and desktop could not be verified.
    denied,  ///< The caller's commit gate declined the write.
    os_error,  ///< A Windows clipboard operation failed.
  };

  /**
   * @brief Result of reading text from the host clipboard.
   */
  struct read_result_t {
    status_e status;  ///< Read outcome.
    std::string text;  ///< UTF-8 text when the status is OK, empty otherwise.
  };

  /**
   * @brief Call the supplied continuation inline on the calling thread while permission is stable, or skip it to deny.
   * @details The gate may call the continuation at most once and must not retain it.
   */
  using write_commit_gate_t = std::function<void(const std::function<void()> &)>;

  /**
   * @brief Read CF_UNICODETEXT from the host's active Windows session and return it as UTF-8.
   * @details Preserves CR, LF, and CRLF exactly. This is a synchronous Windows operation.
   * @return The outcome and, on success, the text.
   */
  read_result_t read_text();

  /**
   * @brief Write UTF-8 as CF_UNICODETEXT to the host's active Windows session.
   * @details Preserves CR, LF, and CRLF exactly. The synchronous gate encloses the destructive Windows commit.
   * @param text The UTF-8 text, without an embedded NUL.
   * @param gate The final permission check and ordering around the commit.
   * @return The outcome of the write. Windows can fail to publish after the previous contents have been cleared.
   */
  status_e write_text(std::string_view text, const write_commit_gate_t &gate);

  namespace detail {
    /**
     * @brief Name and visibility evidence for the process's window station.
     */
    struct window_station_t {
      bool is_winsta0;  ///< The station has the interactive station name.
      bool visible;  ///< The station has a display surface.
    };

    /**
     * @brief Name and input evidence for the calling thread's desktop.
     */
    struct desktop_t {
      bool is_default;  ///< The desktop has the standard user desktop name.
      bool receives_input;  ///< The desktop currently receives user input.
    };

    /**
     * @brief Sources of Windows session evidence, injectable independently in unit tests.
     */
    struct session_api_t {
      std::function<std::optional<std::uint32_t>()> process_session;  ///< Session ID of the current process when known.
      std::function<std::optional<bool>(std::uint32_t)> wts_active;  ///< Whether WTS reports active, empty if the query is unavailable.
      std::function<std::uint32_t()> console_session;  ///< Current physical console session ID or the Windows transition sentinel.
      std::function<std::optional<window_station_t>()> window_station;  ///< Name and visibility of the current process's station.
      std::function<std::optional<desktop_t>()> thread_desktop;  ///< Name and input status of the calling thread's desktop.
    };

    /**
     * @brief Verify the active interactive desktop owned by the current process.
     * @param api The independent session, station and desktop probes.
     * @return Whether this process can use its interactive clipboard.
     */
    bool interactive_session_available(const session_api_t &api);

    /**
     * @brief Synchronous Windows operations injected by clipboard tests.
     */
    struct native_api_t {
      std::function<bool()> session_available;  ///< Verify the current interactive session and desktop.
      std::function<void *()> create_owner;  ///< Create a hidden clipboard owner window.
      std::function<void(void *)> destroy_owner;  ///< Destroy the owner on the creating thread.
      std::function<status_e(void *)> open;  ///< Open the clipboard with an optional owner.
      std::function<bool()> close;  ///< Close a successfully opened clipboard.
      std::function<bool()> has_text;  ///< Test CF_UNICODETEXT availability.
      std::function<void *()> get_text;  ///< Borrow the clipboard's Unicode text memory handle.
      std::function<bool()> empty;  ///< Clear the clipboard and assign the owner.
      std::function<bool(void *)> set_text;  ///< Transfer a memory handle for CF_UNICODETEXT on success.
      std::function<std::size_t(void *)> size;  ///< Query a global memory block's size in bytes.
      std::function<void *(std::size_t)> allocate;  ///< Allocate zero-initialized movable global memory.
      std::function<void(void *)> free;  ///< Free an application-owned global memory block.
      std::function<wchar_t *(void *)> lock;  ///< Get the wide text storage in a global memory block.
      std::function<bool(void *)> unlock;  ///< Release one lock on a global memory block.
    };

    /**
     * @brief Read text through an injected clipboard API using the production validation and lifetime rules.
     * @param api The synchronous clipboard operations.
     * @return The outcome and, on success, the text.
     */
    read_result_t read_text(const native_api_t &api);

    /**
     * @brief Write text through an injected clipboard API using the production validation and lifetime rules.
     * @param api The synchronous clipboard operations.
     * @param text The UTF-8 text to write.
     * @param gate The final permission check and ordering around the commit.
     * @return The outcome of the write.
     */
    status_e write_text(const native_api_t &api, std::string_view text, const write_commit_gate_t &gate);
  }  // namespace detail
}  // namespace platf::clipboard
