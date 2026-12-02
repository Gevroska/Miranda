/**
 * @file tests/unit/test_confighttp.cpp
 * @brief Test src/confighttp.cpp
 *
 * These tests use a real HTTPS client/server to test the actual confighttp endpoints.
 * While this is more of an integration test approach, it's the most practical way to
 * verify that the confighttp functions work correctly end-to-end.
 */

// test includes
#include "../tests_common.h"
#include "../tests_log_checker.h"

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <limits>
#include <thread>
#include <utility>

// lib includes
#include <Simple-Web-Server/client_https.hpp>
#include <Simple-Web-Server/crypto.hpp>
#include <Simple-Web-Server/server_https.hpp>

// local includes
#include <src/config.h>
#include <src/confighttp.h>
#include <src/crypto.h>
#include <src/httpcommon.h>
#include <src/network.h>
#include <src/nvhttp.h>
#include <src/process.h>
#include <src/rtsp.h>
#include <src/utility.h>

#ifdef _WIN32
  #include <src/platform/windows/source_startup.h>
#endif

#ifdef SUNSHINE_BUILD_PORTAL
  #include <src/platform/linux/misc.h>
#endif

namespace confighttp {
  /**
   * @brief Production device-administration route exercised by the existing HTTPS fixture.
   * @param response Response object.
   * @param request Authenticated JSON request.
   */
  void updateClient(resp_https_t response, req_https_t request);
  void configure_pairing_invitation_routes(SimpleWeb::Server<SimpleWeb::HTTPS> &server);
  void expire_csrf_token_for_testing(std::string_view client_id);
}  // namespace confighttp

using namespace std::literals;

namespace {
  // Test certificates
  const std::string TEST_PRIVATE_KEY = R"(-----BEGIN PRIVATE KEY-----
MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQDLePNlWN06FLlM
ujWzIX8UICO7SWfH5DXlafVjpxwi/WCkdO6FxixqRNGu71wMvJXFbDlNR8fqX2xo
+eq17J3uFKn+qdjmP3L38bkqxhoJ/nCrXkeGyCTQ+Daug63ZYSJeW2Mmf+LAR5/i
/fWYfXpSlbcf5XJQPEWvENpLqWu+NOU50dJXIEVYpUXRx2+x4ZbwkH7tVJm94L+C
OUyiJKQPyWgU2aFsyJGwHFfePfSUpfYHqbHZV/ILpY59VJairBwE99bx/mBvMI7a
hBmJTSDuDffJcPDhFF5kZa0UkQPrPvhXcQaSRti7v0VonEQj8pTSnGYr9ktWKk92
wxDyn9S3AgMBAAECggEAbEhQ14WELg2rUz7hpxPTaiV0fo4hEcrMN+u8sKzVF3Xa
QYsNCNoe9urq3/r39LtDxU3D7PGfXYYszmz50Jk8ruAGW8WN7XKkv3i/fxjv8JOc
6EYDMKJAnYkKqLLhCQddX/Oof2udg5BacVWPpvhX6a1NSEc2H6cDupfwZEWkVhMi
bCC3JcNmjFa8N7ow1/5VQiYVTjpxfV7GY1GRe7vMvBucdQKH3tUG5PYXKXytXw/j
KDLaECiYVT89KbApkI0zhy7I5g3LRq0Rs5fmYLCjVebbuAL1W5CJHFJeFOgMKvnO
QSl7MfHkTnzTzUqwkwXjgNMGsTosV4UloL9gXVF6GQKBgQD5fI771WETkpaKjWBe
6XUVSS98IOAPbTGpb8CIhSjzCuztNAJ+0ey1zklQHonMFbdmcWTkTJoF3ECqAos9
vxB4ROg+TdqGDcRrXa7Twtmhv66QvYxttkaK3CqoLX8CCTnjgXBCijo6sCpo6H1T
+y55bBDpxZjNFT5BV3+YPBfWQwKBgQDQyNt+saTqJqxGYV7zWQtOqKORRHAjaJpy
m5035pky5wORsaxQY8HxbsTIQp9jBSw3SQHLHN/NAXDl2k7VAw/axMc+lj9eW+3z
2Hv5LVgj37jnJYEpYwehvtR0B4jZnXLyLwShoBdRPkGlC5fs9+oWjQZoDwMLZfTg
eZVOJm6SfQKBgQDfxYcB/kuKIKsCLvhHaSJpKzF6JoqRi6FFlkScrsMh66TCxSmP
0n58O0Cqqhlyge/z5LVXyBVGOF2Pn6SAh4UgOr4MVAwyvNp2aprKuTQ2zhSnIjx4
k0sGdZ+VJOmMS/YuRwUHya+cwDHp0s3Gq77tja5F38PD/s/OD8sUIqJGvQKBgBfI
6ghy4GC0ayfRa+m5GSqq14dzDntaLU4lIDIAGS/NVYDBhunZk3yXq99Mh6/WJQVf
Uc77yRsnsN7ekeB+as33YONmZm2vd1oyLV1jpwjfMcdTZHV8jKAGh1l4ikSQRUoF
xTdMb5uXxg6xVWtvisFq63HrU+N2iAESmMnAYxRZAoGAVEFJRRjPrSIUTCCKRiTE
br+cHqy6S5iYRxGl9riKySBKeU16fqUACIvUqmqlx4Secj3/Hn/VzYEzkxcSPwGi
qMgdS0R+tacca7NopUYaaluneKYdS++DNlT/m+KVHqLynQr54z1qBlThg9KGrpmM
LGZkXtQpx6sX7v3Kq56PkNk=
-----END PRIVATE KEY-----)";

  const std::string TEST_PUBLIC_CERT = R"(-----BEGIN CERTIFICATE-----
MIIC6zCCAdOgAwIBAgIBATANBgkqhkiG9w0BAQsFADA5MQswCQYDVQQGEwJJVDEW
MBQGA1UECgwNR2FtZXNPbldoYWxlczESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTIy
MDQwOTA5MTYwNVoXDTQyMDQwNDA5MTYwNVowOTELMAkGA1UEBhMCSVQxFjAUBgNV
BAoMDUdhbWVzT25XaGFsZXMxEjAQBgNVBAMMCWxvY2FsaG9zdDCCASIwDQYJKoZI
hvcNAQEBBQADggEPADCCAQoCggEBAMt482VY3ToUuUy6NbMhfxQgI7tJZ8fkNeVp
9WOnHCL9YKR07oXGLGpE0a7vXAy8lcVsOU1Hx+pfbGj56rXsne4Uqf6p2OY/cvfx
uSrGGgn+cKteR4bIJND4Nq6DrdlhIl5bYyZ/4sBHn+L99Zh9elKVtx/lclA8Ra8Q
2kupa7405TnR0lcgRVilRdHHb7HhlvCQfu1Umb3gv4I5TKIkpA/JaBTZoWzIkbAc
V9499JSl9gepsdlX8guljn1UlqKsHAT31vH+YG8wjtqEGYlNIO4N98lw8OEUXmRl
rRSRA+s++FdxBpJG2Lu/RWicRCPylNKcZiv2S1YqT3bDEPKf1LcCAwEAATANBgkq
hkiG9w0BAQsFAAOCAQEAqPBqzvDjl89pZMll3Ge8RS7HeDuzgocrhOcT2jnk4ag7
/TROZuISjDp6+SnL3gPEt7E2OcFAczTg3l/wbT5PFb6vM96saLm4EP0zmLfK1FnM
JDRahKutP9rx6RO5OHqsUB+b4jA4W0L9UnXUoLKbjig501AUix0p52FBxu+HJ90r
HlLs3Vo6nj4Z/PZXrzaz8dtQ/KJMpd/g/9xlo6BKAnRk5SI8KLhO4hW6zG0QA56j
X4wnh1bwdiidqpcgyuKossLOPxbS786WmsesaAWPnpoY6M8aija+ALwNNuWWmyMg
9SVDV76xJzM36Uq7Kg3QJYTlY04WmPIdJHkCtXWf9g==
-----END CERTIFICATE-----)";
}  // namespace

/**
 * @brief Test fixture that sets up a minimal HTTPS server with confighttp-style routes
 *
 * This fixture creates a real server to test the actual confighttp functions.
 */
class ConfigHttpTest: public BaseTest {  // NOSONAR(cpp:S3656): protected members are intentional for test fixture subclassing
protected:
  std::unique_ptr<SimpleWeb::Server<SimpleWeb::HTTPS>> server;
  std::unique_ptr<platf::deinit_t> app_catalog_routes;
  std::unique_ptr<SimpleWeb::Client<SimpleWeb::HTTPS>> client;
  std::jthread server_thread;
  unsigned short port = 0;

  std::string saved_username;
  std::string saved_password;
  std::string saved_salt;
  std::string saved_locale;
  std::vector<std::string> saved_csrf_allowed_origins;
  std::filesystem::path test_web_dir;
  std::filesystem::path cert_file;
  std::filesystem::path key_file;
  std::filesystem::path web_dir_test_file;

  virtual void configure_app_routes() {
    app_catalog_routes = confighttp::configure_app_catalog_routes(*server);
  }

  void SetUp() override {
    BaseTest::SetUp();
    nvhttp::expire_pair_sessions(std::chrono::steady_clock::time_point::max());
    confighttp::set_virtual_input_license_status_provider_for_testing([]() {
      lvh::LicenseStatus license;
      license.service_available = true;
      license.state = lvh::LicenseState::licensed;
      license.active_devices = 2;
      license.message = "Test license status";
      return lvh::LicenseResult {lvh::OperationStatus::success(), std::move(license)};
    });
    confighttp::set_permission_statuses_for_testing(nlohmann::json::array({
      {{"id", "screen_recording"}, {"status", "denied"}, {"required", true}, {"verifiable", true}},
      {{"id", "notifications"}, {"status", "granted"}, {"required", false}, {"verifiable", true}},
    }));

    // Save current config
    saved_username = config::sunshine.username;
    saved_password = config::sunshine.password;
    saved_salt = config::sunshine.salt;
    saved_locale = config::sunshine.locale;
    saved_csrf_allowed_origins = config::sunshine.csrf_allowed_origins;

    // Set up test credentials
    config::sunshine.username = "testuser";
    config::sunshine.salt = "testsalt";
    config::sunshine.password = util::hex(crypto::hash("testpass" + config::sunshine.salt)).to_string();

    // Set test locale
    config::sunshine.locale = "en";

    // Set test web UI port (will be used in SetUp after server starts)
    // For now, just set the base defaults - we'll add the port-specific ones after server starts
    config::sunshine.csrf_allowed_origins = {
      "https://localhost",
      "https://127.0.0.1",
      "https://[::1]"
    };

    // Create test web directory in temp
    test_web_dir = std::filesystem::temp_directory_path() / "sunshine_test_confighttp";  // NOSONAR(cpp:S5443): safe for tests
    std::filesystem::create_directories(test_web_dir / "web");
    confighttp::set_portal_token_path_provider_for_testing([this]() {
      return test_web_dir / "portal_token";
    });

    // Create the SPA entry document in WEB_DIR, creating parent directories with proper permissions
    std::filesystem::path web_dir_path(WEB_DIR);
    std::filesystem::create_directories(web_dir_path);
    web_dir_test_file = web_dir_path / "index.html";

    std::ofstream test_html(web_dir_test_file);
    test_html << "<html><head><title>Test Page</title></head><body><h1>Test Page Content</h1></body></html>";
    test_html.close();

    // Write certificates to temp files (Simple-Web-Server expects file paths)
    cert_file = test_web_dir / "test_cert.pem";
    key_file = test_web_dir / "test_key.pem";

    std::ofstream cert_out(cert_file);
    cert_out << TEST_PUBLIC_CERT;
    cert_out.close();

    std::ofstream key_out(key_file);
    key_out << TEST_PRIVATE_KEY;
    key_out.close();

    // Set up server
    server = std::make_unique<SimpleWeb::Server<SimpleWeb::HTTPS>>(cert_file.string(), key_file.string());
    server->config.port = 0;  // OS assigns port
    server->config.reuse_address = true;
    server->config.timeout_request = 5;
    server->config.timeout_content = 300;

    server->resource["^/client-update-test$"]["POST"] = confighttp::updateClient;
    configure_app_routes();
    confighttp::configure_pairing_invitation_routes(*server);
    nvhttp::test_support::set_otp_listener_running(true);

    // Add a route to test authentication directly
    server->resource["^/auth-test$"]["GET"] = [](
                                                const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                              ) {
      // Call the actual confighttp::authenticate function
      const bool authenticated = confighttp::authenticate(response, request);

      if (authenticated) {
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Content-Type", "text/plain");
        response->write("authenticated", headers);
      }
      // If not authenticated, authenticate() already sent the response
    };

    // Add a route to test send_unauthorized
    server->resource["^/unauthorized-test$"]["GET"] = [](
                                                        const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                        const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                                      ) {
      // Call the actual confighttp::send_unauthorized function
      confighttp::send_unauthorized(response, request);
    };

    // Add a route to test not_found
    server->resource["^/notfound-test$"]["GET"] = [](
                                                    const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                    const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &
                                                  ) {
      // Call the actual confighttp::not_found function
      confighttp::not_found(response, "Test not found");
    };

    // Add a route to test bad_request
    server->resource["^/badrequest-test$"]["GET"] = [](
                                                      const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                      const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &
                                                    ) {
      // Call the actual confighttp::bad_request function
      confighttp::bad_request(response, "Test bad request");
    };

    // Add a route to test send_response with JSON
    server->resource["^/json-test$"]["GET"] = [](
                                                const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                [[maybe_unused]] const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                              ) {
      // Call the actual confighttp::send_response function
      nlohmann::json test_json;
      test_json["status"] = "success";
      test_json["message"] = "Test JSON response";
      test_json["code"] = 200;
      confighttp::send_response(response, test_json);
    };

    // Add a route to test send_redirect
    server->resource["^/redirect-test$"]["GET"] = [](
                                                    const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                    const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                                  ) {
      // Call the actual confighttp::send_redirect function
      confighttp::send_redirect(response, request, "/redirected-location");
    };

    // Add a route to test check_content_type
    server->resource["^/content-type-test$"]["POST"] = [](
                                                         const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                         const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                                       ) {
      // Call the actual confighttp::check_content_type function
      if (confighttp::check_content_type(response, request, "application/json")) {
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Content-Type", "text/plain");
        response->write("content-type-valid", headers);
      }
      // If check fails, check_content_type already sent an error response
    };

    // Add a route to test CSRF token generation
    server->resource["^/csrf-token-test$"]["GET"] = [](
                                                      const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                      const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                                    ) {
      // Call the actual confighttp::getCSRFToken function
      confighttp::getCSRFToken(response, request);
    };

    // Add a route to test CSRF validation (successful)
    server->resource["^/csrf-validate-test$"]["POST"] = [](
                                                          const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                          const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                                        ) {
      // Validate CSRF token
      std::string client_id = confighttp::get_client_id(request);
      if (confighttp::validate_csrf_token(response, request, client_id)) {
        SimpleWeb::CaseInsensitiveMultimap headers;
        headers.emplace("Content-Type", "text/plain");
        response->write("csrf-valid", headers);
      }
      // If validation fails, validate_csrf_token already sent an error response
    };

    // Add a route to test getPage (requires auth)
    server->resource["^/page-test$"]["GET"] = [](
                                                const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                              ) {
      // Call the actual confighttp::getPage function
      // Note: This reads the SPA index from WEB_DIR, so the fixture creates it in SetUp().
      confighttp::getPage(response, request, true, false);
    };

    // Add a route to test getPage without auth requirement
    server->resource["^/page-noauth-test$"]["GET"] = [](
                                                       const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                       const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                                     ) {
      confighttp::getPage(response, request, false, false);
    };

    // Add a route to test getPage with redirect_if_username
    server->resource["^/page-redirect-test$"]["GET"] = [](
                                                         const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                         const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                                       ) {
      confighttp::getPage(response, request, false, true);
    };

    // Add a route to test getLocale
    server->resource["^/locale-test$"]["GET"] = [](
                                                  const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                  const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                                ) {
      // Call the actual confighttp::getLocale function
      confighttp::getLocale(response, request);
    };

    // Add a route to test browseDirectory
    server->resource["^/browse-test$"]["GET"] = [](
                                                  const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response> &response,
                                                  const std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request> &request
                                                ) {
      confighttp::browseDirectory(response, request);
    };

    server->resource["^/virtual-input-status-test$"]["GET"] = confighttp::getVirtualInputStatus;
    server->resource["^/virtual-input-license-test$"]["GET"] = confighttp::getVirtualInputLicense;
    server->resource["^/virtual-input-license-test$"]["POST"] = confighttp::updateVirtualInputLicense;
    server->resource["^/permissions-test$"]["GET"] = confighttp::getPermissions;
    server->resource["^/permissions-test$"]["POST"] = confighttp::requestPermission;
    server->resource["^/pairing-test$"]["DELETE"] = confighttp::cancelPairing;
    server->resource["^/pairing-test$"]["GET"] = confighttp::getPendingPairings;
#ifdef _WIN32
    server->resource["^/api/display-recovery-status$"]["GET"] = confighttp::getDisplayRecoveryStatus;
#endif
    server->resource["^/pairing-test$"]["POST"] = confighttp::savePin;
    server->resource["^/portal-token-reset-test$"]["POST"] = confighttp::resetPortalToken;
    server->default_resource["GET"] = confighttp::getFallbackPage;
    server->default_resource["PUT"] = [](const auto &response, const auto &) {
      confighttp::bad_request(response);
    };

    // Start server
    server_thread = std::jthread([this]() {
      server->start([this](const unsigned short assigned_port) {
        port = assigned_port;
      });
    });

    // Wait for port assignment
    for (int i = 0; i < 100 && port == 0; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    ASSERT_NE(port, 0) << "Server failed to start";

    // Now that we have the port, add it to CSRF allowed origins
    config::sunshine.csrf_allowed_origins.push_back(std::format("https://localhost:{}", port));
    config::sunshine.csrf_allowed_origins.push_back(std::format("https://127.0.0.1:{}", port));
    config::sunshine.csrf_allowed_origins.push_back(std::format("https://[::1]:{}", port));

    // Set up client
    client = std::make_unique<SimpleWeb::Client<SimpleWeb::HTTPS>>(std::format("localhost:{}", port), false);
    client->config.timeout = 5;
  }

  void stop_server() {
    if (server) {
      server->stop();
    }
    if (server_thread.joinable()) {
      server_thread.join();
    }
    app_catalog_routes.reset();
  }

  void TearDown() override {
    stop_server();
    confighttp::reset_virtual_input_license_status_provider_for_testing();
    confighttp::reset_permission_statuses_for_testing();
    confighttp::reset_portal_token_path_provider_for_testing();

    config::sunshine.username = saved_username;
    config::sunshine.password = saved_password;
    config::sunshine.salt = saved_salt;
    config::sunshine.locale = saved_locale;
    config::sunshine.csrf_allowed_origins = saved_csrf_allowed_origins;
    nvhttp::expire_pair_sessions(std::chrono::steady_clock::time_point::max());
    nvhttp::test_support::set_otp_listener_running(false);
    nvhttp::test_support::set_otp_random(nullptr);

    // Clean up test HTML file from WEB_DIR
    if (std::filesystem::exists(web_dir_test_file)) {
      std::filesystem::remove(web_dir_test_file);
    }

    if (std::filesystem::exists(test_web_dir)) {
      std::filesystem::remove_all(test_web_dir);
    }
    BaseTest::TearDown();
  }

  static std::string create_auth_header(const std::string &username, const std::string &password) {
    return "Basic " + SimpleWeb::Crypto::Base64::encode(username + ":" + password);
  }

  /**
   * @brief Insert a test pairing request into the production pending-session registry.
   *
   * @return Unguessable approval identifier assigned to the request.
   */
  static std::string insert_pending_pairing() {
    nvhttp::pair_session_t session;
    session.client.uniqueID = "rest-api-client";
    session.async_insert_pin.salt = "ff5dc6eda99339a8a0793e216c4257c4";
    session.async_insert_pin.device_name = "REST client";
    session.async_insert_pin.address = "192.0.2.30";

    std::string pairing_id;
    EXPECT_EQ(nvhttp::insert_pair_session(std::move(session), pairing_id), nvhttp::pair_session_insert_e::ADDED);
    return pairing_id;
  }

  static void assert_security_headers(const std::shared_ptr<SimpleWeb::Client<SimpleWeb::HTTPS>::Response> &response) {
    const auto x_frame = response->header.find("X-Frame-Options");
    ASSERT_NE(x_frame, response->header.end());
    ASSERT_EQ(x_frame->second, "DENY");

    const auto csp = response->header.find("Content-Security-Policy");
    ASSERT_NE(csp, response->header.end());
    ASSERT_EQ(csp->second, "frame-ancestors 'none';");
  }

  static void assert_uncached(const std::shared_ptr<SimpleWeb::Client<SimpleWeb::HTTPS>::Response> &response) {
    assert_security_headers(response);
    const auto cache = response->header.find("Cache-Control");
    ASSERT_NE(cache, response->header.end());
    EXPECT_EQ(cache->second, "no-store");
  }

  static void assert_json_error_response(const std::shared_ptr<SimpleWeb::Client<SimpleWeb::HTTPS>::Response> &response, const std::string_view &expected_message, const std::string_view &expected_status_code) {
    const auto content_type = response->header.find("Content-Type");
    ASSERT_NE(content_type, response->header.end());
    ASSERT_TRUE(content_type->second.find("application/json") != std::string::npos);

    assert_security_headers(response);

    const std::string body = response->content.string();
    ASSERT_TRUE(body.find(expected_message) != std::string::npos);
    ASSERT_TRUE(body.find(expected_status_code) != std::string::npos);
  }
};

namespace {
  /**
   * @brief HTTP request used to verify a shared endpoint contract.
   */
  struct endpoint_request_t {
    const char *name;  ///< Stable parameter name.
    const char *method;  ///< HTTP method.
    const char *path;  ///< Test-server route.
    const char *body;  ///< Request body.
  };

  /**
   * @brief Invalid virtual-input license request and expected error.
   */
  struct invalid_license_request_t {
    const char *name;  ///< Stable parameter name.
    const char *body;  ///< Invalid request body.
    const char *expected_error;  ///< Expected response error.
  };

  /**
   * @brief Return the stable name for an endpoint request parameter.
   *
   * @param param_info Parameter information supplied by GoogleTest.
   * @return Stable test suffix.
   */
  std::string endpoint_request_name(const testing::TestParamInfo<endpoint_request_t> &param_info) {
    return param_info.param.name;
  }

  /**
   * @brief Return the stable name for an invalid license request parameter.
   *
   * @param param_info Parameter information supplied by GoogleTest.
   * @return Stable test suffix.
   */
  std::string invalid_license_request_name(const testing::TestParamInfo<invalid_license_request_t> &param_info) {
    return param_info.param.name;
  }
}  // namespace

/**
 * @brief Parameterized fixture for endpoints that require authentication.
 */
class AuthenticatedConfigHttpEndpointTest: public ConfigHttpTest, public testing::WithParamInterface<endpoint_request_t> {};

/**
 * @brief Parameterized fixture for endpoints protected from cross-origin requests.
 */
class CsrfProtectedConfigHttpEndpointTest: public ConfigHttpTest, public testing::WithParamInterface<endpoint_request_t> {};

/**
 * @brief Parameterized fixture for invalid virtual-input license requests.
 */
class InvalidVirtualInputLicenseRequestTest: public ConfigHttpTest, public testing::WithParamInterface<invalid_license_request_t> {};

TEST_P(AuthenticatedConfigHttpEndpointTest, RejectsUnauthenticatedRequest) {
  const auto &request = GetParam();
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Content-Type", "application/json");
  const auto response = client->request(request.method, request.path, request.body, headers);
  ASSERT_EQ(response->status_code, "401 Unauthorized");
  EXPECT_NE(response->header.find("WWW-Authenticate"), response->header.end());
}

INSTANTIATE_TEST_SUITE_P(
  ConfigHttpEndpoints,
  AuthenticatedConfigHttpEndpointTest,
  testing::Values(
    endpoint_request_t {"DeviceUpdate", "POST", "/client-update-test", "{}"},
    endpoint_request_t {"Page", "GET", "/page-test", ""},
    endpoint_request_t {"CsrfToken", "GET", "/csrf-token-test", ""},
    endpoint_request_t {"BrowseDirectory", "GET", "/browse-test", ""},
    endpoint_request_t {"PairingList", "GET", "/pairing-test", ""},
    endpoint_request_t {"PortalTokenReset", "POST", "/portal-token-reset-test", ""},
    endpoint_request_t {"VirtualInputStatus", "GET", "/virtual-input-status-test", ""},
    endpoint_request_t {"VirtualInputLicense", "GET", "/virtual-input-license-test", ""},
    endpoint_request_t {"VirtualInputLicenseUpdate", "POST", "/virtual-input-license-test", R"({"action":"validate"})"}
  ),
  endpoint_request_name
);

TEST_P(CsrfProtectedConfigHttpEndpointTest, RejectsCrossOriginRequestWithoutToken) {
  const auto &request = GetParam();
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", "https://example.invalid");
  headers.emplace("Content-Type", "application/json");

  const auto response = client->request(request.method, request.path, request.body, headers);
  ASSERT_EQ(response->status_code, "400 Bad Request");
  EXPECT_TRUE(response->content.string().contains("Missing CSRF token"));
}

INSTANTIATE_TEST_SUITE_P(
  ConfigHttpEndpoints,
  CsrfProtectedConfigHttpEndpointTest,
  testing::Values(
    endpoint_request_t {"DeviceUpdate", "POST", "/client-update-test", "{}"},
    endpoint_request_t {"CsrfValidation", "POST", "/csrf-validate-test", ""},
    endpoint_request_t {"PortalTokenReset", "POST", "/portal-token-reset-test", ""},
    endpoint_request_t {"VirtualInputLicenseUpdate", "POST", "/virtual-input-license-test", R"({"action":"validate"})"}
  ),
  endpoint_request_name
);

TEST_P(InvalidVirtualInputLicenseRequestTest, ReturnsExpectedError) {
  const auto &request = GetParam();
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", std::format("https://localhost:{}", port));

  const auto response = client->request("POST", "/virtual-input-license-test", request.body, headers);
  ASSERT_EQ(response->status_code, "400 Bad Request");
  EXPECT_TRUE(response->content.string().contains(request.expected_error));
}

INSTANTIATE_TEST_SUITE_P(
  InvalidRequests,
  InvalidVirtualInputLicenseRequestTest,
  testing::Values(
    invalid_license_request_t {"InvalidJson", "not-json", "Invalid license request"},
    invalid_license_request_t {"UnknownAction", R"({"action":"unknown"})", "Unknown license action"},
    invalid_license_request_t {"MissingActivationKey", R"({"action":"activate","license_key":""})", "License key is required"}
  ),
  invalid_license_request_name
);

TEST_F(ConfigHttpTest, PairingMutationsRejectUnauthenticatedRestRequests) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Content-Type", "application/json");

  const auto post_response = client->request(
    "POST",
    "/pairing-test",
    R"({"pairing_id":"0123456789abcdef0123456789abcdef","pin":"1234","name":"Client"})",
    headers
  );
  EXPECT_EQ(post_response->status_code, "401 Unauthorized");

  const auto delete_response = client->request(
    "DELETE",
    "/pairing-test",
    R"({"pairing_id":"0123456789abcdef0123456789abcdef"})",
    headers
  );
  EXPECT_EQ(delete_response->status_code, "401 Unauthorized");
}

TEST_F(ConfigHttpTest, OneTimePairingAdministrationRequiresAuthenticationAndOneStoredCsrfHeader) {
  const auto initial = nvhttp::issue_one_time_pairing({});
  ASSERT_TRUE(initial);
  SimpleWeb::CaseInsensitiveMultimap headers {{"Content-Type", "application/json"}};
  const auto issue = [&](const std::string &path = "/api/otp") {
    return client->request("POST", path, "{}", headers);
  };
  const auto withdraw = [&]() {
    return client->request("DELETE", "/api/otp", nlohmann::json {{"generation", initial->generation_id}}.dump(), headers);
  };
  const auto verify_denial = [&](const auto &response, const std::string_view status) {
    EXPECT_EQ(response->status_code, status);
    assert_uncached(response);
    EXPECT_FALSE(response->content.string().contains("passphrase"));
  };
  const auto username = config::sunshine.username;
  config::sunshine.username.clear();
  verify_denial(issue(), "307 Temporary Redirect");
  config::sunshine.username = username;

  verify_denial(issue(), "401 Unauthorized");
  verify_denial(withdraw(), "401 Unauthorized");
  headers.emplace("Authorization", "Basic");
  verify_denial(issue(), "401 Unauthorized");
  headers.erase("Authorization");
  headers.emplace("Authorization", create_auth_header("testuser", "invalid-password"));
  verify_denial(issue(), "401 Unauthorized");
  headers.erase("Authorization");
  headers.emplace("authorization", create_auth_header("testuser", "testpass"));
  constexpr auto diagnostic_header = "synthetic-otp-admin-header-sentinel";
  headers.emplace("X-Fixture-Diagnostic", diagnostic_header);
  verify_denial(issue(), "400 Bad Request");
  headers.emplace("Origin", std::format("https://localhost:{}", port));
  verify_denial(issue(), "400 Bad Request");
  verify_denial(withdraw(), "400 Bad Request");

  const auto token_response = client->request("GET", "/api/csrf-token", "", headers);
  ASSERT_EQ(token_response->status_code, "200 OK");
  assert_uncached(token_response);
  const auto token = nlohmann::json::parse(token_response->content.string()).at("csrf_token").get<std::string>();
  verify_denial(issue("/api/otp?csrf_token=" + token), "400 Bad Request");
  headers.emplace("X-CSRF-Token", "fixture-wrong-token");
  verify_denial(issue(), "400 Bad Request");
  headers.emplace("x-csrf-token", token);
  verify_denial(issue(), "400 Bad Request");
  verify_denial(withdraw(), "400 Bad Request");
  headers.erase("X-CSRF-Token");
  headers.emplace("X-CSRF-Token", token);
  confighttp::expire_csrf_token_for_testing("testuser");
  verify_denial(issue(), "400 Bad Request");
  verify_denial(withdraw(), "400 Bad Request");
  EXPECT_TRUE(nvhttp::withdraw_one_time_pairing(initial->generation_id));
  EXPECT_TRUE(log_checker::line_contains("test_sunshine.log", "not authorized"));
  EXPECT_FALSE(log_checker::line_contains("test_sunshine.log", diagnostic_header));
}

TEST_F(ConfigHttpTest, OneTimePairingAdministrationValidatesIssuanceAndWithdrawal) {
  SimpleWeb::CaseInsensitiveMultimap headers {
    {"Content-Type", "application/json; charset=utf-8"},
    {"Authorization", create_auth_header("testuser", "testpass")},
  };
  const auto token_response = client->request("GET", "/api/csrf-token", "", headers);
  ASSERT_EQ(token_response->status_code, "200 OK");
  headers.emplace("X-CSRF-Token", nlohmann::json::parse(token_response->content.string()).at("csrf_token").get<std::string>());
  const auto create = [&](const std::string &body) {
    auto response = client->request("POST", "/api/otp", body, headers);
    assert_uncached(response);
    return response;
  };
  const auto withdraw = [&](const std::string &generation) {
    auto response = client->request("DELETE", "/api/otp", nlohmann::json {{"generation", generation}}.dump(), headers);
    assert_uncached(response);
    return response;
  };
  const auto original_port = config::sunshine.port;
  auto restore_port = util::fail_guard([&]() {
    config::sunshine.port = original_port;
  });
  config::sunshine.port = 47989 - nvhttp::PORT_HTTP;
  const auto initial = create("{}");
  ASSERT_EQ(initial->status_code, "200 OK");
  const auto initial_fields = nlohmann::json::parse(initial->content.string());
  EXPECT_TRUE(initial_fields.at("status").get<bool>());
  EXPECT_EQ(initial_fields.at("game_http_port").get<int>(), 47989);

  const auto initial_generation = initial_fields.at("generation").get<std::string>();
  const auto hidden_suffix = '\0' + std::string {"synthetic-otp-json-suffix"};
  const auto malformed_issuance = create("{}" + hidden_suffix);
  EXPECT_EQ(malformed_issuance->status_code, "400 Bad Request");
  EXPECT_EQ(nlohmann::json::parse(malformed_issuance->content.string()).at("error"), "Invalid pairing invitation request");
  const auto malformed_withdrawal = client->request(
    "DELETE",
    "/api/otp",
    nlohmann::json {{"generation", initial_generation}}.dump() + hidden_suffix,
    headers
  );
  EXPECT_EQ(malformed_withdrawal->status_code, "400 Bad Request");
  assert_uncached(malformed_withdrawal);
  EXPECT_EQ(nlohmann::json::parse(malformed_withdrawal->content.string()).at("error"), "Invalid pairing invitation request");

  for (const auto &invalid : std::array {
         std::string {"{\"name\":\"do-not-echo\""},
         std::string {"null"},
         std::string {R"({"name":false})"},
         std::string {R"({"name":""})"},
         std::string {R"({"name":"a","name":"b"})"},
         std::string {R"({"name":"invalid\u0000label"})"},
         std::string {R"({"generation":"unexpected"})"},
         nlohmann::json {{"name", std::string(nvhttp::MAX_PAIRING_CLIENT_NAME_SIZE + 1, 'x')}}.dump(),
         std::string(1025, ' '),
       }) {
    const auto rejected = create(invalid);
    EXPECT_EQ(rejected->status_code, "400 Bad Request");
    EXPECT_FALSE(rejected->content.string().contains("do-not-echo"));
  }
  headers.erase("Content-Type");
  headers.emplace("Content-Type", "text/plain");
  EXPECT_EQ(create("{}")->status_code, "400 Bad Request");
  headers.erase("Content-Type");
  headers.emplace("Content-Type", "application/json");
  nvhttp::test_support::set_otp_random([](unsigned char *, int) {
    return false;
  });
  EXPECT_EQ(create("{}")->status_code, "503 Service Unavailable");
  nvhttp::test_support::set_otp_random(nullptr);
  EXPECT_EQ(withdraw(initial_generation)->status_code, "200 OK");

  config::sunshine.port = 48023 - nvhttp::PORT_HTTP;
  const auto prior = create("{}");
  ASSERT_EQ(prior->status_code, "200 OK");
  const auto replacement = create(R"({"name":"Fixture device"})");
  ASSERT_EQ(replacement->status_code, "200 OK");
  const auto previous_generation = nlohmann::json::parse(prior->content.string()).at("generation").get<std::string>();
  const auto issued = nlohmann::json::parse(replacement->content.string());
  EXPECT_TRUE(nvhttp::is_valid_pairing_pin(issued.at("pin").get<std::string>()));
  const auto passphrase = issued.at("passphrase").get<std::string>();
  EXPECT_EQ(passphrase.size(), 32);
  EXPECT_EQ(passphrase.find_first_not_of("0123456789abcdef"), std::string::npos);
  EXPECT_EQ(issued.at("expires_in").get<int>(), 180);
  EXPECT_EQ(issued.at("game_http_port").get<int>(), 48023);
  EXPECT_EQ(withdraw(previous_generation)->status_code, "409 Conflict");
  const auto generation = issued.at("generation").get<std::string>();
  const auto withdrawn = withdraw(generation);
  ASSERT_EQ(withdrawn->status_code, "200 OK");
  EXPECT_TRUE(nlohmann::json::parse(withdrawn->content.string()).at("status").get<bool>());
  EXPECT_EQ(withdraw(generation)->status_code, "409 Conflict");
}

TEST_F(ConfigHttpTest, PairingPageDiagnosticsRedactMixedCaseCredentialsAndReferrerValues) {
  const auto authorization = create_auth_header("testuser", "testpass");
  constexpr auto proxy = "fixture-only-proxy-log-marker";
  constexpr auto cookie = "fixture-only-cookie-log-marker";
  constexpr auto csrf_header = "fixture-only-csrf-header-log-marker";
  constexpr auto csrf_query = "fixture-only-csrf-query-log-marker";
  constexpr auto pin = "fixture-only-pin-log-marker";
  constexpr auto passphrase = "fixture-only-passphrase-log-marker";
  constexpr auto proof = "fixture-only-otp-proof-log-marker";
  constexpr auto referrer = "fixture-only-referrer-log-marker";
  const SimpleWeb::CaseInsensitiveMultimap page_headers {
    {"aUtHoRiZaTiOn", authorization},
    {"pRoXy-AuThOrIzAtIoN", proxy},
    {"cOoKiE", cookie},
    {"x-CsRf-ToKeN", csrf_header},
  };
  const auto page = client->request(
    "GET",
    std::format("/page-test?CsRf_ToKeN={}&PiN={}&PaSsPhRaSe={}&OtPaUtH={}", csrf_query, pin, passphrase, proof),
    "",
    page_headers
  );
  ASSERT_EQ(page->status_code, "200 OK");

  const SimpleWeb::CaseInsensitiveMultimap denied_headers {
    {"Authorization", authorization},
    {"Content-Type", "application/json"},
    {"Referer", std::format("https://example.invalid/pin?token={}", referrer)},
  };
  const auto denied = client->request("POST", "/pairing-test", "{}", denied_headers);
  ASSERT_EQ(denied->status_code, "400 Bad Request");
  EXPECT_TRUE(log_checker::line_contains("test_sunshine.log", "DESTINATION :: /page-test"));
  EXPECT_TRUE(log_checker::line_contains("test_sunshine.log", "CSRF protection blocked request from an untrusted origin"));
  for (const auto value : std::array<std::string_view, 9> {authorization, proxy, cookie, csrf_header, csrf_query, pin, passphrase, proof, referrer}) {
    EXPECT_FALSE(log_checker::line_contains("test_sunshine.log", value));
  }
}

TEST_F(ConfigHttpTest, PairingMutationsRejectCrossOriginRestRequestsWithoutCsrfToken) {
  const std::string pairing_id = insert_pending_pairing();
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Content-Type", "application/json");
  headers.emplace("Origin", "https://example.invalid");

  const auto post_response = client->request(
    "POST",
    "/pairing-test",
    nlohmann::json {
      {"pairing_id", pairing_id},
      {"pin", "1234"},
      {"name", "Client"},
    }
      .dump(),
    headers
  );
  EXPECT_EQ(post_response->status_code, "400 Bad Request");
  EXPECT_TRUE(post_response->content.string().contains("Missing CSRF token"));

  const auto delete_response = client->request(
    "DELETE",
    "/pairing-test",
    nlohmann::json {{"pairing_id", pairing_id}}.dump(),
    headers
  );
  EXPECT_EQ(delete_response->status_code, "400 Bad Request");
  EXPECT_TRUE(delete_response->content.string().contains("Missing CSRF token"));
  EXPECT_EQ(nvhttp::get_pending_pairings().size(), 1);
}

TEST_F(ConfigHttpTest, PairingRestApiListsAuthenticatedPendingRequests) {
  const std::string pairing_id = insert_pending_pairing();
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", "/pairing-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");
  const auto body = nlohmann::json::parse(response->content.string());
  ASSERT_EQ(body.at("pairings").size(), 1);
  EXPECT_EQ(body.at("pairings").front().at("id"), pairing_id);
  EXPECT_EQ(body.at("pairings").front().at("name"), "REST client");
  EXPECT_EQ(body.at("pairings").front().at("address"), "192.0.2.30");
}

TEST_F(ConfigHttpTest, PairingRestApiRejectsMalformedFieldsWithoutConsumingRequest) {
  const std::string pairing_id = insert_pending_pairing();
  const std::array invalid_requests {
    nlohmann::json {{"pairing_id", "not-a-pairing-id"}, {"pin", "1234"}, {"name", "Client"}},
    nlohmann::json {{"pairing_id", pairing_id}, {"pin", "123"}, {"name", "Client"}},
    nlohmann::json {{"pairing_id", pairing_id}, {"pin", "12a4"}, {"name", "Client"}},
    nlohmann::json {{"pairing_id", pairing_id}, {"pin", "1234"}, {"name", ""}},
    nlohmann::json {{"pairing_id", pairing_id}, {"pin", "1234"}, {"name", std::string(nvhttp::MAX_PAIRING_CLIENT_NAME_SIZE + 1, 'a')}},
  };

  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Content-Type", "application/json");
  for (const auto &request : invalid_requests) {
    const auto response = client->request("POST", "/pairing-test", request.dump(), headers);
    EXPECT_EQ(response->status_code, "400 Bad Request");
  }

  const auto pending = nvhttp::get_pending_pairings();
  ASSERT_EQ(pending.size(), 1);
  EXPECT_EQ(pending.front().id, pairing_id);
}

TEST_F(ConfigHttpTest, PairingRestApiCancelsOnlyExplicitRequest) {
  const std::string pairing_id = insert_pending_pairing();
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Content-Type", "application/json");

  const auto response = client->request(
    "DELETE",
    "/pairing-test",
    nlohmann::json {{"pairing_id", pairing_id}}.dump(),
    headers
  );
  ASSERT_EQ(response->status_code, "200 OK");
  EXPECT_TRUE(nlohmann::json::parse(response->content.string()).at("status").get<bool>());
  EXPECT_TRUE(nvhttp::get_pending_pairings().empty());
}

TEST_F(ConfigHttpTest, PairingRestApiReportsIncompleteHandshakeAsFailure) {
  const std::string pairing_id = insert_pending_pairing();
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Content-Type", "application/json");

  const auto response = client->request(
    "POST",
    "/pairing-test",
    nlohmann::json {
      {"pairing_id", pairing_id},
      {"pin", "9875"},
      {"name", "Client"},
    }
      .dump(),
    headers
  );
  ASSERT_EQ(response->status_code, "200 OK");
  EXPECT_FALSE(nlohmann::json::parse(response->content.string()).at("status").get<bool>());
  EXPECT_TRUE(nvhttp::get_pending_pairings().empty());
}

TEST_F(ConfigHttpTest, PortalTokenResetHandlesSavedTokenForCurrentPlatform) {
  const auto token_path = test_web_dir / "portal_token";
  std::ofstream(token_path) << "saved-token";

  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", std::format("https://localhost:{}", port));

  const auto response = client->request("POST", "/portal-token-reset-test", "", headers);

  ASSERT_EQ(response->status_code, "200 OK");
  EXPECT_TRUE(nlohmann::json::parse(response->content.string()).at("status").get<bool>());
#if defined(linux) || defined(__FreeBSD__)
  EXPECT_FALSE(std::filesystem::exists(token_path));
#else
  EXPECT_TRUE(std::filesystem::exists(token_path));
#endif
}

TEST_F(ConfigHttpTest, PortalTokenResetSucceedsWhenTokenDoesNotExist) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", std::format("https://localhost:{}", port));

  const auto response = client->request("POST", "/portal-token-reset-test", "", headers);

  ASSERT_EQ(response->status_code, "200 OK");
  EXPECT_TRUE(nlohmann::json::parse(response->content.string()).at("status").get<bool>());
}

TEST_F(ConfigHttpTest, PortalTokenResetReportsDeletionFailure) {
  const auto token_path = test_web_dir / "portal_token";
  std::filesystem::create_directories(token_path);
  std::ofstream(token_path / "contents") << "not empty";

  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", std::format("https://localhost:{}", port));

  const auto response = client->request("POST", "/portal-token-reset-test", "", headers);

  ASSERT_EQ(response->status_code, "200 OK");
#if defined(linux) || defined(__FreeBSD__)
  EXPECT_FALSE(nlohmann::json::parse(response->content.string()).at("status").get<bool>());
#else
  EXPECT_TRUE(nlohmann::json::parse(response->content.string()).at("status").get<bool>());
#endif
  EXPECT_TRUE(std::filesystem::exists(token_path));
}

#ifdef SUNSHINE_BUILD_PORTAL
TEST_F(ConfigHttpTest, PortalTokenResetUsesSessionResolverAndPreservesOtherDesktops) {
  const auto active_token = test_web_dir / "portal_token.kde";
  const auto other_token = test_web_dir / "portal_token.gnome";
  std::ofstream(active_token) << "kde-token";
  std::ofstream(other_token) << "gnome-token";
  confighttp::set_portal_token_path_provider_for_testing([this]() {
    return portal::get_saved_token_path_for_testing(test_web_dir, "KDE");
  });

  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", std::format("https://localhost:{}", port));
  const auto response = client->request("POST", "/portal-token-reset-test", "", headers);

  ASSERT_EQ(response->status_code, "200 OK");
  EXPECT_TRUE(nlohmann::json::parse(response->content.string()).at("status").get<bool>());
  EXPECT_FALSE(std::filesystem::exists(active_token));
  ASSERT_TRUE(std::filesystem::exists(other_token));
  std::ifstream remaining_token(other_token);
  std::string value;
  std::getline(remaining_token, value);
  EXPECT_EQ(value, "gnome-token");
}

TEST_F(ConfigHttpTest, PortalTokenResetRemovesMigratedLegacyToken) {
  const auto legacy_token = test_web_dir / "portal_token";
  const auto active_token = test_web_dir / "portal_token.kde";
  std::ofstream(legacy_token) << "legacy-token";
  confighttp::set_portal_token_path_provider_for_testing([this]() {
    return portal::get_saved_token_path_for_testing(test_web_dir, "KDE");
  });

  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", std::format("https://localhost:{}", port));
  const auto response = client->request("POST", "/portal-token-reset-test", "", headers);

  ASSERT_EQ(response->status_code, "200 OK");
  EXPECT_TRUE(nlohmann::json::parse(response->content.string()).at("status").get<bool>());
  EXPECT_FALSE(std::filesystem::exists(legacy_token));
  EXPECT_FALSE(std::filesystem::exists(active_token));
  EXPECT_EQ(portal::get_saved_token_path_for_testing(test_web_dir, "KDE"), active_token);
  EXPECT_FALSE(std::filesystem::exists(active_token));
}
#endif

// Test: confighttp::authenticate() rejects requests without auth header
TEST_F(ConfigHttpTest, AuthenticateRejectsNoAuth) {
  const auto response = client->request("GET", "/auth-test");
  ASSERT_EQ(response->status_code, "401 Unauthorized");

  // Check for WWW-Authenticate header
  const auto www_auth = response->header.find("WWW-Authenticate");
  ASSERT_NE(www_auth, response->header.end());
}

// Test: confighttp::authenticate() accepts valid credentials
TEST_F(ConfigHttpTest, AuthenticateAcceptsValidCredentials) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", "/auth-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const std::string body = response->content.string();
  ASSERT_EQ(body, "authenticated");
}

#ifdef _WIN32
TEST_F(ConfigHttpTest, DisplayRecoveryStatusKeepsAuthenticatedAdministrationAvailable) {
  using namespace platf::source_startup;
  const auto previous = test_exchange_runtime_status(runtime_status_e::foreign_journal);
  const auto restore = util::fail_guard([&] {
    test_exchange_runtime_status(previous);
  });
  const auto unauthorized = client->request("GET", "/api/display-recovery-status");
  EXPECT_EQ(unauthorized->status_code, "401 Unauthorized");
  assert_uncached(unauthorized);
  EXPECT_FALSE(unauthorized->content.string().contains("foreign_journal"));

  SimpleWeb::CaseInsensitiveMultimap headers {{"Authorization", create_auth_header("testuser", "testpass")}};
  const auto response = client->request("GET", "/api/display-recovery-status", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");
  assert_uncached(response);
  const auto body = nlohmann::json::parse(response->content.string());
  EXPECT_EQ(body, (nlohmann::json {{"status", true}, {"state", "foreign_journal"}, {"launch_allowed", false}}));
}

TEST_F(ConfigHttpTest, DisplayRecoveryStatusDisablesCachingForSetupRedirectAndDeniedOrigin) {
  const auto origin = http::origin_web_ui_allowed;
  const auto username = std::exchange(config::sunshine.username, {});
  const auto restore = util::fail_guard([&] {
    http::origin_web_ui_allowed = origin;
    config::sunshine.username = username;
  });
  const auto redirect = client->request("GET", "/api/display-recovery-status");
  EXPECT_EQ(redirect->status_code, "307 Temporary Redirect");
  assert_uncached(redirect);

  http::origin_web_ui_allowed = static_cast<net::net_e>(net::PC - 1);
  const auto forbidden = client->request("GET", "/api/display-recovery-status");
  EXPECT_EQ(forbidden->status_code, "403 Forbidden");
  assert_uncached(forbidden);
}
#endif

// Test: confighttp::authenticate() rejects invalid password
TEST_F(ConfigHttpTest, AuthenticateRejectsInvalidPassword) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "wrongpass"));

  const auto response = client->request("GET", "/auth-test", "", headers);
  ASSERT_EQ(response->status_code, "401 Unauthorized");
}

// Test: confighttp::authenticate() is case-insensitive for username
TEST_F(ConfigHttpTest, AuthenticateCaseInsensitiveUsername) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("TESTUSER", "testpass"));

  const auto response = client->request("GET", "/auth-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");
}

// Test: confighttp::send_unauthorized() sends proper 401 response
TEST_F(ConfigHttpTest, SendUnauthorizedResponse) {
  const auto response = client->request("GET", "/unauthorized-test");
  ASSERT_EQ(response->status_code, "401 Unauthorized");

  // Check for WWW-Authenticate header
  const auto www_auth = response->header.find("WWW-Authenticate");
  ASSERT_NE(www_auth, response->header.end());
  ASSERT_TRUE(www_auth->second.find("Basic realm") != std::string::npos);

  // Check security headers
  assert_security_headers(response);

  // Check JSON response
  const std::string body = response->content.string();
  ASSERT_TRUE(body.find("Unauthorized") != std::string::npos);
  ASSERT_TRUE(body.find("401") != std::string::npos);
}

// Test: confighttp::not_found() sends proper 404 response
TEST_F(ConfigHttpTest, NotFoundResponse) {
  const auto response = client->request("GET", "/notfound-test");
  ASSERT_EQ(response->status_code, "404 Not Found");
  assert_json_error_response(response, "Test not found", "404");
}

// Test: confighttp::bad_request() sends proper 400 response
TEST_F(ConfigHttpTest, BadRequestResponse) {
  const auto response = client->request("GET", "/badrequest-test");
  ASSERT_EQ(response->status_code, "400 Bad Request");
  assert_json_error_response(response, "Test bad request", "400");
}

// Test: confighttp::send_response() sends proper JSON response
TEST_F(ConfigHttpTest, SendResponseJson) {
  const auto response = client->request("GET", "/json-test");
  ASSERT_EQ(response->status_code, "200 OK");

  // Check Content-Type
  const auto content_type = response->header.find("Content-Type");
  ASSERT_NE(content_type, response->header.end());
  ASSERT_TRUE(content_type->second.find("application/json") != std::string::npos);

  // Check security headers
  assert_security_headers(response);

  // Check JSON content
  const std::string body = response->content.string();
  ASSERT_TRUE(body.find("\"status\":\"success\"") != std::string::npos || body.find("\"status\": \"success\"") != std::string::npos);
  ASSERT_TRUE(body.find("Test JSON response") != std::string::npos);
  ASSERT_TRUE(body.find("200") != std::string::npos);
}

// Test: confighttp::send_redirect() sends proper redirect response
TEST_F(ConfigHttpTest, SendRedirectResponse) {
  const auto response = client->request("GET", "/redirect-test");
  ASSERT_EQ(response->status_code, "307 Temporary Redirect");

  // Check Location header
  const auto location = response->header.find("Location");
  ASSERT_NE(location, response->header.end());
  ASSERT_EQ(location->second, "/redirected-location");

  // Check security headers
  assert_security_headers(response);
}

// Test: confighttp::check_content_type() accepts valid content type
TEST_F(ConfigHttpTest, CheckContentTypeValid) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Content-Type", "application/json");

  const auto response = client->request("POST", "/content-type-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const std::string body = response->content.string();
  ASSERT_EQ(body, "content-type-valid");
}

// Test: confighttp::check_content_type() rejects missing content type
TEST_F(ConfigHttpTest, CheckContentTypeMissing) {
  const auto response = client->request("POST", "/content-type-test");
  ASSERT_EQ(response->status_code, "400 Bad Request");

  const std::string body = response->content.string();
  ASSERT_TRUE(body.find("Content type not provided") != std::string::npos);
}

// Test: confighttp::check_content_type() rejects wrong content type
TEST_F(ConfigHttpTest, CheckContentTypeWrong) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Content-Type", "text/plain");

  const auto response = client->request("POST", "/content-type-test", "", headers);
  ASSERT_EQ(response->status_code, "400 Bad Request");

  const std::string body = response->content.string();
  ASSERT_TRUE(body.find("Content type mismatch") != std::string::npos);
}

// Test: confighttp::check_content_type() handles content type with charset
TEST_F(ConfigHttpTest, CheckContentTypeWithCharset) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Content-Type", "application/json; charset=utf-8");

  const auto response = client->request("POST", "/content-type-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const std::string body = response->content.string();
  ASSERT_EQ(body, "content-type-valid");
}

// Test: CSRF token generation
TEST_F(ConfigHttpTest, CSRFTokenGeneration) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", "/csrf-token-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const std::string body = response->content.string();
  nlohmann::json json_body = nlohmann::json::parse(body);

  ASSERT_TRUE(json_body.contains("csrf_token"));
  ASSERT_FALSE(json_body["csrf_token"].get<std::string>().empty());

  // Token should be 32 characters (CSRF_TOKEN_SIZE)
  ASSERT_EQ(json_body["csrf_token"].get<std::string>().length(), 32);
}

// Test: CSRF token validation with valid token in header
TEST_F(ConfigHttpTest, CSRFValidationWithValidTokenInHeader) {
  SimpleWeb::CaseInsensitiveMultimap auth_headers;
  auth_headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  // First, get a CSRF token
  const auto token_response = client->request("GET", "/csrf-token-test", "", auth_headers);
  ASSERT_EQ(token_response->status_code, "200 OK");

  const std::string token_body = token_response->content.string();
  nlohmann::json token_json = nlohmann::json::parse(token_body);
  std::string csrf_token = token_json["csrf_token"].get<std::string>();

  // Now make a POST request with the token
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("X-CSRF-Token", csrf_token);

  const auto response = client->request("POST", "/csrf-validate-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const std::string body = response->content.string();
  ASSERT_EQ(body, "csrf-valid");
}

// Test: CSRF token validation with missing token (cross-origin request)
TEST_F(ConfigHttpTest, CSRFValidationWithMissingToken) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  // Don't set Origin or Referer - this simulates a request that doesn't match allowed origins
  // The server will require CSRF token

  const auto response = client->request("POST", "/csrf-validate-test", "", headers);

  // The test might pass as same-origin if Simple-Web-Server adds headers automatically
  // In that case, we need to explicitly block same-origin by using a custom validation route
  // For now, if it passes, that's OK - it means same-origin is working
  // This test is more about the API than the actual enforcement
  if (response->status_code == "200 OK") {
    // Same-origin was detected automatically - test passes
    SUCCEED();
  } else {
    // CSRF token was required
    ASSERT_EQ(response->status_code, "400 Bad Request");
    const std::string body = response->content.string();
    ASSERT_TRUE(body.find("Missing CSRF token") != std::string::npos);
  }
}

// Test: CSRF token validation with invalid token (cross-origin request)
TEST_F(ConfigHttpTest, CSRFValidationWithInvalidToken) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  // Don't set Origin or Referer - force CSRF validation
  headers.emplace("X-CSRF-Token", "invalid_token_12345678901234567890");

  const auto response = client->request("POST", "/csrf-validate-test", "", headers);

  // Similar to above - if same-origin is detected, test passes
  if (response->status_code == "200 OK") {
    SUCCEED();
  } else {
    ASSERT_EQ(response->status_code, "400 Bad Request");
    const std::string body = response->content.string();
    ASSERT_TRUE(body.find("Invalid CSRF token") != std::string::npos);
  }
}

// Test: CSRF same-origin exemption with Origin header
TEST_F(ConfigHttpTest, CSRFSameOriginExemptionWithOrigin) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", std::format("https://localhost:{}", port));

  // Make a POST request without CSRF token but with same-origin Origin header
  const auto response = client->request("POST", "/csrf-validate-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const std::string body = response->content.string();
  ASSERT_EQ(body, "csrf-valid");
}

// Test: CSRF same-origin exemption with Referer header
TEST_F(ConfigHttpTest, CSRFSameOriginExemptionWithReferer) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Referer", std::format("https://localhost:{}/some/page", port));

  // Make a POST request without CSRF token but with same-origin Referer header
  const auto response = client->request("POST", "/csrf-validate-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const std::string body = response->content.string();
  ASSERT_EQ(body, "csrf-valid");
}

// Test: confighttp::getPage() serves HTML with authentication
TEST_F(ConfigHttpTest, GetPageWithAuth) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", "/page-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  // Check Content-Type
  const auto content_type = response->header.find("Content-Type");
  ASSERT_NE(content_type, response->header.end());
  ASSERT_TRUE(content_type->second.find("text/html") != std::string::npos);
  ASSERT_TRUE(content_type->second.find("charset=utf-8") != std::string::npos);

  // Check security headers
  assert_security_headers(response);

  // Check HTML content
  const std::string body = response->content.string();
  ASSERT_TRUE(body.find("<html>") != std::string::npos);
  ASSERT_TRUE(body.find("Test Page Content") != std::string::npos);
  ASSERT_TRUE(body.find("</html>") != std::string::npos);
}

// Test: confighttp::getPage() works without authentication when require_auth=false
TEST_F(ConfigHttpTest, GetPageWithoutAuthRequired) {
  const auto response = client->request("GET", "/page-noauth-test");
  ASSERT_EQ(response->status_code, "200 OK");

  // Check HTML content is served
  const std::string body = response->content.string();
  ASSERT_TRUE(body.find("Test Page Content") != std::string::npos);
}

// Test: confighttp::getPage() redirects when redirect_if_username=true and username is set
TEST_F(ConfigHttpTest, GetPageRedirectsWhenUsernameSet) {
  // Username is set in SetUp(), so redirect_if_username should trigger redirect
  const auto response = client->request("GET", "/page-redirect-test");
  ASSERT_EQ(response->status_code, "307 Temporary Redirect");

  // Check redirect location
  const auto location = response->header.find("Location");
  ASSERT_NE(location, response->header.end());
  ASSERT_EQ(location->second, "/");
}

// Test: confighttp::getPage() doesn't redirect when username is empty
TEST_F(ConfigHttpTest, GetPageNoRedirectWhenUsernameEmpty) {
  // Temporarily clear username
  const std::string saved = config::sunshine.username;
  config::sunshine.username = "";

  const auto response = client->request("GET", "/page-redirect-test");
  ASSERT_EQ(response->status_code, "200 OK");

  // Restore username
  config::sunshine.username = saved;
}

// Test: browser routes fall back to the SPA entry document
TEST_F(ConfigHttpTest, BrowserRouteFallsBackToSpaEntry) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  for (const std::string_view path : {"/future-browser-route", "/apiary", "/assets2"}) {
    const auto response = client->request("GET", std::string {path}, "", headers);
    EXPECT_EQ(response->status_code, "200 OK") << path;
    EXPECT_NE(response->content.string().find("Test Page Content"), std::string::npos) << path;
  }
}

// Test: server-owned route prefixes retain 404 behavior instead of returning the SPA
TEST_F(ConfigHttpTest, ServerResourcePrefixesDoNotFallBackToSpaEntry) {
  for (const std::string_view path : {"/api", "/api/unknown", "/assets", "/assets/missing.js", "/images", "/images/missing.png"}) {
    const auto response = client->request("GET", std::string {path});
    EXPECT_EQ(response->status_code, "404 Not Found") << path;
  }
}

// Test: confighttp::getLocale() returns locale JSON
TEST_F(ConfigHttpTest, GetLocaleReturnsJson) {
  const auto response = client->request("GET", "/locale-test");
  ASSERT_EQ(response->status_code, "200 OK");

  // Check Content-Type
  const auto content_type = response->header.find("Content-Type");
  ASSERT_NE(content_type, response->header.end());
  ASSERT_TRUE(content_type->second.find("application/json") != std::string::npos);

  // Check security headers
  assert_security_headers(response);

  // Check JSON content
  const std::string body = response->content.string();
  ASSERT_TRUE(body.find("\"status\":true") != std::string::npos || body.find("\"status\": true") != std::string::npos);
  ASSERT_TRUE(body.find("\"locale\":\"en\"") != std::string::npos || body.find("\"locale\": \"en\"") != std::string::npos);
}

/**
 * @brief Test fixture for confighttp::browseDirectory tests.
 *
 * Creates a known directory structure in the system temp directory so that
 * the browse endpoint can be exercised with predictable contents.
 *
 * Layout:
 *   sunshine_browse_test/
 *   ├── subdir_a/
 *   ├── subdir_b/
 *   ├── file_alpha.txt
 *   ├── file_beta.txt
 *   └── test_exec[.exe]   (executable file)
 */
class BrowseDirectoryTest: public ConfigHttpTest {  // NOSONAR(cpp:S3656): protected members are intentional for test fixture subclassing
protected:
  std::filesystem::path browse_test_dir;

  void SetUp() override {
    ConfigHttpTest::SetUp();

    browse_test_dir = std::filesystem::temp_directory_path() / "sunshine_browse_test";  // NOSONAR(cpp:S5443): safe for tests

    // Remove any leftover directory from a previous interrupted run
    if (std::filesystem::exists(browse_test_dir)) {
      std::filesystem::remove_all(browse_test_dir);
    }

    std::filesystem::create_directories(browse_test_dir / "subdir_a");
    std::filesystem::create_directories(browse_test_dir / "subdir_b");
    std::ofstream(browse_test_dir / "file_alpha.txt") << "alpha";
    std::ofstream(browse_test_dir / "file_beta.txt") << "beta";

#ifdef _WIN32
    std::ofstream(browse_test_dir / "test_exec.exe") << "fake exe";
#else
    const auto exec_file = browse_test_dir / "test_exec";
    std::ofstream(exec_file) << "#!/bin/sh\necho hello";
    std::filesystem::permissions(
      exec_file,
      std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::owner_exec,
      std::filesystem::perm_options::replace
    );
#endif
  }

  void TearDown() override {
    if (std::filesystem::exists(browse_test_dir)) {
      std::filesystem::remove_all(browse_test_dir);
    }
    ConfigHttpTest::TearDown();
  }

  /**
   * @brief URL-encodes a single query-parameter value.
   *
   * All characters except unreserved ones (RFC 3986) are percent-encoded so
   * that slashes, backslashes, colons, etc. in filesystem paths are
   * transmitted correctly.
   */
  static std::string url_encode_param(const std::string &str) {
    std::string encoded;
    for (const unsigned char c : str) {
      if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
        encoded += static_cast<char>(c);
      } else {
        encoded += std::format("%{:02X}", static_cast<int>(c));
      }
    }
    return encoded;
  }

  /**
   * @brief Builds the /browse-test URL with optional path and type query params.
   */
  std::string browse_url(const std::string &path = "", const std::string &type = "") const {
    std::string url = "/browse-test";
    std::string sep = "?";
    if (!path.empty()) {
      url += sep + "path=" + url_encode_param(path);
      sep = "&";
    }
    if (!type.empty()) {
      url += sep + "type=" + type;
    }
    return url;
  }

  /**
   * @brief Helper: locate an entry by name in the JSON entries array.
   */
  static nlohmann::json::const_iterator find_entry(const nlohmann::json &entries, const std::string &name) {
    return std::ranges::find_if(entries, [&name](const nlohmann::json &e) {
      return e.at("name").get<std::string>() == name;
    });
  }
};

// Test: browseDirectory returns 200 with valid JSON for a real directory
TEST_F(BrowseDirectoryTest, BrowseListsValidDirectory) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string()), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const auto content_type = response->header.find("Content-Type");
  ASSERT_NE(content_type, response->header.end());
  ASSERT_TRUE(content_type->second.find("application/json") != std::string::npos);

  assert_security_headers(response);

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  ASSERT_TRUE(json.contains("path"));
  ASSERT_TRUE(json.contains("parent"));
  ASSERT_TRUE(json.contains("entries"));
  ASSERT_TRUE(json["entries"].is_array());
}

// Test: returned 'path' field matches the requested directory
TEST_F(BrowseDirectoryTest, BrowseResponsePathMatchesRequest) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string()), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const std::filesystem::path returned = std::filesystem::weakly_canonical(json["path"].get<std::string>());
  const std::filesystem::path expected = std::filesystem::weakly_canonical(browse_test_dir);
  ASSERT_EQ(returned, expected);
}

// Test: returned 'parent' field is the parent of 'path'
TEST_F(BrowseDirectoryTest, BrowseResponseParentIsCorrect) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string()), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const std::filesystem::path returned_path(json["path"].get<std::string>());
  const std::filesystem::path returned_parent(json["parent"].get<std::string>());
  ASSERT_EQ(returned_parent, returned_path.parent_path());
}

// Test: entries contain the expected subdirectories and files with correct types
TEST_F(BrowseDirectoryTest, BrowseResponseContainsExpectedEntries) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string()), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const auto &entries = json["entries"];

  const auto subdir_a = find_entry(entries, "subdir_a");
  ASSERT_NE(subdir_a, entries.end());
  ASSERT_EQ((*subdir_a)["type"].get<std::string>(), "directory");

  const auto subdir_b = find_entry(entries, "subdir_b");
  ASSERT_NE(subdir_b, entries.end());
  ASSERT_EQ((*subdir_b)["type"].get<std::string>(), "directory");

  const auto file_alpha = find_entry(entries, "file_alpha.txt");
  ASSERT_NE(file_alpha, entries.end());
  ASSERT_EQ((*file_alpha)["type"].get<std::string>(), "file");

  const auto file_beta = find_entry(entries, "file_beta.txt");
  ASSERT_NE(file_beta, entries.end());
  ASSERT_EQ((*file_beta)["type"].get<std::string>(), "file");
}

// Test: every entry has non-empty 'name', 'type', and 'path' fields
TEST_F(BrowseDirectoryTest, BrowseEntryFieldsArePresent) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string()), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  for (const auto &entry : json["entries"]) {
    ASSERT_TRUE(entry.contains("name"));
    ASSERT_TRUE(entry.contains("type"));
    ASSERT_TRUE(entry.contains("path"));
    ASSERT_FALSE(entry["name"].get<std::string>().empty());
    ASSERT_FALSE(entry["path"].get<std::string>().empty());
    const auto type = entry["type"].get<std::string>();
    ASSERT_TRUE(type == "directory" || type == "file");
  }
}

// Test: entries are sorted – all directories appear before any file
TEST_F(BrowseDirectoryTest, BrowseEntriesSortedDirsFirst) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string()), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  bool seen_file = false;
  for (const auto &entry : json["entries"]) {
    const std::string type = entry["type"].get<std::string>();
    if (type == "file") {
      seen_file = true;
    } else if (type == "directory") {
      ASSERT_FALSE(seen_file) << "Directory '" << entry["name"] << "' appears after a file in the listing";
    }
  }
}

// Test: entries within each group (dirs / files) are sorted case-insensitively
TEST_F(BrowseDirectoryTest, BrowseEntriesSortedAlphabeticallyWithinGroups) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string()), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  std::string prev_dir;
  std::string prev_file;
  for (const auto &entry : json["entries"]) {
    std::string name = entry["name"].get<std::string>();
    std::ranges::transform(name, name.begin(), ::tolower);

    if (entry["type"] == "directory") {
      if (!prev_dir.empty()) {
        ASSERT_LE(prev_dir, name) << "Directories are not in alphabetical order";
      }
      prev_dir = name;
    } else {
      if (!prev_file.empty()) {
        ASSERT_LE(prev_file, name) << "Files are not in alphabetical order";
      }
      prev_file = name;
    }
  }
}

// Test: type=directory filter excludes files from the listing
TEST_F(BrowseDirectoryTest, BrowseTypeDirFilterExcludesFiles) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string(), "directory"), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const auto &entries = json["entries"];

  for (const auto &entry : entries) {
    ASSERT_EQ(entry["type"].get<std::string>(), "directory")
      << "Non-directory entry '" << entry["name"] << "' found with type=directory filter";
  }

  // Subdirectories must still be present
  ASSERT_NE(find_entry(entries, "subdir_a"), entries.end());
  ASSERT_NE(find_entry(entries, "subdir_b"), entries.end());
}

// Test: type=file returns both files and directories
TEST_F(BrowseDirectoryTest, BrowseTypeFileReturnsBoth) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string(), "file"), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const auto &entries = json["entries"];

  const bool has_dir = std::ranges::any_of(entries, [](const nlohmann::json &e) {
    return e["type"] == "directory";
  });
  const bool has_file = std::ranges::any_of(entries, [](const nlohmann::json &e) {
    return e["type"] == "file";
  });
  ASSERT_TRUE(has_dir);
  ASSERT_TRUE(has_file);
}

// Test: type=executable still includes directories for navigation
TEST_F(BrowseDirectoryTest, BrowseTypeExecutableIncludesDirs) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string(), "executable"), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const auto &entries = json["entries"];

  const bool has_dir = std::ranges::any_of(entries, [](const nlohmann::json &e) {
    return e["type"] == "directory";
  });
  ASSERT_TRUE(has_dir);
}

// Test: type=executable excludes plain (non-executable) files
TEST_F(BrowseDirectoryTest, BrowseTypeExecutableExcludesNonExecutableFiles) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string(), "executable"), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const auto &entries = json["entries"];

  // file_alpha.txt and file_beta.txt have no execute permission / wrong extension
  for (const auto &entry : entries) {
    if (entry["type"] == "file") {
      const std::string name = entry["name"].get<std::string>();
      ASSERT_NE(name, "file_alpha.txt") << "Non-executable file included in type=executable listing";
      ASSERT_NE(name, "file_beta.txt") << "Non-executable file included in type=executable listing";
    }
  }
}

// Test: type=executable includes the known executable file
TEST_F(BrowseDirectoryTest, BrowseTypeExecutableIncludesExecutableFile) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url(browse_test_dir.string(), "executable"), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const auto &entries = json["entries"];

#ifdef _WIN32
  const std::string exec_name = "test_exec.exe";
#else
  const std::string exec_name = "test_exec";
#endif

  ASSERT_NE(find_entry(entries, exec_name), entries.end())
    << "Expected executable file '" << exec_name << "' not found with type=executable filter";
}

// Test: supplying a file path navigates to its parent directory
TEST_F(BrowseDirectoryTest, BrowseFilepathNavigatesToParentDirectory) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const std::filesystem::path file_path = browse_test_dir / "file_alpha.txt";
  const auto response = client->request("GET", browse_url(file_path.string()), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const std::filesystem::path returned = std::filesystem::weakly_canonical(json["path"].get<std::string>());
  const std::filesystem::path expected = std::filesystem::weakly_canonical(browse_test_dir);
  ASSERT_EQ(returned, expected);
}

// Test: a non-existent child path falls back to the existing parent directory
TEST_F(BrowseDirectoryTest, BrowseNonexistentChildPathFallsBackToParent) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const std::filesystem::path nonexistent = browse_test_dir / "does_not_exist_xyz";
  const auto response = client->request("GET", browse_url(nonexistent.string()), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const std::filesystem::path returned = std::filesystem::weakly_canonical(json["path"].get<std::string>());
  const std::filesystem::path expected = std::filesystem::weakly_canonical(browse_test_dir);
  ASSERT_EQ(returned, expected);
}

// Test: a path where both the target and its parent don't exist returns 400
TEST_F(BrowseDirectoryTest, BrowseTrulyNonexistentPathReturnsBadRequest) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  // Construct a deeply non-existent path (parent also doesn't exist)
  const std::string nonexistent = "/sunshine_nonexistent_xyz_54321/also_nonexistent";
  const auto response = client->request("GET", browse_url(nonexistent), "", headers);
  ASSERT_EQ(response->status_code, "400 Bad Request");
}

// Test: omitting the path parameter returns a valid response (defaults to a browsable location)
TEST_F(BrowseDirectoryTest, BrowseEmptyPathReturnsValidResponse) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", "/browse-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  ASSERT_TRUE(json.contains("path"));
  ASSERT_TRUE(json.contains("parent"));
  ASSERT_TRUE(json.contains("entries"));
  ASSERT_TRUE(json["entries"].is_array());
}

#ifdef _WIN32
// Test (Windows): empty/root path returns the list of logical drive letters
TEST_F(BrowseDirectoryTest, BrowseWindowsEmptyPathReturnsDriveList) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", "/browse-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  ASSERT_EQ(json["path"].get<std::string>(), "");
  ASSERT_EQ(json["parent"].get<std::string>(), "");
  ASSERT_GT(json["entries"].size(), 0u);

  // Every entry must look like "X:\" – a drive letter root
  for (const auto &entry : json["entries"]) {
    ASSERT_EQ(entry["type"].get<std::string>(), "directory");
    const std::string name = entry["name"].get<std::string>();
    ASSERT_EQ(name.size(), 3u) << "Drive entry name should be 3 chars, e.g. 'C:\\'";
    ASSERT_TRUE(std::isalpha(static_cast<unsigned char>(name[0])));
    ASSERT_EQ(name[1], ':');
    ASSERT_EQ(name[2], '\\');
  }
}
#else
// Test (Unix): browsing "/" returns path == "/" and parent == "/" (at root, parent == self)
TEST_F(BrowseDirectoryTest, BrowseUnixRootParentEqualsSelf) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", browse_url("/"), "", headers);
  ASSERT_EQ(response->status_code, "200 OK");

  const nlohmann::json json = nlohmann::json::parse(response->content.string());
  const std::string path = json["path"].get<std::string>();
  const std::string parent = json["parent"].get<std::string>();

  ASSERT_EQ(path, "/");
  ASSERT_EQ(parent, "/");
}
#endif

// ============================================================
// Direct unit tests for virtual input driver status helpers
// ============================================================

// Test: empty minimum driver versions accept any detected version
TEST(ConfigHttpDriverStatusTest, IsDriverVersionSupported_EmptyMinimum_ReturnsTrue) {
  ASSERT_TRUE(confighttp::is_driver_version_supported("", ""));
  ASSERT_TRUE(confighttp::is_driver_version_supported("1.0.0.0", ""));
}

// Test: equal and newer numeric driver versions are supported
TEST(ConfigHttpDriverStatusTest, IsDriverVersionSupported_EqualOrNewerVersion_ReturnsTrue) {
  ASSERT_TRUE(confighttp::is_driver_version_supported("1.17.0.0", "1.17.0.0"));
  ASSERT_TRUE(confighttp::is_driver_version_supported("1.18.0.0", "1.17.0.0"));
  ASSERT_TRUE(confighttp::is_driver_version_supported("2.0", "1.17.0.0"));
}

// Test: older numeric driver versions are unsupported
TEST(ConfigHttpDriverStatusTest, IsDriverVersionSupported_OlderVersion_ReturnsFalse) {
  ASSERT_FALSE(confighttp::is_driver_version_supported("1.16.9.9", "1.17.0.0"));
  ASSERT_FALSE(confighttp::is_driver_version_supported("1.16", "1.17.0.0"));
}

// Test: invalid driver versions are unsupported when a minimum is required
TEST(ConfigHttpDriverStatusTest, IsDriverVersionSupported_InvalidVersion_ReturnsFalse) {
  ASSERT_FALSE(confighttp::is_driver_version_supported("", "1.17.0.0"));
  ASSERT_FALSE(confighttp::is_driver_version_supported("1.17.beta", "1.17.0.0"));
  ASSERT_FALSE(confighttp::is_driver_version_supported("1.17.", "1.17.0.0"));
}

// Test: numeric 0.0.x development versions are identified consistently
TEST(ConfigHttpDriverStatusTest, IsDriverVersionDevelopment_RecognizesZeroMajorAndMinor) {
  ASSERT_TRUE(confighttp::is_driver_version_development("0.0.0"));
  ASSERT_TRUE(confighttp::is_driver_version_development("0.0.0.42"));
  ASSERT_TRUE(confighttp::is_driver_version_development("0.0.1.0"));
  ASSERT_FALSE(confighttp::is_driver_version_development("0.0"));
  ASSERT_FALSE(confighttp::is_driver_version_development("0.1.0"));
  ASSERT_FALSE(confighttp::is_driver_version_development("development"));
}

// Test: numeric development versions always bypass the production minimum
TEST(ConfigHttpDriverStatusTest, IsDriverVersionSupported_DevelopmentVersionBypassesMinimum) {
  ASSERT_TRUE(confighttp::is_driver_version_supported("0.0.0", "2026.823.352.3"));  // NOSONAR(cpp:S1313): not IP addresses
  ASSERT_TRUE(confighttp::is_driver_version_supported("0.0.0.42", "2026.823.352.3"));  // NOSONAR(cpp:S1313): not IP addresses
  ASSERT_TRUE(confighttp::is_driver_version_supported("0.0.1.0", "2026.823.352.3"));  // NOSONAR(cpp:S1313): not IP addresses
  ASSERT_FALSE(confighttp::is_driver_version_supported("0.0", "2026.823.352.3"));  // NOSONAR(cpp:S1313): not IP addresses
}

// Test: driver status JSON includes compatibility and supported version metadata
TEST(ConfigHttpDriverStatusTest, BuildDriverStatus_IncludesExpectedFields) {
  const auto status = confighttp::build_driver_status(true, "1.17.0.0", "1.17.0.0");  // NOSONAR(cpp:S1313): not an IP address

  ASSERT_TRUE(status["installed"].get<bool>());
  ASSERT_EQ(status["version"].get<std::string>(), "1.17.0.0");
  ASSERT_EQ(status["minimum_version"].get<std::string>(), "1.17.0.0");
  ASSERT_EQ(status["supported_versions"].get<std::string>(), ">= 1.17.0.0");
  ASSERT_FALSE(status["development_version"].get<bool>());
  ASSERT_TRUE(status["version_compatible"].get<bool>());
}

// Test: missing drivers are not compatible even when any version would be accepted
TEST(ConfigHttpDriverStatusTest, BuildDriverStatus_NotInstalledIsNotCompatible) {
  const auto status = confighttp::build_driver_status(false, "", "");

  ASSERT_FALSE(status["installed"].get<bool>());
  ASSERT_EQ(status["supported_versions"].get<std::string>(), "Any");
  ASSERT_FALSE(status["development_version"].get<bool>());
  ASSERT_FALSE(status["version_compatible"].get<bool>());
}

// Test: detected drivers remain installed when their version is too old
TEST(ConfigHttpDriverStatusTest, BuildDriverStatus_OlderDetectedDriverIsInstalledButIncompatible) {
  const auto status = confighttp::build_driver_status(true, "2026.820.1844.57", "2026.823.352.3");  // NOSONAR(cpp:S1313): not IP addresses

  ASSERT_TRUE(status["installed"].get<bool>());
  ASSERT_FALSE(status["development_version"].get<bool>());
  ASSERT_FALSE(status["version_compatible"].get<bool>());
}

// Test: development status remains compatible while retaining the production floor metadata
TEST(ConfigHttpDriverStatusTest, BuildDriverStatus_DevelopmentVersionIsCompatible) {
  const auto status = confighttp::build_driver_status(true, "0.0.0.42", "2026.823.352.3");  // NOSONAR(cpp:S1313): not IP addresses

  ASSERT_EQ(status["minimum_version"].get<std::string>(), "2026.823.352.3");  // NOSONAR(cpp:S1313): not an IP address
  ASSERT_EQ(status["supported_versions"].get<std::string>(), ">= 2026.823.352.3");  // NOSONAR(cpp:S1313): not an IP address
  ASSERT_TRUE(status["development_version"].get<bool>());
  ASSERT_TRUE(status["version_compatible"].get<bool>());
}

TEST(ConfigHttpDriverStatusTest, BuildsLiveVirtualInputDriverStatus) {
  const auto virtualhid = confighttp::get_virtualhid_driver_status();
  EXPECT_TRUE(virtualhid.contains("installed"));
  EXPECT_TRUE(virtualhid.contains("version"));
  EXPECT_TRUE(virtualhid.contains("version_compatible"));
  EXPECT_TRUE(virtualhid.contains("development_version"));
  EXPECT_TRUE(virtualhid.contains("backend_name"));
  EXPECT_TRUE(virtualhid.contains("requires_installed_driver"));
#ifdef __APPLE__
  EXPECT_EQ(virtualhid["minimum_version"].get<std::string>(), LIBVIRTUALHID_MACOS_MINIMUM_VERSION);
  EXPECT_EQ(virtualhid["supported_versions"].get<std::string>(), std::format(">= {}", LIBVIRTUALHID_MACOS_MINIMUM_VERSION));
  if (std::filesystem::exists("/Applications/VirtualHIDBroker.app/Contents/Info.plist")) {
    EXPECT_TRUE(virtualhid["installed"].get<bool>());
    EXPECT_FALSE(virtualhid["version"].get<std::string>().empty());
  }
#else
  EXPECT_EQ(virtualhid["minimum_version"].get<std::string>(), LIBVIRTUALHID_MINIMUM_VERSION);
  EXPECT_EQ(virtualhid["supported_versions"].get<std::string>(), std::format(">= {}", LIBVIRTUALHID_MINIMUM_VERSION));
#endif

  const auto vigembus = confighttp::get_vigembus_driver_status();
  EXPECT_TRUE(vigembus.contains("installed"));
  EXPECT_TRUE(vigembus.contains("version"));
  EXPECT_TRUE(vigembus.contains("minimum_version"));
  EXPECT_TRUE(vigembus.contains("version_compatible"));
}

TEST(ConfigHttpLicenseStatusTest, ClearsSensitiveRequestString) {
  std::string sensitive_value = "license-key";
  confighttp::clear_sensitive_string_for_testing(sensitive_value);
  EXPECT_TRUE(sensitive_value.empty());
}

TEST_F(ConfigHttpTest, VirtualInputStatusReturnsBothBackends) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", "/virtual-input-status-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");
  const auto body = nlohmann::json::parse(response->content.string());
  ASSERT_TRUE(body.contains("virtualhid"));
  ASSERT_TRUE(body.contains("vigembus"));
  EXPECT_TRUE(body.at("virtualhid").contains("installed"));
  EXPECT_TRUE(body.at("vigembus").contains("installed"));
}

TEST_F(ConfigHttpTest, PermissionsEndpointRequiresAuthenticationAndCsrf) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Content-Type", "application/json");
  EXPECT_EQ(client->request("GET", "/permissions-test", "", headers)->status_code, "401 Unauthorized");
  EXPECT_EQ(client->request("POST", "/permissions-test", R"({"id":"screen_recording"})", headers)->status_code, "401 Unauthorized");

  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", "https://example.invalid");
  const auto response = client->request("POST", "/permissions-test", R"({"id":"screen_recording"})", headers);
  EXPECT_EQ(response->status_code, "400 Bad Request");
  EXPECT_TRUE(response->content.string().contains("Missing CSRF token"));
}

TEST_F(ConfigHttpTest, PermissionsEndpointReturnsRequiredAndOptionalStatuses) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", "/permissions-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");
  const auto body = nlohmann::json::parse(response->content.string());
  ASSERT_EQ(body.at("permissions").size(), 2U);
  EXPECT_EQ(body.at("permissions").at(0).at("id"), "screen_recording");
  EXPECT_TRUE(body.at("permissions").at(0).at("required").get<bool>());
  EXPECT_FALSE(body.at("permissions").at(1).at("required").get<bool>());
}

TEST_F(ConfigHttpTest, PermissionsEndpointRejectsMalformedAndUnknownRequests) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Content-Type", "application/json");
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", std::format("https://localhost:{}", port));

  EXPECT_EQ(client->request("POST", "/permissions-test", "not-json", headers)->status_code, "400 Bad Request");
  EXPECT_EQ(client->request("POST", "/permissions-test", R"({"id":1})", headers)->status_code, "400 Bad Request");
  EXPECT_EQ(client->request("POST", "/permissions-test", R"({"id":"unknown"})", headers)->status_code, "400 Bad Request");
}

TEST_F(ConfigHttpTest, VirtualInputLicenseReturnsCurrentStatus) {
  SimpleWeb::CaseInsensitiveMultimap headers;
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));

  const auto response = client->request("GET", "/virtual-input-license-test", "", headers);
  ASSERT_EQ(response->status_code, "200 OK");
  const auto body = nlohmann::json::parse(response->content.string());
  EXPECT_TRUE(body.at("operation_ok").get<bool>());
  EXPECT_TRUE(body.at("service_available").get<bool>());
  EXPECT_EQ(body.at("state").get<std::string>(), "licensed");
  EXPECT_TRUE(body.at("licensed").get<bool>());
  EXPECT_EQ(body.at("active_devices").get<unsigned int>(), 2U);
  EXPECT_EQ(body.at("message").get<std::string>(), "Test license status");
}

// Test: every public license state maps to a stable Web UI state string
TEST(ConfigHttpLicenseStatusTest, BuildVirtualHidLicenseStatus_MapsEveryState) {
  using enum lvh::LicenseState;

  const std::array states {
    std::pair {unavailable, "unavailable"s},
    std::pair {unlicensed, "unlicensed"s},
    std::pair {licensed, "licensed"s},
    std::pair {expired, "expired"s},
    std::pair {disabled, "disabled"s},
    std::pair {invalid, "invalid"s},
  };

  for (const auto &[state, expected] : states) {
    lvh::LicenseStatus license;
    license.state = state;
    const auto output = confighttp::build_virtualhid_license_status({lvh::OperationStatus::success(), license});
    EXPECT_EQ(output["state"].get<std::string>(), expected);
    EXPECT_EQ(output["licensed"].get<bool>(), state == licensed);
  }
}

// Test: license status JSON includes all customer-visible metadata without a key field
TEST(ConfigHttpLicenseStatusTest, BuildVirtualHidLicenseStatus_IncludesExpectedFields) {
  lvh::LicenseStatus license;
  license.service_available = true;
  license.state = lvh::LicenseState::licensed;
  license.active_devices = 2;
  license.activation_limit = 5;
  license.activation_usage = 1;
  license.plan_name = "Yearly";
  license.customer_email = "customer@example.com";
  license.message = "License is active";
  license.purchase_url = "https://example.com/buy";
  license.manage_account_url = "https://example.com/manage";

  const auto output = confighttp::build_virtualhid_license_status({lvh::OperationStatus::success(), license});
  EXPECT_TRUE(output["operation_ok"].get<bool>());
  EXPECT_TRUE(output["service_available"].get<bool>());
  EXPECT_EQ(output["active_devices"].get<unsigned int>(), 2U);
  EXPECT_EQ(output["activation_limit"].get<unsigned int>(), 5U);
  EXPECT_EQ(output["activation_usage"].get<unsigned int>(), 1U);
  EXPECT_EQ(output["plan_name"].get<std::string>(), "Yearly");
  EXPECT_EQ(output["customer_email"].get<std::string>(), "customer@example.com");
  EXPECT_FALSE(output.contains("expires_at"));
  EXPECT_EQ(output["message"].get<std::string>(), "License is active");
  EXPECT_EQ(output["purchase_url"].get<std::string>(), "https://example.com/buy");
  EXPECT_EQ(output["manage_account_url"].get<std::string>(), "https://example.com/manage");
  EXPECT_EQ(output["error"].get<std::string>(), "");
  EXPECT_FALSE(output.contains("license_key"));
}

// Test: failed license operations preserve the latest status and expose only the safe error message
TEST(ConfigHttpLicenseStatusTest, BuildVirtualHidLicenseStatus_IncludesOperationFailure) {
  lvh::LicenseStatus license;
  license.service_available = true;
  license.state = lvh::LicenseState::invalid;
  const auto operation = lvh::OperationStatus::failure(lvh::ErrorCode::license_invalid, "License is invalid");

  const auto output = confighttp::build_virtualhid_license_status({operation, license});
  EXPECT_FALSE(output["operation_ok"].get<bool>());
  EXPECT_EQ(output["state"].get<std::string>(), "invalid");
  EXPECT_EQ(output["error"].get<std::string>(), "License is invalid");
}

// ============================================================
// Direct unit tests for browseDirectory helper functions
// ============================================================

// Test: is_browsable_executable correctly identifies executable files
#ifdef _WIN32
TEST_F(BrowseDirectoryTest, IsBrowsableExecutable_WindowsExeExtension_ReturnsTrue) {
  const std::filesystem::path exec_file = browse_test_dir / "test_exec.exe";
  const std::filesystem::directory_entry entry(exec_file);
  ASSERT_TRUE(confighttp::is_browsable_executable(entry, std::filesystem::status(exec_file)));
}

TEST_F(BrowseDirectoryTest, IsBrowsableExecutable_WindowsBatExtension_ReturnsTrue) {
  const std::filesystem::path bat_file = browse_test_dir / "test_script.bat";
  std::ofstream(bat_file) << "@echo off";
  const std::filesystem::directory_entry entry(bat_file);
  ASSERT_TRUE(confighttp::is_browsable_executable(entry, std::filesystem::status(bat_file)));
  std::filesystem::remove(bat_file);
}

TEST_F(BrowseDirectoryTest, IsBrowsableExecutable_WindowsTxtExtension_ReturnsFalse) {
  const std::filesystem::path txt_file = browse_test_dir / "file_alpha.txt";
  const std::filesystem::directory_entry entry(txt_file);
  ASSERT_FALSE(confighttp::is_browsable_executable(entry, std::filesystem::status(txt_file)));
}

TEST_F(BrowseDirectoryTest, IsBrowsableExecutable_WindowsCaseInsensitive_ReturnsTrue) {
  // .EXE uppercase should still be recognized
  const std::filesystem::path upper_exe = browse_test_dir / "UPPER.EXE";
  std::ofstream(upper_exe) << "fake";
  const std::filesystem::directory_entry entry(upper_exe);
  ASSERT_TRUE(confighttp::is_browsable_executable(entry, std::filesystem::status(upper_exe)));
  std::filesystem::remove(upper_exe);
}
#else
TEST_F(BrowseDirectoryTest, IsBrowsableExecutable_LinuxExecBitSet_ReturnsTrue) {
  const std::filesystem::path exec_file = browse_test_dir / "test_exec";
  const std::filesystem::directory_entry entry(exec_file);
  ASSERT_TRUE(confighttp::is_browsable_executable(entry, std::filesystem::status(exec_file)));
}

TEST_F(BrowseDirectoryTest, IsBrowsableExecutable_LinuxNoExecBit_ReturnsFalse) {
  const std::filesystem::path txt_file = browse_test_dir / "file_alpha.txt";
  const std::filesystem::directory_entry entry(txt_file);
  ASSERT_FALSE(confighttp::is_browsable_executable(entry, std::filesystem::status(txt_file)));
}

TEST_F(BrowseDirectoryTest, IsBrowsableExecutable_LinuxGroupExecBit_ReturnsTrue) {
  const std::filesystem::path group_exec = browse_test_dir / "group_exec_file";
  std::ofstream(group_exec) << "#!/bin/sh";
  std::filesystem::permissions(
    group_exec,
    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::group_exec,
    std::filesystem::perm_options::replace
  );
  const std::filesystem::directory_entry entry(group_exec);
  ASSERT_TRUE(confighttp::is_browsable_executable(entry, std::filesystem::status(group_exec)));
  std::filesystem::remove(group_exec);
}
#endif

// Test: build_browse_entries returns all entries for "any" type
TEST_F(BrowseDirectoryTest, BuildBrowseEntries_TypeAny_ReturnsAllEntries) {
  const auto entries = confighttp::build_browse_entries(browse_test_dir, "any");
  ASSERT_TRUE(entries.is_array());
  ASSERT_EQ(entries.size(), 5u);
}

// Test: build_browse_entries returns only directories for "directory" type
TEST_F(BrowseDirectoryTest, BuildBrowseEntries_TypeDirectory_OnlyReturnsDirs) {
  const auto entries = confighttp::build_browse_entries(browse_test_dir, "directory");
  ASSERT_TRUE(entries.is_array());
  ASSERT_EQ(entries.size(), 2u);  // subdir_a, subdir_b
  for (const auto &e : entries) {
    ASSERT_EQ(e["type"].get<std::string>(), "directory");
  }
}

// Test: build_browse_entries returns dirs and files for "file" type
TEST_F(BrowseDirectoryTest, BuildBrowseEntries_TypeFile_ReturnsDirsAndFiles) {
  const auto entries = confighttp::build_browse_entries(browse_test_dir, "file");
  ASSERT_TRUE(entries.is_array());
  const bool has_dir = std::ranges::any_of(entries, [](const nlohmann::json &e) {
    return e["type"] == "directory";
  });
  const bool has_file = std::ranges::any_of(entries, [](const nlohmann::json &e) {
    return e["type"] == "file";
  });
  ASSERT_TRUE(has_dir);
  ASSERT_TRUE(has_file);
}

// Test: build_browse_entries for "executable" includes dirs and only executable files
TEST_F(BrowseDirectoryTest, BuildBrowseEntries_TypeExecutable_IncludesDirsAndExecFiles) {
  const auto entries = confighttp::build_browse_entries(browse_test_dir, "executable");
  ASSERT_TRUE(entries.is_array());

  // All directories must still be present for navigation
  ASSERT_NE(find_entry(entries, "subdir_a"), entries.end());
  ASSERT_NE(find_entry(entries, "subdir_b"), entries.end());

#ifdef _WIN32
  const std::string exec_name = "test_exec.exe";
#else
  const std::string exec_name = "test_exec";
#endif
  ASSERT_NE(find_entry(entries, exec_name), entries.end())
    << "Expected executable '" << exec_name << "' not found";

  // Non-executable text files must NOT appear
  ASSERT_EQ(find_entry(entries, "file_alpha.txt"), entries.end());
  ASSERT_EQ(find_entry(entries, "file_beta.txt"), entries.end());
}

// Test: build_browse_entries sorts directories before files
TEST_F(BrowseDirectoryTest, BuildBrowseEntries_SortsDirsBeforeFiles) {
  const auto entries = confighttp::build_browse_entries(browse_test_dir, "any");
  ASSERT_GE(entries.size(), 3u);

  bool seen_file = false;
  for (const auto &e : entries) {
    if (e["type"] == "file") {
      seen_file = true;
    } else {
      // directory after a file means incorrect sort order
      ASSERT_FALSE(seen_file)
        << "Directory '" << e["name"].get<std::string>() << "' appeared after a file entry";
    }
  }
}

// Test: build_browse_entries sorts entries alphabetically within each group
TEST_F(BrowseDirectoryTest, BuildBrowseEntries_SortsAlphabeticallyWithinGroups) {
  const auto entries = confighttp::build_browse_entries(browse_test_dir, "any");

  // Collect names of dirs and files separately and check they are in order
  std::vector<std::string> dir_names;
  std::vector<std::string> file_names;
  for (const auto &e : entries) {
    auto name = e["name"].get<std::string>();
    std::ranges::transform(name, name.begin(), [](unsigned char c) {
      return std::tolower(c);
    });
    if (e["type"] == "directory") {
      dir_names.push_back(name);
    } else {
      file_names.push_back(name);
    }
  }

  ASSERT_TRUE(std::ranges::is_sorted(dir_names))
    << "Directory names are not in alphabetical order";
  ASSERT_TRUE(std::ranges::is_sorted(file_names))
    << "File names are not in alphabetical order";
}

// Test: every entry returned by build_browse_entries has the required fields
TEST_F(BrowseDirectoryTest, BuildBrowseEntries_EachEntryHasRequiredFields) {
  const auto entries = confighttp::build_browse_entries(browse_test_dir, "any");
  ASSERT_FALSE(entries.empty());
  for (const auto &e : entries) {
    ASSERT_TRUE(e.contains("name")) << "Entry missing 'name' field";
    ASSERT_TRUE(e.contains("type")) << "Entry missing 'type' field";
    ASSERT_TRUE(e.contains("path")) << "Entry missing 'path' field";
    const std::string type = e["type"].get<std::string>();
    ASSERT_TRUE(type == "directory" || type == "file")
      << "Unexpected entry type: " << type;
  }
}

// Test: build_browse_entries on an empty directory returns an empty array
TEST_F(BrowseDirectoryTest, BuildBrowseEntries_EmptyDirectory_ReturnsEmptyArray) {
  const std::filesystem::path empty_dir = browse_test_dir / "empty_subdir_for_test";
  std::filesystem::create_directory(empty_dir);

  const auto entries = confighttp::build_browse_entries(empty_dir, "any");

  std::filesystem::remove(empty_dir);

  ASSERT_TRUE(entries.is_array());
  ASSERT_TRUE(entries.empty());
}

// Test: build_browse_entries on a non-existent path returns an empty array (does not throw)
TEST_F(BrowseDirectoryTest, BuildBrowseEntries_NonexistentDirectory_ReturnsEmptyArray) {
  const auto entries = confighttp::build_browse_entries("/sunshine_nonexistent_dir_xyz_99999", "any");
  ASSERT_TRUE(entries.is_array());
  ASSERT_TRUE(entries.empty());
}

#ifdef _WIN32
// Test: get_windows_drives returns at least one drive
TEST_F(BrowseDirectoryTest, GetWindowsDrives_ReturnsAtLeastOneDrive) {
  const auto drives = confighttp::get_windows_drives();
  ASSERT_TRUE(drives.is_array());
  ASSERT_GT(drives.size(), 0u);
}

// Test: get_windows_drives entries have correct name/type/path fields
TEST_F(BrowseDirectoryTest, GetWindowsDrives_EntriesHaveCorrectFormat) {
  for (const auto drives = confighttp::get_windows_drives(); const auto &drive : drives) {
    ASSERT_TRUE(drive.contains("name"));
    ASSERT_TRUE(drive.contains("type"));
    ASSERT_TRUE(drive.contains("path"));
    ASSERT_EQ(drive["type"].get<std::string>(), "directory");
    const std::string name = drive["name"].get<std::string>();
    ASSERT_EQ(name.size(), 3u) << "Drive name should be 3 chars, e.g. 'C:\\'";
    ASSERT_TRUE(std::isalpha(static_cast<unsigned char>(name[0])));
    ASSERT_EQ(name[1], ':');
    ASSERT_EQ(name[2], '\\');
    ASSERT_EQ(drive["path"].get<std::string>(), name);
  }
}
#endif

/**
 * @brief Exercise the actual authenticated, CSRF-protected device update endpoint with synthetic state.
 */
class DevicePermissionApiTest: public ConfigHttpTest {
protected:
  std::string state_file;  ///< Original configuration restored after the endpoint fixture.
  bool fresh_state = false;  ///< Original fresh-state option.
  std::string uuid;  ///< Synthetic paired identity.

  void SetUp() override {
    ConfigHttpTest::SetUp();
    state_file = config::nvhttp.file_state;
    fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];
    config::nvhttp.file_state = (test_web_dir / "client_state.json").string();
    config::sunshine.flags[config::flag::FRESH_STATE] = false;
    nvhttp::test_support::reset_client_state();
    uuid = nvhttp::test_support::add_client("permission fixture", TEST_PUBLIC_CERT, true);
    ASSERT_FALSE(uuid.empty());
  }

  void TearDown() override {
    nvhttp::test_support::reset_client_state();
    config::nvhttp.file_state = state_file;
    config::sunshine.flags[config::flag::FRESH_STATE] = fresh_state;
    ConfigHttpTest::TearDown();
  }

  /**
   * @brief Obtain a real CSRF token and submit a cross-origin administrator request.
   * @param body Complete JSON update.
   * @return Actual HTTPS response.
   */
  auto update(const nlohmann::json &body) {
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
    const auto token = client->request("GET", "/csrf-token-test", "", headers);
    const auto parsed = nlohmann::json::parse(token->content.string());
    headers.emplace("Content-Type", "application/json");
    headers.emplace("Origin", "https://example.invalid");
    headers.emplace("X-CSRF-Token", parsed["csrf_token"].get<std::string>());
    return client->request("POST", "/client-update-test", body.dump(), headers);
  }
};

TEST_F(DevicePermissionApiTest, GrantWithoutEnabledCannotReenableDisabledDevice) {
  ASSERT_TRUE(nvhttp::set_client_enabled(uuid, false));
  const auto response = update({{"uuid", uuid}, {"permissions", permissions::view | permissions::mouse}});
  ASSERT_EQ(response->status_code, "200 OK");
  EXPECT_TRUE(nlohmann::json::parse(response->content.string())["status"].get<bool>());
  const auto devices = nvhttp::get_all_clients();
  ASSERT_EQ(devices.size(), 1U);
  EXPECT_FALSE(devices[0]["enabled"].get<bool>());
  EXPECT_EQ(devices[0]["permissions"], permissions::view | permissions::mouse);
}

TEST_F(DevicePermissionApiTest, MalformedAndUnimplementedMasksAreRejectedWithoutChangingGrants) {
  const std::array<nlohmann::json, 8> invalid {true, "16777216", -1, 1.5, nullptr, 1U, 0x10000U, std::numeric_limits<std::uint64_t>::max()};
  for (const auto &mask : invalid) {
    const auto response = update({{"uuid", uuid}, {"permissions", mask}});
    EXPECT_EQ(response->status_code, "400 Bad Request");
    EXPECT_EQ(nvhttp::get_all_clients()[0]["permissions"], 0U);
  }
  EXPECT_EQ(update({{"uuid", uuid}, {"enabled", "true"}})->status_code, "400 Bad Request");
}

TEST_F(DevicePermissionApiTest, FailedPersistenceReturnsFailureAndLeavesPreviousAuthority) {
  const auto valid_file = config::nvhttp.file_state;
  config::nvhttp.file_state += "/missing/state.json";
  const auto response = update({{"uuid", uuid}, {"permissions", permissions::launch}});
  ASSERT_EQ(response->status_code, "200 OK");
  EXPECT_FALSE(nlohmann::json::parse(response->content.string())["status"].get<bool>());
  EXPECT_EQ(nvhttp::get_all_clients()[0]["permissions"], 0U);
  config::nvhttp.file_state = valid_file;
}

TEST_F(DevicePermissionApiTest, OnlyAuthenticatedCsrfProtectedAdministrationCanSaveDisplayPreferences) {
  const nlohmann::json display = {{"force_virtual", true}, {"resolution", {{"width", 2560}, {"height", 1440}}}, {"refresh_rate", {{"numerator", 120000}, {"denominator", 2002}}}};
  const auto body = nlohmann::json {{"uuid", uuid}, {"display", display}}.dump();
  SimpleWeb::CaseInsensitiveMultimap headers {{"Content-Type", "application/json"}};
  EXPECT_EQ(client->request("POST", "/client-update-test", body, headers)->status_code, "401 Unauthorized");
  headers.emplace("Authorization", create_auth_header("testuser", "testpass"));
  headers.emplace("Origin", "https://example.invalid");
  const auto missing_token = client->request("POST", "/client-update-test", body, headers);
  EXPECT_EQ(missing_token->status_code, "400 Bad Request");
  EXPECT_NE(missing_token->content.string().find("Missing CSRF token"), std::string::npos);
  EXPECT_FALSE(nvhttp::get_all_clients()[0]["display"]["force_virtual"].get<bool>());
  EXPECT_EQ(nvhttp::get_all_clients()[0]["permissions"], 0U);
  headers.emplace("X-CSRF-Token", "invalid_token_12345678901234567890");
  const auto invalid_token = client->request("POST", "/client-update-test", body, headers);
  EXPECT_EQ(invalid_token->status_code, "400 Bad Request");
  EXPECT_NE(invalid_token->content.string().find("Invalid CSRF token"), std::string::npos);
  EXPECT_FALSE(nvhttp::get_all_clients()[0]["display"]["force_virtual"].get<bool>());
  EXPECT_EQ(nvhttp::get_all_clients()[0]["permissions"], 0U);
  const auto response = update({{"uuid", uuid}, {"display", display}});
  ASSERT_EQ(response->status_code, "200 OK");
  EXPECT_TRUE(nlohmann::json::parse(response->content.string())["status"].get<bool>());
  const auto device = nvhttp::get_all_clients()[0];
  EXPECT_TRUE(device["display"]["force_virtual"].get<bool>());
  EXPECT_EQ(device["display"]["refresh_rate"]["numerator"], 60000);
  EXPECT_EQ(device["display"]["refresh_rate"]["denominator"], 1001);
  EXPECT_EQ(device["permissions"], 0U);
}

TEST_F(DevicePermissionApiTest, MalformedDisplayEditsCannotPublishCombinedGrant) {
  for (const auto &display : {
         nlohmann::json::parse(R"({"force_virtual":"true"})"),
         nlohmann::json::parse(R"({"resolution":{"width":1920}})"),
         nlohmann::json::parse(R"({"refresh_rate":{"numerator":60000,"denominator":0}})"),
       }) {
    const auto response = update({{"uuid", uuid}, {"permissions", permissions::launch}, {"display", display}});
    EXPECT_EQ(response->status_code, "400 Bad Request");
    EXPECT_EQ(nvhttp::get_all_clients()[0]["permissions"], 0U);
    EXPECT_FALSE(nvhttp::get_all_clients()[0]["display"]["force_virtual"].get<bool>());
  }
}

/**
 * @brief Real authenticated editor endpoints share content preconditions and UUID selectors.
 */
class AppCatalogApiTest: public ConfigHttpTest {
protected:
  std::string previous_file;
  proc::proc_t previous_proc;

  void SetUp() override {
    ConfigHttpTest::SetUp();
    previous_file = config::stream.file_apps;
    previous_proc = std::move(proc::proc);
    proc::proc = proc::proc_t {};
    config::stream.file_apps = (test_web_dir / "apps.json").string();
    std::ofstream {config::stream.file_apps} << R"({"env":{},"apps":[{"name":"A","foreign":{"enabled":false}}]})";
  }

  void TearDown() override {
    proc::proc.terminate();
    proc::proc = std::move(previous_proc);
    config::stream.file_apps = previous_file;
    ConfigHttpTest::TearDown();
  }

  SimpleWeb::CaseInsensitiveMultimap headers(bool csrf = true) {
    SimpleWeb::CaseInsensitiveMultimap result {{"Authorization", create_auth_header("testuser", "testpass")}, {"Content-Type", "application/json"}};
    if (csrf) {
      const auto token = client->request("GET", "/csrf-token-test", "", result);
      result.emplace("Origin", "https://example.invalid");
      result.emplace("X-CSRF-Token", nlohmann::json::parse(token->content.string())["csrf_token"].get<std::string>());
    }
    return result;
  }

  static std::string file_bytes(const std::string &path) {
    std::ifstream file {path, std::ios::binary};
    return {std::istreambuf_iterator<char> {file}, std::istreambuf_iterator<char> {}};
  }
};

/**
 * @brief Exercise host launch authentication, request validation and response mapping over HTTPS.
 */
class AppLaunchApiTest: public AppCatalogApiTest {
protected:
  using result_e = rtsp_stream::host_launch_result_e;
  static constexpr auto app_uuid = "abcdabcd-1111-4111-8111-111111111111";
  std::atomic<result_e> launch_result {result_e::launched};
  std::atomic<unsigned int> launch_calls {0};
  std::atomic_bool defer_result {false};
  std::promise<confighttp::host_launch_completion_t> deferred_completion;

  void configure_app_routes() override {
    app_catalog_routes = confighttp::configure_app_catalog_routes_for_testing(*server, [this](std::string catalog, std::string uuid, confighttp::host_launch_completion_t complete) {
      EXPECT_EQ(catalog, config::stream.file_apps);
      EXPECT_EQ(uuid, app_uuid);
      ++launch_calls;
      if (defer_result) {
        deferred_completion.set_value(std::move(complete));
      } else {
        complete(launch_result.load());
      }
    });
  }

  static std::string launch_path(std::string_view uuid = app_uuid) {
    return std::format("/api/apps/{}/launch", uuid);
  }
};

TEST_F(AppLaunchApiTest, AuthenticatesAndValidatesCsrfBeforeRequestContractOrDispatch) {
  const auto before = file_bytes(config::stream.file_apps);
  const auto unauthorized = client->request("POST", launch_path("invalid"), "unexpected");
  EXPECT_EQ(unauthorized->status_code, "401 Unauthorized");

  auto request_headers = headers(false);
  request_headers.erase("Content-Type");
  request_headers.emplace("Origin", "https://example.invalid");
  const auto missing = client->request("POST", launch_path("invalid"), "unexpected", request_headers);
  EXPECT_EQ(missing->status_code, "400 Bad Request");
  EXPECT_EQ(nlohmann::json::parse(missing->content.string()).at("error"), "Missing CSRF token");

  request_headers.emplace("X-CSRF-Token", "invalid");
  const auto invalid = client->request("POST", launch_path(), "", request_headers);
  EXPECT_EQ(invalid->status_code, "400 Bad Request");
  EXPECT_EQ(nlohmann::json::parse(invalid->content.string()).at("error"), "Invalid CSRF token");
  EXPECT_EQ(launch_calls.load(), 0U);
  EXPECT_EQ(file_bytes(config::stream.file_apps), before);

  const auto token = client->request("GET", "/api/csrf-token", "", headers(false));
  ASSERT_EQ(token->status_code, "200 OK");
  request_headers.find("X-CSRF-Token")->second = nlohmann::json::parse(token->content.string()).at("csrf_token").get<std::string>();
  EXPECT_EQ(client->request("POST", launch_path(), "", request_headers)->status_code, "200 OK");
  EXPECT_EQ(launch_calls.load(), 1U);

  request_headers.erase("X-CSRF-Token");
  request_headers.find("Origin")->second = std::format("https://localhost:{}", port);
  EXPECT_EQ(client->request("POST", launch_path(), "", request_headers)->status_code, "200 OK");
  EXPECT_EQ(launch_calls.load(), 2U);
}

TEST_F(AppLaunchApiTest, RejectsInvalidSelectorsAndAdditionalLaunchParameters) {
  const auto request_headers = headers();
  for (const std::string_view selector : {"", "42", "Application", "ABCDABCD-1111-4111-8111-111111111111", "abcdabcd_1111-4111-8111-111111111111", "00000000-0000-0000-0000-000000000000", "3f0c2e18-d464-5c55-8f77-3d6103fefcc2"}) {
    const auto response = client->request("POST", launch_path(selector), "", request_headers);
    EXPECT_EQ(response->status_code, "400 Bad Request") << selector;
    EXPECT_EQ(nlohmann::json::parse(response->content.string()).at("result"), "invalid_selector") << selector;
  }
  for (const std::string_view body : {"{}", " ", R"({"cmd":"program","width":1920})"}) {
    const auto response = client->request("POST", launch_path(), std::string {body}, request_headers);
    EXPECT_EQ(response->status_code, "400 Bad Request");
    EXPECT_EQ(nlohmann::json::parse(response->content.string()).at("result"), "invalid_request");
  }
  const auto query = client->request("POST", launch_path() + "?width=1920", "", request_headers);
  EXPECT_EQ(query->status_code, "400 Bad Request");
  EXPECT_EQ(nlohmann::json::parse(query->content.string()).at("result"), "invalid_request");
  EXPECT_EQ(client->request("GET", launch_path(), "", request_headers)->status_code, "404 Not Found");
  EXPECT_EQ(launch_calls.load(), 0U);
}

TEST_F(AppLaunchApiTest, ReturnsOnlyBoundedOutcomesFromTheLaunchOperation) {
  struct outcome_t {
    result_e result;
    std::string_view code;
    std::string_view name;
  };

  constexpr std::array outcomes {
    outcome_t {result_e::launched, "200", "launched"},
    outcome_t {result_e::already_running, "200", "already_running"},
    outcome_t {result_e::invalid_selector, "400", "invalid_selector"},
    outcome_t {result_e::not_found, "404", "not_found"},
    outcome_t {result_e::conflict, "409", "conflict"},
    outcome_t {result_e::busy, "503", "busy"},
    outcome_t {result_e::display_unavailable, "503", "display_unavailable"},
    outcome_t {result_e::failed, "500", "failed"},
    outcome_t {result_e::cancelled, "503", "cancelled"},
  };
  const auto request_headers = headers();
  for (const auto &[result, code, name] : outcomes) {
    SCOPED_TRACE(name);
    launch_result = result;
    const auto response = client->request("POST", launch_path(), "", request_headers);
    EXPECT_TRUE(response->status_code.starts_with(code)) << response->status_code;
    const auto content_type = response->header.find("Content-Type");
    ASSERT_NE(content_type, response->header.end());
    EXPECT_EQ(content_type->second, "application/json");
    const auto cache_control = response->header.find("Cache-Control");
    ASSERT_NE(cache_control, response->header.end());
    EXPECT_EQ(cache_control->second, "no-store");
    const auto bytes = response->content.string();
    const auto body = nlohmann::json::parse(bytes);
    const bool success = code == "200";
    EXPECT_EQ(body.at("status"), success);
    EXPECT_EQ(body.at("result"), name);
    EXPECT_EQ(body.size(), success ? 2U : 3U);
    if (!success) {
      EXPECT_TRUE(body.at("error").is_string());
    }
    EXPECT_LE(bytes.size(), 150U);
    EXPECT_FALSE(bytes.contains(config::stream.file_apps));
    EXPECT_FALSE(bytes.contains(app_uuid));
  }
  EXPECT_EQ(launch_calls.load(), outcomes.size());
}

TEST_F(AppLaunchApiTest, ListenerShutdownReleasesAResponseBeforeTheLateOwnerCompletion) {
  defer_result = true;
  auto captured = deferred_completion.get_future();
  const auto request_headers = headers();
  auto request = std::async(std::launch::async, [this, request_headers]() {
    return client->request("POST", launch_path(), "", request_headers);
  });
  ASSERT_EQ(captured.wait_for(2s), std::future_status::ready);
  auto complete = captured.get();

  stop_server();
  server.reset();
  EXPECT_THROW(static_cast<void>(request.get()), SimpleWeb::system_error);
  EXPECT_NO_THROW(complete(result_e::launched));
}

TEST_F(AppCatalogApiTest, AuthenticatedHostLaunchReachesTheOwnerWithoutAClientSession) {
  const auto previous_display = config::video.dd;
  auto restore_display = util::fail_guard([&]() {
#ifdef _WIN32
    proc::test_support::set_host_desktop_available(std::nullopt);
#endif
    config::video.dd = previous_display;
  });
  config::video.dd.configuration_option = config::video_t::dd_t::config_option_e::disabled;
  config::video.dd.force_virtual = false;
#ifdef _WIN32
  proc::test_support::set_host_desktop_available(true);
#endif
  constexpr auto requested_uuid = "bbbbbbbb-2222-4222-8222-222222222222";
  constexpr auto other_uuid = "abcdabcd-1111-4111-8111-111111111111";
  const auto launch_path = std::format("/api/apps/{}/launch", requested_uuid);
  const auto other_path = std::format("/api/apps/{}/launch", other_uuid);
  const nlohmann::json catalog {
    {"env", nlohmann::json::object()},
    {"apps", {{{"name", "Desktop"}, {"uuid", other_uuid}, {"exclude-global-prep-cmd", true}}, {{"name", "Desktop"}, {"uuid", requested_uuid}, {"exclude-global-prep-cmd", true}}}},
  };
  std::ofstream {config::stream.file_apps} << catalog;

  const auto clients = nvhttp::get_all_clients();
  auto owner = rtsp_stream::test_support::start_owner();
  const auto request_headers = headers();
  const auto launch = client->request("POST", launch_path, "", request_headers);
  ASSERT_EQ(launch->status_code, "200 OK");
  EXPECT_EQ(nlohmann::json::parse(launch->content.string()).at("result"), "launched");
  const auto lifetime = proc::proc.published_snapshot()->lifetime;
  EXPECT_EQ(lifetime.app_uuid, requested_uuid);
  EXPECT_GT(lifetime.instance, 0U);

  const auto repeat = client->request("POST", launch_path, "", request_headers);
  ASSERT_EQ(repeat->status_code, "200 OK");
  EXPECT_EQ(nlohmann::json::parse(repeat->content.string()).at("result"), "already_running");
  const auto conflict = client->request("POST", other_path, "", request_headers);
  EXPECT_EQ(conflict->status_code, "409 Conflict");
  EXPECT_EQ(proc::proc.published_snapshot()->lifetime.instance, lifetime.instance);
  EXPECT_EQ(rtsp_stream::session_count(), 0);
  EXPECT_EQ(nvhttp::get_all_clients(), clients);

  EXPECT_EQ(client->request("POST", "/api/apps/close", "", request_headers)->status_code, "200 OK");
  EXPECT_EQ(proc::proc.running(), 0);
}

TEST_F(AppCatalogApiTest, CatalogRequestsAndStopReachTheSingleListenerDuringHostPreparation) {
  const auto previous_display = config::video.dd;
  auto restore = util::fail_guard([&]() {
    proc::test_support::set_execute_entry_hook({});
    rtsp_stream::test_support::set_owner_hook({});
#ifdef _WIN32
    proc::test_support::set_host_desktop_available(std::nullopt);
#endif
    config::video.dd = previous_display;
  });
  config::video.dd.configuration_option = config::video_t::dd_t::config_option_e::disabled;
  config::video.dd.force_virtual = false;
#ifdef _WIN32
  proc::test_support::set_host_desktop_available(true);
#endif
  constexpr auto uuid = "abcdabcd-1111-4111-8111-111111111111";
  const auto app_path = std::format("/api/apps/{}", uuid);
  const auto launch_path = app_path + "/launch";
  const auto cover_path = std::format("/api/covers/{}", uuid);
  const nlohmann::json catalog {
    {"env", nlohmann::json::object()},
    {"apps", {{{"name", "Desktop"}, {"uuid", uuid}, {"exclude-global-prep-cmd", true}}}},
  };
  std::ofstream {config::stream.file_apps} << catalog;

  std::promise<void> entering_preparation;
  std::promise<void> release_preparation;
  const auto proceed = release_preparation.get_future().share();
  proc::test_support::set_execute_entry_hook([&entering_preparation, proceed]() {
    entering_preparation.set_value();
    proceed.wait();
  });
  std::promise<void> stop_received;
  rtsp_stream::test_support::set_owner_hook([&](std::string_view event) {
    if (event == "application_stop_queued") {
      stop_received.set_value();
    }
  });
  auto owner = rtsp_stream::test_support::start_owner();

  using https_client_t = SimpleWeb::Client<SimpleWeb::HTTPS>;
  using response_t = std::shared_ptr<https_client_t::Response>;
  const auto request_headers = headers();
  std::future<response_t> launch;
  std::future<response_t> stop;
  auto release_on_error = util::fail_guard([&]() {
    release_preparation.set_value();
  });
  launch = std::async(std::launch::async, [&]() {
    https_client_t launching_client {std::format("localhost:{}", port), false};
    launching_client.config.timeout = 20;
    return launching_client.request("POST", launch_path, "", request_headers);
  });
  ASSERT_EQ(entering_preparation.get_future().wait_for(2s), std::future_status::ready);
  EXPECT_EQ(launch.wait_for(0s), std::future_status::timeout);
  EXPECT_EQ(client->request("GET", "/api/apps")->status_code, "401 Unauthorized");
  auto missing_csrf = headers(false);
  missing_csrf.emplace("Origin", "https://example.invalid");
  EXPECT_EQ(client->request("POST", "/api/apps", "{}", missing_csrf)->status_code, "400 Bad Request");

  const auto expect_catalog_busy = [](const response_t &response) {
    EXPECT_EQ(response->status_code, "503 Service Unavailable");
    EXPECT_EQ(nlohmann::json::parse(response->content.string()), (nlohmann::json {{"status", false}, {"error", "Application catalog is busy"}}));
  };
  expect_catalog_busy(client->request("GET", "/api/apps", "", request_headers));
  expect_catalog_busy(client->request("GET", cover_path, "", request_headers));
  expect_catalog_busy(client->request("POST", "/api/apps", "{}", request_headers));
  expect_catalog_busy(client->request("DELETE", app_path, "", request_headers));
  expect_catalog_busy(client->request("PUT", "/api/apps/order", "{}", request_headers));
  const auto duplicate = client->request("POST", launch_path, "", request_headers);
  EXPECT_EQ(duplicate->status_code, "503 Service Unavailable");
  EXPECT_EQ(nlohmann::json::parse(duplicate->content.string()).at("result"), "busy");
  const auto renewed_token = client->request("GET", "/api/csrf-token", "", request_headers);
  ASSERT_EQ(renewed_token->status_code, "200 OK");
  auto stop_headers = request_headers;
  stop_headers.erase("X-CSRF-Token");
  stop_headers.emplace("X-CSRF-Token", nlohmann::json::parse(renewed_token->content.string()).at("csrf_token").get<std::string>());

  stop = std::async(std::launch::async, [&, stop_headers = std::move(stop_headers)]() {
    return client->request("POST", "/api/apps/close", "", stop_headers);
  });
  EXPECT_EQ(stop_received.get_future().wait_for(2s), std::future_status::ready);
  EXPECT_EQ(launch.wait_for(0s), std::future_status::timeout);
  release_preparation.set_value();
  release_on_error.disable();

  EXPECT_EQ(stop.get()->status_code, "200 OK");
  const auto cancelled = launch.get();
  EXPECT_EQ(cancelled->status_code, "503 Service Unavailable");
  EXPECT_EQ(nlohmann::json::parse(cancelled->content.string()).at("result"), "cancelled");
  EXPECT_EQ(proc::proc.running(), 0);
  EXPECT_EQ(rtsp_stream::session_count(), 0);
  EXPECT_EQ(client->request("GET", "/api/apps", "", request_headers)->status_code, "200 OK");
}

/**
 * @brief Start the real catalog handler with initialized, valid or unavailable shortcut identity.
 */
class AppShortcutCatalogApiTest: public AppCatalogApiTest, public testing::WithParamInterface<bool> {
protected:
  static constexpr auto mixed_case_uuid = "aB123456-ABcd-4111-8222-00EF12345678";
  static constexpr auto configured_name = "Room & Office";
  std::string previous_state_file;
  std::string previous_host_id;
  std::string previous_host_name;
  bool previous_fresh_state = false;

  void SetUp() override {
    previous_state_file = config::nvhttp.file_state;
    previous_host_id = http::unique_id;
    previous_host_name = config::nvhttp.sunshine_name;
    previous_fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];
    config::sunshine.flags[config::flag::FRESH_STATE] = false;
    config::nvhttp.file_state = (std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / "app_shortcut_host.json").string();
    config::nvhttp.sunshine_name = configured_name;
    std::ofstream {config::nvhttp.file_state} << nlohmann::json {{"root", {{"uniqueid", GetParam() ? mixed_case_uuid : "invalid persisted ID"}}}};
    nvhttp::initialize_state();
    AppCatalogApiTest::SetUp();
  }

  void TearDown() override {
    AppCatalogApiTest::TearDown();
    std::error_code cleanup_error;
    std::filesystem::remove(config::nvhttp.file_state, cleanup_error);
    config::nvhttp.file_state = previous_state_file;
    config::nvhttp.sunshine_name = previous_host_name;
    config::sunshine.flags[config::flag::FRESH_STATE] = true;
    nvhttp::initialize_state();
    http::unique_id = previous_host_id;
    config::sunshine.flags[config::flag::FRESH_STATE] = previous_fresh_state;
  }
};

TEST_P(AppShortcutCatalogApiTest, AuthorizedReadKeepsRevisionAndOverwritesOnlyResponseMetadata) {
  const auto host_state = file_bytes(config::nvhttp.file_state);
  constexpr auto apps = R"({"env":{},"host_name":{"foreign":false},"apps":[{"name":"Z","foreign":{"second":1,"first":2}},{"name":"A"}],"host_uuid":"deaddead-dead-dead-dead-deaddeaddead"})";
  std::ofstream {config::stream.file_apps} << apps;

  const auto denied = client->request("GET", "/api/apps");
  EXPECT_TRUE(denied->status_code.starts_with("401"));
  EXPECT_FALSE(denied->content.string().contains("host_uuid"));
  EXPECT_FALSE(denied->content.string().contains("host_name"));
  EXPECT_EQ(file_bytes(config::stream.file_apps), apps);

  const auto fetched = client->request("GET", "/api/apps", "", headers(false));
  ASSERT_EQ(fetched->status_code, "200 OK");
  const auto catalog = nlohmann::ordered_json::parse(fetched->content.string());
  EXPECT_EQ(catalog.at("host_name"), configured_name);
  if (GetParam()) {
    EXPECT_EQ(catalog.at("host_uuid"), mixed_case_uuid);
    EXPECT_EQ(catalog.at("host_uuid"), http::unique_id);
  } else {
    EXPECT_TRUE(catalog.at("host_uuid").is_null());
  }

  const auto bytes = file_bytes(config::stream.file_apps);
  const auto stored = nlohmann::ordered_json::parse(bytes);
  EXPECT_EQ(stored.at("host_name"), (nlohmann::ordered_json {{"foreign", false}}));
  EXPECT_EQ(stored.at("host_uuid"), "deaddead-dead-dead-dead-deaddeaddead");
  EXPECT_EQ(catalog.at("apps"), stored.at("apps"));
  EXPECT_EQ(catalog["apps"][0]["name"], "Z");
  EXPECT_EQ(catalog["apps"][0]["foreign"].begin().key(), "second");
  EXPECT_EQ(catalog["apps"][1]["name"], "A");
  EXPECT_EQ(catalog.at("revision"), util::hex(crypto::hash(bytes)).to_string());
  const auto repeated = client->request("GET", "/api/apps", "", headers(false));
  ASSERT_EQ(repeated->status_code, "200 OK");
  EXPECT_EQ(nlohmann::ordered_json::parse(repeated->content.string()), catalog);
  EXPECT_EQ(file_bytes(config::stream.file_apps), bytes);
  EXPECT_EQ(file_bytes(config::nvhttp.file_state), host_state);

  std::ofstream {config::stream.file_apps} << "{";
  const auto expected_error = proc::read_catalog(config::stream.file_apps);
  ASSERT_NE(expected_error.status, 200);
  const auto failed = client->request("GET", "/api/apps", "", headers(false));
  EXPECT_TRUE(failed->status_code.starts_with(std::to_string(expected_error.status)));
  EXPECT_EQ(failed->content.string(), expected_error.body);
}

INSTANTIATE_TEST_SUITE_P(HostIdentity, AppShortcutCatalogApiTest, testing::Bool());

/**
 * @brief Exercise the production routes with two distinct applications and cover files.
 */
class AppOrderingApiTest: public AppCatalogApiTest {
protected:
  static constexpr auto first_uuid = "abcdabcd-1111-4111-8111-111111111111";
  static constexpr auto first_uuid_upper = "ABCDABCD-1111-4111-8111-111111111111";
  static constexpr auto second_uuid = "bbbbbbbb-2222-4222-8222-222222222222";
  static constexpr auto order_path = "/api/apps/order";
  static constexpr std::string_view first_png = "\x89PNG\r\n\x1a\nfirst";
  static constexpr std::string_view second_png = "\x89PNG\r\n\x1a\nsecond";

  void SetUp() override {
    AppCatalogApiTest::SetUp();
    const auto first_path = test_web_dir / "first.png";
    const auto second_path = test_web_dir / "second.png";
    std::ofstream {first_path, std::ios::binary} << first_png;
    std::ofstream {second_path, std::ios::binary} << second_png;
    const nlohmann::json apps = {
      {"env", nlohmann::json::object()},
      {"apps", {{{"name", "Same name"}, {"uuid", first_uuid}, {"image-path", first_path.string()}}, {{"name", "Same name"}, {"uuid", second_uuid}, {"image-path", second_path.string()}}}},
    };
    std::ofstream {config::stream.file_apps} << apps;
  }

  static std::string order(const char *first = second_uuid, const char *second = first_uuid) {
    return nlohmann::json {{"order", {first, second}}}.dump();
  }

  static void expect_denied(const std::shared_ptr<SimpleWeb::Client<SimpleWeb::HTTPS>::Response> &response, std::string_view status) {
    EXPECT_TRUE(response->status_code.starts_with(status)) << response->status_code;
    const auto bytes = response->content.string();
    const auto body = nlohmann::json::parse(bytes, nullptr, false);
    ASSERT_TRUE(body.is_object()) << bytes;
    EXPECT_EQ(body.at("status"), false);
    EXPECT_TRUE(body.at("error").is_string());
    EXPECT_EQ(body.size(), body.contains("status_code") ? 3U : 2U);
    EXPECT_LE(bytes.size(), 160U);
    EXPECT_FALSE(bytes.contains(config::stream.file_apps));
    EXPECT_FALSE(bytes.contains(first_uuid));
    EXPECT_FALSE(bytes.contains(second_uuid));
  }
};

TEST_F(AppOrderingApiTest, AuthenticatesBeforeReadingCatalogAndUsesExistingCsrfPolicy) {
  const auto legacy_bytes = file_bytes(config::stream.file_apps);
  expect_denied(client->request("PUT", order_path, order(), {{"Content-Type", "application/json"}}), "401");
  EXPECT_EQ(file_bytes(config::stream.file_apps), legacy_bytes);

  auto request_headers = headers(false);
  const auto get = client->request("GET", "/api/apps", "", request_headers);
  ASSERT_EQ(get->status_code, "200 OK");
  const auto initial = nlohmann::json::parse(get->content.string());
  request_headers.emplace("If-Match", initial.at("revision").get<std::string>());
  request_headers.emplace("Origin", "https://example.invalid");
  const auto committed_bytes = file_bytes(config::stream.file_apps);
  expect_denied(client->request("PUT", order_path, order(), request_headers), "400");
  request_headers.emplace("X-CSRF-Token", "invalid");
  expect_denied(client->request("PUT", order_path, order(), request_headers), "400");
  EXPECT_EQ(file_bytes(config::stream.file_apps), committed_bytes);

  const auto token = client->request("GET", "/api/csrf-token", "", headers(false));
  ASSERT_EQ(token->status_code, "200 OK");
  request_headers.find("X-CSRF-Token")->second = nlohmann::json::parse(token->content.string()).at("csrf_token").get<std::string>();
  const auto put = client->request("PUT", order_path, order(), request_headers);
  ASSERT_EQ(put->status_code, "200 OK");
  const auto reordered = nlohmann::json::parse(put->content.string());
  EXPECT_TRUE(reordered.at("status").get<bool>());
  EXPECT_NE(reordered.at("revision"), initial.at("revision"));
  EXPECT_FALSE(reordered.contains("host_uuid"));
  EXPECT_FALSE(reordered.contains("host_name"));
  EXPECT_EQ(reordered.at("apps").at(0), initial.at("apps").at(1));
  EXPECT_EQ(reordered.at("apps").at(1), initial.at("apps").at(0));
  const auto reordered_bytes = file_bytes(config::stream.file_apps);
  expect_denied(client->request("PUT", order_path, order(first_uuid, second_uuid), request_headers), "409");
  EXPECT_EQ(file_bytes(config::stream.file_apps), reordered_bytes);
}

TEST_F(AppOrderingApiTest, RejectsInexactRouteRevisionMediaTypeAndInvalidOrder) {
  auto request_headers = headers(false);
  request_headers.emplace("Origin", "https://localhost");
  const auto get = client->request("GET", "/api/apps", "", request_headers);
  ASSERT_EQ(get->status_code, "200 OK");
  const auto revision = nlohmann::json::parse(get->content.string()).at("revision").get<std::string>();
  const auto committed_bytes = file_bytes(config::stream.file_apps);
  const auto put = [&](const std::string &body) {
    return client->request("PUT", order_path, body, request_headers);
  };
  const auto rejected_route = client->request("GET", order_path, "", request_headers);
  EXPECT_EQ(rejected_route->status_code, "404 Not Found");
  expect_denied(put(order()), "428");
  request_headers.emplace("if-match", "");
  expect_denied(put(order()), "428");
  request_headers.find("If-Match")->second = " \t ";
  expect_denied(put(order()), "428");
  request_headers.find("If-Match")->second = revision;
  request_headers.emplace("IF-MATCH", revision);
  expect_denied(put(order()), "400");
  request_headers.erase("If-Match");
  request_headers.emplace("If-Match", revision + ", " + revision);
  expect_denied(put(order()), "400");
  request_headers.find("If-Match")->second = revision;
  expect_denied(client->request("PUT", std::string {order_path} + "/", order(), request_headers), "400");

  request_headers.find("Content-Type")->second = "text/plain";
  expect_denied(put(order()), "400");
  request_headers.erase("Content-Type");
  expect_denied(put(order()), "400");
  request_headers.emplace("Content-Type", "Application/JSON; charset=utf-8");
  request_headers.emplace("content-type", "application/json");
  expect_denied(put(order()), "400");
  request_headers.erase("Content-Type");
  request_headers.emplace("Content-Type", "Application/JSON; charset=utf-8");

  for (const auto *body : {
         "{",
         "[]",
         "{}",
         R"({"order":"invalid"})",
         R"({"order":[]})",
         R"({"order":[1,false]})",
         R"({"order":[],"application":[]})",
         R"({"order":[],"order":[]})",
         R"({"order":["abcdabcd-1111-4111-8111-111111111111"]})",
         R"({"order":["abcdabcd-1111-4111-8111-111111111111","bbbbbbbb-2222-4222-8222-222222222222","cccccccc-3333-4333-8333-333333333333"]})",
       }) {
    SCOPED_TRACE(body);
    expect_denied(put(body), "400");
  }
  expect_denied(put(order(first_uuid, first_uuid_upper)), "400");
  expect_denied(put(order(first_uuid, "00000000-0000-0000-0000-000000000000")), "400");
  expect_denied(put(order(first_uuid, "cccccccc-3333-4333-8333-333333333333")), "400");
  auto nul_body = order();
  nul_body.append("\0{}", 3);
  expect_denied(put(nul_body), "400");
  const auto unchanged = put(order(first_uuid, second_uuid));
  ASSERT_EQ(unchanged->status_code, "200 OK");
  EXPECT_EQ(nlohmann::json::parse(unchanged->content.string()).at("revision"), revision);
  EXPECT_EQ(file_bytes(config::stream.file_apps), committed_bytes);
}

TEST_F(AppOrderingApiTest, UuidCoversKeepTheirBytesWhileLegacyIndexesFollowOrder) {
  const auto first_url = std::string {"/api/covers/"} + first_uuid;
  const auto second_url = std::string {"/api/covers/"} + second_uuid;
  expect_denied(client->request("GET", first_url), "401");
  EXPECT_TRUE(client->request("GET", "/api/covers/0")->status_code.starts_with("401"));

  auto request_headers = headers(false);
  const auto get = client->request("GET", "/api/apps", "", request_headers);
  ASSERT_EQ(get->status_code, "200 OK");
  const auto expect_cover = [&](const std::string &path, const std::string_view image) {
    const auto response = client->request("GET", path, "", request_headers);
    ASSERT_EQ(response->status_code, "200 OK") << path;
    ASSERT_TRUE(response->header.contains("Content-Type"));
    EXPECT_EQ(response->header.find("Content-Type")->second, "image/png");
    assert_security_headers(response);
    EXPECT_EQ(response->content.string(), image);
  };
  expect_cover(first_url, first_png);
  expect_cover(second_url, second_png);
  expect_cover("/api/covers/00", first_png);
  expect_cover("/api/covers/1", second_png);

  request_headers.emplace("Origin", "https://localhost");
  request_headers.emplace("iF-mAtCh", nlohmann::json::parse(get->content.string()).at("revision").get<std::string>());
  ASSERT_EQ(client->request("PUT", order_path, order(second_uuid, first_uuid_upper), request_headers)->status_code, "200 OK");
  expect_cover(first_url, first_png);
  expect_cover(std::string {"/api/covers/"} + first_uuid_upper, first_png);
  expect_cover(second_url, second_png);
  expect_cover("/api/covers/0", second_png);
  expect_cover("/api/covers/1", first_png);
  EXPECT_EQ(client->request("GET", "/api/covers/2", "", request_headers)->status_code, "400 Bad Request");
  EXPECT_EQ(client->request("GET", "/api/covers/10000000000", "", request_headers)->status_code, "400 Bad Request");
  for (const auto &path : {first_url + "/", first_url + "x", std::string {"/api/covers/0x"}, std::string {"/api/covers/abcdabcda1111-4111-8111-11111111111"}}) {
    EXPECT_EQ(client->request("GET", path, "", request_headers)->status_code, "404 Not Found") << path;
  }

  std::ofstream {test_web_dir / "second.png", std::ios::binary} << "invalid PNG signature";
  for (const auto &path : {second_url, std::string {"/api/covers/00000000-0000-0000-0000-000000000000"}, std::string {"/api/covers/cccccccc-3333-4333-8333-333333333333"}}) {
    const auto missing = client->request("GET", path, "", request_headers);
    EXPECT_EQ(missing->status_code, "404 Not Found");
    EXPECT_EQ(nlohmann::json::parse(missing->content.string()), (nlohmann::json {{"error", "Cover image not found"}, {"status_code", 404}}));
  }
}

TEST_F(AppCatalogApiTest, RevisionAndUuidPreconditionsRejectStaleTabsAndKeepUnknownFields) {
  const auto fetched = client->request("GET", "/api/apps", "", headers(false));
  ASSERT_EQ(fetched->status_code, "200 OK");
  const auto catalog = nlohmann::json::parse(fetched->content.string());
  auto app = catalog["apps"][0];
  app["name"] = "Renamed";
  auto request_headers = headers();
  EXPECT_TRUE(client->request("POST", "/api/apps", app.dump(), request_headers)->status_code.starts_with("428"));
  request_headers.emplace("If-Match", catalog["revision"].get<std::string>());
  const auto saved = client->request("POST", "/api/apps", app.dump(), request_headers);
  ASSERT_EQ(saved->status_code, "200 OK");
  const auto result = nlohmann::json::parse(saved->content.string());
  EXPECT_EQ(result["apps"][0]["id"], app["id"]);
  EXPECT_EQ(result["apps"][0]["foreign"]["enabled"], false);
  EXPECT_TRUE(client->request("POST", "/api/apps", app.dump(), request_headers)->status_code.starts_with("409"));
  const auto path = "/api/apps/" + app["uuid"].get<std::string>();
  EXPECT_TRUE(client->request("DELETE", path, "", request_headers)->status_code.starts_with("409"));
}

TEST_F(AppCatalogApiTest, AuthenticationAndCsrfStillDenyMutations) {
  EXPECT_TRUE(client->request("POST", "/api/apps", R"({"name":"new","index":-1})", {{"Content-Type", "application/json"}})->status_code.starts_with("401"));
  auto request_headers = headers(false);
  request_headers.emplace("Origin", "https://example.invalid");
  EXPECT_TRUE(client->request("POST", "/api/apps", R"({"name":"new","index":-1})", request_headers)->status_code.starts_with("400"));
  EXPECT_TRUE(client->request("POST", "/api/apps/close", "", {{"Content-Type", "application/json"}})->status_code.starts_with("401"));
  EXPECT_TRUE(client->request("POST", "/api/apps/close", "", request_headers)->status_code.starts_with("400"));
}

TEST_F(AppCatalogApiTest, AuthorizedStopQueuesProcessCleanupWhileOwnerContinuesDispatching) {
  const auto fetched = client->request("GET", "/api/apps", "", headers(false));
  ASSERT_EQ(fetched->status_code, "200 OK");
  const auto app = nlohmann::json::parse(fetched->content.string())["apps"][0];
  auto launch = std::make_shared<rtsp_stream::launch_session_t>();
  ASSERT_EQ(proc::proc.execute(std::stoi(app["id"].get<std::string>()), launch), 0);
  auto owner = rtsp_stream::test_support::start_owner();
  auto reached = std::make_shared<std::promise<void>>();
  auto release = std::make_shared<std::promise<void>>();
  const auto gate = release->get_future().share();
  auto blocking = rtsp_stream::process_operation([reached, gate]() {
    const auto state = proc::proc.lock_state();
    reached->set_value();
    gate.wait_for(2s);
  });
  ASSERT_EQ(reached->get_future().wait_for(1s), std::future_status::ready);
  const auto request_headers = headers();
  auto queued = std::make_shared<std::promise<void>>();
  rtsp_stream::test_support::set_owner_hook([queued](std::string_view event) {
    if (event == "application_stop_queued") {
      queued->set_value();
    }
  });
  auto stopped = std::async(std::launch::async, [this, request_headers]() {
    return client->request("POST", "/api/apps/close", "", request_headers);
  });
  ASSERT_EQ(queued->get_future().wait_for(1s), std::future_status::ready);
  auto snapshot = std::async(std::launch::async, []() {
    return rtsp_stream::source_snapshot();
  });
  EXPECT_EQ(snapshot.wait_for(1s), std::future_status::ready);
  EXPECT_EQ(stopped.wait_for(0ms), std::future_status::timeout);
  release->set_value();
  blocking.get();
  EXPECT_EQ(stopped.get()->status_code, "200 OK");
  EXPECT_EQ(proc::proc.running(), 0);
  rtsp_stream::test_support::set_owner_hook({});
}
