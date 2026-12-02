/**
 * @file src/stream.h
 * @brief Declarations for the streaming protocols.
 */
#pragma once

// standard includes
#include <array>
#include <atomic>
#include <cstddef>
#include <optional>
#include <utility>

// lib includes
#include <boost/asio.hpp>

// local includes
#include "audio.h"
#include "capture_source.h"
#include "crypto.h"
#include "permissions.h"
#include "video.h"

namespace stream {
  constexpr auto VIDEO_STREAM_PORT = 9;  ///< GameStream base-port offset used for the video UDP stream.
  constexpr auto CONTROL_PORT = 10;  ///< GameStream base-port offset used for the control channel.
  constexpr auto AUDIO_STREAM_PORT = 11;  ///< GameStream base-port offset used for the audio UDP stream.

  struct session_t;

  /** @brief One uninterrupted lifetime of authorized video connections, independent of source ownership. */
  class viewing_context_t {
  public:
    /** @brief Reserve another viewer if this context has never lost its last member. */
    bool add_viewer() {
      auto count = viewers_.load();
      while (count != 0) {
        if (viewers_.compare_exchange_weak(count, count + 1)) {
          return true;
        }
      }
      return false;
    }

    /** @brief Leave once when the viewer stops or a published start fails. */
    void remove_viewer() {
      viewers_.fetch_sub(1);
    }

    /** @brief Whether at least one original or joining viewer still belongs to this context. */
    bool alive() const {
      return viewers_.load() != 0;
    }

  private:
    std::atomic_uint viewers_ {1};  ///< Starts with the viewer that created the context.
  };

  /**
   * @brief Stream configuration shared by capture and network senders.
   */
  struct config_t {
    audio::config_t audio;  ///< Audio capture configuration for the stream.
    video::config_t monitor;  ///< Video capture and encoder configuration for the selected monitor.

    int packetsize;  ///< Maximum payload size for network packets.
    int minRequiredFecPackets;  ///< Minimum recovery packets required before FEC is emitted.
    int mlFeatureFlags;  ///< Moonlight feature flags negotiated for this session.
    int controlProtocolType;  ///< GameStream control protocol variant selected by the client.
    int audioQosType;  ///< Audio QoS type.
    int videoQosType;  ///< Video QoS type.

    uint32_t encryptionFlagsEnabled;  ///< Bitmask of GameStream encryption features enabled for the session.

    std::optional<int> gcmap;  ///< Optional game-controller mapping override from the launch request.
  };

  /**
   * @brief Validate one Input Only access unit's negotiated UDP and FEC bounds.
   * @param packetsize RTSP packet size before the sender adds protocol overhead.
   * @param min_fec_shards Requested minimum number of parity shards.
   * @param encrypted Whether the Video AES-GCM prefix is included in each datagram.
   * @return Whether both the sender and client can represent the negotiated packet layout.
   */
  bool valid_input_only_transport(int packetsize, int min_fec_shards, bool encrypted);

  namespace session {
    /**
     * @brief Enumerates supported state options.
     */
    enum class state_e : int {
      STOPPED,  ///< The session is stopped
      STOPPING,  ///< The session is stopping
      STARTING,  ///< The session is starting
      RUNNING,  ///< The session is running
    };

    /**
     * @brief Allocate and initialize platform input state for a stream.
     *
     * @param config Configuration values to apply.
     * @param launch_session Launch session.
     * @return Allocated object or identifier, or an error value on failure.
     */
    std::shared_ptr<session_t> alloc(config_t &config, rtsp_stream::launch_session_t &launch_session);
    /**
     * @brief Start a streaming session for the supplied peer address.
     *
     * @param session Active streaming or pairing session for the request.
     * @param addr_string Addr string.
     * @param viewing_context Current viewing lifetime; updated by a successful video start.
     * @return Start status.
     */
    int start(session_t &session, const std::string &addr_string, std::shared_ptr<viewing_context_t> *viewing_context = nullptr);
    /**
     * @brief Stop a streaming session and prevent more packets from being queued.
     *
     * @param session Active streaming or pairing session for the request.
     */
    void stop(session_t &session);
    /**
     * @brief Wait for worker threads owned by the session to exit.
     *
     * @param session Active streaming or pairing session for the request.
     */
    void join(session_t &session);
    /**
     * @brief Platform handle returned from stream setup.
     *
     * @param session Active streaming or pairing session for the request.
     * @return Current lifecycle state for the stream session.
     */
    state_e state(session_t &session);
    /**
     * @brief Return the authenticated pairing UUID for a stream session.
     * @param session Stream session whose authenticated identity is requested.
     * @return Persistent pairing UUID retained from the HTTPS launch request.
     */
    const std::string &client_uuid(session_t &session);
    /**
     * @brief Return the paired client certificate for a stream session.
     *
     * @param session Active streaming or pairing session for the request.
     * @return PEM certificate associated with the session's client.
     */
    const std::string &client_cert(session_t &session);
    /** @brief Determine whether the immutable connection kind is Input Only. */
    bool input_only(const session_t &session);
    /** @brief Check whether an attached controller still has its original viewing context. */
    bool context_active(const session_t &session);
    /** @brief Check the current base grant and any exact viewing-context requirement. */
    bool authorized(const session_t &session, permissions::mask_t grant);
    /** @brief Owner accounting identifier retained independently of the RTSP handshake token. */
    std::uint32_t launch_id(session_t &session);
    /** @brief Immutable managed source binding for later D capture integration; carries no capture pin. */
    const std::shared_ptr<const rtsp_stream::capture_source_t> &source(session_t &session);
    /** @brief Owner-preissued ticket; D shares it through actual detached resource destruction. */
    const std::shared_ptr<rtsp_stream::capture_pin_t> &source_pin(session_t &session);
    /** @brief Safely unwind a failed/partial start before releasing its prepared-source ownership. */
    void abort_start(session_t &session);
    /**
     * @brief Apply current device input rights and wait for category cleanup.
     * @param session Active stream whose viewing authority remains valid.
     * @param allowed Current explicit grants.
     */
    void update_permissions(session_t &session, permissions::mask_t allowed);
  }  // namespace session
#ifdef SUNSHINE_TESTS
  namespace test_support {
    /** @brief Create an inert RUNNING stream whose only activity is its production lifecycle. */
    std::shared_ptr<session_t> make_clipboard_stream(std::string uuid, std::string cert, std::shared_ptr<viewing_context_t> &context);
    /** @brief Allocate a real Input Only slot without opening network sockets or input backends. */
    std::shared_ptr<session_t> make_input_only_stream(rtsp_stream::launch_session_t &launch);
    /** @brief Exercise the production control termination decision using the current published observation only. */
    bool control_would_terminate(bool has_session_awaiting_peer);
    /** @brief Exercise the production last-session legacy restoration decision without another process refresh. */
    bool last_session_would_revert(bool revert_on_disconnect);
    enum class start_fault_e {
      control_registered,
      first_worker_started
    };
    /** @brief Substitute inert control/worker dependencies while injecting faults in the actual start path. */
    void set_start_fault(std::optional<start_fault_e> fault);
    /** @brief Actual registered slots and started/ended test workers after partial-start unwind. */
    std::array<std::size_t, 3> start_fault_observation();
  }  // namespace test_support
#endif
}  // namespace stream
