/**
 * @file src/nvhttp.cpp
 * @brief Definitions for the nvhttp (GameStream) server.
 */
// macros
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

// lib includes
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <Simple-Web-Server/server_http.hpp>

// local includes
#include "app_catalog.h"
#include "config.h"
#include "display_device.h"
#include "file_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "process.h"
#include "rtsp.h"
#include "string_hash.h"
#include "system_tray.h"
#include "utility.h"
#include "uuid.h"
#include "video.h"

#ifdef _WIN32
  #include "platform/windows/source_backend.h"
#endif

using namespace std::literals;

namespace {
  constexpr auto clipboard_path = "/actions/clipboard"sv;

  /** @brief Recognize an exact clipboard target from a rejected connection's request line. */
  bool is_clipboard_request_line(std::string_view line) {
    const auto target_start = line.find(' ');
    if (target_start == std::string_view::npos) {
      return false;
    }
    const auto uri = line.substr(target_start + 1);
    const auto target_end = uri.find(' ');
    if (target_end == std::string_view::npos) {
      return false;
    }
    const auto target = uri.substr(0, target_end);
    return target.substr(0, target.find('?')) == clipboard_path;
  }
}  // namespace

namespace SimpleWeb {
  Server<nvhttp::SunshineHTTPS>::Server(const std::string &certification_file, const std::string &private_key_file):
      ServerBase<nvhttp::SunshineHTTPS>::ServerBase(443) {
    // Disabling TLS 1.0 and 1.1 (see RFC 8996)
    context.set_options(boost::asio::ssl::context::no_tlsv1);
    context.set_options(boost::asio::ssl::context::no_tlsv1_1);
    context.use_certificate_chain_file(certification_file);
    context.use_private_key_file(private_key_file, boost::asio::ssl::context::pem);
  }

  std::optional<nvhttp::verified_client_t> Server<nvhttp::SunshineHTTPS>::connection_identity(const std::shared_ptr<Request> &request) {
    if (request) {
      if (const auto connection = request->connection.lock()) {
        return connection->socket->verified_client;
      }
    }
    return std::nullopt;
  }

  void Server<nvhttp::SunshineHTTPS>::after_bind() {
    if (verify) {
      context.set_verify_mode(boost::asio::ssl::verify_peer | boost::asio::ssl::verify_fail_if_no_peer_cert | boost::asio::ssl::verify_client_once);
      context.set_verify_callback([](int, boost::asio::ssl::verify_context &) {
        // To respond with an error message, a connection must be established
        return 1;
      });
    }
  }

  void Server<nvhttp::SunshineHTTPS>::handle_handshake(const std::shared_ptr<Session> &session, const error_code &ec) {
    if (!ec) {
      if (verify) {
        session->connection->socket->verified_client = verify(session->connection->socket->native_handle());
        if (!session->connection->socket->verified_client) {
          reject_unverified_request(session);
          return;
        }
      }
      this->read(session);
    } else if (this->on_error) {
      this->on_error(session->request, ec);
    }
  }

  void Server<nvhttp::SunshineHTTPS>::reject_unverified_request(const std::shared_ptr<Session> &session) {
    constexpr std::size_t max_request_line = 8192;
    auto prefix = std::make_shared<asio::streambuf>(max_request_line);
    session->connection->set_timeout(config.timeout_request);
    asio::async_read_until(*session->connection->socket, *prefix, "\r\n", [this, session, prefix](const error_code &error, std::size_t) {
      if (auto lock = session->connection->handler_runner->continue_lock(); lock) {
        session->connection->cancel_timeout();
        if (error) {
          session->connection->close();
          return;
        }
        std::istream input {prefix.get()};
        std::string line;
        std::getline(input, line);
        if (is_clipboard_request_line(line)) {
          session->request->path = clipboard_path;
        }
        this->write(session, on_verify_failed);
      }
    });
  }

  void Server<nvhttp::SunshineHTTPS>::accept() {
    auto connection = create_connection(*io_service, context);

    acceptor->async_accept(connection->socket->lowest_layer(), [this, connection](const error_code &ec) {
      if (auto lock = connection->handler_runner->continue_lock(); lock) {
        if (ec != error::operation_aborted) {
          this->accept();
        }

        auto session = std::make_shared<Session>(config.max_request_streambuf_size, connection);

        if (!ec) {
          boost::asio::ip::tcp::no_delay option(true);
          error_code option_error;
          session->connection->socket->lowest_layer().set_option(option, option_error);

          session->connection->set_timeout(config.timeout_request);
          session->connection->socket->async_handshake(boost::asio::ssl::stream_base::server, [this, session](const error_code &ec) {
            session->connection->cancel_timeout();
            if (auto lock = session->connection->handler_runner->continue_lock(); lock) {
              this->handle_handshake(session, ec);
            }
          });
        } else if (this->on_error) {
          this->on_error(session->request, ec);
        }
      }
    });
  }
}  // namespace SimpleWeb

namespace nvhttp {
#ifdef SUNSHINE_TESTS
  namespace {
    std::function<void(const rtsp_stream::launch_session_t &)> source_configure_hook;  ///< Fake-only display setup; never establishes retained-source lifetime.
    std::function<int()> source_probe_hook;  ///< Fake-only encoder qualification result.
    std::function<void()> source_rollback_hook;  ///< Matching fake cleanup without touching hardware.
    std::function<int()> source_sessions_hook;  ///< Fake-only existing-viewer count for HTTP component fixtures.
    std::function<std::optional<bool>()> source_availability_hook;  ///< Checked read-only preflight replacement for inert fixtures.
    std::mutex client_pre_reconcile_hook_mutex;  ///< Protects publication of the test-only durable-update boundary.
    std::function<void()> client_pre_reconcile_hook;  ///< Runs after durable authorization publication and auth-lock release.
  }  // namespace
#endif

  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  crypto::cert_chain_t cert_chain;  ///< Enabled paired-client certificates accepted by Sunshine's GameStream HTTPS server.

  /**
   * @brief Get the mutex protecting paired-client authorization state.
   *
   * @return Mutex serializing paired-client state and certificate authorization changes.
   */
  std::mutex &client_auth_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  /**
   * @brief HTTPS server type used for GameStream endpoints requiring TLS.
   */
  using SunshineHTTPSServer = SimpleWeb::Server<SunshineHTTPS>;
  using https_server_t = SunshineHTTPSServer;
  /**
   * @brief Plain HTTP server type used for GameStream endpoints without TLS.
   */
  using http_server_t = SimpleWeb::Server<SimpleWeb::HTTP>;

  /**
   * @brief Internal HTTPS credential paths for the configuration server.
   */
  struct conf_intern_t {
    std::string servercert;  ///< Server certificate PEM string.
    std::string pkey;  ///< Private key PEM string or path.
  };

  conf_intern_t conf_intern;  ///< TLS credential paths loaded from Sunshine's runtime configuration.

  /**
   * @brief Certificate entry associated with a client name and UUID.
   */
  struct named_cert_t {
    std::string name;  ///< Human-readable name for this item.
    std::string uuid;  ///< Persistent Moonlight client UUID associated with the certificate.
    std::string cert;  ///< Certificate PEM string or path.
    bool enabled = true;  ///< Whether this persisted client entry may connect.
    permissions::mask_t permissions = 0;  ///< Explicit implemented rights; pairing alone grants nothing.
    std::uint64_t revision = 0;  ///< Monotonic in-process authorization revision.
    std::shared_ptr<std::atomic_bool> viewing_authority;  ///< In-memory effective View lifetime, retired at durable publication.
    display_policy::device_preferences_t display;  ///< Typed administrator-owned fresh-source preferences.
    bool display_valid = true;  ///< Malformed saved preferences are preserved until explicitly repaired.
  };

  /**
   * @brief Persisted pairing data for one Moonlight client.
   */
  struct client_t {
    std::vector<named_cert_t> named_devices;  ///< Persisted Moonlight clients allowed to pair or reconnect.
  };

  // uniqueID, session
  std::unordered_map<std::string, pair_session_t, util::transparent_string_hash, std::equal_to<>> map_id_sess;  ///< Pairing sessions keyed by temporary unique ID.

  /**
   * @brief Get the mutex protecting pairing-session state.
   *
   * @return Mutex serializing pairing-session storage and lifecycle transitions.
   */
  std::mutex &map_id_sess_mutex() {
    static std::mutex mutex;
    return mutex;
  }

  constexpr auto OTP_VALIDITY = std::chrono::seconds {180};
  constexpr std::size_t MAX_OTP_SESSION_ID_SIZE = 128;
  constexpr std::size_t MAX_OTP_CERT_HEX_SIZE = 32 * 1024;
  constexpr std::size_t OTP_DIGEST_SIZE = 32;

  /**
   * @brief RAM-only credentials and policy for the currently unclaimed invitation.
   */
  struct otp_invitation_t {
    otp_credentials_t credentials;  ///< Credentials issued directly to the administrator.
    std::string name;  ///< Administrator-supplied client name, or a neutral default.
    std::chrono::steady_clock::time_point expires_at;  ///< Deadline shared by the invitation and admitted handshake.

    ~otp_invitation_t() {
      OPENSSL_cleanse(credentials.pin.data(), credentials.pin.size());
      OPENSSL_cleanse(credentials.passphrase.data(), credentials.passphrase.size());
    }
  };

  std::unique_ptr<otp_invitation_t> otp_invitation;  ///< Unclaimed invitation, protected by the pairing registry mutex.
  bool otp_listener_running = false;  ///< Invitation issuance is available while the HTTP listener accepts requests.

#ifdef SUNSHINE_TESTS
  std::optional<std::chrono::steady_clock::time_point> pairing_time_override;  ///< Deterministic fixture clock, protected by the pairing registry mutex.
  bool (*otp_random_override)(unsigned char *, int) = nullptr;  ///< Fixture generator, protected by the pairing registry mutex.
  std::function<void(std::function<void()>)> otp_delivery_failure_observer;  ///< Observes the exact send callback while the registry mutex is held.
#endif

  /**
   * @brief Read the pairing clock with the registry mutex held.
   */
  std::chrono::steady_clock::time_point pairing_now_unlocked() {
#ifdef SUNSHINE_TESTS
    if (pairing_time_override) {
      return *pairing_time_override;
    }
#endif
    return std::chrono::steady_clock::now();
  }

  /**
   * @brief Fill invitation entropy with a checked random source while the registry mutex is held.
   */
  bool otp_random_unlocked(unsigned char *data, int size) {
#ifdef SUNSHINE_TESTS
    if (otp_random_override) {
      return otp_random_override(data, size);
    }
#endif
    return RAND_bytes(data, size) == 1;
  }

  std::mutex client_mutation_mutex;  ///< Serializes persistence, publication and completed revocation barriers.
  std::uint64_t authorization_revision = 0;  ///< Next revision, guarded by client_auth_mutex().
  std::condition_variable clipboard_write_drained;  ///< Wakes administrative operations after destructive publication.
  std::optional<std::string> clipboard_writer;  ///< Owns the UUID of the sole destructive commit under client_auth_mutex().

  /** @brief Drain destructive work for a pairing after publishing its new authorization. */
  void drain_clipboard_write(std::string_view uuid) {
    std::unique_lock lock {client_auth_mutex()};
    clipboard_write_drained.wait(lock, [&]() {
      return !clipboard_writer || *clipboard_writer != uuid;
    });
  }

  client_t client_root;  ///< In-memory representation of the paired-client database.

  /** @brief Prepare a grant handle before persisting a candidate; never reactivate a retired handle. */
  void prepare_viewing_authority(named_cert_t &client) {
    if (!client.enabled || !permissions::allows(client.permissions, permissions::view)) {
      client.viewing_authority.reset();
    } else if (!client.viewing_authority) {
      client.viewing_authority = std::make_shared<std::atomic_bool>(true);
    }
  }

  /** @brief Publish saved authorization under client_auth_mutex() without waiting for any consumer. */
  void publish_clients(client_t candidate) {
    for (const auto &old : client_root.named_devices) {
      if (old.viewing_authority && !std::ranges::any_of(candidate.named_devices, [&](const auto &entry) {
            return entry.viewing_authority == old.viewing_authority;
          })) {
        old.viewing_authority->store(false);
      }
    }
    client_root = std::move(candidate);
  }

  std::atomic<uint32_t> session_id_counter;  ///< Monotonic counter used to allocate GameStream session IDs.

  /**
   * @brief Case-insensitive map used for HTTP headers and query parameters.
   */
  using args_t = SimpleWeb::CaseInsensitiveMultimap;
  /**
   * @brief Shared HTTPS response object passed to GameStream handlers.
   */
  using resp_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Response>;
  /**
   * @brief Shared HTTPS request object received by GameStream handlers.
   */
  using req_https_t = std::shared_ptr<typename SimpleWeb::ServerBase<SunshineHTTPS>::Request>;
  /**
   * @brief Shared HTTP response object passed to redirect and discovery handlers.
   */
  using resp_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response>;
  /**
   * @brief Shared HTTP request object received by redirect and discovery handlers.
   */
  using req_http_t = std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Request>;

  /**
   * @brief Certificate operations supported by the pairing API.
   */
  enum class op_e {
    ADD,  ///< Add certificate
    REMOVE  ///< Remove certificate
  };

  /**
   * @brief Read a named query argument from the HTTP request map.
   *
   * @param args Parsed query-string argument map.
   * @param name Query parameter name to read.
   * @param default_value Value returned when the parameter is absent.
   * @return Query parameter value, default value, or an empty string.
   */
  std::string get_arg(const args_t &args, const char *name, const char *default_value = nullptr) {
    auto it = args.find(name);
    if (it == std::end(args)) {
      if (default_value != nullptr) {
        return std::string(default_value);
      }

      throw std::out_of_range(name);
    }
    return it->second;
  }

  /**
   * @brief Accept the paired-device collection formats supported by the state writer.
   */
  void validate_named_devices(const proc::catalog::json &root) {
    const auto devices = root.find("named_devices");
    if (devices != root.end() && !devices->is_array() && *devices != "") {
      throw std::invalid_argument {"paired state: expected a device array or legacy empty string"};
    }
  }

  namespace {
    bool host_id_durable = false;  ///< Written only during initialization, before either HTTP listener starts.

    /**
     * @brief Check the host UUID spelling without altering the GameStream identifier.
     */
    bool valid_host_uuid(std::string_view id) {
      if (id.size() != 36) {
        return false;
      }
      for (std::size_t i = 0; i < id.size(); ++i) {
        const bool separator = i == 8 || i == 13 || i == 18 || i == 23;
        if (separator ? id[i] != '-' : "0123456789abcdefABCDEF"sv.find(id[i]) == std::string_view::npos) {
          return false;
        }
      }
      return true;
    }
  }  // namespace

  /**
   * @brief Persist the current state unless pairing is deliberately in memory only.
   */
  bool save_state(const client_t &client = client_root) {
    if (config::sunshine.flags[config::flag::FRESH_STATE]) {
      return true;
    }
    const auto &path = config::nvhttp.file_state;
    const auto prepare = [&](const std::string &original) -> std::optional<std::string> {
      auto tree = original.empty() && !fs::exists(path) ? proc::catalog::json::object() : proc::catalog::parse(original);
      // No replacement means a successful read-only transaction; invalid state must throw.
      if (!tree.is_object() || (tree.contains("root") && !tree["root"].is_object())) {
        throw std::invalid_argument {"paired state: expected document and root objects"};
      }
      auto &root = tree["root"];
      if (root.is_null()) {
        root = proc::catalog::json::object();
      }
      if (const auto id = root.find("uniqueid"); id != root.end() && id->is_string()) {
        const auto &committed_id = id->get_ref<const std::string &>();
        if (committed_id != http::unique_id && valid_host_uuid(committed_id)) {
          throw std::invalid_argument {"paired state: a different host identity was committed"};
        }
      }
      validate_named_devices(root);
      const auto previous = root.value("named_devices", proc::catalog::json::array());
      root["uniqueid"] = http::unique_id;
      root.erase("devices");
      auto devices = proc::catalog::json::array();
      for (const auto &device : client.named_devices) {
        auto node = proc::catalog::json::object();
        bool matched = false;
        if (previous.is_array()) {
          for (const auto &saved : previous) {
            if (saved.is_object() && saved.value("uuid", "") == device.uuid) {
              if (matched) {
                throw std::invalid_argument {"paired state: duplicate saved pairing UUID"};
              }
              node = saved;
              matched = true;
            }
          }
        }
        node["name"] = device.name;
        node["cert"] = device.cert;
        node["uuid"] = device.uuid;
        // Retain the inherited property-tree scalar contract for authority fields.
        node["enabled"] = device.enabled ? "true" : "false";
        node["permissions"] = std::to_string(device.permissions);
        if (device.display_valid) {
          node["display"] = display_policy::serialize_device(device.display, node.value("display", proc::catalog::json::object()));
        }
        devices.push_back(std::move(node));
      }
      root["named_devices"] = std::move(devices);
      return tree.dump(2) + "\n";
    };
    // An initializer that could not verify its identity must contend for the same guard as a startup commit.
    return host_id_durable ? http::update_state_file_bytes(path, prepare) : http::update_host_identity_state(path, prepare);
  }

  /**
   * @brief Convert a PEM certificate to Sunshine's canonical OpenSSL serialization.
   *
   * @param cert_pem PEM-encoded certificate to canonicalize.
   * @return Canonical PEM text, or an empty string when the certificate is invalid.
   */
  std::string canonical_certificate_pem(const std::string_view cert_pem) {
    auto certificate = crypto::x509(cert_pem);
    return certificate ? crypto::pem(certificate) : std::string {};
  }

  /**
   * @brief Rebuild the GameStream trust stores from enabled paired-client records.
   *
   * @note The caller must hold `client_auth_mutex()`.
   */
  void rebuild_client_cert_chain() {
    cert_chain.clear();
    for (const auto &named_cert : client_root.named_devices) {
      if (!named_cert.enabled) {
        continue;
      }

      auto certificate = crypto::x509(named_cert.cert);
      if (!certificate) {
        BOOST_LOG(warning) << "Ignoring invalid paired-client certificate"sv;
        continue;
      }

      cert_chain.add(std::move(certificate));
    }
  }

  /**
   * @brief Check whether a certificate exactly matches an enabled paired-client record.
   *
   * @param certificate Parsed client certificate to compare by canonical X.509 identity.
   * @return `true` only when exactly one matching paired-client record is enabled.
   * @note The caller must hold `client_auth_mutex()`.
   */
  bool is_client_enabled(const X509 *certificate) {
    bool matched = false;
    for (const auto &named_cert : client_root.named_devices) {
      if (auto stored_certificate = crypto::x509(named_cert.cert); !stored_certificate || X509_cmp(stored_certificate.get(), certificate) != 0) {
        continue;
      }

      if (matched || !named_cert.enabled) {
        return false;
      }
      matched = true;
    }
    return matched;
  }

  /**
   * @brief Verify a client certificate against the exact enabled paired identity.
   *
   * @param certificate Parsed client certificate presented during the TLS handshake.
   * @return `nullptr` when authorized, otherwise a non-sensitive error string.
   * @note The caller must hold `client_auth_mutex()`.
   */
  const char *verify_client_certificate(X509 *certificate) {
    if (const auto verification_error = cert_chain.verify(certificate); verification_error) {
      return verification_error;
    }
    return is_client_enabled(certificate) ? nullptr : "Client certificate identity is not enabled";
  }

  /**
   * @brief Resolve one exact certificate to its enabled persistent pairing.
   * @param certificate Client certificate to authenticate.
   * @param original_uuid Original handshake UUID, or an empty value during initial authentication.
   * @return Authorized paired identity, or no value for missing, disabled, duplicate or stale records.
   * @note The caller must hold client_auth_mutex().
   */
  std::optional<verified_client_t> resolve_client_identity(X509 *certificate, const std::string_view original_uuid = {}, std::shared_ptr<const std::atomic_bool> *viewing_authority = nullptr) {
    if (const auto verification_error = verify_client_certificate(certificate); verification_error) {
      BOOST_LOG(warning) << "SSL Verification error :: "sv << verification_error;
      return std::nullopt;
    }

    for (const auto &client : client_root.named_devices) {
      auto stored_certificate = crypto::x509(client.cert);
      if (stored_certificate && X509_cmp(stored_certificate.get(), certificate) == 0) {
        if (client.uuid.empty() || (!original_uuid.empty() && client.uuid != original_uuid)) {
          return std::nullopt;
        }
        if (viewing_authority) {
          *viewing_authority = client.viewing_authority;
        }
        return verified_client_t {client.uuid, crypto::pem(stored_certificate), client.name, client.permissions, client.revision, client.display, client.display_valid};
      }
    }
    return std::nullopt;
  }

  std::optional<verified_client_t> current_client(const std::string_view uuid, const std::string_view cert) {
    if (uuid.empty() || cert.empty()) {
      return std::nullopt;
    }
    auto certificate = crypto::x509(cert);
    if (!certificate) {
      return std::nullopt;
    }
    std::lock_guard lock {client_auth_mutex()};
    return resolve_client_identity(certificate.get(), uuid);
  }

  std::shared_ptr<const std::atomic_bool> current_viewing_authority(std::string_view uuid, std::string_view cert) {
    if (uuid.empty()) {
      return {};
    }
    auto certificate = crypto::x509(cert);
    if (!certificate) {
      return {};
    }
    std::lock_guard lock {client_auth_mutex()};
    std::shared_ptr<const std::atomic_bool> authority;
    resolve_client_identity(certificate.get(), uuid, &authority);
    return authority;
  }

  /**
   * @brief Revalidate the request's original TLS identity against current paired-client state.
   * @param request Request whose connection supplied the original identity.
   * @return Current paired identity when its original UUID and exact certificate remain enabled.
   */
  std::optional<verified_client_t> request_client_identity(const req_https_t &request) {
    const auto original = https_server_t::connection_identity(request);
    if (!original || original->uuid.empty()) {
      return std::nullopt;
    }
    auto certificate = crypto::x509(original->cert);
    if (!certificate) {
      return std::nullopt;
    }
    std::lock_guard lock {client_auth_mutex()};
    return resolve_client_identity(certificate.get(), original->uuid);
  }

  /**
   * @brief Return the protocol's unauthorized response without dispatching a protected handler.
   * @param response Response to populate and close.
   * @param request Request rejected by client authorization.
   */
  void unauthorized(resp_https_t response, req_https_t request) {
    if (request->path == clipboard_path) {
      const SimpleWeb::CaseInsensitiveMultimap headers {{"Cache-Control", "no-store"}, {"Content-Length", "0"}};
      response->write(SimpleWeb::StatusCode::client_error_unauthorized, headers);
      response->close_connection_after_response = true;
      return;
    }
    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 401);
    tree.put("root.<xmlattr>.query", request->path);
    tree.put("root.<xmlattr>.status_message", "The client is not authorized. Certificate verification failed.");
    std::ostringstream data;
    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  /**
   * @brief Gate each HTTPS dispatch on the connection's original, currently enabled pairing.
   * @param handler Handler receiving a copy of the currently authorized paired identity.
   * @return Route handler that rejects missing and stale authentication before any protected operation.
   */
  template<class Handler>
  auto authenticated(Handler handler) {
    return [handler = std::move(handler)](resp_https_t response, req_https_t request) {
      const auto identity = request_client_identity(request);
      if (!identity) {
        unauthorized(std::move(response), std::move(request));
        return;
      }
      handler(std::move(response), std::move(request), *identity);
    };
  }

  namespace {
    namespace clipboard = platf::clipboard;
    using http_status = SimpleWeb::StatusCode;

    constexpr std::size_t gamestream_max_request_bytes = 2 * clipboard::max_utf8_bytes;

    /** @brief Check a deferred request's exact pairing, grants and original stream together. */
    bool authorize_clipboard(
      const verified_client_t &request,
      permissions::mask_t required,
      const std::weak_ptr<stream::session_t> &slot,
      const std::function<bool()> &operation
    ) {
      auto certificate = crypto::x509(request.cert);
      if (!certificate) {
        return false;
      }
      std::lock_guard lock {client_auth_mutex()};
      const auto current = resolve_client_identity(certificate.get(), request.uuid);
      return current && current->revision == request.revision &&
             permissions::allows(current->permissions, permissions::view) &&
             permissions::allows(current->permissions, required) &&
             rtsp_stream::clipboard_stream_running(slot) && operation();
    }

    /** @brief Trim HTTP optional whitespace around media-type tokens. */
    std::string_view trim_header(std::string_view value) {
      const auto first = value.find_first_not_of(" \t");
      if (first == std::string_view::npos) {
        return {};
      }
      return value.substr(first, value.find_last_not_of(" \t") - first + 1);
    }

    /** @brief Accept plain text with the optional UTF-8 charset supplied by Artemis. */
    bool is_clipboard_text_type(const args_t &headers) {
      const auto [first, last] = headers.equal_range("Content-Type");
      if (first == last || std::next(first) != last) {
        return false;
      }
      const std::string_view value = first->second;
      const auto semicolon = value.find(';');
      if (!SimpleWeb::case_insensitive_equal(std::string {trim_header(value.substr(0, semicolon))}, "text/plain")) {
        return false;
      }
      if (semicolon == std::string_view::npos) {
        return true;
      }
      const auto parameter = trim_header(value.substr(semicolon + 1));
      const auto equals = parameter.find('=');
      if (equals == std::string_view::npos || !SimpleWeb::case_insensitive_equal(std::string {trim_header(parameter.substr(0, equals))}, "charset")) {
        return false;
      }
      auto charset = trim_header(parameter.substr(equals + 1));
      if (charset.size() >= 2 && charset.front() == '"' && charset.back() == '"') {
        charset = charset.substr(1, charset.size() - 2);
      }
      return SimpleWeb::case_insensitive_equal(std::string {charset}, "utf-8");
    }

    /** @brief Require an unambiguous fixed-length body for a clipboard write. */
    bool valid_clipboard_framing(const args_t &headers, std::size_t size, bool write) {
      if (headers.contains("Transfer-Encoding") || (!write && size != 0)) {
        return false;
      }
      const auto [length, length_end] = headers.equal_range("Content-Length");
      if (length == length_end) {
        return !write && size == 0;
      }
      if (std::next(length) != length_end) {
        return false;
      }
      const auto value = trim_header(length->second);
      if (value.empty()) {
        return false;
      }
      std::size_t declared = 0;
      const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), declared);
      return error == std::errc {} && end == value.data() + value.size() && declared == size;
    }

    /** @brief Translate the backend's exact outcome to an HTTP status understood by clipboard clients. */
    http_status clipboard_http_status(clipboard::status_e status) {
      switch (status) {
        case clipboard::status_e::ok:
          return http_status::success_ok;
        case clipboard::status_e::invalid_text:
          return http_status::client_error_bad_request;
        case clipboard::status_e::too_large:
          return http_status::client_error_payload_too_large;
        case clipboard::status_e::no_text:
          return http_status::client_error_not_found;
        case clipboard::status_e::busy:
        case clipboard::status_e::unavailable:
          return http_status::server_error_service_unavailable;
        case clipboard::status_e::denied:
          return http_status::client_error_forbidden;
        case clipboard::status_e::malformed_text:
        case clipboard::status_e::os_error:
          return http_status::server_error_internal_server_error;
      }
      return http_status::server_error_internal_server_error;
    }

    /** @brief Emit clipboard HTTP responses without protocol XML or clipboard data on failure. */
    void write_clipboard_response(const resp_https_t &response, http_status status, const std::string *text = nullptr) {
      if (text) {
        response->write(status, *text, {{"Cache-Control", "no-store"}, {"Content-Type", "text/plain; charset=utf-8"}});
      } else {
        response->write(status, {{"Cache-Control", "no-store"}, {"Content-Length", "0"}});
      }
    }
  }  // namespace

  /** @brief Own at most one clipboard job and its pending TLS response for this listener. */
  class clipboard_service_t: public std::enable_shared_from_this<clipboard_service_t> {
    struct job_t {
      verified_client_t identity;  ///< Exact request-time pairing and grant revision.
      std::weak_ptr<stream::session_t> slot;  ///< Exact active viewer; retains no media while waiting.
      std::optional<std::string> write_text;  ///< A POST body, which may be empty. GET has no body.
      boost::asio::io_context::executor_type executor;  ///< Listener-owned execution context.
      std::shared_ptr<SimpleWeb::ScopeRunner> scope;  ///< Prevents completion after listener destruction.

      permissions::mask_t direction() const {
        return write_text ? permissions::clipboard_write : permissions::clipboard_read;
      }
    };

    clipboard_backend_t backend;  ///< Immutable until after the worker drains.
    std::mutex mutex;  ///< Protects admission, the single job and response lifetime.
    std::condition_variable ready;  ///< Waits for a submitted job or shutdown.
    std::once_flag shutdown;  ///< Serializes repeat shutdown callers.
    bool stopping = false;  ///< New jobs and destructive commits are refused once set.
    std::optional<job_t> pending;  ///< Job consumed by the clipboard worker only.
    resp_https_t response;  ///< Owned here until delivered by the listener or discarded on shutdown.
    std::jthread worker;  ///< Runs the synchronous native clipboard backend.

    /** @brief Give the write gate a receipt ordered against authority publication and shutdown. */
    void commit(const job_t &job, const std::function<void()> &publish) {
      if (!authorize_clipboard(job.identity, job.direction(), job.slot, [&]() {
            std::lock_guard lock {mutex};
            if (stopping || clipboard_writer) {
              return false;
            }
            clipboard_writer = job.identity.uuid;
            return true;
          })) {
        return;
      }
      auto release = util::fail_guard([]() {
        {
          std::lock_guard lock {client_auth_mutex()};
          clipboard_writer.reset();
        }
        clipboard_write_drained.notify_all();
      });
      publish();
    }

    /** @brief Perform a bounded native job after rechecking the request-time snapshot. */
    clipboard::read_result_t perform(const job_t &job) {
      if (!authorize_clipboard(job.identity, job.direction(), job.slot, [&]() {
            std::lock_guard lock {mutex};
            return !stopping;
          })) {
        return {clipboard::status_e::denied, {}};
      }
      if (job.write_text) {
        return {backend.write(*job.write_text, [&](const auto &publish) {
                  commit(job, publish);
                }),
                {}};
      }
      return backend.read();
    }

    /** @brief Return native results through the listener after revalidating a successful read. */
    void complete(const job_t &job, clipboard::read_result_t result) {
      resp_https_t reply;
      {
        std::lock_guard lock {mutex};
        if (stopping) {
          return;
        }
        reply = std::move(response);
      }
      auto status = clipboard_http_status(result.status);
      if (status == http_status::success_ok && !job.write_text) {
        if (result.text.size() > clipboard::max_utf8_bytes) {
          status = http_status::client_error_payload_too_large;
        } else if (authorize_clipboard(job.identity, job.direction(), job.slot, [&]() {
                     std::lock_guard lock {mutex};
                     if (stopping) {
                       return false;
                     }
                     write_clipboard_response(reply, http_status::success_ok, &result.text);
                     return true;
                   })) {
          return;
        } else {
          status = http_status::client_error_forbidden;
        }
      }
      write_clipboard_response(reply, status);
    }

    /** @brief Do not retain a response or any connection in a worker or posted completion. */
    void run() {
      platf::set_thread_name("nvhttp::clipboard");
      for (;;) {
        std::unique_lock lock {mutex};
        ready.wait(lock, [this]() {
          return stopping || pending;
        });
        if (stopping) {
          return;
        }
        auto job = std::move(*pending);
        pending.reset();
        lock.unlock();

        clipboard::read_result_t result {clipboard::status_e::os_error, {}};
        try {
          result = perform(job);
        } catch (const std::exception &) {
          BOOST_LOG(error) << "Clipboard operation failed";
        }
        const auto executor = job.executor;
        boost::asio::post(executor, [weak = weak_from_this(), job = std::move(job), result = std::move(result)]() mutable {
          if (auto lock = job.scope->continue_lock(); lock) {
            if (auto service = weak.lock()) {
              service->complete(job, std::move(result));
            }
          }
        });
      }
    }

  public:
    explicit clipboard_service_t(clipboard_backend_t backend):
        backend {std::move(backend)} {
      if (this->backend.read && this->backend.write) {
        worker = std::jthread([this]() {
          run();
        });
      }
    }

    /** @brief Classify and submit an authenticated request before releasing the listener callback. */
    void submit(
      resp_https_t reply,
      const req_https_t &request,
      const verified_client_t &identity,
      bool write,
      boost::asio::io_context::executor_type executor,
      const std::shared_ptr<SimpleWeb::ScopeRunner> &scope
    ) {
      const auto size = request->content.size();
      if (!valid_clipboard_framing(request->header, size, write)) {
        reply->close_connection_after_response = true;
        write_clipboard_response(reply, http_status::client_error_bad_request);
        return;
      }
      const auto args = request->parse_query_string();
      const auto [type, end] = args.equal_range("type");
      if (type == end || std::next(type) != end || type->second != "text") {
        write_clipboard_response(reply, http_status::client_error_bad_request);
        return;
      }
      if (!backend.read || !backend.write) {
        write_clipboard_response(reply, http_status::server_error_not_implemented);
        return;
      }
      if (write && !is_clipboard_text_type(request->header)) {
        write_clipboard_response(reply, http_status::client_error_unsupported_media_type);
        return;
      }
      if (size > clipboard::max_utf8_bytes) {
        write_clipboard_response(reply, http_status::client_error_payload_too_large);
        return;
      }
      const auto direction = write ? permissions::clipboard_write : permissions::clipboard_read;
      if (!permissions::allows(identity.permissions, permissions::view) || !permissions::allows(identity.permissions, direction)) {
        write_clipboard_response(reply, http_status::client_error_forbidden);
        return;
      }
      auto slot = rtsp_stream::clipboard_stream(identity.uuid, identity.cert);
      if (slot.expired()) {
        write_clipboard_response(reply, http_status::client_error_forbidden);
        return;
      }

      {
        std::lock_guard lock {mutex};
        if (stopping || response) {
          write_clipboard_response(reply, http_status::server_error_service_unavailable);
          return;
        }
        pending.emplace(job_t {identity, std::move(slot), write ? std::optional {request->content.string()} : std::nullopt, executor, scope});
        response = std::move(reply);
      }
      ready.notify_one();
    }

    /** @brief Prevent further OS entry, drain accepted work and release the pending reply while the executor is alive. */
    void stop() noexcept {
      std::call_once(shutdown, [this]() {
        {
          std::lock_guard lock {mutex};
          stopping = true;
          pending.reset();
        }
        ready.notify_one();
        if (worker.joinable()) {
          worker.join();
        }
        resp_https_t abandoned;
        {
          std::lock_guard lock {mutex};
          abandoned = std::move(response);
        }
        if (abandoned) {
          abandoned->close_connection_after_response = true;
        }
      });
    }
  };

  /**
   * @brief Require a current effective action right at the RTSP serialization point.
   * @param required Effective right required by this route.
   * @param handler Protected handler executed only while authorized.
   * @return Authenticated route with host-side action enforcement.
   */
  template<class Handler>
  auto permitted(permissions::mask_t required, Handler handler) {
    return authenticated([required, handler = std::move(handler)](auto response, auto request, const auto &identity) {
      if (!rtsp_stream::authorize_operation(identity.uuid, identity.cert, required, []() {
          })) {
        pt::ptree tree;
        tree.put("root.<xmlattr>.status_code", 403);
        tree.put("root.<xmlattr>.status_message", "Permission denied");
        std::ostringstream data;
        pt::write_xml(data, tree);
        response->write(data.str());
        response->close_connection_after_response = true;
      } else {
        handler(std::move(response), std::move(request), identity);
      }
    });
  }

  /**
   * @brief Authenticate the TLS peer and retain its original persistent pairing identity.
   * @param ssl Connection whose peer certificate was supplied during the guarded handshake.
   * @return Exact enabled paired identity, or no value when authorization fails.
   */
  std::optional<verified_client_t> verify_connection(SSL *ssl) {
    crypto::x509_t certificate {
#if OPENSSL_VERSION_MAJOR >= 3
      SSL_get1_peer_certificate(ssl)
#else
      SSL_get_peer_certificate(ssl)
#endif
    };
    if (!certificate) {
      BOOST_LOG(info) << "unknown -- denied"sv;
      return std::nullopt;
    }

    std::lock_guard lock {client_auth_mutex()};
    const auto identity = resolve_client_identity(certificate.get());
    std::array<char, 256> subject_name;
    X509_NAME_oneline(X509_get_subject_name(certificate.get()), subject_name.data(), subject_name.size());
    BOOST_LOG(debug) << subject_name.data() << " -- "sv << (identity ? "verified"sv : "denied"sv);
    return identity;
  }

  /**
   * @brief Interpret a complete enable flag, or use the legacy default when the field is absent.
   * @return An enabled or disabled value, or no value for a malformed present field.
   */
  std::optional<bool> paired_device_enabled(const proc::catalog::json &device) {
    const auto enabled = device.find("enabled");
    if (enabled == device.end()) {
      return true;
    }
    if (enabled->is_boolean()) {
      return enabled->get<bool>();
    }
    if (*enabled == "true" || *enabled == "1" || (enabled->is_number_integer() && *enabled == 1)) {
      return true;
    }
    if (*enabled == "false" || *enabled == "0" || (enabled->is_number_integer() && *enabled == 0)) {
      return false;
    }
    return std::nullopt;
  }

  /**
   * @brief Validate legacy authority fields before restoring pairings from a document without a host ID.
   */
  void validate_clients_for_identity_migration(const proc::catalog::json &root, const pt::ptree &raw) {
    if (const auto legacy = root.find("devices"); legacy != root.end() && *legacy != "") {
      if (!legacy->is_array()) {
        throw std::invalid_argument {"paired state: expected a legacy device array or empty string"};
      }
      for (const auto &device : *legacy) {
        if (!device.contains("uniqueid") || !device.at("uniqueid").is_string()) {
          throw std::invalid_argument {"paired state: invalid legacy device identity"};
        }
        const auto certs = device.find("certs");
        if (certs != device.end() && *certs != "" && (!certs->is_array() || !std::ranges::all_of(*certs, [](const auto &cert) {
              return cert.is_string();
            }))) {
          throw std::invalid_argument {"paired state: expected a legacy certificate array or empty string"};
        }
      }
    }

    const auto devices = root.find("named_devices");
    if (devices == root.end() || !devices->is_array()) {
      return;
    }
    std::size_t index = 0;
    for (const auto &[_, node] : raw.get_child("named_devices")) {
      const auto &device = devices->at(index++);
      for (const auto *key : {"name", "cert", "uuid"}) {
        if (!device.contains(key) || !device.at(key).is_string()) {
          throw std::invalid_argument {"paired state: invalid paired-device identity"};
        }
      }
      if (!paired_device_enabled(device).has_value()) {
        throw std::invalid_argument {"paired state: invalid paired-device enable flag"};
      }
      const auto grant = device.find("permissions");
      if (grant != device.end() && ((!grant->is_string() && !grant->is_number_integer()) || !permissions::parse(node.get<std::string>("permissions")))) {
        throw std::invalid_argument {"paired state: invalid paired-device permission mask"};
      }
    }
  }

  /**
   * @brief Decode paired clients from the same state snapshot used for the host identity.
   */
  client_t decode_clients(const pt::ptree &root, const proc::catalog::json &typed) {
    client_t client;

    // Import from old format
    if (root.get_child_optional("devices")) {
      auto device_nodes = root.get_child("devices");
      for (auto &[_, device_node] : device_nodes) {
        auto uniqID = device_node.get<std::string>("uniqueid");

        if (device_node.count("certs")) {
          for (auto &[_, el] : device_node.get_child("certs")) {
            named_cert_t named_cert;
            named_cert.name = ""s;
            named_cert.cert = el.get_value<std::string>();
            named_cert.uuid = uuid_util::uuid_t::generate().string();
            client.named_devices.emplace_back(named_cert);
          }
        }
      }
    }

    if (root.count("named_devices")) {
      std::size_t index = 0;
      const auto &devices = typed.at("root").at("named_devices");
      for (auto &[_, el] : root.get_child("named_devices")) {
        const auto &node = devices.at(index++);
        named_cert_t named_cert;
        named_cert.name = el.get_child("name").get_value<std::string>();
        named_cert.cert = el.get_child("cert").get_value<std::string>();
        named_cert.uuid = el.get_child("uuid").get_value<std::string>();
        const auto enabled = paired_device_enabled(node);
        named_cert.enabled = enabled.value_or(false);
        if (!enabled.has_value()) {
          BOOST_LOG(warning) << "Invalid paired-client enable flag requires an explicit administrator update"sv;
        }
        const auto grant = permissions::parse(el.get<std::string>("permissions", "0"));
        named_cert.permissions = grant.value_or(0);
        if (!grant) {
          BOOST_LOG(warning) << "Invalid paired-client permission mask requires an explicit administrator grant"sv;
        }
        try {
          if (node.contains("display")) {
            named_cert.display = display_policy::parse_device(node.at("display"));
          }
        } catch (const std::exception &) {
          named_cert.display_valid = false;
          BOOST_LOG(warning) << "Invalid paired-client display preferences require an explicit administrator update"sv;
        }
        client.named_devices.emplace_back(named_cert);
      }
    }

    for (auto &named_cert : client.named_devices) {
      auto canonical_certificate = canonical_certificate_pem(named_cert.cert);
      if (!canonical_certificate.empty()) {
        named_cert.cert = std::move(canonical_certificate);
      }
    }
    return client;
  }

  void initialize_state() {
    host_id_durable = false;
    if (config::sunshine.flags[config::flag::FRESH_STATE]) {
      return;
    }

    http::unique_id.clear();
    std::string generated_id;
    const auto generate_id = [&]() -> const std::string & {
      if (generated_id.empty()) {
        generated_id = uuid_util::uuid_t::generate().string();
      }
      return generated_id;
    };
    const auto &path = config::nvhttp.file_state;
    std::optional<std::string> effective_id;
    client_t clients;
    const auto decode_state = [&](const std::string &bytes) {
      auto typed = proc::catalog::parse(bytes);
      std::istringstream input {bytes};
      pt::ptree tree;
      pt::read_json(input, tree);
      const auto value = tree.get_optional<std::string>("root.uniqueid");
      effective_id = value ? *value : generate_id();
      const auto root = typed.find("root");
      if (!typed.is_object() || (root != typed.end() && !root->is_object())) {
        throw std::invalid_argument {"paired state: expected document and root objects"};
      }
      if (root != typed.end()) {
        validate_named_devices(*root);
        const auto &raw = tree.get_child("root");
        if (!root->contains("uniqueid")) {
          validate_clients_for_identity_migration(*root, raw);
        }
        clients = decode_clients(raw, typed);
      }
      return typed;
    };
    bool valid_id = false;
    const bool durable = http::update_host_identity_state(path, [&](const std::string &original) -> std::optional<std::string> {
      auto tree = original.empty() && !fs::exists(path) ? proc::catalog::json::object() : decode_state(original);
      if (!tree.contains("root")) {
        tree["root"] = proc::catalog::json::object();
      }
      auto &root = tree["root"];
      if (const auto id = root.find("uniqueid"); id != root.end()) {
        valid_id = effective_id && id->is_string() && id->get_ref<const std::string &>() == *effective_id && valid_host_uuid(*effective_id);
        return std::nullopt;
      }
      root["uniqueid"] = generate_id();
      valid_id = true;
      return tree.dump(2) + "\n";
    });

    try {
      if (!durable) {
        // Recover the ordinary GameStream identity and paired records even if protected preparation was refused.
        effective_id.reset();
        clients = {};
        if (fs::exists(path)) {
          if (!fs::is_regular_file(path)) {
            throw std::runtime_error {"State path is not a regular file"};
          }
          std::ifstream file {path, std::ios::binary};
          const std::string bytes {std::istreambuf_iterator<char> {file}, std::istreambuf_iterator<char> {}};
          if (!file || file.bad()) {
            throw std::runtime_error {"State file could not be read"};
          }
          decode_state(bytes);
        }
      }
      if (!effective_id) {
        effective_id = generate_id();
      }
      std::lock_guard lock {client_auth_mutex()};
      for (auto &device : clients.named_devices) {
        device.revision = ++authorization_revision;
        prepare_viewing_authority(device);
      }
      publish_clients(std::move(clients));
      rebuild_client_cert_chain();
      host_id_durable = durable && valid_id;
    } catch (const std::exception &) {
      BOOST_LOG(error) << "Couldn't load paired state from "sv << path;
    }
    if (effective_id) {
      http::unique_id = std::move(*effective_id);
    }
  }

  std::optional<std::string_view> shortcut_host_uuid() {
    return host_id_durable ? std::optional<std::string_view> {http::unique_id} : std::nullopt;
  }

  /**
   * @brief Add authorized client data.
   *
   * A completed pairing replaces all records with the same exact X.509 identity so legacy duplicate records cannot make the newly paired client fail authorization.
   *
   * @param name Human-readable name to assign.
   * @param cert Certificate data or object used by the operation.
   * @return Persistent UUID for the added client, or an empty string when the certificate is invalid.
   */
  std::string add_authorized_client(const std::string &name, std::string &&cert) {
    auto certificate = crypto::x509(cert);
    if (!certificate) {
      return {};
    }

    named_cert_t named_cert;
    named_cert.name = name;
    named_cert.cert = crypto::pem(certificate);
    named_cert.uuid = uuid_util::uuid_t::generate().string();
    const auto uuid = named_cert.uuid;

    std::lock_guard mutation {client_mutation_mutex};
    std::vector<named_cert_t> replaced;
    {
      std::lock_guard lock {client_auth_mutex()};
      auto candidate = client_root;
      std::erase_if(candidate.named_devices, [&](const named_cert_t &existing) {
        auto stored = crypto::x509(existing.cert);
        if (stored && X509_cmp(stored.get(), certificate.get()) == 0) {
          replaced.push_back(existing);
          return true;
        }
        return false;
      });
      named_cert.revision = ++authorization_revision;
      candidate.named_devices.emplace_back(std::move(named_cert));
      if (!save_state(candidate)) {
        return {};
      }
      publish_clients(std::move(candidate));
      rebuild_client_cert_chain();
    }
    for (const auto &old : replaced) {
      drain_clipboard_write(old.uuid);
      rtsp_stream::reconcile_client(old.uuid, old.cert, true);
    }
    return uuid;
  }

  /**
   * @brief Create launch session.
   *
   * @param host_audio Host audio.
   * @param args Arguments forwarded to the callable or parser.
   * @param identity Verified paired identity associated with this request.
   * @return Constructed launch session object.
   */
  std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session(bool host_audio, const args_t &args, const verified_client_t &identity) {
    auto launch_session = std::make_shared<rtsp_stream::launch_session_t>();

    launch_session->id = ++session_id_counter;

    auto rikey = util::from_hex_vec(get_arg(args, "rikey"), true);
    std::copy(rikey.cbegin(), rikey.cend(), std::back_inserter(launch_session->gcm_key));

    launch_session->host_audio = host_audio;
    auto mode = std::stringstream(get_arg(args, "mode", "0x0x0"));
    // Split mode by the char "x", to populate width/height/fps
    int x = 0;
    std::string segment;
    while (std::getline(mode, segment, 'x')) {
      if (x == 0) {
        launch_session->width = atoi(segment.c_str());
      }
      if (x == 1) {
        launch_session->height = atoi(segment.c_str());
      }
      if (x == 2) {
        launch_session->fps = atoi(segment.c_str());
      }
      x++;
    }
    launch_session->unique_id = (get_arg(args, "uniqueid", "unknown"));
    launch_session->appid = 0;  // Resolved only inside authorized serialized preparation.
    launch_session->enable_sops = util::from_view(get_arg(args, "sops", "0"));
    launch_session->surround_info = (int) util::from_view(get_arg(args, "surroundAudioInfo", "196610"));
    launch_session->surround_params = (get_arg(args, "surroundParams", ""));
    launch_session->continuous_audio = util::from_view(get_arg(args, "continuousAudio", "0"));
    launch_session->gcmap = (int) util::from_view(get_arg(args, "gcmap", "0"));
    launch_session->enable_hdr = util::from_view(get_arg(args, "hdrMode", "0"));

    // Encrypted RTSP is enabled with client reported corever >= 1
    auto corever = util::from_view(get_arg(args, "corever", "0"));
    if (corever >= 1) {
      launch_session->rtsp_cipher = crypto::cipher::gcm_t {
        launch_session->gcm_key,
        false
      };
      launch_session->rtsp_iv_counter = 0;
    }
    launch_session->rtsp_url_scheme = launch_session->rtsp_cipher ? "rtspenc://"s : "rtsp://"s;
    launch_session->client_uuid = identity.uuid;
    launch_session->client_cert = identity.cert;
    launch_session->client_name = identity.name;
    launch_session->authorization_revision = identity.revision;

    // Generate the unique identifiers for this connection that we will send later during RTSP handshake
    std::array<unsigned char, 8> raw_payload;
    RAND_bytes(raw_payload.data(), raw_payload.size());
    launch_session->av_ping_payload = util::hex_vec(raw_payload);
    RAND_bytes((unsigned char *) &launch_session->control_connect_data, sizeof(launch_session->control_connect_data));

    launch_session->iv.resize(16);
    uint32_t prepend_iv = util::endian::big<uint32_t>((int) util::from_view(get_arg(args, "rikeyid")));
    auto prepend_iv_p = (uint8_t *) &prepend_iv;
    std::copy(prepend_iv_p, prepend_iv_p + sizeof(prepend_iv), std::begin(launch_session->iv));
    return launch_session;
  }

  /**
   * @brief Write a completed response to the client waiting for PIN approval.
   *
   * @param sess Pairing session that owns the waiting response.
   * @param tree XML response body to write.
   * @return `true` when a live response was available.
   */
  bool write_pairing_response(pair_session_t &sess, const pt::ptree &tree) {
    std::ostringstream data;
    pt::write_xml(data, tree);

    auto &response = sess.async_insert_pin.response;
    if (response.has_left() && response.left()) {
      response.left()->close_connection_after_response = true;
      response.left()->write(data.str());
    } else if (response.has_right() && response.right()) {
      response.right()->write(data.str());
      response.right()->close_connection_after_response = true;
    } else {
      return false;
    }

    response = std::monostate {};
    return true;
  }

  /**
   * @brief Publish the final result of a pairing handshake.
   *
   * @param sess Pairing session whose waiter should be notified.
   * @param success Whether the client completed the authenticated handshake.
   */
  void complete_pairing(const pair_session_t &sess, const bool success) {
    {
      std::lock_guard lock {sess.completion->mutex};
      if (sess.completion->result.has_value()) {
        return;
      }
      sess.completion->result = success;
    }
    sess.completion->condition.notify_all();
  }

  /**
   * @brief Expire stale pairing sessions while the session mutex is held.
   *
   * @param now Monotonic time used to evaluate session deadlines.
   */
  void expire_pair_sessions_unlocked(const std::chrono::steady_clock::time_point now) {
    if (otp_invitation && otp_invitation->expires_at <= now) {
      otp_invitation.reset();
    }
    for (auto it = map_id_sess.begin(); it != map_id_sess.end();) {
      if (it->second.async_insert_pin.expires_at > now) {
        ++it;
        continue;
      }

      if (it->second.origin == pairing_origin_e::manual_pin) {
        pt::ptree tree;
        tree.put("root.paired", 0);
        tree.put("root.<xmlattr>.status_code", 408);
        tree.put("root.<xmlattr>.status_message", "Pairing session expired");
        write_pairing_response(it->second, tree);
      }
      complete_pairing(it->second, false);
      it = map_id_sess.erase(it);
    }
  }

  /**
   * @brief Close invitation issuance and settle admitted Artemis attempts under the registry mutex.
   */
  void close_otp_listener_unlocked() {
    otp_listener_running = false;
    otp_invitation.reset();
    std::erase_if(map_id_sess, [](const auto &entry) {
      if (entry.second.origin != pairing_origin_e::one_time_code) {
        return false;
      }
      complete_pairing(entry.second, false);
      return true;
    });
  }

  std::optional<otp_credentials_t> issue_one_time_pairing(std::string name) {
    if (!name.empty() && !is_valid_otp_pairing_name(name)) {
      return std::nullopt;
    }

    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(pairing_now_unlocked());
    if (!otp_listener_running) {
      return std::nullopt;
    }

    std::array<unsigned char, 16> passphrase {};
    std::array<unsigned char, 16> generation {};
    std::uint16_t pin_value = 0;
    auto scrub_entropy = util::fail_guard([&]() {
      OPENSSL_cleanse(passphrase.data(), passphrase.size());
      OPENSSL_cleanse(generation.data(), generation.size());
      OPENSSL_cleanse(&pin_value, sizeof(pin_value));
    });
    if (!otp_random_unlocked(passphrase.data(), static_cast<int>(passphrase.size())) || !otp_random_unlocked(generation.data(), static_cast<int>(generation.size()))) {
      return std::nullopt;
    }
    do {
      if (!otp_random_unlocked(reinterpret_cast<unsigned char *>(&pin_value), sizeof(pin_value))) {
        return std::nullopt;
      }
    } while (pin_value >= 60000);  // Keep a whole number of equally likely 10,000-value intervals.

    auto fresh = std::make_unique<otp_invitation_t>();
    fresh->credentials.pin = std::format("{:04}", pin_value % 10000);
    fresh->credentials.passphrase = util::hex_vec(passphrase, true);
    fresh->credentials.generation_id = util::hex_vec(generation, true);
    const auto lower_hex = [](char &c) {
      if (c >= 'A' && c <= 'F') {
        c += 'a' - 'A';
      }
    };
    std::ranges::for_each(fresh->credentials.passphrase, lower_hex);
    std::ranges::for_each(fresh->credentials.generation_id, lower_hex);
    fresh->credentials.expires_in = OTP_VALIDITY;
    fresh->name = name.empty() ? "Artemis" : std::move(name);
    fresh->expires_at = pairing_now_unlocked() + OTP_VALIDITY;
    std::optional<otp_credentials_t> credentials {fresh->credentials};
    otp_invitation = std::move(fresh);
    return credentials;
  }

  bool withdraw_one_time_pairing(const std::string_view generation_id) {
    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(pairing_now_unlocked());
    if (!otp_invitation || otp_invitation->credentials.generation_id != generation_id) {
      return false;
    }
    otp_invitation.reset();
    return true;
  }

  pair_session_insert_e insert_pair_session(pair_session_t sess, std::string &pairing_id, const bool replace_abandoned_manual) {
    std::scoped_lock lock {map_id_sess_mutex()};
    const auto now = pairing_now_unlocked();
    expire_pair_sessions_unlocked(now);
    pairing_id.clear();

    const auto previous = map_id_sess.find(sess.client.uniqueID);
    if (previous != map_id_sess.end() && (!replace_abandoned_manual || previous->second.origin != pairing_origin_e::manual_pin || previous->second.last_phase == PAIR_PHASE::NONE)) {
      return pair_session_insert_e::ALREADY_EXISTS;
    }
    if (previous == map_id_sess.end() && map_id_sess.size() >= MAX_PENDING_PAIRING_SESSIONS) {
      return pair_session_insert_e::FULL;
    }

    do {
      pairing_id = crypto::rand_alphabet(PAIRING_ID_SIZE, "0123456789abcdef"sv);
    } while (std::ranges::any_of(map_id_sess, [&](const auto &entry) {
      return entry.second.async_insert_pin.id == pairing_id;
    }));

    sess.async_insert_pin.id = pairing_id;
    sess.async_insert_pin.expires_at = now + PAIRING_SESSION_TIMEOUT;
    if (previous == map_id_sess.end()) {
      map_id_sess.try_emplace(sess.client.uniqueID, std::move(sess));
    } else {
      // A fresh manual certificate request can replace an abandoned manual handshake and wake its waiter.
      complete_pairing(previous->second, false);
      previous->second = std::move(sess);
    }
    return pair_session_insert_e::ADDED;
  }

  /**
   * @brief Verify that every byte of a parameter is an ASCII hexadecimal digit.
   */
  bool is_ascii_hex(const std::string_view value) {
    return std::ranges::all_of(value, [](char character) {
      return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F');
    });
  }

  bool is_valid_pairing_id(const std::string_view pairing_id) {
    return pairing_id.size() == PAIRING_ID_SIZE && is_ascii_hex(pairing_id);
  }

  bool is_valid_pairing_pin(const std::string_view pin) {
    return pin.size() == 4 && std::ranges::all_of(pin, [](const char character) {
             return character >= '0' && character <= '9';
           });
  }

  bool is_valid_pairing_name(const std::string_view name) {
    return !name.empty() && name.size() <= MAX_PAIRING_CLIENT_NAME_SIZE;
  }

  bool is_valid_otp_pairing_name(const std::string_view name) {
    return is_valid_pairing_name(name) && std::ranges::none_of(name, [](unsigned char c) {
             return c < 0x20 || c == 0x7F;
           });
  }

  void expire_pair_sessions(const std::chrono::steady_clock::time_point now) {
    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(now);
  }

  std::vector<pending_pairing_t> get_pending_pairings() {
    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(pairing_now_unlocked());

    std::vector<const pair_session_t *> pending_sessions;
    pending_sessions.reserve(map_id_sess.size());
    for (const auto &[_, sess] : map_id_sess) {
      if (sess.origin == pairing_origin_e::manual_pin && sess.last_phase == PAIR_PHASE::NONE) {
        pending_sessions.push_back(&sess);
      }
    }
    std::ranges::sort(pending_sessions, {}, [](const pair_session_t *sess) {
      return sess->async_insert_pin.expires_at;
    });

    std::vector<pending_pairing_t> result;
    result.reserve(pending_sessions.size());
    for (const auto *sess : pending_sessions) {
      result.push_back({
        .id = sess->async_insert_pin.id,
        .name = sess->async_insert_pin.device_name,
        .address = sess->async_insert_pin.address,
      });
    }
    return result;
  }

  bool cancel_pairing(const std::string_view pairing_id) {
    if (!is_valid_pairing_id(pairing_id)) {
      return false;
    }

    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(pairing_now_unlocked());

    const auto sess_it = std::ranges::find_if(map_id_sess, [&](const auto &entry) {
      return entry.second.last_phase == PAIR_PHASE::NONE && entry.second.async_insert_pin.id == pairing_id;
    });
    if (sess_it == map_id_sess.end()) {
      return false;
    }

    pt::ptree tree;
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", 400);
    tree.put("root.<xmlattr>.status_message", "Pairing request cancelled by operator");
    write_pairing_response(sess_it->second, tree);
    complete_pairing(sess_it->second, false);
    map_id_sess.erase(sess_it);
    return true;
  }

  void remove_session(const pair_session_t &sess) {
    std::scoped_lock lock {map_id_sess_mutex()};
    if (const auto sess_it = map_id_sess.find(sess.client.uniqueID); sess_it != map_id_sess.end()) {
      complete_pairing(sess_it->second, false);
      map_id_sess.erase(sess_it);
    }
  }

  /**
   * @brief Return the GameStream pairing failure response.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param status_msg Status msg.
   */
  void fail_pair(pair_session_t &sess, pt::ptree &tree, const std::string &status_msg) {
    tree.put("root.paired", 0);
    tree.put("root.<xmlattr>.status_code", 400);
    tree.put("root.<xmlattr>.status_message", status_msg);
    sess.failed = true;
    complete_pairing(sess, false);
  }

  /**
   * @brief Return the server certificate text for pairing responses.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param pin PIN supplied by the client during pairing.
   */
  void getservercert(pair_session_t &sess, pt::ptree &tree, const std::string &pin) {
    if (sess.last_phase != PAIR_PHASE::NONE) {
      fail_pair(sess, tree, "Out of order call to getservercert");
      return;
    }
    sess.last_phase = PAIR_PHASE::GETSERVERCERT;

    if (sess.async_insert_pin.salt.size() < 32) {
      fail_pair(sess, tree, "Salt too short");
      return;
    }
    if (sess.origin == pairing_origin_e::one_time_code && conf_intern.servercert.empty()) {
      fail_pair(sess, tree, "Pairing certificate unavailable");
      return;
    }

    std::string_view salt_view {sess.async_insert_pin.salt.data(), 32};

    auto salt = util::from_hex<std::array<uint8_t, 16>>(salt_view, true);

    auto key = crypto::gen_aes_key(salt, pin);
    sess.cipher_key = std::make_unique<crypto::aes_t>(key);

    tree.put("root.paired", 1);
    tree.put("root.plaincert", util::hex_vec(conf_intern.servercert, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Handle the client-challenge phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param challenge Client challenge bytes from the pairing request.
   */
  void clientchallenge(pair_session_t &sess, pt::ptree &tree, const std::string &challenge) {
    if (sess.last_phase != PAIR_PHASE::GETSERVERCERT) {
      fail_pair(sess, tree, "Out of order call to clientchallenge");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTCHALLENGE;

    if (!sess.cipher_key) {
      fail_pair(sess, tree, "Cipher key not set");
      return;
    }
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    std::vector<uint8_t> decrypted;
    if (cipher.decrypt(challenge, decrypted) != 0 && sess.origin == pairing_origin_e::one_time_code) {
      fail_pair(sess, tree, "Invalid client challenge");
      return;
    }

    auto x509 = crypto::x509(conf_intern.servercert);
    auto sign = crypto::signature(x509);
    auto serversecret = crypto::rand(16);

    decrypted.insert(std::end(decrypted), std::begin(sign), std::end(sign));
    decrypted.insert(std::end(decrypted), std::begin(serversecret), std::end(serversecret));

    auto hash = crypto::hash({(char *) decrypted.data(), decrypted.size()});
    auto serverchallenge = crypto::rand(16);

    std::string plaintext;
    plaintext.reserve(hash.size() + serverchallenge.size());

    plaintext.insert(std::end(plaintext), std::begin(hash), std::end(hash));
    plaintext.insert(std::end(plaintext), std::begin(serverchallenge), std::end(serverchallenge));

    std::vector<uint8_t> encrypted;
    if (cipher.encrypt(plaintext, encrypted) != 0 && sess.origin == pairing_origin_e::one_time_code) {
      fail_pair(sess, tree, "Pairing challenge response unavailable");
      return;
    }

    sess.serversecret = std::move(serversecret);
    sess.serverchallenge = std::move(serverchallenge);

    tree.put("root.paired", 1);
    tree.put("root.challengeresponse", util::hex_vec(encrypted, true));
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Handle the server-challenge response phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param encrypted_response Encrypted response.
   */
  void serverchallengeresp(pair_session_t &sess, pt::ptree &tree, const std::string &encrypted_response) {
    if (sess.last_phase != PAIR_PHASE::CLIENTCHALLENGE) {
      fail_pair(sess, tree, "Out of order call to serverchallengeresp");
      return;
    }
    sess.last_phase = PAIR_PHASE::SERVERCHALLENGERESP;

    if (!sess.cipher_key || sess.serversecret.empty()) {
      fail_pair(sess, tree, "Cipher key or serversecret not set");
      return;
    }

    std::vector<uint8_t> decrypted;
    crypto::cipher::ecb_t cipher(*sess.cipher_key, false);

    if (cipher.decrypt(encrypted_response, decrypted) != 0 && sess.origin == pairing_origin_e::one_time_code) {
      fail_pair(sess, tree, "Invalid server challenge response");
      return;
    }

    sess.clienthash = std::move(decrypted);

    auto serversecret = sess.serversecret;
    auto sign = crypto::sign256(crypto::pkey(conf_intern.pkey), serversecret);

    serversecret.insert(std::end(serversecret), std::begin(sign), std::end(sign));

    tree.put("root.pairingsecret", util::hex_vec(serversecret, true));
    tree.put("root.paired", 1);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Handle the client pairing-secret phase of GameStream pairing.
   *
   * @param sess Pairing session that owns the request state.
   * @param tree XML property tree used for the response body.
   * @param client_pairing_secret Client pairing secret.
   */
  void clientpairingsecret(pair_session_t &sess, pt::ptree &tree, const std::string &client_pairing_secret) {
    if (sess.last_phase != PAIR_PHASE::SERVERCHALLENGERESP) {
      fail_pair(sess, tree, "Out of order call to clientpairingsecret");
      return;
    }
    sess.last_phase = PAIR_PHASE::CLIENTPAIRINGSECRET;

    auto &client = sess.client;

    if (client_pairing_secret.size() <= 16) {
      fail_pair(sess, tree, "Client pairing secret too short");
      return;
    }

    std::string_view secret {client_pairing_secret.data(), 16};
    std::string_view sign {client_pairing_secret.data() + secret.size(), client_pairing_secret.size() - secret.size()};

    auto x509 = crypto::x509(client.cert);
    if (!x509) {
      fail_pair(sess, tree, "Invalid client certificate");
      return;
    }
    auto x509_sign = crypto::signature(x509);

    std::string data;
    data.reserve(sess.serverchallenge.size() + x509_sign.size() + secret.size());

    data.insert(std::end(data), std::begin(sess.serverchallenge), std::end(sess.serverchallenge));
    data.insert(std::end(data), std::begin(x509_sign), std::end(x509_sign));
    data.insert(std::end(data), std::begin(secret), std::end(secret));

    auto hash = crypto::hash(data);

    // if hash not correct, probably MITM
    bool same_hash = hash.size() == sess.clienthash.size() && std::equal(hash.begin(), hash.end(), sess.clienthash.begin());
    auto verify = crypto::verify256(crypto::x509(client.cert), secret, sign);
    bool paired = false;
    if (same_hash && verify) {
      // The client is now successfully paired and will be authorized to connect
      paired = !add_authorized_client(client.name, std::move(client.cert)).empty();
    }

    tree.put("root.paired", paired ? 1 : 0);
    tree.put("root.<xmlattr>.status_code", 200);
    complete_pairing(sess, paired);
  }

  template<class T>
  struct tunnel;

  /**
   * @brief HTTPS tunnel session used for encrypted client requests.
   */
  template<>
  struct tunnel<SunshineHTTPS> {
    static auto constexpr to_string = "HTTPS"sv;  ///< To string.
  };

  /**
   * @brief Plain HTTP server wrapper used for non-TLS endpoints.
   */
  template<>
  struct tunnel<SimpleWeb::HTTP> {
    static auto constexpr to_string = "NONE"sv;  ///< To string.
  };

  /**
   * @brief Write req details to the log.
   *
   * @param request HTTP request data from the client.
   */
  template<class T>
  void print_req(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    BOOST_LOG(debug) << "TUNNEL :: "sv << tunnel<T>::to_string;

    BOOST_LOG(debug) << "METHOD :: "sv << request->method;
    BOOST_LOG(debug) << "DESTINATION :: "sv << request->path;

    for (auto &[name, val] : request->header) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;

    for (auto &[name, val] : request->parse_query_string()) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;
  }

  /**
   * @brief Return a GameStream HTTP not-found response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void not_found(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    pt::ptree tree;
    tree.put("root.<xmlattr>.status_code", 404);

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());

    *response
      << "HTTP/1.1 404 NOT FOUND\r\n"
      << data.str();

    response->close_connection_after_response = true;
  }

  /**
   * @brief Serialize one immediate GameStream pairing response.
   */
  template<class Response>
  bool write_pairing_result(const std::shared_ptr<Response> &response, const pt::ptree &tree) {
    std::ostringstream data;
    pt::write_xml(data, tree);
    if (!data) {
      return false;
    }
    response->write(data.str());
    response->close_connection_after_response = true;
    return static_cast<bool>(*response);
  }

  /**
   * @brief Send an interim OTP response and discard that exact claim if delivery fails.
   */
  template<class Response>
  bool send_otp_step_unlocked(const std::shared_ptr<Response> &response, const pt::ptree &tree, const pair_session_t &session) {
    std::function<void(const boost::system::error_code &)> on_send = [id = session.client.uniqueID, claim = session.completion](const boost::system::error_code &error) {
      if (!error) {
        return;
      }
      std::scoped_lock lock {map_id_sess_mutex()};
      const auto it = map_id_sess.find(id);
      if (it != map_id_sess.end() && it->second.completion == claim) {
        complete_pairing(it->second, false);
        map_id_sess.erase(it);
      }
    };
    if (!write_pairing_result(response, tree)) {
      return false;
    }
#ifdef SUNSHINE_TESTS
    if (otp_delivery_failure_observer) {
      otp_delivery_failure_observer([on_send]() {
        on_send(boost::system::errc::make_error_code(boost::system::errc::connection_reset));
      });
    }
#endif
    response->send(std::move(on_send));
    return true;
  }

  /**
   * @brief Return the only value of a case-insensitive query parameter, when present exactly once.
   */
  const std::string *single_pairing_arg(const args_t &args, const char *name) {
    auto [first, last] = args.equal_range(name);
    return first != last && std::next(first) == last ? &first->second : nullptr;
  }

  /**
   * @brief Parse a complete, single PEM certificate after validating the encoded parameter.
   */
  std::string parse_otp_certificate(const std::string &encoded_cert) {
    auto certificate = util::from_hex_vec(encoded_cert, true);
    constexpr auto begin = "-----BEGIN CERTIFICATE-----"sv;
    constexpr auto end = "-----END CERTIFICATE-----"sv;
    const auto end_pos = certificate.find(end, begin.size());
    if (!certificate.starts_with(begin) || end_pos == std::string::npos) {
      return {};
    }
    const auto pem = std::string_view {certificate};
    const auto is_pem_whitespace = [](char c) {
      return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    const auto body = pem.substr(begin.size(), end_pos - begin.size());
    if (!std::ranges::all_of(body, [&](char c) {
          return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                 c == '+' || c == '/' || c == '=' || is_pem_whitespace(c);
        }) ||
        !std::ranges::all_of(pem.substr(end_pos + end.size()), is_pem_whitespace)) {
      return {};
    }
    return canonical_certificate_pem(certificate);
  }

  /**
   * @brief Verify the Artemis proof over the PIN, transmitted salt text and passphrase.
   */
  bool verify_otp_proof(const otp_credentials_t &credentials, const std::string_view salt, const std::array<unsigned char, OTP_DIGEST_SIZE> &proof) {
    std::string message;
    message.reserve(credentials.pin.size() + salt.size() + credentials.passphrase.size());
    std::array<unsigned char, OTP_DIGEST_SIZE> expected {};
    auto scrub_message = util::fail_guard([&]() {
      OPENSSL_cleanse(message.data(), message.size());
      OPENSSL_cleanse(expected.data(), expected.size());
    });
    message.append(credentials.pin);
    message.append(salt);
    message.append(credentials.passphrase);
    unsigned int expected_size = 0;
    return EVP_Digest(message.data(), message.size(), expected.data(), &expected_size, EVP_sha256(), nullptr) == 1 &&
           expected_size == expected.size() &&
           CRYPTO_memcmp(expected.data(), proof.data(), proof.size()) == 0;
  }

  /**
   * @brief Claim an Artemis invitation and start the existing certificate handshake.
   */
  template<class Response>
  void start_otp_pairing(const std::shared_ptr<Response> &response, const args_t &args) {
    const auto reject = [&]() {
      pt::ptree tree;
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "One-time pairing request rejected");
      write_pairing_result(response, tree);
    };

    const auto *phrase = single_pairing_arg(args, "phrase");
    const auto *id = single_pairing_arg(args, "uniqueid");
    const auto *proof_hex = single_pairing_arg(args, "otpauth");
    const auto *salt = single_pairing_arg(args, "salt");
    const auto *cert_hex = single_pairing_arg(args, "clientcert");
    if (!phrase || *phrase != "getservercert"sv || args.contains("clientchallenge") || args.contains("serverchallengeresp") || args.contains("clientpairingsecret") || !id || id->empty() || id->size() > MAX_OTP_SESSION_ID_SIZE || !std::ranges::all_of(*id, [](unsigned char c) {
          return c >= 0x21 && c <= 0x7E;
        }) ||
        !proof_hex || proof_hex->size() != OTP_DIGEST_SIZE * 2 || !is_ascii_hex(*proof_hex) || !salt || salt->size() != 32 || !is_ascii_hex(*salt) || !cert_hex || cert_hex->empty() || cert_hex->size() > MAX_OTP_CERT_HEX_SIZE || cert_hex->size() % 2 != 0 || !is_ascii_hex(*cert_hex)) {
      reject();
      return;
    }
    const auto proof = util::from_hex<std::array<unsigned char, OTP_DIGEST_SIZE>>(*proof_hex, true);

    std::scoped_lock lock {map_id_sess_mutex()};
    const auto now = pairing_now_unlocked();
    expire_pair_sessions_unlocked(now);
    if (!otp_invitation || map_id_sess.contains(*id) || map_id_sess.size() >= MAX_PENDING_PAIRING_SESSIONS || !verify_otp_proof(otp_invitation->credentials, *salt, proof)) {
      reject();
      return;
    }

    auto certificate = parse_otp_certificate(*cert_hex);
    if (certificate.empty() || otp_invitation->expires_at <= pairing_now_unlocked()) {
      expire_pair_sessions_unlocked(pairing_now_unlocked());
      reject();
      return;
    }

    // Claim before preparing the certificate response so a failed preparation cannot rearm the invitation.
    auto invitation = std::move(otp_invitation);
    pair_session_t session;
    session.client.uniqueID = *id;
    session.client.cert = std::move(certificate);
    session.client.name = std::move(invitation->name);
    session.async_insert_pin.salt = *salt;
    session.async_insert_pin.expires_at = std::min(now + PAIRING_SESSION_TIMEOUT, invitation->expires_at);
    session.origin = pairing_origin_e::one_time_code;

    pt::ptree tree;
    getservercert(session, tree, invitation->credentials.pin);
    invitation.reset();
    if (session.failed) {
      reject();
      return;
    }
    const auto it = map_id_sess.try_emplace(*id, std::move(session)).first;
    auto remove_incomplete_claim = util::fail_guard([&]() {
      complete_pairing(it->second, false);
      map_id_sess.erase(it);
    });
    if (send_otp_step_unlocked(response, tree, it->second)) {
      remove_incomplete_claim.disable();
    }
  }

  /**
   * @brief Start a GameStream pairing session for a `getservercert` request.
   *
   * @tparam T HTTP server transport type.
   * @param response HTTP response retained while Web UI PIN approval is pending.
   * @param request HTTP request containing the client pairing parameters.
   * @param args Parsed request query parameters.
   * @param tree XML property tree used for immediate responses.
   * @param unique_id Client-provided pairing-session identifier.
   * @return `true` when the response remains pending for Web UI PIN approval.
   */
  template<class T>
  bool start_pairing_session(
    const std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> &response,
    const std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> &request,
    const args_t &args,
    pt::ptree &tree,
    const std::string &unique_id
  ) {
    const bool pin_stdin = config::sunshine.flags[config::flag::PIN_STDIN];
    pair_session_t fresh_sess;
    fresh_sess.client.uniqueID = unique_id;
    fresh_sess.client.cert = util::from_hex_vec(get_arg(args, "clientcert"), true);
    fresh_sess.async_insert_pin.salt = get_arg(args, "salt");
    fresh_sess.async_insert_pin.device_name = get_arg(args, "devicename");
    fresh_sess.async_insert_pin.address = net::addr_to_normalized_string(request->remote_endpoint().address());
    if (!pin_stdin) {
      fresh_sess.async_insert_pin.response = response;
    }

    std::string pairing_id;
    const auto insert_result = insert_pair_session(std::move(fresh_sess), pairing_id, true);
    switch (insert_result) {
      using enum pair_session_insert_e;

      case ALREADY_EXISTS:
        tree.put("root.paired", 0);
        tree.put("root.<xmlattr>.status_code", 409);
        tree.put("root.<xmlattr>.status_message", "A pairing session with this uniqueid already exists");
        return false;
      case FULL:
        tree.put("root.paired", 0);
        tree.put("root.<xmlattr>.status_code", 503);
        tree.put("root.<xmlattr>.status_message", "Too many pending pairing sessions");
        return false;
      case ADDED:
        break;
      default:
        // All enumerators are handled above; any other value cannot occur.
        std::unreachable();
    }

    if (!pin_stdin) {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
      system_tray::update_tray_require_pin();
#endif
      return true;
    }

    std::string pin;
    std::cout << "Please insert pin: "sv;
    std::getline(std::cin, pin);

    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(pairing_now_unlocked());
    const auto sess_it = map_id_sess.find(unique_id);
    if (sess_it == map_id_sess.end() || sess_it->second.async_insert_pin.id != pairing_id) {
      tree.put("root.paired", 0);
      tree.put("root.<xmlattr>.status_code", 408);
      tree.put("root.<xmlattr>.status_message", "Pairing session expired");
      return false;
    }

    getservercert(sess_it->second, tree, pin);
    if (sess_it->second.failed) {
      map_id_sess.erase(sess_it);
    }
    return false;
  }

  /**
   * @brief Advance the certificate handshake, returning whether it reached a terminal state.
   */
  bool advance_pairing_session(pair_session_t &session, const args_t &args, pt::ptree &tree) {
    if (const auto challenge_it = args.find("clientchallenge"); challenge_it != args.end()) {
      auto challenge = util::from_hex_vec(challenge_it->second, true);
      clientchallenge(session, tree, challenge);
    } else if (const auto response_it = args.find("serverchallengeresp"); response_it != args.end()) {
      auto encrypted_response = util::from_hex_vec(response_it->second, true);
      serverchallengeresp(session, tree, encrypted_response);
    } else if (const auto secret_it = args.find("clientpairingsecret"); secret_it != args.end()) {
      auto pairingsecret = util::from_hex_vec(secret_it->second, true);
      clientpairingsecret(session, tree, pairingsecret);
      return true;
    } else {
      fail_pair(session, tree, "Invalid pairing request");
    }
    return session.failed;
  }

  /**
   * @brief Dispatch the top-level GameStream pairing request by phase.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void pair(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    BOOST_LOG(debug) << "GameStream pairing request";
    const auto args = request->parse_query_string();
    if (args.contains("otpauth")) {
      start_otp_pairing(response, args);
      return;
    }

    pt::ptree tree;
    auto fg = util::fail_guard([&tree, &response]() {
      write_pairing_result(response, tree);
    });

    if (args.find("uniqueid"s) == std::end(args)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing uniqueid parameter");

      return;
    }

    auto uniqID {get_arg(args, "uniqueid")};

    const auto phrase_it = args.find("phrase");
    if (phrase_it != std::end(args) && phrase_it->second == "getservercert"sv) {
      if (start_pairing_session<T>(response, request, args, tree, uniqID)) {
        fg.disable();
      }
      return;
    }
    if (phrase_it != std::end(args) && phrase_it->second == "pairchallenge"sv) {
      tree.put("root.paired", 1);
      tree.put("root.<xmlattr>.status_code", 200);
      return;
    }

    std::scoped_lock lock {map_id_sess_mutex()};
    expire_pair_sessions_unlocked(pairing_now_unlocked());
    auto sess_it = map_id_sess.find(uniqID);
    if (sess_it == std::end(map_id_sess)) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Invalid uniqueid");

      return;
    }

    auto &session = sess_it->second;
    if (session.origin == pairing_origin_e::one_time_code) {
      fg.disable();
      auto remove_incomplete_claim = util::fail_guard([&]() {
        complete_pairing(session, false);
        map_id_sess.erase(sess_it);
      });
      if (advance_pairing_session(session, args, tree)) {
        write_pairing_result(response, tree);
      } else if (send_otp_step_unlocked(response, tree, session)) {
        remove_incomplete_claim.disable();
      }
    } else if (advance_pairing_session(session, args, tree)) {
      map_id_sess.erase(sess_it);
    }
  }

  bool pin(const std::string_view pairing_id, const std::string &pin, std::string name) {
    if (!is_valid_pairing_id(pairing_id) || !is_valid_pairing_pin(pin) || !is_valid_pairing_name(name)) {
      return false;
    }

    std::shared_ptr<pairing_completion_t> completion;
    auto completion_deadline = std::chrono::steady_clock::time_point::min();
    {
      std::scoped_lock lock {map_id_sess_mutex()};
      const auto now = pairing_now_unlocked();
      expire_pair_sessions_unlocked(now);
      const auto sess_it = std::ranges::find_if(map_id_sess, [&](const auto &entry) {
        return entry.second.last_phase == PAIR_PHASE::NONE && entry.second.async_insert_pin.id == pairing_id;
      });
      if (sess_it == map_id_sess.end()) {
        return false;
      }

      auto &sess = sess_it->second;
      pt::ptree tree;
      getservercert(sess, tree, pin);
      if (!sess.failed) {
        sess.client.name = std::move(name);
      }

      if (!write_pairing_response(sess, tree) || sess.failed) {
        complete_pairing(sess, false);
        map_id_sess.erase(sess_it);
        return false;
      }

      completion = sess.completion;
      completion_deadline = std::min(sess.async_insert_pin.expires_at, now + config::stream.ping_timeout);
    }

    {
      std::unique_lock lock {completion->mutex};
      if (completion->condition.wait_until(lock, completion_deadline, [&completion]() {
            return completion->result.has_value();
          })) {
        return *completion->result;
      }
    }

    std::scoped_lock lock {map_id_sess_mutex()};
    if (const auto sess_it = std::ranges::find_if(map_id_sess, [&](const auto &entry) {
          return entry.second.async_insert_pin.id == pairing_id && entry.second.completion == completion;
        });
        sess_it != map_id_sess.end()) {
      complete_pairing(sess_it->second, false);
      map_id_sess.erase(sess_it);
    }
    return false;
  }

  uint32_t get_codec_mode_flags() {
    uint32_t codec_mode_flags = SCM_H264;
    if (video::last_encoder_probe_supported_yuv444_for_codec[0]) {
      codec_mode_flags |= SCM_H264_HIGH8_444;
    }
    if (video::active_hevc_mode >= 2) {
      codec_mode_flags |= SCM_HEVC;
      if (video::last_encoder_probe_supported_yuv444_for_codec[1]) {
        codec_mode_flags |= SCM_HEVC_REXT8_444;
      }
    }
    if ((video::active_hevc_mode == 3 || video::active_hevc_mode == 5) && video::last_encoder_probe_supported_dynamic_range_for_codec[1]) {
      codec_mode_flags |= SCM_HEVC_MAIN10;
    }
    if ((video::active_hevc_mode == 4 || video::active_hevc_mode == 5) && video::last_encoder_probe_supported_dynamic_range_yuv444_for_codec[1]) {
      codec_mode_flags |= SCM_HEVC_REXT10_444;
    }

    if (video::active_av1_mode >= 2) {
      codec_mode_flags |= SCM_AV1_MAIN8;
      if (video::last_encoder_probe_supported_yuv444_for_codec[2]) {
        codec_mode_flags |= SCM_AV1_HIGH8_444;
      }
    }
    if ((video::active_av1_mode == 3 || video::active_av1_mode == 5) && video::last_encoder_probe_supported_dynamic_range_for_codec[2]) {
      codec_mode_flags |= SCM_AV1_MAIN10;
    }
    if ((video::active_av1_mode == 4 || video::active_av1_mode == 5) && video::last_encoder_probe_supported_dynamic_range_yuv444_for_codec[2]) {
      codec_mode_flags |= SCM_AV1_HIGH10_444;
    }
    return codec_mode_flags;
  }

  /**
   * @brief Build the GameStream server-info response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  template<class T>
  void serverinfo(std::shared_ptr<typename SimpleWeb::ServerBase<T>::Response> response, std::shared_ptr<typename SimpleWeb::ServerBase<T>::Request> request) {
    print_req<T>(request);

    int pair_status = 0;
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      auto args = request->parse_query_string();
      auto clientID = args.find("uniqueid"s);

      if (clientID != std::end(args)) {
        pair_status = 1;
      }
    }

    auto local_endpoint = request->local_endpoint();

    pt::ptree tree;

    tree.put("root.<xmlattr>.status_code", 200);
    tree.put("root.hostname", config::nvhttp.sunshine_name);

    tree.put("root.appversion", VERSION);
    tree.put("root.GfeVersion", GFE_VERSION);
    tree.put("root.uniqueid", http::unique_id);
    tree.put("root.HttpsPort", net::map_port(PORT_HTTPS));
    tree.put("root.ExternalPort", net::map_port(PORT_HTTP));
    tree.put("root.MaxLumaPixelsHEVC", video::active_hevc_mode > 1 ? "1869449984" : "0");

    // Only include the MAC address for requests sent from paired clients over HTTPS.
    // For HTTP requests, use a placeholder MAC address that Moonlight knows to ignore.
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      tree.put("root.mac", platf::get_mac_address(net::addr_to_normalized_string(local_endpoint.address())));
    } else {
      tree.put("root.mac", "00:00:00:00:00:00");
    }

    // Moonlight clients track LAN IPv6 addresses separately from LocalIP which is expected to
    // always be an IPv4 address. If we return that same IPv6 address here, it will clobber the
    // stored LAN IPv4 address. To avoid this, we need to return an IPv4 address in this field
    // when we get a request over IPv6.
    //
    // HACK: We should return the IPv4 address of local interface here, but we don't currently
    // have that implemented. For now, we will emulate the behavior of GFE+GS-IPv6-Forwarder,
    // which returns 127.0.0.1 as LocalIP for IPv6 connections. Moonlight clients with IPv6
    // support know to ignore this bogus address.
    if (local_endpoint.address().is_v6() && !local_endpoint.address().to_v6().is_v4_mapped()) {
      tree.put("root.LocalIP", "127.0.0.1");
    } else {
      tree.put("root.LocalIP", net::addr_to_normalized_string(local_endpoint.address()));
    }

    const uint32_t codec_mode_flags = get_codec_mode_flags();
    tree.put("root.ServerCodecModeSupport", codec_mode_flags);

    if (!config::nvhttp.external_ip.empty()) {
      tree.put("root.ExternalIP", config::nvhttp.external_ip);
    }

    permissions::mask_t grant = 0;
    if constexpr (std::is_same_v<SunshineHTTPS, T>) {
      if (const auto identity = request_client_identity(request)) {
        grant = identity->permissions;
      }
    }
#ifndef _WIN32
    grant &= ~(permissions::clipboard_read | permissions::clipboard_write);
#endif
    tree.put("root.Permission", grant);
    std::pair<int, std::string> current_application {0, ""};
    if (permissions::allows(grant, permissions::view)) {
      const auto snapshot = proc::proc.published_snapshot();
      current_application = {snapshot->lifetime.appid, snapshot->lifetime.app_uuid};
      rtsp_stream::refresh_process_liveness();
    }
    const auto current_appid = current_application.first;
    tree.put("root.PairStatus", pair_status);
    tree.put("root.currentgame", current_appid);
    tree.put("root.currentgameuuid", current_application.second);
    tree.put("root.state", current_appid > 0 ? "SUNSHINE_SERVER_BUSY" : "SUNSHINE_SERVER_FREE");

    std::ostringstream data;

    pt::write_xml(data, tree);
    response->write(data.str());
    response->close_connection_after_response = true;
  }

  nlohmann::json get_all_clients() {
    nlohmann::json named_cert_nodes = nlohmann::json::array();
    std::lock_guard lock {client_auth_mutex()};
    for (const auto &named_cert : client_root.named_devices) {
      nlohmann::json named_cert_node;
      named_cert_node["name"] = named_cert.name;
      named_cert_node["uuid"] = named_cert.uuid;
      named_cert_node["enabled"] = named_cert.enabled;
      named_cert_node["permissions"] = named_cert.permissions;
      named_cert_node["display"] = display_policy::serialize_device(named_cert.display);
      named_cert_node["display_valid"] = named_cert.display_valid;
      named_cert_nodes.push_back(named_cert_node);
    }

    return named_cert_nodes;
  }

  /**
   * @brief Build the GameStream application list response.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void applist(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);
    const auto identity = request_client_identity(request);
    if (!identity) {
      unauthorized(std::move(response), std::move(request));
      return;
    }
    const auto published = proc::proc.published_snapshot();
    auto refreshed = std::make_shared<int>(published->operation_in_progress ? 200 : 503);
    try {
      auto operation = rtsp_stream::process_operation([file = config::stream.file_apps, identity = *identity, refreshed]() {
        const auto state = proc::proc.lock_state();
        const auto current = current_client(identity.uuid, identity.cert);
        if (!current || current->revision != identity.revision || !permissions::allows(current->permissions, permissions::list)) {
          return;
        }
        *refreshed = proc::read_catalog_now(file).status;
      });
      if (!published->operation_in_progress) {
        operation.get();
      }
    } catch (...) {}

    pt::ptree tree;

    auto g = util::fail_guard([&tree, &response]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    auto &apps = tree.add_child("root", pt::ptree {});

    apps.put("<xmlattr>.status_code", 200);
    if (!published->operation_in_progress && *refreshed != 200) {
      apps.put("<xmlattr>.status_code", 503);
      return;
    }

    std::size_t index = 0;
    const auto current = current_client(identity->uuid, identity->cert);
    if (!current || current->revision != identity->revision || !permissions::allows(current->permissions, permissions::list)) {
      apps.put("<xmlattr>.status_code", 403);
      return;
    }
    const auto observation = published->operation_in_progress ? published : proc::proc.published_snapshot();
    for (const auto &proc : *observation->apps) {
      pt::ptree app;

      app.put("IsHdrSupported"s, video::active_hevc_mode >= 3 ? 1 : 0);
      app.put("AppTitle"s, proc.name);
      app.put("ID", proc.id);
      app.put("UUID", proc.uuid);
      app.put("IDX", index++);

      apps.push_back(std::make_pair("App", app));
    }
    if (observation->input_only_id > 0 && permissions::allows(current->permissions, permissions::view)) {
      pt::ptree app;
      app.put("IsHdrSupported", 0);
      app.put("AppTitle", "Remote Input");
      app.put("ID", observation->input_only_id);
      app.put("UUID", proc::catalog::input_only_uuid);
      app.put("IDX", index);
      apps.push_back(std::make_pair("App", app));
    }
  }

  /** @brief Decoded Artemis virtual-display intent for a stream request. */
  enum class virtual_display_intent_e {
    default_policy,  ///< No client opt-in. Host, app and device preferences still apply.
    requested,  ///< Require Virtual when preparing a fresh source.
    invalid  ///< A repeated, empty or unsupported option.
  };

  /**
   * @brief Classify virtualDisplay without affecting admission or source policy.
   * @param args Case-insensitive query arguments with decoded values.
   * @return The intent from the single option, or the default policy when absent.
   */
  virtual_display_intent_e virtual_display_intent(const args_t &args) {
    const auto [first, last] = args.equal_range("virtualDisplay");
    if (first == last) {
      return virtual_display_intent_e::default_policy;
    }
    if (std::next(first) == last) {
      if (first->second == "0") {
        return virtual_display_intent_e::default_policy;
      }
      if (first->second == "1") {
        return virtual_display_intent_e::requested;
      }
    }
    return virtual_display_intent_e::invalid;
  }

  /**
   * @brief Prepare an authorized launch or join before exposing an RTSP admission.
   * @param resuming Whether the request resumes the currently selected application.
   * @param host_audio Host audio preference retained across resume requests.
   * @param response Protocol response.
   * @param request Original authenticated HTTPS request.
   * @param identity Request-bound original paired identity.
   */
  void prepare_stream(bool resuming, bool &host_audio, resp_https_t response, req_https_t request, const verified_client_t &identity) {
    print_req<SunshineHTTPS>(request);
    pt::ptree tree;
    const auto result_field = resuming ? "root.resume" : "root.gamesession";
    tree.put(result_field, 0);
    auto respond = util::fail_guard([&]() {
      std::ostringstream data;
      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });
    auto args = request->parse_query_string();
    int target = 0;
    if (!args.contains("rikey") || !args.contains("rikeyid") || (!resuming && ((!args.contains("appid") && !args.contains("appuuid")) || !args.contains("localAudioPlayMode")))) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Missing a required stream parameter");
      return;
    }
    if (args.count("appid") > 1 || args.count("appuuid") > 1) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Repeated application selector");
      return;
    }
    const auto input_only_id = proc::proc.published_snapshot()->input_only_id;
    bool input_only;
    try {
      input_only = proc::catalog::select_input_only(args.contains("appid") ? std::optional {get_arg(args, "appid")} : std::nullopt, args.contains("appuuid") ? std::optional {get_arg(args, "appuuid")} : std::nullopt, input_only_id, resuming);
    } catch (const proc::catalog::error &error) {
      tree.put("root.<xmlattr>.status_code", error.status);
      tree.put("root.<xmlattr>.status_message", error.what());
      return;
    }
    const auto display_intent = virtual_display_intent(args);
    std::shared_ptr<rtsp_stream::launch_session_t> session;
    try {
      session = make_launch_session(input_only ? false : host_audio, args, identity);
    } catch (const std::exception &) {
      tree.put("root.<xmlattr>.status_code", 400);
      tree.put("root.<xmlattr>.status_message", "Invalid stream parameters");
      return;
    }
    if (input_only) {
      const auto encryption = net::encryption_mode_for_address(request->remote_endpoint().address());
      session->appid = input_only_id;
      session->app_uuid = proc::catalog::input_only_uuid;
      session->host_audio = false;
      session->continuous_audio = false;
      session->surround_params.clear();
      const auto status = !session->rtsp_cipher && encryption == config::ENCRYPTION_MODE_MANDATORY ? 403 : rtsp_stream::prepare_input_only(session);
      tree.put("root.<xmlattr>.status_code", status);
      if (status != 200) {
        tree.put("root.<xmlattr>.status_message", "Input Only admission denied or unavailable");
        return;
      }
      tree.put("root.sessionUrl0", std::format("{}{}:{}", session->rtsp_url_scheme, net::addr_to_url_escaped_string(request->local_endpoint().address()), static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))));
      tree.put(result_field, 1);
      return;
    }
    if (rtsp_stream::has_source_backend()) {
      struct application_operation_t {
        bool execute = false;
        bool selector_unavailable = false;
        std::uint64_t instance = 0;
      };

      auto application = std::make_shared<application_operation_t>();
      auto physical_available = std::make_shared<std::optional<bool>>(true);
      const auto encryption = net::encryption_mode_for_address(request->remote_endpoint().address());
      auto status = rtsp_stream::prepare_source_launch(session, [session, args, identity, resuming, display_intent, encryption, &host_audio, application, physical_available](const rtsp_stream::source_snapshot_t &active) -> std::pair<int, std::shared_ptr<const display_policy::source_request_t>> {
        const auto client = current_client(identity.uuid, identity.cert);
        if (!client || !permissions::allows(client->permissions, permissions::view)) {
          return {403, {}};
        }
        const auto observation = proc::proc.published_snapshot();
        const auto current = std::pair {observation->lifetime.appid, observation->lifetime.app_uuid};
        const auto selected_current = active.managed ? std::pair {active.appid, active.app_uuid} : current;
        std::vector<std::pair<int, std::string>> applications;
        const auto &apps = *observation->apps;
        for (const auto &app : apps) {
          applications.emplace_back(std::stoi(app.id), app.uuid);
        }
        std::pair<int, std::string> selected;
        try {
          selected = proc::catalog::resolve(args.contains("appid") ? std::optional {get_arg(args, "appid")} : std::nullopt, args.contains("appuuid") ? std::optional {get_arg(args, "appuuid")} : std::nullopt, applications, selected_current, resuming);
        } catch (const proc::catalog::error &error) {
          application->selector_unavailable = error.status == 404;
          return {error.status, {}};
        }
        const bool same = selected == selected_current && (selected_current.first > 0 || active.managed);
        if (!same && !permissions::allows(client->permissions, permissions::launch)) {
          return {403, {}};
        }
        if (active.managed && !same) {
          return {503, {}};
        }
        if (!session->rtsp_cipher && encryption == config::ENCRYPTION_MODE_MANDATORY) {
          return {403, {}};
        }
        if (display_intent == virtual_display_intent_e::invalid) {
          return {400, {}};
        }
        session->appid = selected.first;
        session->app_uuid = selected.second;
        if (!active.managed && args.contains("localAudioPlayMode")) {
          host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
        }
        session->host_audio = host_audio;
        application->execute = selected.first > 0 && !same;
        if (active.managed) {
          return {200, active.request};
        }
        display_policy::fresh_source_t fresh;
        if (!*physical_available) {
          return {503, {}};
        }
        fresh.physical_source_available = **physical_available;
        fresh.client_requests_virtual = display_intent == virtual_display_intent_e::requested;
        fresh.authenticated_client_uuid = client->uuid;
        fresh.application_uuid = selected.first > 0 ? std::optional {selected.second} : std::nullopt;
        fresh.device = client->display;
        fresh.device_preferences_valid = client->display_valid;
        fresh.selected_mode = {{static_cast<std::uint32_t>(session->width), static_cast<std::uint32_t>(session->height)}, {static_cast<std::uint32_t>(session->fps), 1}, session->enable_hdr};
        for (const auto &app : apps) {
          if (app.uuid == selected.second) {
            fresh.app_force_virtual = app.force_virtual_display;
            fresh.application_has_lifetime = !app.cmd.empty();
            break;
          }
        }
        const auto parsed = display_device::parse_configuration(config::video, *session);
        bool exact_source_rate = true;
        if (std::holds_alternative<display_device::configuration_disabled_tag_t>(parsed)) {
          fresh.native_action = display_policy::native_action_e::revert;
        }
        if (const auto configuration = std::get_if<display_device::SingleDisplayConfiguration>(&parsed)) {
          fresh.native_action = display_policy::native_action_e::configure;
          fresh.native_configuration = *configuration;
          if (configuration->m_resolution) {
            fresh.selected_mode.resolution = {configuration->m_resolution->m_width, configuration->m_resolution->m_height};
          }
          if (configuration->m_refresh_rate) {
            const auto rate = std::get_if<display_device::Rational>(&*configuration->m_refresh_rate);
            if (rate) {
              fresh.selected_mode.refresh_rate = {rate->m_numerator, rate->m_denominator};
            } else {
              exact_source_rate = false;
            }
          }
          if (configuration->m_hdr_state) {
            fresh.requested_hdr = *configuration->m_hdr_state == display_device::HdrState::Enabled;
          }
        }
        auto source = display_policy::resolve(config::video, fresh);
        if (source->virtual_display && (!exact_source_rate || std::holds_alternative<display_device::failed_to_parse_tag_t>(parsed))) {
          return {503, {}};
        }
        return {200, std::move(source)};
      },
                                                       [session, application]() {
                                                         if (!application->execute) {
                                                           return 200;
                                                         }
                                                         const auto result = proc::proc.execute(session->appid, session, &application->instance);
                                                         return result ? result : 200;
                                                       },
                                                       [application]() {
                                                         if (application->execute) {
                                                           proc::proc.terminate_instance(application->instance);
                                                         }
                                                       },
                                                       [session, file = config::stream.file_apps, identity, physical_available]() {
                                                         const auto state = proc::proc.lock_state();
                                                         const auto current = current_client(identity.uuid, identity.cert);
                                                         if (session->source_cancel->load() || !current || current->revision != session->authorization_revision || !permissions::allows(current->permissions, permissions::view)) {
                                                           return;
                                                         }
                                                         const auto refreshed = proc::read_catalog_now(file);
                                                         if (refreshed.status != 200) {
                                                           throw std::runtime_error {"Application catalog refresh failed"};
                                                         }
#ifdef SUNSHINE_TESTS
                                                         if (source_availability_hook) {
                                                           *physical_available = source_availability_hook();
                                                         } else
#endif
                                                         {
#ifdef _WIN32
                                                           *physical_available = platf::source_backend::physical_source_available();
#endif
                                                         }
                                                       });
      const auto current = current_client(identity.uuid, identity.cert);
      if (status == 200 && (!current || current->revision != session->authorization_revision || !permissions::allows(current->permissions, permissions::view))) {
        rtsp_stream::launch_session_clear(session->id);
        status = 403;
      }
      tree.put("root.<xmlattr>.status_code", status);
      if (status != 200) {
        const auto message = status == 404 && application->selector_unavailable ? "The requested application is no longer available" :
                             status == 403                                      ? "Permission denied or required encryption unavailable" :
                                                                                  "Managed source preparation failed or another operation is pending";
        tree.put("root.<xmlattr>.status_message", message);
        return;
      }
      tree.put("root.sessionUrl0", std::format("{}{}:{}", session->rtsp_url_scheme, net::addr_to_url_escaped_string(request->local_endpoint().address()), static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))));
      tree.put(result_field, 1);
      return;
    }
    bool configured = false;
    bool started_application = false;
    bool selector_unavailable = false;
    const auto status = rtsp_stream::prepare_launch(session, [&]() {
      const auto client = current_client(identity.uuid, identity.cert);
      if (!client || !permissions::allows(client->permissions, permissions::view)) {
        return 403;
      }
      proc::refresh(config::stream.file_apps);
      const auto current_identity = proc::proc.active_identity();
      const auto current = current_identity.first;
      const bool active =
#ifdef SUNSHINE_TESTS
        source_sessions_hook ? source_sessions_hook() > 0 :
#endif
                               rtsp_stream::session_count() > 0;
      std::vector<std::pair<int, std::string>> applications;
      for (const auto &app : proc::proc.apps_snapshot()) applications.emplace_back(std::stoi(app.id), app.uuid);
      std::pair<int, std::string> selected;
      try {
        selected = proc::catalog::resolve(args.contains("appid") ? std::optional {get_arg(args, "appid")} : std::nullopt, args.contains("appuuid") ? std::optional {get_arg(args, "appuuid")} : std::nullopt, applications, current_identity, resuming);
      } catch (const proc::catalog::error &error) {
        selector_unavailable = error.status == 404;
        return error.status;
      }
      target = selected.first;
      const bool same_application = selected == current_identity && (current > 0 || active);
      if (!same_application && !permissions::allows(client->permissions, permissions::launch))
        return 403;
      if (active && !same_application)
        return 503;
      const auto encryption = net::encryption_mode_for_address(request->remote_endpoint().address());
      if (!session->rtsp_cipher && encryption == config::ENCRYPTION_MODE_MANDATORY) {
        return 403;
      }
      if (display_intent == virtual_display_intent_e::invalid) {
        return 400;
      }
      if (!active && display_intent == virtual_display_intent_e::requested) {
        return 503;
      }
      session->appid = target;
      session->app_uuid = std::move(selected.second);
      session->joining = active;
      if (!active && args.contains("localAudioPlayMode")) {
        host_audio = util::from_view(get_arg(args, "localAudioPlayMode"));
      }
      session->host_audio = host_audio;
      if (current > 0 && !same_application) {
        proc::proc.terminate();
      }
      if (!active) {
        configured = true;
#ifdef SUNSHINE_TESTS
        if (source_configure_hook) {
          source_configure_hook(*session);
        } else
#endif
        {
          display_device::configure_display(config::video, *session);
        }
        const auto probe_result =
#ifdef SUNSHINE_TESTS
          source_probe_hook ? source_probe_hook() :
#endif
                              video::probe_encoders();
        if (probe_result)
          return 503;
      }
      if (target > 0 && !same_application) {
        const auto error = proc::proc.execute(target, session);
        if (error) {
          return error;
        }
        started_application = true;
      }
      return 200;
    },
                                                    [&]() {
                                                      if (started_application) {
                                                        proc::proc.terminate();
                                                      }
                                                      if (configured) {
#ifdef SUNSHINE_TESTS
                                                        if (source_rollback_hook) {
                                                          source_rollback_hook();
                                                        } else
#endif
                                                        {
                                                          display_device::revert_configuration();
                                                        }
                                                      }
                                                    });
    tree.put("root.<xmlattr>.status_code", status);
    if (status != 200) {
      const auto message = status == 404 && selector_unavailable ? "The requested application is no longer available" :
                           status == 403                         ? "Permission denied or required encryption unavailable" :
                                                                   "Stream preparation failed or another session is pending";
      tree.put("root.<xmlattr>.status_message", message);
      return;
    }
    tree.put("root.sessionUrl0", std::format("{}{}:{}", session->rtsp_url_scheme, net::addr_to_url_escaped_string(request->local_endpoint().address()), static_cast<int>(net::map_port(rtsp_stream::RTSP_SETUP_PORT))));
    tree.put(result_field, 1);
  }

  /**
   * @brief Start an application or join the already selected target without replacing it.
   * @param host_audio Host audio preference.
   * @param response Protocol response.
   * @param request Authenticated request.
   * @param identity Original paired identity.
   */
  void launch(bool &host_audio, resp_https_t response, req_https_t request, const verified_client_t &identity) {
    prepare_stream(false, host_audio, std::move(response), std::move(request), identity);
  }

  /**
   * @brief Join the current application with effective viewing authority.
   * @param host_audio Host audio preference.
   * @param response Protocol response.
   * @param request Authenticated request.
   * @param identity Original paired identity.
   */
  void resume(bool &host_audio, resp_https_t response, req_https_t request, const verified_client_t &identity) {
    prepare_stream(true, host_audio, std::move(response), std::move(request), identity);
  }

  /**
   * @brief Check whether cel.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void cancel(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    pt::ptree tree;
    auto g = util::fail_guard([&tree, &response]() {
      std::ostringstream data;

      pt::write_xml(data, tree);
      response->write(data.str());
      response->close_connection_after_response = true;
    });

    tree.put("root.cancel", 0);
    tree.put("root.<xmlattr>.status_code", 500);

    const auto identity = request_client_identity(request);
    if (!identity || !rtsp_stream::stop_process_application(rtsp_stream::process_authority_t {identity->uuid, identity->cert, identity->revision, permissions::launch})) {
      tree.put("root.<xmlattr>.status_code", 403);
      return;
    }
    tree.put("root.cancel", 1);
    tree.put("root.<xmlattr>.status_code", 200);
  }

  /**
   * @brief Return an application asset requested by the client.
   *
   * @param response HTTP response object to populate.
   * @param request HTTP request data from the client.
   */
  void appasset(resp_https_t response, req_https_t request) {
    print_req<SunshineHTTPS>(request);

    auto args = request->parse_query_string();
    const auto selected = (int) util::from_view(get_arg(args, "appid"));
    std::string app_image;
    for (const auto &app : *proc::proc.published_snapshot()->apps) {
      if (std::stoi(app.id) == selected) {
        app_image = app.image_path;
        break;
      }
    }
    app_image = proc::validate_app_image_path(app_image);

    std::ifstream in(app_image, std::ios::binary);
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/png");
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
    response->close_connection_after_response = true;
  }

  void setup(const std::string &pkey, const std::string &cert) {
    conf_intern.pkey = pkey;
    conf_intern.servercert = cert;
  }

  /**
   * @brief Install protected routes once for the production listener and native loopback regressions.
   * @param https_server Configured HTTPS listener.
   * @param host_audio Retained launch/resume host audio preference.
   * @param clipboard Optional test backend replacing the platform clipboard.
   */
  void configure_gamestream_routes(https_server_t &https_server, bool &host_audio, std::optional<clipboard_backend_t> clipboard = std::nullopt) {
    if (!clipboard) {
#ifdef _WIN32
      clipboard = clipboard_backend_t {platf::clipboard::read_text, platf::clipboard::write_text};
#else
      clipboard.emplace();
#endif
    }
    https_server.configure_clipboard(std::move(*clipboard));
    https_server.default_resource["GET"] = authenticated([](auto response, auto request, const auto &) {
      not_found<SunshineHTTPS>(response, request);
    });
    https_server.resource["^/serverinfo$"]["GET"] = permitted(0, [](auto response, auto request, const auto &) {
      serverinfo<SunshineHTTPS>(response, request);
    });
    https_server.resource["^/pair$"]["GET"] = authenticated([](auto response, auto request, const auto &) {
      pair<SunshineHTTPS>(response, request);
    });
    https_server.resource["^/applist$"]["GET"] = permitted(permissions::list, [](auto response, auto request, const auto &) {
      applist(response, request);
    });
    https_server.resource["^/appasset$"]["GET"] = permitted(permissions::list, [](auto response, auto request, const auto &) {
      appasset(response, request);
    });
    https_server.resource["^/launch$"]["GET"] = authenticated([&host_audio](auto response, auto request, const auto &identity) {
      launch(host_audio, response, request, identity);
    });
    https_server.resource["^/resume$"]["GET"] = authenticated([&host_audio](auto response, auto request, const auto &identity) {
      resume(host_audio, response, request, identity);
    });
    https_server.resource["^/cancel$"]["GET"] = permitted(permissions::launch, [](auto response, auto request, const auto &) {
      cancel(response, request);
    });
  }

  void start() {
    platf::set_thread_name("nvhttp");
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    auto port_http = net::map_port(PORT_HTTP);
    auto port_https = net::map_port(PORT_HTTPS);
    auto address_family = net::af_from_enum_string(config::sunshine.address_family);

    auto pkey = file_handler::read_file(config::nvhttp.pkey.c_str());
    auto cert = file_handler::read_file(config::nvhttp.cert.c_str());
    setup(pkey, cert);

    // resume doesn't always get the parameter "localAudioPlayMode"
    // launch will store it in host_audio
    bool host_audio {};

    https_server_t https_server {config::nvhttp.cert, config::nvhttp.pkey};
    http_server_t http_server;

    // Authenticate once per TLS connection, then revalidate its original pairing for every request.
    https_server.verify = verify_connection;
    https_server.on_verify_failed = unauthorized;

    configure_gamestream_routes(https_server, host_audio);

    https_server.config.reuse_address = true;
    https_server.config.address = net::get_bind_address(address_family);
    https_server.config.port = port_https;

    http_server.default_resource["GET"] = not_found<SimpleWeb::HTTP>;
    http_server.resource["^/serverinfo$"]["GET"] = serverinfo<SimpleWeb::HTTP>;
    http_server.resource["^/pair$"]["GET"] = [](auto resp, auto req) {
      pair<SimpleWeb::HTTP>(resp, req);
    };

    http_server.config.reuse_address = true;
    http_server.config.address = net::get_bind_address(address_family);
    http_server.config.port = port_http;

    auto accept_and_run = [&](auto *web_server) {
      try {
        std::string name = "nvhttp::" + std::to_string(web_server->config.port);
        platf::set_thread_name(name);
        web_server->start([&](unsigned short) {
          if constexpr (std::is_same_v<decltype(web_server), http_server_t *>) {
            std::scoped_lock lock {map_id_sess_mutex()};
            if (!shutdown_event->peek()) {
              otp_listener_running = true;
            }
          }
        });
      } catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling http_server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }

        BOOST_LOG(fatal) << "Couldn't start http server on ports ["sv << port_https << ", "sv << port_https << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
    };
    std::jthread ssl {accept_and_run, &https_server};
    std::jthread tcp {accept_and_run, &http_server};

    // Wait for any event
    shutdown_event->view();

    {
      std::scoped_lock lock {map_id_sess_mutex()};
      close_otp_listener_unlocked();
    }

    https_server.stop();
    http_server.stop();

    ssl.join();
    tcp.join();

    std::scoped_lock lock {map_id_sess_mutex()};
    for (const auto &[_, session] : map_id_sess) {
      complete_pairing(session, false);
    }
    map_id_sess.clear();
  }

  bool erase_all_clients() {
    std::lock_guard mutation {client_mutation_mutex};
    std::vector<named_cert_t> removed;
    {
      std::lock_guard lock {client_auth_mutex()};
      removed = client_root.named_devices;
      if (!save_state(client_t {})) {
        return false;
      }
      publish_clients({});
      cert_chain.clear();
    }
    for (const auto &device : removed) {
      drain_clipboard_write(device.uuid);
      rtsp_stream::reconcile_client(device.uuid, device.cert, true);
    }
    return true;
  }

  bool unpair_client(const std::string_view uuid) {
    std::lock_guard mutation {client_mutation_mutex};
    std::string cert;
    {
      std::lock_guard lock {client_auth_mutex()};
      auto candidate = client_root;
      const auto it = std::ranges::find(candidate.named_devices, uuid, &named_cert_t::uuid);
      if (it == candidate.named_devices.end()) {
        return false;
      }
      cert = it->cert;
      std::erase_if(candidate.named_devices, [&](const auto &device) {
        return device.uuid == uuid;
      });
      if (!save_state(candidate)) {
        return false;
      }
      publish_clients(std::move(candidate));
      rebuild_client_cert_chain();
    }
    drain_clipboard_write(uuid);
    rtsp_stream::reconcile_client(uuid, cert, true);
    return true;
  }

  bool update_client(const std::string_view uuid, const std::optional<bool> enabled, const std::optional<permissions::mask_t> grant, const std::optional<display_policy::device_preferences_t> display) {
    if ((grant && !permissions::valid(*grant)) || (!grant && !enabled && !display)) {
      return false;
    }
    if (display) {
      try {
        if (display_policy::parse_device(display_policy::serialize_device(*display)) != *display) {
          return false;
        }
      } catch (const std::exception &) {
        return false;
      }
    }
    std::lock_guard mutation {client_mutation_mutex};
    std::string cert;
    bool destroy = false;
    const bool authorization_update = enabled.has_value() || grant.has_value();
    {
      std::lock_guard lock {client_auth_mutex()};
      auto candidate = client_root;
      const auto it = std::ranges::find(candidate.named_devices, uuid, &named_cert_t::uuid);
      if (it == candidate.named_devices.end()) {
        return false;
      }
      if (enabled) {
        it->enabled = *enabled;
      }
      if (grant) {
        it->permissions = *grant;
      }
      if (display) {
        it->display = *display;
        it->display_valid = true;
      }
      if (authorization_update) {
        it->revision = ++authorization_revision;
        prepare_viewing_authority(*it);
      }
      cert = it->cert;
      destroy = !it->enabled;
      if (!save_state(candidate)) {
        return false;
      }
      publish_clients(std::move(candidate));
      if (authorization_update) {
        rebuild_client_cert_chain();
      }
    }
    if (authorization_update) {
#ifdef SUNSHINE_TESTS
      try {
        std::function<void()> hook;
        {
          std::lock_guard lock {client_pre_reconcile_hook_mutex};
          hook = client_pre_reconcile_hook;
        }
        if (hook) {
          hook();
        }
      } catch (...) {
        // A test observer must not bypass the actual revocation barrier.
      }
#endif
      drain_clipboard_write(uuid);
      rtsp_stream::reconcile_client(uuid, cert, destroy);
    }
    return true;
  }

  bool set_client_enabled(const std::string_view uuid, bool enabled) {
    return update_client(uuid, enabled, std::nullopt);
  }

  /**
   * @brief Get cert by UUID.
   */
  std::string get_cert_by_uuid(const std::string_view uuid) {
    std::lock_guard lock {client_auth_mutex()};
    for (const auto &named_cert : client_root.named_devices) {
      if (named_cert.uuid == uuid) {
        return named_cert.cert;
      }
    }
    return {};
  }

#ifdef SUNSHINE_TESTS
  namespace test_support {
    void set_client_pre_reconcile_hook(std::function<void()> hook) {
      std::lock_guard lock {client_pre_reconcile_hook_mutex};
      client_pre_reconcile_hook = std::move(hook);
    }

    void set_source_preparation_hooks(std::function<void(const rtsp_stream::launch_session_t &)> configure, std::function<int()> probe, std::function<void()> rollback, std::function<int()> sessions, std::function<std::optional<bool>()> availability) {
      rtsp_stream::catalog_operation([&]() {
        source_configure_hook = std::move(configure);
        source_probe_hook = std::move(probe);
        source_rollback_hook = std::move(rollback);
        source_sessions_hook = std::move(sessions);
        source_availability_hook = std::move(availability);
      });
    }

    void set_gamestream_routes(SimpleWeb::Server<SunshineHTTPS> &server, bool &host_audio, std::optional<clipboard_backend_t> clipboard) {
      configure_gamestream_routes(server, host_audio, std::move(clipboard));
    }

    std::unique_ptr<SimpleWeb::Server<SunshineHTTPS>> make_https_server(
      const std::string &certificate_file,
      const std::string &private_key_file,
      std::shared_ptr<SimpleWeb::ScopeRunner> &handler_scope,
      bool authenticate_clients
    ) {
      /**
       * @brief Expose the production HTTPS handler scope to lifetime regression tests.
       */
      class test_https_server_t: public SunshineHTTPSServer {
      public:
        using SunshineHTTPSServer::handler_runner;
        using SunshineHTTPSServer::SunshineHTTPSServer;
      };

      auto server = std::make_unique<test_https_server_t>(certificate_file, private_key_file);
      handler_scope = server->handler_runner;
      if (authenticate_clients) {
        server->verify = verify_connection;
        server->on_verify_failed = unauthorized;
      }
      return server;
    }

    void set_authenticated_handler(
      SimpleWeb::ServerBase<SunshineHTTPS> &server,
      const std::string &path,
      std::function<void(resp_https_t, req_https_t, const verified_client_t &)> handler
    ) {
      server.resource[path]["GET"] = authenticated(std::move(handler));
    }

    std::shared_ptr<rtsp_stream::launch_session_t> make_launch_session(const verified_client_t &identity, const SimpleWeb::CaseInsensitiveMultimap &args) {
      return nvhttp::make_launch_session(false, args, identity);
    }

    void pair_http(
      std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Response> response,
      std::shared_ptr<typename SimpleWeb::ServerBase<SimpleWeb::HTTP>::Request> request
    ) {
      pair<SimpleWeb::HTTP>(std::move(response), std::move(request));
    }

    void set_otp_listener_running(const bool running) {
      std::scoped_lock lock {map_id_sess_mutex()};
      if (running) {
        otp_listener_running = true;
      } else {
        close_otp_listener_unlocked();
      }
    }

    void set_pairing_time(const std::optional<std::chrono::steady_clock::time_point> now) {
      std::scoped_lock lock {map_id_sess_mutex()};
      pairing_time_override = now;
    }

    void set_otp_random(bool (*generate)(unsigned char *, int)) {
      std::scoped_lock lock {map_id_sess_mutex()};
      otp_random_override = generate;
    }

    void set_otp_delivery_failure_observer(std::function<void(std::function<void()>)> observe) {
      std::scoped_lock lock {map_id_sess_mutex()};
      otp_delivery_failure_observer = std::move(observe);
    }

    void reset_client_state() {
      std::lock_guard lock {client_auth_mutex()};
      publish_clients({});
      cert_chain.clear();
    }

    std::string add_client(const std::string &name, std::string cert, bool enabled) {
      auto uuid = add_authorized_client(name, std::move(cert));
      if (!uuid.empty() && !enabled) {
        set_client_enabled(uuid, false);
      }
      return uuid;
    }

    bool duplicate_client(const std::string_view uuid) {
      std::lock_guard lock {client_auth_mutex()};
      const auto client_it = std::ranges::find(client_root.named_devices, uuid, &named_cert_t::uuid);
      if (client_it == client_root.named_devices.end()) {
        return false;
      }

      auto duplicate = *client_it;
      duplicate.uuid = uuid_util::uuid_t::generate().string();
      client_root.named_devices.emplace_back(std::move(duplicate));
      rebuild_client_cert_chain();
      save_state();
      return true;
    }

    bool authorize_client_certificate(const std::string_view cert) {
      auto certificate = crypto::x509(cert);
      if (!certificate) {
        return false;
      }

      std::lock_guard lock {client_auth_mutex()};
      return verify_client_certificate(certificate.get()) == nullptr;
    }

    bool complete_pairing(const std::string_view pairing_id, const bool success) {
      std::scoped_lock lock {map_id_sess_mutex()};
      const auto sess_it = std::ranges::find_if(map_id_sess, [&](const auto &entry) {
        return entry.second.async_insert_pin.id == pairing_id;
      });
      if (sess_it == map_id_sess.end()) {
        return false;
      }

      nvhttp::complete_pairing(sess_it->second, success);
      map_id_sess.erase(sess_it);
      return true;
    }

    void reload_client_state() {
      initialize_state();
    }
  }  // namespace test_support
#endif
}  // namespace nvhttp

namespace SimpleWeb {
  Server<nvhttp::SunshineHTTPS>::~Server() {
    stop();
    handler_runner->stop();
  }

  void Server<nvhttp::SunshineHTTPS>::stop() noexcept {
    if (clipboard) {
      clipboard->stop();
    }
    ServerBase<nvhttp::SunshineHTTPS>::stop();
  }

  void Server<nvhttp::SunshineHTTPS>::configure_clipboard(nvhttp::clipboard_backend_t backend) {
    config.max_request_streambuf_size = nvhttp::gamestream_max_request_bytes;
    if (!on_error) {
      // The pinned chunked-body reader can call this callback on an interrupted read.
      on_error = [](const auto &, const auto &) {
      };
    }
    clipboard = std::make_shared<nvhttp::clipboard_service_t>(std::move(backend));
    for (const std::string method : {"GET", "POST"}) {
      resource["^/actions/clipboard$"][method] = nvhttp::authenticated([this, write = method == "POST"](auto response, auto request, const auto &identity) {
        clipboard->submit(std::move(response), request, identity, write, io_service->get_executor(), handler_runner);
      });
    }
  }
}  // namespace SimpleWeb
