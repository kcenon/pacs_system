// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file resilience_test.cpp
 * @brief Resilience tests for dicom_server_v2 (Wave 1-B)
 *
 * Verifies production stability under adversarial DICOM network conditions:
 *   1. Association storm exceeding max_associations (cap + rejection + recovery)
 *   2. Idle association reaping via idle_timeout while active peers stay alive
 *   3. Unauthorized AE whitelist flood rejection vs authorized SCU isolation
 *   4. Malformed PDU / abrupt disconnect storm recovery
 */

#include <catch2/catch_test_macros.hpp>

#include "kcenon/pacs/network/association.h"
#include "kcenon/pacs/network/dimse/dimse_message.h"
#include "kcenon/pacs/network/dimse/status_codes.h"
#include "kcenon/pacs/network/server_config.h"
#include "kcenon/pacs/network/v2/dicom_server_v2.h"
#include "kcenon/pacs/services/verification_scp.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
    #include <arpa/inet.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <unistd.h>
#endif

#ifdef PACS_WITH_NETWORK_SYSTEM

using namespace kcenon::pacs;
using namespace kcenon::pacs::network;
using namespace std::chrono_literals;

namespace {

constexpr const char* VERIFICATION_SOP_CLASS = "1.2.840.10008.1.1";
constexpr const char* EXPLICIT_VR_LE = "1.2.840.10008.1.2.1";
constexpr uint8_t CONTEXT_ID = 1;

constexpr uint16_t RESILIENCE_MAX_ASSOC_PORT = 11451;
constexpr uint16_t RESILIENCE_IDLE_PORT = 11452;
constexpr uint16_t RESILIENCE_WHITELIST_PORT = 11453;
constexpr uint16_t RESILIENCE_MALFORMED_PORT = 11454;

template <typename Pred>
bool eventually(Pred&& pred, std::chrono::milliseconds timeout = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

association_config make_scu_config(const std::string& called_ae,
                                   const std::string& calling_ae = "RESILIENCE_SCU") {
    association_config cfg;
    cfg.calling_ae_title = calling_ae;
    cfg.called_ae_title = called_ae;
    cfg.proposed_contexts.push_back({
        CONTEXT_ID,
        VERIFICATION_SOP_CLASS,
        {EXPLICIT_VR_LE}
    });
    return cfg;
}

bool verify_c_echo(association& assoc, uint16_t msg_id) {
    if (assoc.send_dimse(CONTEXT_ID, dimse::make_c_echo_rq(msg_id)).is_err()) {
        return false;
    }
    auto rsp = assoc.receive_dimse(3s);
    return rsp.is_ok() &&
           rsp.value().second.command() == dimse::command_field::c_echo_rsp &&
           rsp.value().second.status() == dimse::status_success;
}

}  // namespace

// =============================================================================
// 1. Association storm exceeding max_associations
// =============================================================================
TEST_CASE("dicom_server_v2 resilience: association storm exceeding max_associations",
          "[resilience][server_v2][storm]") {
    constexpr size_t kCap = 3;
    constexpr int kExcess = 6;

    server_config cfg;
    cfg.ae_title = "RES_STORM_SCP";
    cfg.port = RESILIENCE_MAX_ASSOC_PORT;
    cfg.max_associations = kCap;
    cfg.idle_timeout = 30s;

    v2::dicom_server_v2 server(cfg);
    server.register_service(std::make_shared<services::verification_scp>());
    REQUIRE(server.start().is_ok());

    // Establish kCap healthy associations
    std::vector<association> healthy;
    healthy.reserve(kCap);
    for (size_t i = 0; i < kCap; ++i) {
        auto res = association::connect(
            "localhost", RESILIENCE_MAX_ASSOC_PORT,
            make_scu_config("RES_STORM_SCP", "HEALTHY_" + std::to_string(i)), 5s);
        REQUIRE(res.is_ok());
        REQUIRE(verify_c_echo(res.value(), static_cast<uint16_t>(i + 1)));
        healthy.push_back(std::move(res.value()));
    }

    REQUIRE(eventually([&] { return server.active_associations() == kCap; }));

    // Launch concurrent excess association storm
    std::vector<std::future<bool>> storm;
    for (int i = 0; i < kExcess; ++i) {
        storm.push_back(std::async(std::launch::async, [i]() {
            auto res = association::connect(
                "localhost", RESILIENCE_MAX_ASSOC_PORT,
                make_scu_config("RES_STORM_SCP", "STORM_" + std::to_string(i)), 2s);
            if (res.is_ok()) {
                (void)res.value().release(1s);
                return true;
            }
            return false;
        }));
    }

    int storm_admitted = 0;
    for (auto& f : storm) {
        if (f.get()) {
            ++storm_admitted;
        }
    }

    CHECK(storm_admitted == 0);
    CHECK(server.get_statistics().rejected_associations >= 1);
    CHECK(server.active_associations() <= kCap);

    // Existing healthy associations must remain fully operational
    for (size_t i = 0; i < healthy.size(); ++i) {
        CHECK(verify_c_echo(healthy[i], static_cast<uint16_t>(100 + i)));
    }

    // Release all healthy associations and verify recovery
    for (auto& assoc : healthy) {
        (void)assoc.release(3s);
    }
    healthy.clear();

    REQUIRE(eventually([&] { return server.active_associations() == 0; }));

    auto recovery = association::connect(
        "localhost", RESILIENCE_MAX_ASSOC_PORT,
        make_scu_config("RES_STORM_SCP", "RECOVERY_SCU"), 5s);
    REQUIRE(recovery.is_ok());
    CHECK(verify_c_echo(recovery.value(), 999));
    (void)recovery.value().release(3s);

    server.stop();
}

// =============================================================================
// 2. Idle association timeout reaping vs active keepalive
// =============================================================================
TEST_CASE("dicom_server_v2 resilience: idle timeout reaping vs active keepalive",
          "[resilience][server_v2][timeout]") {
    server_config cfg;
    cfg.ae_title = "RES_IDLE_SCP";
    cfg.port = RESILIENCE_IDLE_PORT;
    cfg.max_associations = 8;
    cfg.idle_timeout = 1s;

    v2::dicom_server_v2 server(cfg);
    server.register_service(std::make_shared<services::verification_scp>());
    REQUIRE(server.start().is_ok());

    auto idle_res = association::connect(
        "localhost", RESILIENCE_IDLE_PORT,
        make_scu_config("RES_IDLE_SCP", "IDLE_SCU"), 5s);
    REQUIRE(idle_res.is_ok());

    auto active_res = association::connect(
        "localhost", RESILIENCE_IDLE_PORT,
        make_scu_config("RES_IDLE_SCP", "ACTIVE_SCU"), 5s);
    REQUIRE(active_res.is_ok());

    REQUIRE(eventually([&] { return server.active_associations() == 2; }));

    // Keep active SCU busy for > 2s while idle SCU sends nothing
    for (uint16_t id = 1; id <= 6; ++id) {
        REQUIRE(verify_c_echo(active_res.value(), id));
        std::this_thread::sleep_for(400ms);
    }

    // Idle association must have been reaped; active association must remain open
    REQUIRE(eventually([&] { return server.active_associations() == 1; }, 4000ms));
    CHECK(verify_c_echo(active_res.value(), 99));

    (void)active_res.value().release(3s);
    server.stop();
}

// =============================================================================
// 3. Unauthorized AE whitelist flood rejection vs authorized SCU isolation
// =============================================================================
TEST_CASE("dicom_server_v2 resilience: AE whitelist flood rejection",
          "[resilience][server_v2][security]") {
    server_config cfg;
    cfg.ae_title = "RES_WL_SCP";
    cfg.port = RESILIENCE_WHITELIST_PORT;
    cfg.max_associations = 8;
    cfg.idle_timeout = 10s;
    cfg.ae_whitelist = {"TRUSTED_SCU"};
    cfg.accept_unknown_calling_ae = false;

    v2::dicom_server_v2 server(cfg);
    server.register_service(std::make_shared<services::verification_scp>());
    REQUIRE(server.start().is_ok());

    // Flood with unauthorized calling AE titles
    std::vector<std::future<bool>> rogue_attempts;
    for (int i = 0; i < 5; ++i) {
        rogue_attempts.push_back(std::async(std::launch::async, [i]() {
            auto res = association::connect(
                "localhost", RESILIENCE_WHITELIST_PORT,
                make_scu_config("RES_WL_SCP", "ROGUE_" + std::to_string(i)), 2s);
            if (res.is_ok()) {
                (void)res.value().release(1s);
                return true;
            }
            return false;
        }));
    }

    for (auto& f : rogue_attempts) {
        CHECK_FALSE(f.get());
    }

    // Authorized SCU must still connect and C-ECHO cleanly
    auto trusted = association::connect(
        "localhost", RESILIENCE_WHITELIST_PORT,
        make_scu_config("RES_WL_SCP", "TRUSTED_SCU"), 5s);
    REQUIRE(trusted.is_ok());
    CHECK(verify_c_echo(trusted.value(), 1));
    (void)trusted.value().release(3s);

    server.stop();
}

// =============================================================================
// 4. Malformed PDU / abrupt disconnect storm recovery
// =============================================================================
TEST_CASE("dicom_server_v2 resilience: malformed PDU and abrupt disconnect storm",
          "[resilience][server_v2][malformed]") {
#if defined(_WIN32)
    SUCCEED("Raw POSIX socket malformed PDU storm skipped on Windows");
#else
    server_config cfg;
    cfg.ae_title = "RES_MAL_SCP";
    cfg.port = RESILIENCE_MALFORMED_PORT;
    cfg.max_associations = 16;
    cfg.idle_timeout = 5s;

    v2::dicom_server_v2 server(cfg);
    server.register_service(std::make_shared<services::verification_scp>());
    REQUIRE(server.start().is_ok());

    // Send malformed PDU payloads (invalid PDU type, huge length, truncated header)
    const std::vector<std::vector<uint8_t>> malformed_payloads = {
        {0xFF, 0x00, 0x00, 0x00, 0x00, 0x10, 0xDE, 0xAD},
        {0x01, 0x00, 0x7F, 0xFF, 0xFF, 0xFF, 0x00, 0x01},
        {0x04, 0x00, 0x00},
        {0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
        {0x07, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00}
    };

    for (int round = 0; round < 2; ++round) {
        for (const auto& payload : malformed_payloads) {
            int fd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0) {
                continue;
            }
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(RESILIENCE_MALFORMED_PORT);
            ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
            if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
                (void)::send(fd, payload.data(), payload.size(), 0);
                std::this_thread::sleep_for(10ms);
            }
            ::close(fd);
        }
    }

    REQUIRE(eventually([&] { return server.active_associations() == 0; }, 5000ms));

    // Verify healthy SCU still succeeds after malformed PDU storm
    auto probe = association::connect(
        "localhost", RESILIENCE_MALFORMED_PORT,
        make_scu_config("RES_MAL_SCP", "HEALTHY_PROBE"), 5s);
    REQUIRE(probe.is_ok());
    CHECK(verify_c_echo(probe.value(), 42));
    (void)probe.value().release(3s);

    server.stop();
#endif
}

#endif  // PACS_WITH_NETWORK_SYSTEM
