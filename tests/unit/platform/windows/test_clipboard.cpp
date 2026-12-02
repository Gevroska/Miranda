/**
 * @file tests/unit/platform/windows/test_clipboard.cpp
 * @brief Tests for Windows clipboard text validation and native resource ownership.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <cstdint>
  #include <limits>
  #include <optional>
  #include <stdexcept>
  #include <string>
  #include <string_view>
  #include <vector>

  // local includes
  #include "src/platform/windows/clipboard.h"

namespace {
  using namespace std::literals;
  using namespace platf::clipboard;

  constexpr auto multilingual_utf8 = "caf\xC3\xA9\r\n\xE6\xBC\xA2\n\xF0\x9F\x98\x80\rtext"sv;
  constexpr auto multilingual_utf16 = L"caf\u00E9\r\n\u6F22\n\U0001F600\rtext"sv;

  struct ClipboardSessionTest: lizardbyte::common::testing::BaseTest {
    static constexpr std::uint32_t process_session_id = 7;
    static constexpr std::uint32_t other_session_id = 3;
    static constexpr auto transition_id = std::numeric_limits<std::uint32_t>::max();

    std::optional<std::uint32_t> process_session = process_session_id;
    std::optional<bool> active = true;
    std::uint32_t console_session = other_session_id;
    std::optional<detail::window_station_t> station = detail::window_station_t {true, true};
    std::optional<detail::desktop_t> desktop = detail::desktop_t {true, true};
    int wts_queries = 0;
    int console_queries = 0;

    const detail::session_api_t api {
      .process_session = [&]() {
        return process_session;
      },
      .wts_active = [&](std::uint32_t session) {
        EXPECT_EQ(session, process_session);
        ++wts_queries;
        return active;
      },
      .console_session = [&]() {
        ++console_queries;
        return console_session;
      },
      .window_station = [&]() {
        return station;
      },
      .thread_desktop = [&]() {
        return desktop;
      },
    };

    bool available() const {
      return detail::interactive_session_available(api);
    }
  };

  struct ClipboardTest: lizardbyte::common::testing::BaseTest {
    enum class failure_e {
      none,
      owner,
      allocate,
      lock,
      unlock,
      get_text,
      empty,
      set_text,
      close
    };

    std::vector<std::string_view> calls;
    std::wstring storage {L'\0'};
    std::optional<std::size_t> reported_size;
    status_e open_result = status_e::ok;
    failure_e failure = failure_e::none;
    bool has_text = true;
    int session_probes = 0;
    int unavailable_from_probe = 0;
    int owner_handle = 0;
    int memory_handle = 0;

    const write_commit_gate_t gate = [&](const auto &commit) {
      calls.push_back("gate enter");
      commit();
      calls.push_back("gate exit");
    };

    const detail::native_api_t api {
      .session_available = [&]() {
        calls.push_back("session");
        ++session_probes;
        return unavailable_from_probe == 0 || session_probes < unavailable_from_probe;
      },
      .create_owner = [&]() -> void * {
        calls.push_back("owner");
        return failure == failure_e::owner ? nullptr : &owner_handle;
      },
      .destroy_owner = [&](void *owner) {
        EXPECT_EQ(owner, &owner_handle);
        calls.push_back("destroy");
      },
      .open = [&](void *owner) {
        EXPECT_TRUE(owner == nullptr || owner == &owner_handle);
        calls.push_back(owner ? "open with owner" : "open for read");
        return open_result;
      },
      .close = [&]() {
        calls.push_back("close");
        return failure != failure_e::close;
      },
      .has_text = [&]() {
        calls.push_back("format");
        return has_text;
      },
      .get_text = [&]() -> void * {
        calls.push_back("get");
        return failure == failure_e::get_text ? nullptr : &memory_handle;
      },
      .empty = [&]() {
        calls.push_back("empty");
        return failure != failure_e::empty;
      },
      .set_text = [&](void *memory) {
        EXPECT_EQ(memory, &memory_handle);
        calls.push_back("set");
        return failure != failure_e::set_text;
      },
      .size = [&](void *memory) {
        EXPECT_EQ(memory, &memory_handle);
        calls.push_back("size");
        return reported_size.value_or(storage.size() * sizeof(wchar_t));
      },
      .allocate = [&](std::size_t size) -> void * {
        calls.push_back("allocate");
        EXPECT_EQ(size % sizeof(wchar_t), 0);
        storage.assign(size / sizeof(wchar_t), L'X');
        return failure == failure_e::allocate ? nullptr : &memory_handle;
      },
      .free = [&](void *memory) {
        EXPECT_EQ(memory, &memory_handle);
        calls.push_back("free");
      },
      .lock = [&](void *memory) {
        EXPECT_EQ(memory, &memory_handle);
        calls.push_back("lock");
        return failure == failure_e::lock ? nullptr : storage.data();
      },
      .unlock = [&](void *memory) {
        EXPECT_EQ(memory, &memory_handle);
        calls.push_back("unlock");
        return failure != failure_e::unlock;
      },
    };

    void set_read_text(std::wstring_view wide) {
      storage.assign(wide);
      storage.push_back(L'\0');
    }

    read_result_t read() {
      calls.clear();
      session_probes = 0;
      return detail::read_text(api);
    }

    status_e write(std::string_view text) {
      calls.clear();
      session_probes = 0;
      return detail::write_text(api, text, gate);
    }
  };
}  // namespace

TEST_F(ClipboardSessionTest, UsesMatchingPhysicalConsoleWhenWtsIsUnavailable) {
  active = std::nullopt;
  console_session = process_session_id;
  EXPECT_TRUE(available());
  EXPECT_EQ(wts_queries, 1);
  EXPECT_EQ(console_queries, 1);
}

TEST_F(ClipboardSessionTest, RejectsKnownInactiveSessionDespiteMatchingPhysicalConsole) {
  active = false;
  console_session = process_session_id;
  EXPECT_FALSE(available());
  EXPECT_EQ(wts_queries, 1);
  EXPECT_EQ(console_queries, 0);
}

TEST_F(ClipboardSessionTest, AllowsActiveNonConsoleSession) {
  EXPECT_TRUE(available());
  EXPECT_EQ(wts_queries, 1);
  EXPECT_EQ(console_queries, 0);
}

TEST_F(ClipboardSessionTest, RejectsForeignMissingOrTransitioningConsoleWhenWtsIsUnavailable) {
  active = std::nullopt;
  for (const auto id : {other_session_id, std::uint32_t {0}, transition_id}) {
    console_session = id;
    EXPECT_FALSE(available());
  }
  EXPECT_EQ(console_queries, 3);
}

TEST_F(ClipboardSessionTest, RejectsSessionZeroOrUnverifiedProcessSession) {
  process_session = std::nullopt;
  EXPECT_FALSE(available());
  process_session = 0;
  console_session = 0;
  EXPECT_FALSE(available());
  process_session = transition_id;
  console_session = transition_id;
  EXPECT_FALSE(available());
  EXPECT_EQ(wts_queries, 0);
  EXPECT_EQ(console_queries, 0);
}

TEST_F(ClipboardSessionTest, RequiresKnownVisibleWinSta0EvenOnMatchingConsole) {
  active = std::nullopt;
  console_session = process_session_id;
  station = std::nullopt;
  EXPECT_FALSE(available());
  station = detail::window_station_t {false, true};
  EXPECT_FALSE(available());
  station = detail::window_station_t {true, false};
  EXPECT_FALSE(available());
}

TEST_F(ClipboardSessionTest, RequiresKnownDefaultInputDesktopForWtsAndConsoleFallback) {
  console_session = process_session_id;
  for (const std::optional<bool> activity : {std::optional<bool> {true}, std::optional<bool> {}}) {
    active = activity;
    desktop = std::nullopt;
    EXPECT_FALSE(available());
    desktop = detail::desktop_t {false, true};
    EXPECT_FALSE(available());
    desktop = detail::desktop_t {true, false};
    EXPECT_FALSE(available());
  }
}

TEST_F(ClipboardTest, PreservesUnicodeSupplementaryCharactersAndLineEndings) {
  ASSERT_EQ(write(multilingual_utf8), status_e::ok);
  ASSERT_EQ(storage.size(), multilingual_utf16.size() + 1);
  EXPECT_EQ(storage.back(), L'\0');
  EXPECT_EQ(std::wstring_view(storage).substr(0, storage.size() - 1), multilingual_utf16);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "owner", "open with owner", "gate enter", "session", "empty", "set", "close", "gate exit", "destroy"}));

  auto result = read();
  EXPECT_EQ(result.status, status_e::ok);
  EXPECT_EQ(result.text, multilingual_utf8);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "open for read", "format", "get", "size", "lock", "unlock", "close", "session"}));
}

TEST_F(ClipboardTest, ValidEmptyTextIsDistinctFromAbsentText) {
  ASSERT_EQ(write({}), status_e::ok);
  EXPECT_EQ(storage, std::wstring(1, L'\0'));
  const auto empty_result = read();
  EXPECT_EQ(empty_result.status, status_e::ok);
  EXPECT_TRUE(empty_result.text.empty());

  has_text = false;
  const auto absent = read();
  EXPECT_EQ(absent.status, status_e::no_text);
  EXPECT_TRUE(absent.text.empty());
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "open for read", "format", "close", "session"}));
}

TEST_F(ClipboardTest, RejectsInvalidUtf8AndNulBeforeNativeOperations) {
  for (const auto text : {"A\0B"sv, "\xC0\x80"sv, "\xED\xA0\x80"sv, "\xF4\x90\x80\x80"sv, "\xE2\x82"sv, "\x80"sv}) {
    EXPECT_EQ(write(text), status_e::invalid_text);
    EXPECT_TRUE(calls.empty());
  }
}

TEST_F(ClipboardTest, EnforcesExactUtf8ByteLimitInBothDirections) {
  const std::string max_ascii(max_utf8_bytes, 'a');
  EXPECT_EQ(write(max_ascii), status_e::ok);
  const auto ascii_result = read();
  EXPECT_EQ(ascii_result.status, status_e::ok);
  EXPECT_EQ(ascii_result.text, max_ascii);

  EXPECT_EQ(write(std::string(max_utf8_bytes + 1, 'a')), status_e::too_large);
  EXPECT_TRUE(calls.empty());

  auto wide = std::wstring(max_utf8_bytes / 2, L'\u00E9');
  set_read_text(wide);
  const auto result = read();
  EXPECT_EQ(result.status, status_e::ok);
  EXPECT_EQ(result.text.size(), max_utf8_bytes);
  wide.push_back(L'\u00E9');
  set_read_text(wide);
  EXPECT_EQ(read().status, status_e::too_large);

  set_read_text(std::wstring(max_utf8_bytes + 1, L'a'));
  EXPECT_EQ(read().status, status_e::too_large);
}

TEST_F(ClipboardTest, RequiresCompleteTerminatorWithinTheReportedGlobalMemory) {
  storage = L"a\0ignored"s;
  reported_size = sizeof(wchar_t) + 1;
  const auto truncated = read();
  EXPECT_EQ(truncated.status, status_e::malformed_text);
  EXPECT_TRUE(truncated.text.empty());
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "open for read", "format", "get", "size", "lock", "unlock", "close", "session"}));

  reported_size = 1;
  EXPECT_EQ(read().status, status_e::malformed_text);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "open for read", "format", "get", "size", "close", "session"}));

  reported_size.reset();
  const auto result = read();
  EXPECT_EQ(result.status, status_e::ok);
  EXPECT_EQ(result.text, "a");
}

TEST_F(ClipboardTest, ReportsInvalidUtf16AndReleasesBorrowedMemoryBeforeClose) {
  for (const auto unit : {0xD800, 0xDC00}) {
    storage = {static_cast<wchar_t>(unit), L'\0'};
    const auto result = read();
    EXPECT_EQ(result.status, status_e::malformed_text);
    EXPECT_TRUE(result.text.empty());
    EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "open for read", "format", "get", "size", "lock", "unlock", "close", "session"}));
  }
}

TEST_F(ClipboardTest, UnavailableSessionPreventsClipboardAcquisition) {
  unavailable_from_probe = 1;
  EXPECT_EQ(read().status, status_e::unavailable);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session"}));
  EXPECT_EQ(write("text"), status_e::unavailable);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session"}));
}

TEST_F(ClipboardTest, SessionTransitionDiscardsReadAndStopsWriteBeforeEmpty) {
  unavailable_from_probe = 2;
  set_read_text(L"local text");
  const auto result = read();
  EXPECT_EQ(result.status, status_e::unavailable);
  EXPECT_TRUE(result.text.empty());

  EXPECT_EQ(write("new text"), status_e::unavailable);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "owner", "open with owner", "gate enter", "session", "gate exit", "close", "destroy", "free"}));
}

TEST_F(ClipboardTest, OpenFailurePreservesStatusAndOnlyCleansPreviouslyAcquiredResources) {
  for (const auto status : {status_e::busy, status_e::unavailable, status_e::os_error}) {
    open_result = status;
    EXPECT_EQ(read().status, status);
    EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "open for read"}));
    EXPECT_EQ(write("text"), status);
    EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "owner", "open with owner", "destroy", "free"}));
  }
}

TEST_F(ClipboardTest, ReportsReadFailuresAndClosesOnEachPath) {
  for (const auto stage : {failure_e::get_text, failure_e::lock, failure_e::unlock, failure_e::close}) {
    failure = stage;
    const auto result = read();
    EXPECT_EQ(result.status, status_e::os_error);
    EXPECT_TRUE(result.text.empty());
    if (stage == failure_e::close) {
      EXPECT_EQ(calls.back(), "close");
    } else {
      EXPECT_EQ(calls.at(calls.size() - 2), "close");
    }
  }
}

TEST_F(ClipboardTest, PreparationFailuresLeaveClipboardUntouched) {
  failure = failure_e::allocate;
  EXPECT_EQ(write("text"), status_e::os_error);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate"}));

  failure = failure_e::lock;
  EXPECT_EQ(write("text"), status_e::os_error);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "free"}));

  failure = failure_e::unlock;
  EXPECT_EQ(write("text"), status_e::os_error);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "free"}));

  failure = failure_e::owner;
  EXPECT_EQ(write("text"), status_e::os_error);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "owner", "free"}));
}

TEST_F(ClipboardTest, AbsentAndDecliningGatesDoNotEmptyClipboard) {
  EXPECT_EQ(detail::write_text(api, "text", {}), status_e::denied);
  EXPECT_TRUE(calls.empty());

  EXPECT_EQ(detail::write_text(api, "text", [&](const auto &) {
              calls.push_back("decline");
            }),
            status_e::denied);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "owner", "open with owner", "decline", "close", "destroy", "free"}));
}

TEST_F(ClipboardTest, CallsCommitAtMostOnceAndPreservesNativeFailure) {
  failure = failure_e::empty;
  EXPECT_EQ(detail::write_text(api, "text", [&](const auto &commit) {
              commit();
              commit();
            }),
            status_e::os_error);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "owner", "open with owner", "session", "empty", "close", "destroy", "free"}));
}

TEST_F(ClipboardTest, FreesUntransferredMemoryWhenNativeSetFails) {
  failure = failure_e::set_text;
  EXPECT_EQ(write("text"), status_e::os_error);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "owner", "open with owner", "gate enter", "session", "empty", "set", "close", "gate exit", "destroy", "free"}));
}

TEST_F(ClipboardTest, NeverFreesTransferredMemoryEvenIfCloseFails) {
  failure = failure_e::close;
  EXPECT_EQ(write("text"), status_e::os_error);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "owner", "open with owner", "gate enter", "session", "empty", "set", "close", "gate exit", "destroy"}));
}

TEST_F(ClipboardTest, UnwindingGateClosesClipboardBeforeDestroyingOwnerAndFreeingMemory) {
  EXPECT_THROW(detail::write_text(api, "text", [](const auto &) {
                 throw std::runtime_error("gate failure");
               }),
               std::runtime_error);
  EXPECT_EQ(calls, (std::vector<std::string_view> {"session", "allocate", "lock", "unlock", "owner", "open with owner", "close", "destroy", "free"}));
}
#endif
