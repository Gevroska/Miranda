/**
 * @file tests/unit/test_upnp.cpp
 * @brief Test src/upnp.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <miniupnpc/upnpcommands.h>

// local includes
#include <src/confighttp.h>
#include <src/nvhttp.h>
#include <src/rtsp.h>
#include <src/stream.h>
#include <src/upnp.h>

TEST(UpnpExposureTest, NormalPlanKeepsStreamingAndSeparatelyOptedInAdministration) {
  using ports_t = std::vector<std::pair<int, std::string_view>>;
  ports_t expected {
    {rtsp_stream::RTSP_SETUP_PORT, "TCP"},
    {stream::VIDEO_STREAM_PORT, "UDP"},
    {stream::AUDIO_STREAM_PORT, "UDP"},
    {stream::CONTROL_PORT, "UDP"},
    {nvhttp::PORT_HTTP, "TCP"},
    {nvhttp::PORT_HTTPS, "TCP"},
  };
  const auto streaming = upnp::test::plan(upnp::exposure_e::normal, true, false);
  EXPECT_EQ(streaming.ipv4_ports, expected);
  EXPECT_TRUE(streaming.ipv6_pinholes);
  EXPECT_TRUE(streaming.cleanup_deletes);

  expected.emplace_back(confighttp::PORT_HTTPS, "TCP");
  const auto full = upnp::test::plan(upnp::exposure_e::normal, true, true);
  EXPECT_EQ(full.ipv4_ports, expected);
  EXPECT_TRUE(full.ipv6_pinholes);
  EXPECT_TRUE(full.cleanup_deletes);
}

TEST(UpnpExposureTest, QuarantineSelectsOnlyOptedInWebIpv4AndExpiresItsLease) {
  using ports_t = std::vector<std::pair<int, std::string_view>>;
  const auto administration = upnp::test::plan(upnp::exposure_e::administration_only, true, true);
  EXPECT_EQ(administration.ipv4_ports, (ports_t {{confighttp::PORT_HTTPS, "TCP"}}));
  EXPECT_FALSE(administration.ipv6_pinholes);
  EXPECT_FALSE(administration.cleanup_deletes);

  for (const auto &disabled : {
         upnp::test::plan(upnp::exposure_e::administration_only, true, false),
         upnp::test::plan(upnp::exposure_e::administration_only, false, true),
         upnp::test::plan(upnp::exposure_e::normal, false, true),
       }) {
    EXPECT_TRUE(disabled.ipv4_ports.empty());
    EXPECT_FALSE(disabled.ipv6_pinholes);
    EXPECT_FALSE(disabled.cleanup_deletes);
  }
}

TEST(UpnpExposureTest, QuarantineWritesOnlyAbsentOrRecognizedOwnLeases) {
  using upnp::test::may_write_administration_lease;
  EXPECT_TRUE(may_write_administration_lease(714, false, false));
  EXPECT_TRUE(may_write_administration_lease(UPNPCOMMAND_SUCCESS, true, true));
  EXPECT_FALSE(may_write_administration_lease(UPNPCOMMAND_SUCCESS, false, true));
  EXPECT_FALSE(may_write_administration_lease(UPNPCOMMAND_SUCCESS, true, false));
  EXPECT_FALSE(may_write_administration_lease(606, true, true));
}

TEST(UpnpIsValidIgdTest, RejectsNoIgd) {
  ASSERT_FALSE(upnp::is_valid_igd(upnp::igd_status_e::none));
}

TEST(UpnpIsValidIgdTest, AcceptsConnectedIgd) {
  ASSERT_TRUE(upnp::is_valid_igd(upnp::igd_status_e::connected));
}

#if (MINIUPNPC_API_VERSION >= 18)
TEST(UpnpIsValidIgdTest, AcceptsPrivateIpIgd) {
  // MiniUPnPc 2.2.8+ reports a valid connected IGD with a private IP address as igd_status_e::private_ip.
  ASSERT_TRUE(upnp::is_valid_igd(upnp::igd_status_e::private_ip));
}
#endif

TEST(UpnpIsValidIgdTest, AcceptsDisconnectedIgd) {
  // Regression test for #5462: MiniUPnPc 2.2.8+ reports a valid but disconnected IGD as
  // igd_status_e::disconnected. The old check (status == 1 || status == 2) rejected it, so UPnP port
  // mapping silently failed for routers advertising a valid IGD with NewConnectionStatus=Disconnected.
  ASSERT_TRUE(upnp::is_valid_igd(upnp::igd_status_e::disconnected));
}

TEST(UpnpIsValidIgdTest, RejectsUnknownDevice) {
  ASSERT_FALSE(upnp::is_valid_igd(upnp::igd_status_e::unknown_device));
}

TEST(UpnpIsValidIgdTest, RejectsOutOfRange) {
  ASSERT_FALSE(upnp::is_valid_igd(static_cast<upnp::igd_status_e>(-1)));
  ASSERT_FALSE(upnp::is_valid_igd(static_cast<upnp::igd_status_e>(5)));
  ASSERT_FALSE(upnp::is_valid_igd(static_cast<upnp::igd_status_e>(100)));
}
