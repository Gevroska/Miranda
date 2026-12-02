/**
 * @file tests/unit/test_stream.cpp
 * @brief Test src/stream.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// local includes
#include <src/input_only_bootstrap.h>
#include <src/network.h>
#include <src/rtsp.h>
#include <src/stream.h>

namespace stream {
  std::vector<uint8_t> concat_and_insert(uint64_t insert_size, uint64_t slice_size, const std::string_view &data1, const std::string_view &data2);
  std::optional<std::pair<std::uint16_t, std::string_view>> parse_control_packet(const ENetPacket &packet);
}  // namespace stream

namespace stream::session {
  extern std::atomic_uint running_sessions;
}

TEST(ConcatAndInsertTests, ConcatNoInsertionTest) {
  std::array<char, 2> b1 = {'a', 'b'};
  std::array<char, 3> b2 = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(0, 2, std::string_view {b1.data(), b1.size()}, std::string_view {b2.data(), b2.size()});
  auto expected = std::vector<uint8_t> {'a', 'b', 'c', 'd', 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ConcatAndInsertTests, ConcatLargeStrideTest) {
  std::array<char, 2> b1 = {'a', 'b'};
  std::array<char, 3> b2 = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(1, b1.size() + b2.size() + 1, std::string_view {b1.data(), b1.size()}, std::string_view {b2.data(), b2.size()});
  auto expected = std::vector<uint8_t> {0, 'a', 'b', 'c', 'd', 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ConcatAndInsertTests, ConcatSmallStrideTest) {
  std::array<char, 2> b1 = {'a', 'b'};
  std::array<char, 3> b2 = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(1, 1, std::string_view {b1.data(), b1.size()}, std::string_view {b2.data(), b2.size()});
  auto expected = std::vector<uint8_t> {0, 'a', 0, 'b', 0, 'c', 0, 'd', 0, 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ControlPacketTests, RejectsZeroLengthPacket) {
  net::packet_t packet {enet_packet_create(nullptr, 0, 0)};

  ASSERT_NE(packet, nullptr);
  EXPECT_EQ(packet->data, nullptr);
  EXPECT_EQ(stream::parse_control_packet(*packet), std::nullopt);
}

TEST(ControlPacketTests, RejectsOneBytePacket) {
  const std::uint8_t data {0x06};
  net::packet_t packet {enet_packet_create(&data, sizeof(data), 0)};

  ASSERT_NE(packet, nullptr);
  EXPECT_EQ(stream::parse_control_packet(*packet), std::nullopt);
}

TEST(ControlPacketTests, AcceptsTypeWithoutPayload) {
  const std::array<std::uint8_t, 2> data {0x06, 0x02};
  net::packet_t packet {enet_packet_create(data.data(), data.size(), 0)};

  ASSERT_NE(packet, nullptr);
  auto message = stream::parse_control_packet(*packet);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, 0x0206);
  EXPECT_TRUE(message->second.empty());
}

TEST(ControlPacketTests, AcceptsTypeAndPayload) {
  const std::array<std::uint8_t, 5> data {0x06, 0x02, 'a', 'b', 'c'};
  net::packet_t packet {enet_packet_create(data.data(), data.size(), 0)};

  ASSERT_NE(packet, nullptr);
  auto message = stream::parse_control_packet(*packet);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, 0x0206);
  EXPECT_EQ(message->second, "abc");
}

/**
 * @brief Stream allocation retains authenticated pairing metadata independently of protocol uniqueid.
 */
TEST(StreamSessionIdentityTests, AllocationRetainsAuthenticatedUuidAndCertificate) {
  rtsp_stream::launch_session_t launch_session {};
  launch_session.id = 42;
  launch_session.gcm_key.resize(16);
  launch_session.iv.resize(16);
  launch_session.client_uuid = "authenticated-pairing-uuid";
  launch_session.client_cert = "authenticated-paired-certificate";
  launch_session.unique_id = "forged-protocol-client";
  stream::config_t config {};

  const auto session = stream::session::alloc(config, launch_session);

  ASSERT_NE(session, nullptr);
  EXPECT_EQ(stream::session::client_uuid(*session), launch_session.client_uuid);
  EXPECT_EQ(stream::session::client_cert(*session), launch_session.client_cert);
  EXPECT_NE(stream::session::client_uuid(*session), launch_session.unique_id);
  EXPECT_EQ(stream::session::launch_id(*session), 42U);
  EXPECT_FALSE(stream::session::source(*session));
  EXPECT_FALSE(stream::session::source_pin(*session));
}

TEST(InputOnlyBootstrapTest, AcceptsStandardTransportAndLimitsParityToItsRepresentableRange) {
  EXPECT_TRUE(stream::valid_input_only_transport(1392, 2, false));
  EXPECT_TRUE(stream::valid_input_only_transport(1392, 2, true));
  EXPECT_TRUE(stream::valid_input_only_transport(200, 12, true));
  EXPECT_FALSE(stream::valid_input_only_transport(1392, 3, true));
  EXPECT_FALSE(stream::valid_input_only_transport(200, 13, true));
  EXPECT_FALSE(stream::valid_input_only_transport(1392, -1, false));
  EXPECT_FALSE(stream::valid_input_only_transport(1392, 255, false));
}

TEST(InputOnlyBootstrapTest, AccountsForRtpAndEncryptionOverheadInTheDatagramLimit) {
  EXPECT_FALSE(stream::valid_input_only_transport(199, 0, false));
  EXPECT_TRUE(stream::valid_input_only_transport(65'491, 0, false));
  EXPECT_FALSE(stream::valid_input_only_transport(65'492, 0, false));
  EXPECT_TRUE(stream::valid_input_only_transport(65'459, 0, true));
  EXPECT_FALSE(stream::valid_input_only_transport(65'460, 0, true));
}

TEST(InputOnlyBootstrapTest, DecodesOneBlackSdrFrameWithoutReferenceFrames) {
  const auto *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
  ASSERT_NE(codec, nullptr);
  const auto free_context = [](AVCodecContext *context) {
    avcodec_free_context(&context);
  };
  const auto free_packet = [](AVPacket *packet) {
    av_packet_free(&packet);
  };
  const auto free_frame = [](AVFrame *frame) {
    av_frame_free(&frame);
  };
  const std::unique_ptr<AVCodecContext, decltype(free_context)> context {avcodec_alloc_context3(codec), free_context};
  const std::unique_ptr<AVPacket, decltype(free_packet)> packet {av_packet_alloc(), free_packet};
  const std::unique_ptr<AVFrame, decltype(free_frame)> frame {av_frame_alloc(), free_frame};
  ASSERT_TRUE(context);
  ASSERT_TRUE(packet);
  ASSERT_TRUE(frame);
  ASSERT_EQ(avcodec_open2(context.get(), codec, nullptr), 0);
  ASSERT_EQ(av_new_packet(packet.get(), stream::input_only_bootstrap.size()), 0);
  std::memcpy(packet->data, stream::input_only_bootstrap.data(), stream::input_only_bootstrap.size());
  ASSERT_EQ(avcodec_send_packet(context.get(), packet.get()), 0);
  ASSERT_EQ(avcodec_send_packet(context.get(), nullptr), 0);
  ASSERT_EQ(avcodec_receive_frame(context.get(), frame.get()), 0);
  EXPECT_TRUE(frame->flags & AV_FRAME_FLAG_KEY);
  EXPECT_EQ(frame->width, 640);
  EXPECT_EQ(frame->height, 360);
  EXPECT_EQ(frame->format, AV_PIX_FMT_YUV420P);
  EXPECT_EQ(frame->color_range, AVCOL_RANGE_MPEG);
  EXPECT_EQ(frame->colorspace, AVCOL_SPC_BT709);
  for (int plane = 0; plane < 3; ++plane) {
    const auto scale = plane == 0 ? 1 : 2;
    const auto expected = plane == 0 ? 16 : 128;
    for (int row = 0; row < frame->height / scale; ++row) {
      const auto *pixels = frame->data[plane] + row * frame->linesize[plane];
      EXPECT_TRUE(std::all_of(pixels, pixels + frame->width / scale, [expected](auto pixel) {
        return pixel == expected;
      }));
    }
  }
  EXPECT_EQ(avcodec_receive_frame(context.get(), frame.get()), AVERROR_EOF);
}

TEST(StreamSessionIdentityTests, PartialStartUnwindIsIdempotentAndDoesNotConsumeRunningSessionCount) {
  rtsp_stream::launch_session_t launch {};
  launch.gcm_key.resize(16);
  launch.iv.resize(16);
  stream::config_t config {};
  const auto session = stream::session::alloc(config, launch);
  const auto before = stream::session::running_sessions.load();
  EXPECT_NO_THROW(stream::session::abort_start(*session));
  EXPECT_NO_THROW(stream::session::abort_start(*session));
  EXPECT_EQ(stream::session::running_sessions.load(), before);
}

TEST(StreamSessionIdentityTests, ActualPartialStartFaultsDrainRegisteredControlAndStartedWorkerExactlyOnce) {
  for (const auto boundary : {stream::test_support::start_fault_e::control_registered, stream::test_support::start_fault_e::first_worker_started}) {
    stream::test_support::set_start_fault(boundary);
    rtsp_stream::launch_session_t launch {};
    launch.gcm_key.resize(16);
    launch.iv.resize(16);
    stream::config_t config {};
    const auto session = stream::session::alloc(config, launch);
    const auto before = stream::session::running_sessions.load();
    EXPECT_THROW(stream::session::start(*session, "127.0.0.1"), std::runtime_error);
    EXPECT_NO_THROW(stream::session::abort_start(*session));
    EXPECT_NO_THROW(stream::session::abort_start(*session));
    const auto observed = stream::test_support::start_fault_observation();
    EXPECT_EQ(observed[0], 0U);
    EXPECT_EQ(observed[1], boundary == stream::test_support::start_fault_e::first_worker_started ? 1U : 0U);
    EXPECT_EQ(observed[2], observed[1]);
    EXPECT_EQ(stream::session::running_sessions.load(), before);
    stream::test_support::set_start_fault(std::nullopt);
  }
}
