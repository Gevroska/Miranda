/**
 * @file tests/unit/platform/windows/test_nonary_gamepad.cpp
 * @brief Verify the driver ABI translation without requiring an installed driver.
 */
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <limits>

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
  const auto report = platf::nonary::input_report(3, state);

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

TEST(NonaryGamepadTest, SelectsExplicitAndAutomaticProfilesUsingTheDriverMask) {
  using lvg::profile;
  const auto xbox_only = lvg::profile_bit(profile::xbox_series);
  const auto switch_only = lvg::profile_bit(profile::switch_pro);
  const auto ds4_only = lvg::profile_bit(profile::dualshock_4);
  const auto ds5_only = lvg::profile_bit(profile::dualsense);
  const auto available = xbox_only | switch_only | ds4_only | ds5_only;

  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_NINTENDO, available), profile::switch_pro);
  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_XBOX, available), profile::xbox_series);
  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_NINTENDO, xbox_only), profile::xbox_series);
  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_XBOX, switch_only), profile::switch_pro);
  EXPECT_EQ(platf::nonary::choose_profile("switch", LI_CTYPE_XBOX, available), profile::switch_pro);
  EXPECT_EQ(platf::nonary::choose_profile("xseries", LI_CTYPE_NINTENDO, available), profile::xbox_series);
  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_PS, available), profile::dualshock_4);
  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_PS, xbox_only | ds5_only), profile::dualsense);
  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_XBOX, available, true), profile::xbox_series);
  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_UNKNOWN, available, true), profile::dualshock_4);
  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_NINTENDO, available, true), profile::switch_pro);
  EXPECT_EQ(platf::nonary::choose_profile("ds5", LI_CTYPE_XBOX, available), profile::dualsense);
  EXPECT_EQ(platf::nonary::choose_profile("ds4", LI_CTYPE_XBOX, ds5_only), std::nullopt);
  EXPECT_EQ(platf::nonary::choose_profile("switch", LI_CTYPE_NINTENDO, xbox_only), std::nullopt);
  EXPECT_EQ(platf::nonary::choose_profile("auto", LI_CTYPE_UNKNOWN, 0), std::nullopt);
}

TEST(NonaryGamepadTest, NormalizesMotionAndBatteryForTheDriver) {
  platf::gamepad_motion_t motion {
    .id = {2, 0},
    .motionType = LI_MOTION_TYPE_GYRO,
    .x = -2.25f,
    .y = 0.125f,
    .z = std::numeric_limits<float>::max(),
  };
  const auto gyro = platf::nonary::motion_report(2, motion);
  ASSERT_TRUE(gyro);
  EXPECT_EQ(gyro->controller_id, 2);
  EXPECT_EQ(gyro->motion_type, static_cast<std::uint8_t>(lvg::motion_kind::gyroscope));
  EXPECT_EQ(gyro->x_milli, -2250);
  EXPECT_EQ(gyro->y_milli, 125);
  EXPECT_EQ(gyro->z_milli, std::numeric_limits<std::int32_t>::max());

  motion.motionType = 0;
  EXPECT_EQ(platf::nonary::motion_report(2, motion), std::nullopt);

  platf::gamepad_battery_t battery {{2, 0}, LI_BATTERY_STATE_FULL, 100};
  const auto full = platf::nonary::battery_report(2, battery);
  EXPECT_EQ(full.controller_id, 2);
  EXPECT_EQ(full.flags, static_cast<std::uint8_t>(lvg::battery_state::full));
  EXPECT_EQ(full.percent, 100);

  battery.state = LI_BATTERY_STATE_NOT_CHARGING;
  battery.percentage = LI_BATTERY_PERCENTAGE_UNKNOWN;
  const auto not_charging = platf::nonary::battery_report(2, battery);
  EXPECT_EQ(not_charging.flags, static_cast<std::uint8_t>(lvg::battery_state::not_charging));
  EXPECT_EQ(not_charging.percent, LI_BATTERY_PERCENTAGE_UNKNOWN);
}

TEST(NonaryGamepadTest, PreservesTheTwoTouchIdentitiesAndCancelsContacts) {
  platf::nonary::touch_contacts_t contacts;
  platf::gamepad_touch_t touch {{5, 0}, LI_TOUCH_EVENT_MOVE, 998, -0.5f, 1.5f, 0.5f};
  EXPECT_FALSE(contacts.active());
  EXPECT_EQ(contacts.update(5, touch), std::nullopt);

  touch.eventType = LI_TOUCH_EVENT_DOWN;
  const auto first = contacts.update(5, touch);
  ASSERT_TRUE(first);
  EXPECT_EQ(first->header.size, sizeof(*first));
  EXPECT_EQ(first->controller_id, 5);
  EXPECT_EQ(first->contact_index, 0);
  EXPECT_EQ(first->x, 0);
  EXPECT_EQ(first->y, 65535);
  EXPECT_EQ(first->pressure, 32768);
  EXPECT_TRUE(contacts.active());

  touch.pointerId = 24;
  const auto second = contacts.update(5, touch);
  ASSERT_TRUE(second);
  EXPECT_EQ(second->contact_index, 1);
  touch.pointerId = 37;
  EXPECT_EQ(contacts.update(5, touch), std::nullopt);

  touch.eventType = LI_TOUCH_EVENT_UP;
  touch.pointerId = 998;
  const auto up = contacts.update(5, touch);
  ASSERT_TRUE(up);
  EXPECT_EQ(up->contact_index, 0);
  EXPECT_EQ(up->event_type, static_cast<std::uint8_t>(lvg::touch_event::up));
  touch.eventType = LI_TOUCH_EVENT_DOWN;
  touch.pointerId = 37;
  const auto replacement = contacts.update(5, touch);
  ASSERT_TRUE(replacement);
  EXPECT_EQ(replacement->contact_index, 0);

  touch.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
  const auto cancel = contacts.update(5, touch);
  ASSERT_TRUE(cancel);
  EXPECT_EQ(cancel->event_type, static_cast<std::uint8_t>(lvg::touch_event::cancel_all));
  EXPECT_FALSE(contacts.active());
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
