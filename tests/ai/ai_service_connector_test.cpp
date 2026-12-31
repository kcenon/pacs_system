/**
 * @file ai_service_connector_test.cpp
 * @brief Unit tests for ai_service_connector
 */

#include <kcenon/pacs/ai/ai_service_connector.h>
#include <kcenon/pacs/integration/logger_adapter.h>
#include <kcenon/pacs/integration/monitoring_adapter.h>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstring>
#include <thread>
#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace kcenon::pacs::ai;

// =============================================================================
// Test Helpers
// =============================================================================

namespace {

/**
 * @brief RAII wrapper for AI service connector initialization/shutdown
 */
class ai_connector_test_fixture {
public:
    explicit ai_connector_test_fixture(const ai_service_config& config = default_config()) {
        // Initialize dependencies
        kcenon::pacs::integration::logger_config log_config;
        log_config.enable_console = false;
        log_config.enable_file = false;
        kcenon::pacs::integration::logger_adapter::initialize(log_config);

        kcenon::pacs::integration::monitoring_config mon_config;
        mon_config.enable_metrics = true;
        kcenon::pacs::integration::monitoring_adapter::initialize(mon_config);

        // Initialize AI service connector
        (void)ai_service_connector::initialize(config);
    }

    ~ai_connector_test_fixture() {
        ai_service_connector::shutdown();
        kcenon::pacs::integration::monitoring_adapter::shutdown();
        kcenon::pacs::integration::logger_adapter::shutdown();
    }

    ai_connector_test_fixture(const ai_connector_test_fixture&) = delete;
    ai_connector_test_fixture& operator=(const ai_connector_test_fixture&) = delete;

    static ai_service_config default_config() {
        ai_service_config config;
        config.base_url = "http://localhost:8080/api/v1";
        config.service_name = "test_ai_service";
        config.auth_type = authentication_type::none;
        config.connection_timeout = std::chrono::seconds(5);
        config.request_timeout = std::chrono::seconds(30);
        return config;
    }
};

}  // namespace

// =============================================================================
// Initialization Tests
// =============================================================================

TEST_CASE("ai_service_connector initialization and shutdown",
          "[ai_service_connector][init]") {
    SECTION("Basic initialization") {
        kcenon::pacs::integration::logger_config log_config;
        log_config.enable_console = false;
        log_config.enable_file = false;
        kcenon::pacs::integration::logger_adapter::initialize(log_config);

        kcenon::pacs::integration::monitoring_config mon_config;
        kcenon::pacs::integration::monitoring_adapter::initialize(mon_config);

        ai_service_config config;
        config.base_url = "http://localhost:8080/api/v1";
        config.service_name = "test_service";

        auto result = ai_service_connector::initialize(config);
        REQUIRE(result.is_ok());
        REQUIRE(ai_service_connector::is_initialized());

        ai_service_connector::shutdown();
        REQUIRE_FALSE(ai_service_connector::is_initialized());

        kcenon::pacs::integration::monitoring_adapter::shutdown();
        kcenon::pacs::integration::logger_adapter::shutdown();
    }

    SECTION("Initialization without base URL fails") {
        kcenon::pacs::integration::logger_config log_config;
        log_config.enable_console = false;
        kcenon::pacs::integration::logger_adapter::initialize(log_config);

        kcenon::pacs::integration::monitoring_config mon_config;
        kcenon::pacs::integration::monitoring_adapter::initialize(mon_config);

        ai_service_config config;
        // base_url is empty

        auto result = ai_service_connector::initialize(config);
        REQUIRE(result.is_err());
        REQUIRE_FALSE(ai_service_connector::is_initialized());

        kcenon::pacs::integration::monitoring_adapter::shutdown();
        kcenon::pacs::integration::logger_adapter::shutdown();
    }

    SECTION("Shutdown without initialization is safe") {
        ai_service_connector::shutdown();
        REQUIRE_FALSE(ai_service_connector::is_initialized());
    }

    SECTION("Configuration is preserved") {
        kcenon::pacs::integration::logger_config log_config;
        log_config.enable_console = false;
        kcenon::pacs::integration::logger_adapter::initialize(log_config);

        kcenon::pacs::integration::monitoring_config mon_config;
        kcenon::pacs::integration::monitoring_adapter::initialize(mon_config);

        ai_service_config config;
        config.base_url = "https://ai.example.com/api";
        config.service_name = "test_ai";
        config.auth_type = authentication_type::api_key;
        config.api_key = "test-key-123";
        config.connection_timeout = std::chrono::seconds(10);
        config.max_retries = 5;

        auto result = ai_service_connector::initialize(config);
        REQUIRE(result.is_ok());

        auto& stored_config = ai_service_connector::get_config();
        REQUIRE(stored_config.base_url == "https://ai.example.com/api");
        REQUIRE(stored_config.service_name == "test_ai");
        REQUIRE(stored_config.auth_type == authentication_type::api_key);
        REQUIRE(stored_config.api_key == "test-key-123");
        REQUIRE(stored_config.connection_timeout == std::chrono::seconds(10));
        REQUIRE(stored_config.max_retries == 5);

        ai_service_connector::shutdown();
        kcenon::pacs::integration::monitoring_adapter::shutdown();
        kcenon::pacs::integration::logger_adapter::shutdown();
    }
}

// =============================================================================
// Inference Request Tests
// =============================================================================

TEST_CASE("ai_service_connector inference requests",
          "[ai_service_connector][inference]") {
    ai_connector_test_fixture fixture;

    SECTION("Valid inference request returns result without crash") {
        inference_request request;
        request.study_instance_uid = "1.2.840.10008.5.1.4.1.1.2.1";
        request.model_id = "chest-xray-detector";

        auto result = ai_service_connector::request_inference(request);
        // With no AI service running, HTTP call fails gracefully (no crash)
        // result.is_err() is expected when no server is available
        (void)result;
    }

    SECTION("Request with series UID returns result without crash") {
        inference_request request;
        request.study_instance_uid = "1.2.840.10008.5.1.4.1.1.2.1";
        request.series_instance_uid = "1.2.840.10008.5.1.4.1.1.2.1.1";
        request.model_id = "lung-nodule-detector";

        auto result = ai_service_connector::request_inference(request);
        (void)result;
    }

    SECTION("Request with parameters returns result without crash") {
        inference_request request;
        request.study_instance_uid = "1.2.840.10008.5.1.4.1.1.2.1";
        request.model_id = "segmentation-model";
        request.parameters["threshold"] = "0.5";
        request.parameters["output_format"] = "SEG";
        request.priority = 5;

        auto result = ai_service_connector::request_inference(request);
        (void)result;
    }

    SECTION("Request without study UID fails") {
        inference_request request;
        request.model_id = "test-model";
        // study_instance_uid is empty

        auto result = ai_service_connector::request_inference(request);
        REQUIRE(result.is_err());
    }

    SECTION("Request without model ID fails") {
        inference_request request;
        request.study_instance_uid = "1.2.840.10008.5.1.4.1.1.2.1";
        // model_id is empty

        auto result = ai_service_connector::request_inference(request);
        REQUIRE(result.is_err());
    }
}

// =============================================================================
// Status Checking Tests
// =============================================================================

TEST_CASE("ai_service_connector status checking",
          "[ai_service_connector][status]") {
    ai_connector_test_fixture fixture;

    SECTION("Status check handles unavailable service gracefully") {
        // Without a running AI service, status checks should fail gracefully
        auto status_result = ai_service_connector::check_status("nonexistent-job");
        // May fail with HTTP error or job-not-found - either is acceptable
        (void)status_result;
    }

    SECTION("Status check without initialization fails") {
        ai_service_connector::shutdown();
        auto status_result = ai_service_connector::check_status("some-job");
        REQUIRE(status_result.is_err());
    }
}

// =============================================================================
// Job Cancellation Tests
// =============================================================================

TEST_CASE("ai_service_connector job cancellation",
          "[ai_service_connector][cancel]") {
    ai_connector_test_fixture fixture;

    SECTION("Cancel handles unavailable service gracefully") {
        // Without a running AI service, cancel should fail gracefully
        auto cancel_result = ai_service_connector::cancel("nonexistent-job");
        (void)cancel_result;
    }
}

// =============================================================================
// Active Jobs Tests
// =============================================================================

TEST_CASE("ai_service_connector active jobs listing",
          "[ai_service_connector][jobs]") {
    ai_connector_test_fixture fixture;

    SECTION("List active jobs returns result") {
        auto result = ai_service_connector::list_active_jobs();
        REQUIRE(result.is_ok());
        // Without submitted jobs, list should be empty
        REQUIRE(result.value().empty());
    }
}

// =============================================================================
// Health Check Tests
// =============================================================================

TEST_CASE("ai_service_connector health check",
          "[ai_service_connector][health]") {
    ai_connector_test_fixture fixture;

    SECTION("Check health returns result") {
        // Health check should work (even if service is mocked)
        auto healthy = ai_service_connector::check_health();
        // Just verify it doesn't throw
        (void)healthy;
    }

    SECTION("Get latency returns result") {
        auto latency = ai_service_connector::get_latency();
        // Latency might be null if service is unavailable
        // Just verify it doesn't throw
        (void)latency;
    }
}

// =============================================================================
// Credential Update Tests
// =============================================================================

TEST_CASE("ai_service_connector credential update",
          "[ai_service_connector][credentials]") {
    ai_connector_test_fixture fixture;

    SECTION("Update to API key authentication") {
        auto result = ai_service_connector::update_credentials(
            authentication_type::api_key,
            "new-api-key-12345");
        REQUIRE(result.is_ok());

        auto& config = ai_service_connector::get_config();
        REQUIRE(config.auth_type == authentication_type::api_key);
    }

    SECTION("Update to bearer token authentication") {
        auto result = ai_service_connector::update_credentials(
            authentication_type::bearer_token,
            "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9...");
        REQUIRE(result.is_ok());

        auto& config = ai_service_connector::get_config();
        REQUIRE(config.auth_type == authentication_type::bearer_token);
    }

    SECTION("Update to basic authentication") {
        auto result = ai_service_connector::update_credentials(
            authentication_type::basic,
            "username:password");
        REQUIRE(result.is_ok());

        auto& config = ai_service_connector::get_config();
        REQUIRE(config.auth_type == authentication_type::basic);
    }

    SECTION("Invalid basic auth format fails") {
        auto result = ai_service_connector::update_credentials(
            authentication_type::basic,
            "invalid-format-no-colon");
        REQUIRE(result.is_err());
    }
}

// =============================================================================
// Helper Function Tests
// =============================================================================

TEST_CASE("ai_service_connector helper functions",
          "[ai_service_connector][helpers]") {
    SECTION("inference_status_code to_string") {
        REQUIRE(to_string(inference_status_code::pending) == "pending");
        REQUIRE(to_string(inference_status_code::running) == "running");
        REQUIRE(to_string(inference_status_code::completed) == "completed");
        REQUIRE(to_string(inference_status_code::failed) == "failed");
        REQUIRE(to_string(inference_status_code::cancelled) == "cancelled");
        REQUIRE(to_string(inference_status_code::timeout) == "timeout");
    }

    SECTION("authentication_type to_string") {
        REQUIRE(to_string(authentication_type::none) == "none");
        REQUIRE(to_string(authentication_type::api_key) == "api_key");
        REQUIRE(to_string(authentication_type::bearer_token) == "bearer_token");
        REQUIRE(to_string(authentication_type::basic) == "basic");
    }
}

// =============================================================================
// Thread Safety Tests
// =============================================================================

TEST_CASE("ai_service_connector thread safety",
          "[ai_service_connector][threading]") {
    ai_connector_test_fixture fixture;

    SECTION("Concurrent inference requests do not crash") {
        constexpr int num_threads = 4;
        constexpr int requests_per_thread = 3;

        std::vector<std::thread> threads;

        for (int t = 0; t < num_threads; ++t) {
            threads.emplace_back([&, t]() {
                for (int i = 0; i < requests_per_thread; ++i) {
                    inference_request request;
                    request.study_instance_uid = "1.2.840." +
                        std::to_string(t) + "." + std::to_string(i);
                    request.model_id = "test-model";

                    auto result = ai_service_connector::request_inference(request);
                    // With no server, result.is_err() is expected - just verify no crash
                    (void)result;
                }
            });
        }

        for (auto& thread : threads) {
            thread.join();
        }

        REQUIRE(true);  // No crashes means success
    }

    SECTION("Concurrent status checks do not crash") {
        constexpr int num_threads = 4;
        std::vector<std::thread> threads;

        for (int t = 0; t < num_threads; ++t) {
            threads.emplace_back([&]() {
                for (int i = 0; i < 3; ++i) {
                    auto result = ai_service_connector::check_status(
                        "job-" + std::to_string(i));
                    (void)result;
                }
            });
        }

        for (auto& thread : threads) {
            thread.join();
        }

        REQUIRE(true);  // No crashes means success
    }
}

TEST_CASE("ai_service_connector handle_completion_callback notifies listener and waiters",
          "[ai_service_connector][callback]") {
    SECTION("completion callback triggers listener and resolves cached wait_for_completion") {
        ai_connector_test_fixture fixture;

        std::string observed_job;
        inference_status_code observed_code = inference_status_code::pending;
        ai_service_connector::set_completion_callback([&](const inference_status& st) {
            observed_job = st.job_id;
            observed_code = st.status;
        });

        inference_status st;
        st.job_id = "cb-cached-job";
        st.status = inference_status_code::completed;
        st.progress = 100;
        st.result_uids = {"1.2.3.4.5"};

        REQUIRE(ai_service_connector::handle_completion_callback(st).is_ok());
        CHECK(observed_job == "cb-cached-job");
        CHECK(observed_code == inference_status_code::completed);

        auto waited = ai_service_connector::wait_for_completion(
            "cb-cached-job", std::chrono::milliseconds{500});
        REQUIRE(waited.is_ok());
        CHECK(waited.value().status == inference_status_code::completed);
        CHECK(waited.value().result_uids == std::vector<std::string>{"1.2.3.4.5"});
        ai_service_connector::set_completion_callback(nullptr);
    }

#if !defined(_WIN32)
    SECTION("completion callback wakes wait_for_completion before long polling interval") {
        int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd >= 0);

        int opt = 1;
        ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd, 4) == 0);

        socklen_t addr_len = sizeof(addr);
        REQUIRE(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0);
        const uint16_t port = ntohs(addr.sin_port);

        std::atomic<bool> stop_server{false};
        std::thread server_thread([listen_fd, &stop_server]() {
            for (int i = 0; i < 4 && !stop_server.load(); ++i) {
                int client_fd = ::accept(listen_fd, nullptr, nullptr);
                if (client_fd < 0) {
                    break;
                }
                char buf[2048]{};
                const auto n = ::recv(client_fd, buf, sizeof(buf) - 1, 0);
                const std::string_view req(buf, n > 0 ? static_cast<size_t>(n) : 0);
                const bool is_health = req.find("/health") != std::string_view::npos;
                const char* body = is_health
                    ? R"({"status":"ok"})"
                    : R"({"job_id":"cb-wake","status":"running","progress":50})";
                const std::string reply =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                    std::to_string(std::strlen(body)) + "\r\nConnection: close\r\n\r\n" + body;
                (void)::send(client_fd, reply.data(), reply.size(), 0);
                ::close(client_fd);
                if (!is_health) {
                    break;
                }
            }
        });

        ai_service_config cfg = ai_connector_test_fixture::default_config();
        cfg.base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";
        cfg.polling_interval = std::chrono::seconds{10};
        ai_connector_test_fixture fixture(cfg);

        std::thread cb_thread([]() {
            std::this_thread::sleep_for(std::chrono::milliseconds{60});
            inference_status done;
            done.job_id = "cb-wake";
            done.status = inference_status_code::completed;
            done.progress = 100;
            done.result_uids = {"1.2.840.99"};
            (void)ai_service_connector::handle_completion_callback(done);
        });

        const auto started = std::chrono::steady_clock::now();
        auto waited = ai_service_connector::wait_for_completion(
            "cb-wake", std::chrono::seconds{5});
        const auto elapsed = std::chrono::steady_clock::now() - started;

        stop_server.store(true);
        ::shutdown(listen_fd, SHUT_RDWR);
        ::close(listen_fd);
        cb_thread.join();
        server_thread.join();

        INFO((waited.is_err() ? waited.error().message : std::string{}));
        REQUIRE(waited.is_ok());
        CHECK(waited.value().status == inference_status_code::completed);
        CHECK(waited.value().result_uids == std::vector<std::string>{"1.2.840.99"});
        CHECK(elapsed < std::chrono::seconds{2});
    }
#endif
}
