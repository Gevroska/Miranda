/**
 * @file src/platform/windows/clipboard.cpp
 * @brief Windows Unicode clipboard implementation.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <utility>

// platform includes
#include <windows.h>
#include <wtsapi32.h>

// local includes
#include "clipboard.h"
#include "src/utility.h"

namespace platf::clipboard {
  namespace {
    static_assert(sizeof(wchar_t) == 2);

    bool object_has_name(HANDLE object, std::wstring_view expected) {
      // The only names checked here are WinSta0 and Default.
      std::array<wchar_t, 8> name {};
      DWORD size = 0;
      return GetUserObjectInformationW(object, UOI_NAME, name.data(), sizeof(name), &size) &&
             size == (expected.size() + 1) * sizeof(wchar_t) &&
             CompareStringOrdinal(name.data(), static_cast<int>(expected.size()), expected.data(), static_cast<int>(expected.size()), TRUE) == CSTR_EQUAL;
    }

    std::optional<std::uint32_t> get_process_session() {
      DWORD session = 0;
      if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) {
        return std::nullopt;
      }
      return session;
    }

    std::optional<bool> query_wts_activity(std::uint32_t session) {
      LPWSTR state_buffer = nullptr;
      DWORD size = 0, state = 0;
      static_assert(sizeof(state) == sizeof(WTS_CONNECTSTATE_CLASS));
      if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSConnectState, &state_buffer, &size)) {
        return std::nullopt;
      }
      const std::unique_ptr<void, decltype(&WTSFreeMemory)> data {state_buffer, WTSFreeMemory};
      if (!data || size != sizeof(state)) {
        return false;
      }
      std::memcpy(&state, data.get(), sizeof(state));
      return state == WTSActive;
    }

    std::optional<detail::window_station_t> query_window_station() {
      const auto station = GetProcessWindowStation();
      USEROBJECTFLAGS flags {};
      if (!station || !GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), nullptr)) {
        return std::nullopt;
      }
      return detail::window_station_t {object_has_name(station, L"WinSta0"), (flags.dwFlags & WSF_VISIBLE) != 0};
    }

    std::optional<detail::desktop_t> query_thread_desktop() {
      // WinSta0 shares a clipboard across desktops. Require the Default desktop to be receiving input.
      const auto desktop = GetThreadDesktop(GetCurrentThreadId());
      BOOL receives_input = FALSE;
      if (!desktop || !GetUserObjectInformationW(desktop, UOI_IO, &receives_input, sizeof(receives_input), nullptr)) {
        return std::nullopt;
      }
      return detail::desktop_t {object_has_name(desktop, L"Default"), receives_input != FALSE};
    }

    const detail::session_api_t session_api {
      .process_session = get_process_session,
      .wts_active = query_wts_activity,
      .console_session = WTSGetActiveConsoleSessionId,
      .window_station = query_window_station,
      .thread_desktop = query_thread_desktop,
    };

    bool interactive_session_available() {
      return detail::interactive_session_available(session_api);
    }

    status_e open_clipboard(void *owner) {
      SetLastError(ERROR_SUCCESS);
      if (OpenClipboard(static_cast<HWND>(owner))) {
        return status_e::ok;
      }
      const auto error = GetLastError();
      if (!interactive_session_available()) {
        return status_e::unavailable;
      }
      // A clipboard opened with a null HWND can have no open-window handle to inspect.
      if (error == ERROR_ACCESS_DENIED || error == ERROR_BUSY || GetOpenClipboardWindow()) {
        return status_e::busy;
      }
      return status_e::os_error;
    }

    const detail::native_api_t native_api {
      .session_available = interactive_session_available,
      .create_owner = []() -> void * {
        return CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
      },
      .destroy_owner = [](void *owner) {
        DestroyWindow(static_cast<HWND>(owner));
      },
      .open = open_clipboard,
      .close = []() {
        return CloseClipboard() != FALSE;
      },
      .has_text = []() {
        return IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE;
      },
      .get_text = []() {
        return GetClipboardData(CF_UNICODETEXT);
      },
      .empty = []() {
        return EmptyClipboard() != FALSE;
      },
      .set_text = [](void *memory) {
        return SetClipboardData(CF_UNICODETEXT, static_cast<HGLOBAL>(memory)) != nullptr;
      },
      .size = [](void *memory) {
        return GlobalSize(static_cast<HGLOBAL>(memory));
      },
      .allocate = [](std::size_t size) {
        return GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
      },
      .free = [](void *memory) {
        GlobalFree(static_cast<HGLOBAL>(memory));
      },
      .lock = [](void *memory) {
        return static_cast<wchar_t *>(GlobalLock(static_cast<HGLOBAL>(memory)));
      },
      .unlock = [](void *memory) {
        SetLastError(ERROR_SUCCESS);
        return GlobalUnlock(static_cast<HGLOBAL>(memory)) || GetLastError() == ERROR_SUCCESS;
      },
    };

    std::expected<std::wstring, status_e> encode_text(std::string_view text) {
      if (text.size() > max_utf8_bytes) {
        return std::unexpected {status_e::too_large};
      }
      if (text.contains('\0')) {
        return std::unexpected {status_e::invalid_text};
      }
      if (text.empty()) {
        return std::wstring {};
      }

      const auto count = static_cast<int>(text.size());
      const auto size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), count, nullptr, 0);
      if (size == 0) {
        return std::unexpected {GetLastError() == ERROR_NO_UNICODE_TRANSLATION ? status_e::invalid_text : status_e::os_error};
      }
      std::wstring wide(size, L'\0');
      if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), count, wide.data(), size) != size) {
        return std::unexpected {status_e::os_error};
      }
      return wide;
    }

    read_result_t decode_text(const wchar_t *wide, std::size_t bytes) {
      // Every valid UTF-16 code unit consumes at least one UTF-8 byte. Never scan an unbounded block.
      const std::wstring_view bounded {wide, std::min(bytes / sizeof(wchar_t), max_utf8_bytes + 1)};
      const auto length = bounded.find(L'\0');
      if (length == std::wstring_view::npos) {
        return {bounded.size() > max_utf8_bytes ? status_e::too_large : status_e::malformed_text, {}};
      }
      if (length == 0) {
        return {status_e::ok, {}};
      }

      const auto count = static_cast<int>(length);
      const auto size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, count, nullptr, 0, nullptr, nullptr);
      if (size == 0) {
        return {GetLastError() == ERROR_NO_UNICODE_TRANSLATION ? status_e::malformed_text : status_e::os_error, {}};
      }
      if (static_cast<std::size_t>(size) > max_utf8_bytes) {
        return {status_e::too_large, {}};
      }
      std::string text(size, '\0');
      if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, count, text.data(), size, nullptr, nullptr) != size) {
        return {status_e::os_error, {}};
      }
      return {status_e::ok, std::move(text)};
    }

    read_result_t read_open_clipboard(const detail::native_api_t &api) {
      if (!api.has_text()) {
        return {status_e::no_text, {}};
      }
      const auto memory = api.get_text();
      if (!memory) {
        return {status_e::os_error, {}};
      }
      const auto size = api.size(memory);
      if (size < sizeof(wchar_t)) {
        return {status_e::malformed_text, {}};
      }
      const auto wide = api.lock(memory);
      if (!wide) {
        return {status_e::os_error, {}};
      }
      auto unlock = util::fail_guard([&]() {
        api.unlock(memory);
      });
      auto result = decode_text(wide, size);
      unlock.disable();
      if (!api.unlock(memory)) {
        return {status_e::os_error, {}};
      }
      return result;
    }
  }  // namespace

  bool detail::interactive_session_available(const session_api_t &api) {
    const auto session = api.process_session();
    if (!session || *session == 0 || *session == std::numeric_limits<std::uint32_t>::max()) {
      return false;
    }
    const auto active = api.wts_active(*session);
    if (active == false) {
      return false;
    }
    const auto station = api.window_station();
    if (!station || !station->is_winsta0 || !station->visible) {
      return false;
    }
    const auto desktop = api.thread_desktop();
    if (!desktop || !desktop->is_default || !desktop->receives_input) {
      return false;
    }

    // An active WTS session can be remote. When WTS is unavailable (for example, TermService is
    // stopped), only the process already in the attached physical console session can proceed.
    return active.has_value() || api.console_session() == *session;
  }

  read_result_t detail::read_text(const native_api_t &api) {
    if (!api.session_available()) {
      return {status_e::unavailable, {}};
    }
    const auto open_status = api.open(nullptr);
    if (open_status != status_e::ok) {
      return {open_status, {}};
    }
    auto close = util::fail_guard([&]() {
      api.close();
    });
    auto result = read_open_clipboard(api);
    close.disable();
    if (!api.close()) {
      return {status_e::os_error, {}};
    }
    if (!api.session_available()) {
      return {status_e::unavailable, {}};
    }
    return result;
  }

  status_e detail::write_text(const native_api_t &api, std::string_view text, const write_commit_gate_t &gate) {
    const auto wide = encode_text(text);
    if (!wide) {
      return wide.error();
    }
    if (!gate) {
      return status_e::denied;
    }
    if (!api.session_available()) {
      return status_e::unavailable;
    }
    const auto size = (wide->size() + 1) * sizeof(wchar_t);
    const auto memory = api.allocate(size);
    if (!memory) {
      return status_e::os_error;
    }
    auto free = util::fail_guard([&]() {
      api.free(memory);
    });
    const auto storage = api.lock(memory);
    if (!storage) {
      return status_e::os_error;
    }
    std::memcpy(storage, wide->c_str(), size);
    if (!api.unlock(memory)) {
      return status_e::os_error;
    }

    const auto owner = api.create_owner();
    if (!owner) {
      return status_e::os_error;
    }
    const auto destroy = util::fail_guard([&]() {
      api.destroy_owner(owner);
    });
    const auto open_status = api.open(owner);
    if (open_status != status_e::ok) {
      return open_status;
    }
    auto close = util::fail_guard([&]() {
      api.close();
    });
    auto status = status_e::denied;
    gate([&]() {
      if (status != status_e::denied) {
        return;
      }
      if (!api.session_available()) {
        status = status_e::unavailable;
        return;
      }
      status = status_e::os_error;
      if (api.empty() && api.set_text(memory)) {
        free.disable();  // Windows owns the handle from this point.
        status = status_e::ok;
      }
      close.disable();
      if (!api.close()) {
        status = status_e::os_error;
      }
    });
    return status;
  }

  read_result_t read_text() {
    return detail::read_text(native_api);
  }

  status_e write_text(std::string_view text, const write_commit_gate_t &gate) {
    return detail::write_text(native_api, text, gate);
  }
}  // namespace platf::clipboard
