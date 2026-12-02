/**
 * @file tests/unit/platform/windows/test_nonary_gamepad.cpp
 * @brief Verify the driver ABI translation without requiring an installed driver.
 */
#include "../../../tests_common.h"

#ifdef _WIN32
  // local includes
  #include "src/platform/windows/nonary_gamepad.h"

TEST(NonaryGamepadTest, PreservesAxesAndTriggersAndMasksUnrelatedButtons) {
  const platf::gamepad_state_t state {
    .buttonFlags = platf::DPAD_UP | platf::A | platf::PADDLE2 | platf::TOUCHPAD_BUTTON | platf::MISC_BUTTON | 0x80000000u,
    .lt = 0,
    .rt = 255,
    .lsX = -32768,
    .lsY = 32767,
    .rsX = 217,
    .rsY = -14113,
  };
  const auto report = platf::nonary::xbox_series_report(3, state);

  EXPECT_EQ(report.header.size, sizeof(report));
  EXPECT_EQ(report.header.version, lvg::k_protocol_version);
  EXPECT_EQ(report.header.reserved, 0);
  EXPECT_EQ(report.controller_id, 3);
  EXPECT_EQ(report.buttons, lvg::dpad_up | lvg::south | lvg::touchpad | lvg::misc);
  EXPECT_EQ(report.left_x, state.lsX);
  EXPECT_EQ(report.left_y, state.lsY);
  EXPECT_EQ(report.right_x, state.rsX);
  EXPECT_EQ(report.right_y, state.rsY);
  EXPECT_EQ(report.left_trigger, state.lt);
  EXPECT_EQ(report.right_trigger, state.rt);
  EXPECT_EQ(report.reserved, 0);
}

TEST(NonaryGamepadTest, RetriesARemovedControllerOnlyAfterTheRetryInterval) {
  using namespace std::chrono_literals;
  platf::nonary::removal_recovery_t recovery;
  const auto start = platf::nonary::removal_recovery_t::clock_t::time_point {};
  int attempts = 0;
  const auto recreate = [&] {
    return ++attempts == 2;
  };

  EXPECT_TRUE(recovery.ready(start, recreate));
  EXPECT_EQ(attempts, 0);
  recovery.child_removed();
  EXPECT_FALSE(recovery.ready(start, recreate));
  EXPECT_FALSE(recovery.ready(start + 99ms, recreate));
  EXPECT_EQ(attempts, 1);
  EXPECT_TRUE(recovery.ready(start + 100ms, recreate));
  EXPECT_EQ(attempts, 2);
  EXPECT_TRUE(recovery.ready(start + 200ms, recreate));
  EXPECT_EQ(attempts, 2);
}
#endif
