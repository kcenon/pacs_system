// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_runtime_limits_test.cpp
 * @brief PHI W16 runtime, concurrency, capacity, and adversarial corpus tests
 *
 * Covers kcenon/pacs_system#1400 (PHI W16):
 * - V54: Disabled-by-default route absence vs enabled Baseline B & Candidate C
 * - V56: 16-thread mixed concurrency, concurrent index writes, approval store
 *        reconciliation, mid-run revocation, client abort, and graceful stop
 * - V57: Fragmented HTTP messages, oversized query/header rejections,
 *        max_concurrent_reads saturation without affecting unrelated endpoints,
 *        response/in-flight byte limits, and slow-reader chunk drain
 * - V58: Structured DICOM corpus replay, adversarial HTTP/UTF-8/SQL/ref corpus
 *        with B vs C parity, and release_approval_store recovery corpus
 */

#include <catch2/catch_test_macros.hpp>

#ifdef PACS_WITH_DIGITAL_SIGNATURES

#include "../../src/web/phi_patient_model.h"
#include "protected_patient_test_harness.h"

#include <kcenon/pacs/core/dicom_file.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace kcenon::pacs::core;
using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::web;
using namespace kcenon::pacs::web::auth;
using namespace kcenon::pacs::web::test_support;

namespace {

#ifdef _WIN32
using native_socket_t = SOCKET;
constexpr native_socket_t kInvalidSocket = INVALID_SOCKET;
struct wsa_guard {
    wsa_guard() {
        WSADATA wsa{};
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    }
    ~wsa_guard() { WSACleanup(); }
};
void close_native_socket(native_socket_t s) {
    if (s != kInvalidSocket) {
        closesocket(s);
    }
}
#else
using native_socket_t = int;
constexpr native_socket_t kInvalidSocket = -1;
struct wsa_guard {};
void close_native_socket(native_socket_t s) {
    if (s != kInvalidSocket) {
        ::close(s);
    }
}
#endif

auto connect_loopback(uint16_t port, int timeout_ms = 5000) -> native_socket_t {
    native_socket_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kInvalidSocket) {
        return kInvalidSocket;
    }
    int nodelay = 1;
    (void)::setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
                       reinterpret_cast<const char*>(&nodelay),
                       sizeof(nodelay));
#ifdef _WIN32
    DWORD tv = static_cast<DWORD>(timeout_ms);
    (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&tv), sizeof(tv));
    (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO,
                       reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    struct timeval tv {};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close_native_socket(s);
        return kInvalidSocket;
    }
    return s;
}

auto send_fragmented_http(uint16_t port,
                          const std::string& raw_request,
                          std::size_t chunk_size,
                          std::chrono::milliseconds pause_between_chunks,
                          std::size_t read_chunk_size = 4096,
                          std::chrono::milliseconds pause_between_reads =
                              std::chrono::milliseconds(0))
    -> parsed_http_response {
    [[maybe_unused]] wsa_guard wsa;
    native_socket_t s = connect_loopback(port, 8000);
    if (s == kInvalidSocket) {
        throw std::runtime_error("connect_loopback failed");
    }

    std::size_t offset = 0;
    while (offset < raw_request.size()) {
        const std::size_t n =
            (std::min)(chunk_size, raw_request.size() - offset);
        const auto sent = ::send(s, raw_request.data() + offset,
                                 static_cast<int>(n), 0);
        if (sent <= 0) {
            break;
        }
        offset += static_cast<std::size_t>(sent);
        if (pause_between_chunks.count() > 0 && offset < raw_request.size()) {
            std::this_thread::sleep_for(pause_between_chunks);
        }
    }

    std::string raw_response;
    std::vector<char> buf(read_chunk_size);
    for (;;) {
        const auto n =
            ::recv(s, buf.data(), static_cast<int>(buf.size()), 0);
        if (n <= 0) {
            break;
        }
        raw_response.append(buf.data(), static_cast<std::size_t>(n));
        if (pause_between_reads.count() > 0) {
            std::this_thread::sleep_for(pause_between_reads);
        }
    }
    close_native_socket(s);
    return parse_raw_http_response(raw_response);
}

struct w16_live_env {
    std::filesystem::path dir;
    std::shared_ptr<index_database> db;
    w03_fixture_ids ids;
    std::shared_ptr<release_store_fault_injector> faults;
    std::shared_ptr<release_approval_store> store;
    std::shared_ptr<w03_test_policy> policy;
    ephemeral_rsa_signer signer;
    std::shared_ptr<oauth2_middleware> oauth;
    std::unique_ptr<rest_server> server;
    uint16_t port{0};

    w16_live_env(const std::string& prefix,
                 protected_read_implementation_profile profile,
                 bool enable_protected = true,
                 std::size_t max_concurrent_reads = 64,
                 std::size_t max_response_body_bytes = 1024 * 1024,
                 std::size_t max_inflight_response_bytes = 16 * 1024 * 1024,
                 std::size_t concurrency = 8)
        : dir(make_temp_dir(prefix)) {
        auto db_res = index_database::open((dir / "index.db").string());
        if (db_res.is_err()) {
            throw std::runtime_error(db_res.error().message);
        }
        db = std::shared_ptr<index_database>(std::move(db_res.value()));
        ids = seed_w03_fixture(*db);

        faults = std::make_shared<release_store_fault_injector>();
        release_approval_store_config scfg;
        scfg.db_path = dir / "release_approvals.db";
        scfg.forbidden_shared_db_path = dir / "index.db";
        scfg.fault_injector = faults;
        auto st_res = release_approval_store::open(scfg);
        if (st_res.is_err()) {
            throw std::runtime_error(st_res.error().message);
        }
        store = std::shared_ptr<release_approval_store>(
            std::move(st_res.value()));
        policy = std::make_shared<w03_test_policy>(ids, "synthetic_1");

        oauth2_config ocfg;
        ocfg.enabled = true;
        ocfg.issuer = "https://issuer.example.test";
        ocfg.audience = "pacs";
        ocfg.allow_unknown_users = true;
        ocfg.clock_skew_seconds = 60;
        auto jwks = std::make_shared<jwks_provider>();
        if (!jwks->load_from_json(signer.jwks_json())) {
            throw std::runtime_error("Failed to load JWKS");
        }
        oauth = std::make_shared<oauth2_middleware>(ocfg);
        oauth->set_jwks_provider(jwks);

        for (int attempt = 0; attempt < 5; ++attempt) {
            port = reserve_port();
            rest_server_config rcfg;
            rcfg.bind_address = "127.0.0.1";
            rcfg.port = port;
            rcfg.concurrency = concurrency;
            rcfg.enable_rest_api = true;
            if (enable_protected) {
                rcfg.protected_patient_read = make_pilot_protected_config();
                rcfg.protected_patient_read.implementation_profile = profile;
                rcfg.protected_patient_read.max_concurrent_reads =
                    max_concurrent_reads;
                rcfg.protected_patient_read.max_response_body_bytes =
                    max_response_body_bytes;
                rcfg.protected_patient_read.max_inflight_response_bytes =
                    max_inflight_response_bytes;
            }
            server = std::make_unique<rest_server>(rcfg);
            server->set_database(db);
            server->set_oauth2_middleware(oauth);
            if (enable_protected) {
                server->set_patient_disclosure_policy(policy);
                server->set_release_approval_store(store);
            }
            server->start_async();
            if (server->is_running()) {
                break;
            }
            server->stop();
        }
    }

    ~w16_live_env() {
        if (server) {
            server->stop();
        }
        server.reset();
        store.reset();
        db.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

auto locate_seed_corpus_dir() -> std::optional<std::filesystem::path> {
    std::filesystem::path cur = std::filesystem::current_path();
    for (int depth = 0; depth < 6; ++depth) {
        const auto candidate = cur / "fuzz" / "seed_corpus";
        if (std::filesystem::is_directory(candidate)) {
            return candidate;
        }
        if (!cur.has_parent_path() || cur == cur.parent_path()) {
            break;
        }
        cur = cur.parent_path();
    }
    return std::nullopt;
}

}  // namespace

TEST_CASE("W16 V54: default disabled config omits v2 routes while B and C enable them",
          "[phi][w16][v54]") {
    const int64_t now = current_epoch_s();

    {
        w16_live_env disabled_env("phi_v54_disabled",
                                  protected_read_implementation_profile::baseline_b,
                                  false);
        REQUIRE(disabled_env.server->is_running());
        const std::string tok_u1 =
            disabled_env.signer.make_token("U1", "sess-v54-dis", now + 3600);
        const auto cap =
            http_request(disabled_env.port, "GET", "/api/v2/capabilities", tok_u1);
        const auto cnt = http_request(disabled_env.port, "GET",
                                      "/api/v2/dashboard/counts", tok_u1);
        const auto pat =
            http_request(disabled_env.port, "GET", "/api/v2/patients", tok_u1);
        const auto status = http_request(disabled_env.port, "GET",
                                         "/api/v1/system/status", tok_u1);
        CHECK(cap.status == 404);
        CHECK(cnt.status == 404);
        CHECK(pat.status == 404);
        CHECK(status.status == 200);
    }

    for (const auto profile :
         {protected_read_implementation_profile::baseline_b,
          protected_read_implementation_profile::candidate_c}) {
        w16_live_env enabled_env("phi_v54_enabled", profile, true);
        REQUIRE(enabled_env.server->is_running());
        const std::string tok_u1 =
            enabled_env.signer.make_token("U1", "sess-v54-en", now + 3600);
        const auto cap =
            http_request(enabled_env.port, "GET", "/api/v2/capabilities", tok_u1);
        const auto cnt = http_request(enabled_env.port, "GET",
                                      "/api/v2/dashboard/counts", tok_u1);
        const auto pat =
            http_request(enabled_env.port, "GET", "/api/v2/patients", tok_u1);
        CHECK(cap.status == 200);
        CHECK(cnt.status == 200);
        CHECK(pat.status == 200);
        CHECK(pat.body.find("TEST-001") != std::string::npos);
        CHECK(pat.body.find("TEST-002") == std::string::npos);
    }
}

TEST_CASE("W16 V56: 16-thread mixed concurrency, writes, audit, revocation, and clean shutdown",
          "[phi][w16][v56]") {
    const auto snap_before = read_phi_lifecycle_snapshot();
    const int64_t now = current_epoch_s();

    {
        w16_live_env env("phi_v56_conc",
                         protected_read_implementation_profile::candidate_c,
                         true, 64, 1024 * 1024, 16 * 1024 * 1024, 8);
        REQUIRE(env.server->is_running());

        const std::string tok_u1 =
            env.signer.make_token("U1", "sess-v56-u1", now + 3600);
        const std::string tok_u1_rev =
            env.signer.make_token("U1", "sess-v56-rev", now + 3600);
        const std::string tok_u2 =
            env.signer.make_token("U2", "sess-v56-u2", now + 3600);
        const std::string tok_u0 =
            env.signer.make_token("U0", "sess-v56-u0", now + 3600);
        const std::string tok_ud =
            env.signer.make_token("UD", "sess-v56-ud", now + 3600);

        struct worker_outcome {
            int ok_count{0};
            int expected_deny_count{0};
            int unexpected_status{0};
            int leakage_hits{0};
            int exception_count{0};
            std::vector<std::string> release_refs;
        };

        constexpr int kWorkers = 16;
        std::vector<worker_outcome> outcomes(kWorkers);
        std::vector<std::thread> threads;
        threads.reserve(kWorkers);
        std::atomic<bool> start_go{false};

        for (int w = 0; w < kWorkers; ++w) {
            threads.emplace_back([&, w]() {
                while (!start_go.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                auto& out = outcomes[static_cast<std::size_t>(w)];
                try {
                    if (w < 4) {
                        // U1 list + detail reads
                        for (int i = 0; i < 6; ++i) {
                            auto r = http_request(
                                env.port, "GET", "/api/v2/patients?limit=20",
                                tok_u1,
                                "X-PACS-Request-Ref: v56-u1-" +
                                    std::to_string(w) + "-" +
                                    std::to_string(i) + "\r\n");
                            if (r.status == 200) {
                                ++out.ok_count;
                                if (r.body.find("TEST-002") !=
                                    std::string::npos) {
                                    ++out.leakage_hits;
                                }
                                if (auto ref = r.header("x-pacs-release-ref");
                                    !ref.empty()) {
                                    out.release_refs.push_back(ref);
                                }
                                auto refs = extract_all_patient_refs(r.body);
                                if (!refs.empty()) {
                                    auto det = http_request(
                                        env.port, "GET",
                                        "/api/v2/patients/" + refs.front(),
                                        tok_u1,
                                        "X-PACS-Request-Ref: v56-det-" +
                                            std::to_string(w) + "-" +
                                            std::to_string(i) + "\r\n");
                                    if (det.status == 200) {
                                        ++out.ok_count;
                                        if (auto dref =
                                                det.header("x-pacs-release-ref");
                                            !dref.empty()) {
                                            out.release_refs.push_back(dref);
                                        }
                                    } else {
                                        ++out.unexpected_status;
                                    }
                                }
                            } else {
                                ++out.unexpected_status;
                            }
                        }
                    } else if (w < 8) {
                        // U2 list reads (patient_name must NEVER appear)
                        for (int i = 0; i < 6; ++i) {
                            auto r = http_request(
                                env.port, "GET", "/api/v2/patients?limit=20",
                                tok_u2,
                                "X-PACS-Request-Ref: v56-u2-" +
                                    std::to_string(w) + "-" +
                                    std::to_string(i) + "\r\n");
                            if (r.status == 200) {
                                ++out.ok_count;
                                if (r.body.find("patient_name") !=
                                        std::string::npos ||
                                    r.body.find("SAMPLE^A") !=
                                        std::string::npos ||
                                    r.body.find("TEST-001") !=
                                        std::string::npos) {
                                    ++out.leakage_hits;
                                }
                                if (auto ref = r.header("x-pacs-release-ref");
                                    !ref.empty()) {
                                    out.release_refs.push_back(ref);
                                }
                            } else {
                                ++out.unexpected_status;
                            }
                        }
                    } else if (w < 10) {
                        // U0 empty authorized reads
                        for (int i = 0; i < 6; ++i) {
                            auto r = http_request(
                                env.port, "GET", "/api/v2/dashboard/counts",
                                tok_u0,
                                "X-PACS-Request-Ref: v56-u0-" +
                                    std::to_string(w) + "-" +
                                    std::to_string(i) + "\r\n");
                            if (r.status == 200) {
                                ++out.ok_count;
                                if (r.body.find("\"total_patients\":0") ==
                                    std::string::npos) {
                                    ++out.leakage_hits;
                                }
                                if (auto ref = r.header("x-pacs-release-ref");
                                    !ref.empty()) {
                                    out.release_refs.push_back(ref);
                                }
                            } else {
                                ++out.unexpected_status;
                            }
                        }
                    } else if (w < 12) {
                        // UD denied reads
                        for (int i = 0; i < 6; ++i) {
                            auto r = http_request(
                                env.port, "GET", "/api/v2/patients", tok_ud,
                                "X-PACS-Request-Ref: v56-ud-" +
                                    std::to_string(w) + "-" +
                                    std::to_string(i) + "\r\n");
                            if (r.status == 403) {
                                ++out.expected_deny_count;
                                if (r.body.find("TEST-001") !=
                                        std::string::npos ||
                                    r.body.find("SAMPLE^A") !=
                                        std::string::npos) {
                                    ++out.leakage_hits;
                                }
                            } else {
                                ++out.unexpected_status;
                            }
                        }
                    } else if (w == 12) {
                        // Concurrent index_database writes (simulated C-STORE)
                        for (int i = 0; i < 8; ++i) {
                            auto up = env.db->upsert_patient(
                                "CONC-" + std::to_string(i),
                                "CONCURRENT^WRITE", "19990101", "O");
                            if (up.is_ok()) {
                                ++out.ok_count;
                            } else {
                                ++out.unexpected_status;
                            }
                        }
                    } else if (w == 13) {
                        // Concurrent release_approval_store summary/FK checks
                        for (int i = 0; i < 8; ++i) {
                            auto sum = env.store->export_sanitized_summaries();
                            auto fk = env.store->verify_foreign_keys();
                            if (sum.is_ok() && fk.is_ok()) {
                                ++out.ok_count;
                            } else {
                                ++out.unexpected_status;
                            }
                        }
                    } else if (w == 14) {
                        // Mid-run session revocation
                        for (int i = 0; i < 6; ++i) {
                            if (i == 2) {
                                env.policy->revoke_session("sess-v56-rev");
                            }
                            auto r = http_request(
                                env.port, "GET", "/api/v2/dashboard/counts",
                                tok_u1_rev,
                                "X-PACS-Request-Ref: v56-rev-" +
                                    std::to_string(i) + "\r\n");
                            if (i < 2 && r.status == 200) {
                                ++out.ok_count;
                                if (auto ref = r.header("x-pacs-release-ref");
                                    !ref.empty()) {
                                    out.release_refs.push_back(ref);
                                }
                            } else if (i >= 2 && r.status == 401) {
                                ++out.expected_deny_count;
                            } else {
                                ++out.unexpected_status;
                            }
                        }
                    } else {
                        // Abrupt client TCP abort mid-request
                        [[maybe_unused]] wsa_guard wsa;
                        for (int i = 0; i < 4; ++i) {
                            native_socket_t s =
                                connect_loopback(env.port, 3000);
                            if (s != kInvalidSocket) {
                                const std::string partial =
                                    "GET /api/v2/patients HTTP/1.1\r\n"
                                    "Host: 127.0.0.1\r\n"
                                    "Authorization: Bearer ";
                                (void)::send(s, partial.data(),
                                             static_cast<int>(partial.size()),
                                             0);
                                close_native_socket(s);
                                ++out.ok_count;
                            } else {
                                ++out.unexpected_status;
                            }
                        }
                    }
                } catch (...) {
                    ++out.exception_count;
                }
            });
        }

        const auto t0 = std::chrono::steady_clock::now();
        start_go.store(true, std::memory_order_release);
        for (auto& t : threads) {
            t.join();
        }
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0)
                .count();

        std::set<std::string> unique_refs;
        std::size_t total_refs = 0;
        for (int w = 0; w < kWorkers; ++w) {
            const auto& out = outcomes[static_cast<std::size_t>(w)];
            INFO("worker=" << w);
            CHECK(out.exception_count == 0);
            CHECK(out.unexpected_status == 0);
            CHECK(out.leakage_hits == 0);
            for (const auto& ref : out.release_refs) {
                ++total_refs;
                unique_refs.insert(ref);
            }
        }
        CHECK(elapsed_ms < 15000);
        CHECK(total_refs > 0u);
        // Zero double completion: every 200 response carries a unique release_ref
        CHECK(unique_refs.size() == total_refs);
        CHECK_FALSE(env.server->has_active_protected_read_lock());
        CHECK(env.store->verify_foreign_keys().is_ok());

        // Graceful shutdown completes promptly while server is active
        const auto stop_t0 = std::chrono::steady_clock::now();
        env.server->stop();
        const auto stop_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - stop_t0)
                .count();
        CHECK(stop_ms < 5000);
        CHECK_FALSE(env.server->is_running());
    }

    const auto snap_after = read_phi_lifecycle_snapshot();
    CHECK(snap_after.active_instances == snap_before.active_instances);
}

TEST_CASE("W16 V57: fragmented requests, concurrency saturation, byte limits, and slow readers",
          "[phi][w16][v57]") {
    const int64_t now = current_epoch_s();

    SECTION("Fragmented valid request, oversized bounds, and slow-reader drain") {
        w16_live_env env("phi_v57_frag",
                         protected_read_implementation_profile::baseline_b);
        REQUIRE(env.server->is_running());
        const std::string tok_u1 =
            env.signer.make_token("U1", "sess-v57-frag", now + 3600);

        const std::string valid_req =
            "GET /api/v2/dashboard/counts HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Connection: close\r\n"
            "Authorization: Bearer " +
            tok_u1 +
            "\r\n"
            "X-PACS-Request-Ref: v57-frag-ok\r\n\r\n";

        // Send in 7-byte fragments and read back in 16-byte slow chunks
        const auto frag_resp = send_fragmented_http(
            env.port, valid_req, 7, std::chrono::milliseconds(1), 16,
            std::chrono::milliseconds(1));
        CHECK(frag_resp.status == 200);
        CHECK(frag_resp.body.find("\"total_patients\":2") != std::string::npos);
        CHECK_FALSE(frag_resp.header("x-pacs-release-ref").empty());

        // Oversized query (> 2048 bytes) rejected with 400/414 and 0 protected bytes
        const std::string long_query(2400, 'a');
        const auto q_resp = http_request(
            env.port, "GET", "/api/v2/patients?patient_id=" + long_query,
            tok_u1, "X-PACS-Request-Ref: v57-long-q\r\n");
        CHECK((q_resp.status == 400 || q_resp.status == 414));
        CHECK(q_resp.body.find("TEST-001") == std::string::npos);
        CHECK(q_resp.body.find("SAMPLE^A") == std::string::npos);

        // Oversized headers (> 8192 bytes) rejected with 400/431 and 0 protected bytes
        const std::string huge_hdr =
            "X-Filler: " + std::string(9000, 'x') + "\r\n";
        const auto h_resp =
            http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u1,
                         huge_hdr);
        CHECK((h_resp.status == 400 || h_resp.status == 431));
        CHECK(h_resp.body.find("total_patients") == std::string::npos);
    }

    SECTION("max_concurrent_reads saturation keeps unrelated status healthy and recovers") {
        w16_live_env env("phi_v57_sat",
                         protected_read_implementation_profile::baseline_b,
                         true, 2, 1024 * 1024, 16 * 1024 * 1024, 8);
        REQUIRE(env.server->is_running());
        const std::string tok_u1 =
            env.signer.make_token("U1", "sess-v57-sat", now + 3600);

        std::mutex mu;
        std::condition_variable held_cv;
        std::condition_variable release_cv;
        int held = 0;
        bool release = false;

        env.server->set_protected_approval_barrier(
            [&](const release_approval_request&) {
                std::unique_lock<std::mutex> lk(mu);
                ++held;
                held_cv.notify_all();
                release_cv.wait_for(lk, std::chrono::seconds(10),
                                    [&] { return release; });
            });

        std::vector<int> held_statuses(2, 0);
        std::vector<std::thread> held_threads;
        struct barrier_join_guard {
            std::mutex& m;
            std::condition_variable& cv;
            bool& flag;
            std::vector<std::thread>& ths;
            ~barrier_join_guard() {
                {
                    std::lock_guard<std::mutex> lk(m);
                    flag = true;
                }
                cv.notify_all();
                for (auto& t : ths) {
                    if (t.joinable()) {
                        t.join();
                    }
                }
            }
        } guard{mu, release_cv, release, held_threads};

        for (int i = 0; i < 2; ++i) {
            held_threads.emplace_back([&, i]() {
                try {
                    auto r = http_request(
                        env.port, "GET", "/api/v2/dashboard/counts", tok_u1,
                        "X-PACS-Request-Ref: v57-held-" + std::to_string(i) +
                            "\r\n");
                    held_statuses[static_cast<std::size_t>(i)] = r.status;
                } catch (...) {
                    held_statuses[static_cast<std::size_t>(i)] = -1;
                }
            });
        }

        bool both_held = false;
        {
            std::unique_lock<std::mutex> lk(mu);
            both_held = held_cv.wait_for(lk, std::chrono::seconds(5),
                                         [&] { return held >= 2; });
        }
        REQUIRE(both_held);

        // Unrelated system health endpoint stays unaffected (200)
        const auto sys_status =
            http_request(env.port, "GET", "/api/v1/system/status", tok_u1);
        CHECK(sys_status.status == 200);

        // Overflow protected reads fail closed immediately (503, 0 protected bytes)
        for (int i = 0; i < 4; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            const auto ovf = http_request(
                env.port, "GET", "/api/v2/dashboard/counts", tok_u1,
                "X-PACS-Request-Ref: v57-ovf-" + std::to_string(i) + "\r\n");
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count();
            CHECK(ovf.status == 503);
            CHECK(ovf.body.find("total_patients") == std::string::npos);
            CHECK(ms < 1000);
        }

        {
            std::lock_guard<std::mutex> lk(mu);
            release = true;
        }
        release_cv.notify_all();
        for (auto& t : held_threads) {
            t.join();
        }
        CHECK(held_statuses[0] == 200);
        CHECK(held_statuses[1] == 200);

        // Post-saturation recovery succeeds immediately
        env.server->set_protected_approval_barrier(nullptr);
        const auto recovered = http_request(
            env.port, "GET", "/api/v2/dashboard/counts", tok_u1,
            "X-PACS-Request-Ref: v57-recovered\r\n");
        CHECK(recovered.status == 200);
    }

    SECTION("Response body and aggregate in-flight byte budgets fail closed") {
        // 1. Single response body cap (max_response_body_bytes = 96 -> 500, 0 protected bytes)
        {
            w16_live_env env("phi_v57_body_cap",
                             protected_read_implementation_profile::baseline_b,
                             true, 64, 96, 16 * 1024 * 1024, 4);
            REQUIRE(env.server->is_running());
            const std::string tok_u1 =
                env.signer.make_token("U1", "sess-v57-bcap", now + 3600);
            const auto cnt = http_request(
                env.port, "GET", "/api/v2/dashboard/counts", tok_u1,
                "X-PACS-Request-Ref: v57-small-ok\r\n");
            CHECK(cnt.status == 200);
            const auto big = http_request(
                env.port, "GET", "/api/v2/patients?limit=20", tok_u1,
                "X-PACS-Request-Ref: v57-body-cap\r\n");
            CHECK((big.status == 500 || big.status == 503));
            CHECK(big.body.find("TEST-001") == std::string::npos);
            CHECK(big.body.find("SAMPLE^A") == std::string::npos);
        }
        // 2. Aggregate in-flight response byte budget (max_inflight_response_bytes = 96 -> 503, 0 protected bytes)
        {
            w16_live_env env("phi_v57_inflight_cap",
                             protected_read_implementation_profile::baseline_b,
                             true, 64, 1024 * 1024, 96, 4);
            REQUIRE(env.server->is_running());
            const std::string tok_u1 =
                env.signer.make_token("U1", "sess-v57-icap", now + 3600);
            const auto cnt = http_request(
                env.port, "GET", "/api/v2/dashboard/counts", tok_u1,
                "X-PACS-Request-Ref: v57-small-ok2\r\n");
            CHECK(cnt.status == 200);
            const auto big = http_request(
                env.port, "GET", "/api/v2/patients?limit=20", tok_u1,
                "X-PACS-Request-Ref: v57-inflight-cap\r\n");
            CHECK(big.status == 503);
            CHECK(big.body.find("TEST-001") == std::string::npos);
            CHECK(big.body.find("SAMPLE^A") == std::string::npos);
        }
    }
}

TEST_CASE("W16 V58: structured DICOM corpus, adversarial HTTP B/C parity, and audit recovery corpus",
          "[phi][w16][v58]") {
    // 1. Structured DICOM corpus replay (fuzz/seed_corpus + malformed inputs)
    std::vector<std::vector<uint8_t>> dicom_inputs;
    if (auto corpus_dir = locate_seed_corpus_dir(); corpus_dir.has_value()) {
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(*corpus_dir)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            std::ifstream in(entry.path(), std::ios::binary);
            std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
            dicom_inputs.push_back(std::move(bytes));
        }
    }
    // Synthetic malformed, truncated, unknown-VR, and undefined-length inputs
    dicom_inputs.push_back({});
    dicom_inputs.push_back(std::vector<uint8_t>(132, 0x00));
    {
        std::vector<uint8_t> bad_vr(160, 0x00);
        std::memcpy(bad_vr.data() + 128, "DICM", 4);
        // Group 0x0002, Elem 0x0010, unknown VR "ZZ", undefined length 0xFFFFFFFF
        bad_vr[132] = 0x02;
        bad_vr[133] = 0x00;
        bad_vr[134] = 0x10;
        bad_vr[135] = 0x00;
        bad_vr[136] = 'Z';
        bad_vr[137] = 'Z';
        bad_vr[138] = 0xFF;
        bad_vr[139] = 0xFF;
        bad_vr[140] = 0xFF;
        bad_vr[141] = 0xFF;
        dicom_inputs.push_back(std::move(bad_vr));
    }
    {
        std::vector<uint8_t> nested_seq(180, 0x00);
        std::memcpy(nested_seq.data() + 128, "DICM", 4);
        // Undefined-length sequence without matching delimitation
        nested_seq[132] = 0x08;
        nested_seq[133] = 0x00;
        nested_seq[134] = 0x15;
        nested_seq[135] = 0x11;
        nested_seq[136] = 'S';
        nested_seq[137] = 'Q';
        nested_seq[140] = 0xFF;
        nested_seq[141] = 0xFF;
        nested_seq[142] = 0xFF;
        nested_seq[143] = 0xFF;
        dicom_inputs.push_back(std::move(nested_seq));
    }

    REQUIRE(dicom_inputs.size() >= 4u);
    for (const auto& bytes : dicom_inputs) {
        const auto t0 = std::chrono::steady_clock::now();
        auto parsed =
            dicom_file::from_bytes(std::span<const uint8_t>(bytes.data(), bytes.size()));
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        CHECK(ms < 500);
        (void)parsed;
    }

    // 2. Adversarial HTTP / UTF-8 / SQL / ref corpus: B vs C parity
    const int64_t now = current_epoch_s();
    w16_live_env env_b("phi_v58_b",
                       protected_read_implementation_profile::baseline_b);
    w16_live_env env_c("phi_v58_c",
                       protected_read_implementation_profile::candidate_c);
    REQUIRE(env_b.server->is_running());
    REQUIRE(env_c.server->is_running());

    const std::string tok_b =
        env_b.signer.make_token("U1", "sess-v58-b", now + 3600);
    const std::string tok_c =
        env_c.signer.make_token("U1", "sess-v58-c", now + 3600);

    struct adv_case {
        std::string path;
        bool must_reject;
    };
    const std::vector<adv_case> adversarial_paths = {
        {"/api/v2/patients?limit=0", true},
        {"/api/v2/patients?limit=-1", true},
        {"/api/v2/patients?limit=101", true},
        {"/api/v2/patients?limit=18446744073709551616", true},
        {"/api/v2/patients?offset=-5", true},
        {"/api/v2/patients?unknown_param=1", true},
        {"/api/v2/patients?limit=5&limit=10", true},
        {"/api/v2/patients?patient_name=%ZZbad", true},
        {"/api/v2/patients?patient_id=TEST%00-001", true},
        {"/api/v2/patients?patient_id=%27%20OR%201%3D1--", false},
        {"/api/v2/patients?patient_name=%C0%AFinvalid_utf8", false},
        {"/api/v2/patients?sort=pk_asc", true},
        {"/api/v2/patients/forged_not_a_ref", true},
        {"/api/v2/patients/pref_deadbeef", true},
        {"/api/v2/dashboard/counts?unexpected=1", true},
        {"/api/v2/capabilities?unexpected=1", true},
    };

    for (std::size_t i = 0; i < adversarial_paths.size(); ++i) {
        const std::string ref_hdr =
            "X-PACS-Request-Ref: v58-adv-" + std::to_string(i) + "\r\n";
        const auto tb0 = std::chrono::steady_clock::now();
        const auto rb = http_request(env_b.port, "GET",
                                     adversarial_paths[i].path, tok_b, ref_hdr);
        const auto tb_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - tb0)
                .count();

        const auto tc0 = std::chrono::steady_clock::now();
        const auto rc = http_request(env_c.port, "GET",
                                     adversarial_paths[i].path, tok_c, ref_hdr);
        const auto tc_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - tc0)
                .count();

        INFO("path=" << adversarial_paths[i].path);
        CHECK(rb.status == rc.status);
        if (adversarial_paths[i].must_reject) {
            CHECK(rb.status >= 400);
            CHECK(extract_json_string_field(rb.body, "code") ==
                  extract_json_string_field(rc.body, "code"));
        } else {
            CHECK((rb.status >= 400 ||
                   rb.body.find("\"data\":[]") != std::string::npos));
        }
        CHECK(rb.body.find("SAMPLE^A") == std::string::npos);
        CHECK(rc.body.find("SAMPLE^A") == std::string::npos);
        CHECK(rb.body.find("TEST-001") == std::string::npos);
        CHECK(rc.body.find("TEST-001") == std::string::npos);
        CHECK(tb_ms < 500);
        CHECK(tc_ms < 500);
    }

    // 3. Audit recovery corpus: idempotency, conflict rejection, unresolved recovery, FK integrity
    release_approval_request req;
    req.event_key = "v58-ev-corpus-1";
    req.operation_ref = "v58-op-1";
    req.attempt_id = "v58-att-1";
    req.subject = "U1";
    req.session_id = "sess-v58-b";
    req.recipient = "test_client";
    req.purpose = "test_read";
    req.policy_revision = "synthetic_1";
    req.operation = release_operation_kind::counts;
    req.snapshot_id = 1;
    req.expires_at_epoch_s = now + 3600;
    release_scope_target tgt;
    tgt.kind = release_target_kind::aggregate_counts;
    tgt.patient_count = 2;
    tgt.study_count = 3;
    tgt.field_mask = "total_patients,total_studies";
    req.targets.push_back(tgt);

    auto r1 = env_b.store->record_approval(req);
    REQUIRE(r1.is_ok());
    auto r1_dup = env_b.store->record_approval(req);
    REQUIRE(r1_dup.is_ok());
    CHECK(r1_dup.value().deduplicated);
    CHECK(r1_dup.value().release_ref == r1.value().release_ref);

    // Conflicting scope under same event_key MUST be rejected
    req.targets[0].patient_count = 99;
    auto r1_conflict = env_b.store->record_approval(req);
    CHECK(r1_conflict.is_err());

    // Unresolved approval (committed with no delivery outcome) recovers as unknown
    auto recovered = env_b.store->recover_unresolved_approvals(now);
    REQUIRE(recovered.is_ok());
    CHECK(recovered.value() >= 1u);
    CHECK(env_b.store->verify_foreign_keys().is_ok());
}

#else

TEST_CASE("W16 runtime limits tests require OpenSSL digital signatures",
          "[phi][w16]") {
    SUCCEED("Skipped when PACS_WITH_DIGITAL_SIGNATURES is not defined");
}

#endif
