// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_release_test.cpp
 * @brief Live W08 verification tests (V22-V26 and T001-T064) for pre-transfer approval gating
 *
 * Covers kcenon/pacs_system#1394:
 * - V22: Approval barrier ordering (zero protected bytes before ack, 1 matching
 *        durable approval before output, pre-denied never reach approval)
 * - V23: Store faults, collector timeout, lost ack fail closed & event_key reconciliation
 * - V24: Post-approval scope/policy/revocation/snapshot/serializer binding enforcement
 * - V25: Live T001-T064 contract matrix, HEAD/OPTIONS/CORS, uniform safe 404
 * - V26: v1/v2 generation compatibility, capability pre-check, closed legacy/study/DICOMweb routes
 */

#include <catch2/catch_test_macros.hpp>

#ifdef PACS_WITH_DIGITAL_SIGNATURES

#include "protected_patient_test_harness.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::web;
using namespace kcenon::pacs::web::auth;
using namespace kcenon::pacs::web::test_support;

namespace {

struct live_pilot_env {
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

    explicit live_pilot_env(const std::string& prefix,
                            const std::string& cors_origin =
                                "https://viewer.example.test",
                            bool require_remote_collector = false,
                            std::function<kcenon::pacs::VoidResult(
                                const release_approval_summary&)>
                                collector_cb = nullptr)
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
        scfg.require_remote_collector_receipt = require_remote_collector;
        scfg.collector_timeout = std::chrono::milliseconds(150);
        scfg.remote_collector = std::move(collector_cb);
        auto st_res = release_approval_store::open(scfg);
        if (st_res.is_err()) {
            throw std::runtime_error(st_res.error().message);
        }
        store = std::shared_ptr<release_approval_store>(
            std::move(st_res.value()));

        policy = std::make_shared<w03_test_policy>(ids, "synthetic_1");

        oauth2_config oc;
        oc.enabled = true;
        oc.issuer = "https://issuer.example.test";
        oc.audience = "pacs";
        oc.allow_unknown_users = true;
        auto jwks = std::make_shared<jwks_provider>();
        if (!jwks->load_from_json(signer.jwks_json())) {
            throw std::runtime_error("Failed to load test JWKS");
        }
        oauth = std::make_shared<oauth2_middleware>(oc);
        oauth->set_jwks_provider(jwks);

        port = reserve_port();
        rest_server_config rcfg;
        rcfg.bind_address = "127.0.0.1";
        rcfg.port = port;
        rcfg.concurrency = 4;
        rcfg.enable_rest_api = true;
        rcfg.enable_cors = true;
        rcfg.cors_allowed_origins = cors_origin;
        rcfg.protected_patient_read = make_pilot_protected_config();

        server = std::make_unique<rest_server>(rcfg);
        server->set_database(db);
        server->set_oauth2_middleware(oauth);
        server->set_patient_disclosure_policy(policy);
        server->set_release_approval_store(store);
        server->start_async();
    }

    ~live_pilot_env() {
        if (server) {
            server->stop();
            server.reset();
        }
        store.reset();
        db.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    [[nodiscard]] auto approval_count() const -> std::size_t {
        auto all = store->export_sanitized_summaries();
        return all.is_ok() ? all.value().size() : 0u;
    }

    [[nodiscard]] auto make_verified_ctx_for_ref(
        const std::string& sub,
        const std::string& session_id,
        int64_t exp_epoch_s) const -> verified_request_context {
        auto cfg = make_pilot_protected_config();
        verified_request_verifier verifier(cfg, policy);
        request_verification_input inp;
        jwt_claims c;
        c.iss = "https://issuer.example.test";
        c.aud = "pacs";
        c.sub = sub;
        c.jti = session_id;
        c.exp = exp_epoch_s;
        c.scopes = {"pacs.read"};
        c.org = "org-pilot";
        c.purpose = "test_read";
        c.recipient = "test_client";
        c.policy_revision = "synthetic_1";
        inp.authenticated_claims = c;
        inp.header_request_ref = "ref-helper";
        auto v = verifier.verify(inp);
        return std::move(std::get<verified_request_bundle>(v).context);
    }
};

void check_common_v2_headers(const parsed_http_response& resp,
                             const std::string& expected_req_ref = {}) {
    CHECK(resp.header("cache-control") == "no-store");
    CHECK(resp.header("pragma") == "no-cache");
    CHECK(resp.header("x-pacs-contract-version") == "2.0");
    CHECK_FALSE(resp.header("x-pacs-request-ref").empty());
    if (!expected_req_ref.empty()) {
        CHECK(resp.header("x-pacs-request-ref") == expected_req_ref);
    }
}

}  // namespace

// ============================================================================
// V22: Approval barrier ordering & zero bytes before durable acknowledgement
// ============================================================================

TEST_CASE("W08 V22: approval barrier blocks bytes until ack and pre-denied never reach approval",
          "[web][phi][w08][v22]") {
    live_pilot_env env("phi_w08_v22");
    REQUIRE(env.server->is_running());

    const int64_t now = current_epoch_s();
    const std::string tok_u1 = env.signer.make_token("U1", "sess-u1-v22", now + 3600);
    const std::string tok_u0 = env.signer.make_token("U0", "sess-u0-v22", now + 3600);
    const std::string tok_ud = env.signer.make_token("UD", "sess-ud-v22", now + 3600);

    // Issue a current-session ref for U1 -> P1 via normal list first
    auto seed_list = http_request(env.port, "GET", "/api/v2/patients", tok_u1,
                                  "X-PACS-Request-Ref: v22-seed\r\n");
    REQUIRE(seed_list.status == 200);
    const auto seed_refs = extract_all_patient_refs(seed_list.body);
    REQUIRE(seed_refs.size() == 2u);
    const std::string p1_ref = seed_refs[0];

    auto run_barrier_probe = [&](const std::string& path,
                                 const std::string& token,
                                 const std::string& req_ref,
                                 release_target_kind expected_target_kind) {
        const std::size_t before_approvals = env.approval_count();
        std::promise<void> entered_p;
        auto entered_f = entered_p.get_future();
        std::promise<void> release_p;
        auto release_f = release_p.get_future().share();
        std::atomic<int> barrier_hits{0};

        env.server->set_protected_approval_barrier(
            [&](const release_approval_request& /*req*/) {
                if (barrier_hits.fetch_add(1, std::memory_order_acq_rel) == 0) {
                    entered_p.set_value();
                }
                release_f.wait();
            });

        std::atomic<std::size_t> live_bytes{0};
        parsed_http_response resp;
        std::string worker_err;
        std::thread client_t([&]() {
            try {
                resp = http_request(
                    env.port, "GET", path, token,
                    "X-PACS-Request-Ref: " + req_ref + "\r\n", {}, &live_bytes);
            } catch (const std::exception& ex) {
                worker_err = ex.what();
            }
        });

        REQUIRE(entered_f.wait_for(std::chrono::seconds(5)) ==
                std::future_status::ready);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        // While approval is held behind the barrier: 0 bytes received and 0 new committed approvals
        CHECK(live_bytes.load(std::memory_order_acquire) == 0u);
        CHECK(env.approval_count() == before_approvals);

        release_p.set_value();
        client_t.join();
        env.server->set_protected_approval_barrier({});

        REQUIRE(worker_err.empty());
        CHECK(barrier_hits.load() == 1);
        CHECK(resp.status == 200);
        check_common_v2_headers(resp, req_ref);
        CHECK(resp.header_count("x-pacs-release-ref") == 1u);
        const std::string rel_ref = resp.header("x-pacs-release-ref");
        CHECK_FALSE(rel_ref.empty());
        CHECK(env.approval_count() == before_approvals + 1u);

        audit_reviewer_context reviewer{"auditor-v22", true};
        auto scope_res = env.store->reconstruct_scope(reviewer, rel_ref);
        REQUIRE(scope_res.is_ok());
        REQUIRE_FALSE(scope_res.value().empty());
        CHECK(scope_res.value()[0].kind == expected_target_kind);
    };

    // Authorized counts (T001), page (T002), valid empty page (T012), detail (T003)
    run_barrier_probe("/api/v2/dashboard/counts", tok_u1, "v22-counts",
                      release_target_kind::aggregate_counts);
    run_barrier_probe("/api/v2/patients", tok_u1, "v22-list",
                      release_target_kind::patient_row);
    run_barrier_probe("/api/v2/patients", tok_u0, "v22-empty-u0",
                      release_target_kind::empty_page);
    run_barrier_probe("/api/v2/patients?offset=2&limit=20", tok_u1,
                      "v22-empty-offset", release_target_kind::empty_page);
    run_barrier_probe("/api/v2/patients/" + p1_ref, tok_u1, "v22-detail",
                      release_target_kind::patient_row);

    // Pre-denied requests NEVER reach approval barrier and write 0 approvals
    std::atomic<int> denied_barrier_hits{0};
    env.server->set_protected_approval_barrier(
        [&](const release_approval_request&) {
            denied_barrier_hits.fetch_add(1, std::memory_order_relaxed);
        });
    const std::size_t approvals_before_denials = env.approval_count();

    auto r_400 = http_request(env.port, "GET", "/api/v2/patients?limit=0", tok_u1);
    auto r_401 = http_request(env.port, "GET", "/api/v2/dashboard/counts");
    auto r_403 = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_ud);
    auto r_404 = http_request(env.port, "GET", "/api/v2/patients/pref_unissued0000", tok_u1);
    auto r_cap = http_request(env.port, "GET", "/api/v2/capabilities", tok_u1);

    CHECK(r_400.status == 400);
    CHECK(r_401.status == 401);
    CHECK(r_403.status == 403);
    CHECK(r_404.status == 404);
    CHECK(r_cap.status == 200);
    CHECK(r_cap.header_count("x-pacs-release-ref") == 0u);
    CHECK(denied_barrier_hits.load() == 0);
    CHECK(env.approval_count() == approvals_before_denials);
    env.server->set_protected_approval_barrier({});
}

// ============================================================================
// V23: Store faults, collector timeout, lost ack fail closed & reconciliation
// ============================================================================

TEST_CASE("W08 V23: approval store faults, timeout, and lost ack fail closed with event_key reconciliation",
          "[web][phi][w08][v23]") {
    std::atomic<bool> collector_should_fail{false};
    live_pilot_env env(
        "phi_w08_v23",
        "https://viewer.example.test",
        true,
        [&](const release_approval_summary&) -> kcenon::pacs::VoidResult {
            if (collector_should_fail.load(std::memory_order_acquire)) {
                return kcenon::common::make_error<std::monostate>(
                    kcenon::pacs::error_codes::phi_approval_unavailable,
                    "Remote collector rejected approval", "audit");
            }
            return kcenon::common::ok();
        });
    REQUIRE(env.server->is_running());

    const int64_t now = current_epoch_s();
    const std::string tok_u1 = env.signer.make_token("U1", "sess-u1-v23", now + 3600);

    // Seed detail ref cleanly
    auto list_ok = http_request(env.port, "GET", "/api/v2/patients", tok_u1,
                                "X-PACS-Request-Ref: v23-seed\r\n");
    REQUIRE(list_ok.status == 200);
    const auto refs = extract_all_patient_refs(list_ok.body);
    REQUIRE(refs.size() == 2u);
    const std::string p3_ref = refs[1];

    const std::vector<std::string> phi_markers{"TEST-001", "TEST-002", "TEST-003",
                                               "SAMPLE^A",
                                               "\xED\x95\xA9\xEC\x84\xB1^\xEC\x8B\x9C\xED\x97\x98"};

    // Pre-commit store faults: short_write, storage_full, commit_failure, sync_failure
    const std::vector<release_store_fault> pre_commit_faults{
        release_store_fault::short_write,
        release_store_fault::storage_full,
        release_store_fault::commit_failure,
        release_store_fault::sync_failure,
    };

    for (const auto f : pre_commit_faults) {
        const std::size_t before = env.approval_count();
        env.faults->arm(f, true);
        auto r = http_request(env.port, "GET", "/api/v2/patients", tok_u1,
                              "X-PACS-Request-Ref: v23-fault\r\n");
        CHECK(r.status == 503);
        check_common_v2_headers(r, "v23-fault");
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        CHECK(r.body.find("APPROVAL_UNAVAILABLE") != std::string::npos);
        CHECK(count_marker_hits(r.body, phi_markers) == 0u);
        CHECK(env.faults->hit_count(f) >= 1u);
        CHECK(env.approval_count() == before);
    }

    // Remote collector rejection (T049 counts, T051 list, T053 detail)
    collector_should_fail.store(true, std::memory_order_release);
    for (const std::string& path :
         {std::string("/api/v2/dashboard/counts"),
          std::string("/api/v2/patients"),
          "/api/v2/patients/" + p3_ref}) {
        auto r = http_request(env.port, "GET", path, tok_u1,
                              "X-PACS-Request-Ref: v23-collector-rej\r\n");
        CHECK(r.status == 503);
        check_common_v2_headers(r, "v23-collector-rej");
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        CHECK(r.body.find("APPROVAL_UNAVAILABLE") != std::string::npos);
        CHECK(count_marker_hits(r.body, phi_markers) == 0u);
    }
    collector_should_fail.store(false, std::memory_order_release);

    // Collector timeout -> 503 APPROVAL_UNCONFIRMED, 0 protected bytes
    env.faults->arm(release_store_fault::collector_delay, true);
    auto r_timeout = http_request(env.port, "GET", "/api/v2/dashboard/counts",
                                  tok_u1, "X-PACS-Request-Ref: v23-timeout\r\n");
    CHECK(r_timeout.status == 503);
    CHECK(r_timeout.header_count("x-pacs-release-ref") == 0u);
    CHECK(r_timeout.body.find("APPROVAL_UNCONFIRMED") != std::string::npos);
    CHECK(count_marker_hits(r_timeout.body, phi_markers) == 0u);

    // Lost acknowledgement after durable commit (T050 counts, T052 list, T054 detail)
    for (const std::string& path :
         {std::string("/api/v2/dashboard/counts"),
          std::string("/api/v2/patients"),
          "/api/v2/patients/" + p3_ref}) {
        std::string captured_event_key;
        env.server->set_protected_approval_barrier(
            [&](const release_approval_request& req) {
                captured_event_key = req.event_key;
            });
        env.faults->arm(release_store_fault::ack_lost_after_commit, true);
        auto r = http_request(env.port, "GET", path, tok_u1,
                              "X-PACS-Request-Ref: v23-acklost\r\n");
        env.server->set_protected_approval_barrier({});

        CHECK(r.status == 503);
        check_common_v2_headers(r, "v23-acklost");
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        CHECK(r.body.find("APPROVAL_UNCONFIRMED") != std::string::npos);
        CHECK(count_marker_hits(r.body, phi_markers) == 0u);
        REQUIRE_FALSE(captured_event_key.empty());

        auto rec = env.store->reconcile_by_event_key(captured_event_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->reconcile_required == true);
        CHECK(rec.value()->latest_delivery_state.value_or("") == "unknown");
    }
}

// ============================================================================
// V24: Post-approval scope/policy/snapshot/serializer binding & unsent outcome
// ============================================================================

TEST_CASE("W08 V24: post-approval scope, policy, revocation, stale snapshot, and serializer failure reject output and record not_sent",
          "[web][phi][w08][v24]") {
    live_pilot_env env("phi_w08_v24");
    REQUIRE(env.server->is_running());

    const int64_t now = current_epoch_s();
    const std::string tok_u1 = env.signer.make_token("U1", "sess-u1-v24", now + 3600);
    const std::vector<std::string> phi_markers{"TEST-001", "TEST-003", "SAMPLE^A",
                                               "\xED\x95\xA9\xEC\x84\xB1^\xEC\x8B\x9C\xED\x97\x98"};

    auto list_seed = http_request(env.port, "GET", "/api/v2/patients", tok_u1,
                                  "X-PACS-Request-Ref: v24-seed\r\n");
    REQUIRE(list_seed.status == 200);
    const auto refs = extract_all_patient_refs(list_seed.body);
    REQUIRE(refs.size() == 2u);
    const std::string p3_ref = refs[1];

    // 1. Scope shrinks (field patient_name removed) after approval, before output
    {
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
            env.policy->strip_patient_name_field("U1", true);
        });
        auto r = http_request(env.port, "GET", "/api/v2/patients/" + p3_ref,
                              tok_u1, "X-PACS-Request-Ref: v24-scope\r\n");
        env.server->set_protected_post_approval_hook({});
        env.policy->strip_patient_name_field("U1", false);

        CHECK(r.status >= 400);
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        CHECK(count_marker_hits(r.body, phi_markers) == 0u);
        REQUIRE_FALSE(ev_key.empty());
        auto rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->latest_delivery_state.value_or("") == "not_sent");
    }

    // 2. Policy revision changes after approval, before output
    {
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
            env.policy->set_revision("synthetic_2");
        });
        auto r = http_request(env.port, "GET", "/api/v2/patients", tok_u1,
                              "X-PACS-Request-Ref: v24-policy\r\n");
        env.server->set_protected_post_approval_hook({});
        env.policy->set_revision("synthetic_1");

        CHECK(r.status == 503);
        CHECK(r.body.find("POLICY_UNAVAILABLE") != std::string::npos);
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        CHECK(count_marker_hits(r.body, phi_markers) == 0u);
        auto rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->latest_delivery_state.value_or("") == "not_sent");
    }

    // 3. Stale snapshot rejected when snapshot validity fence advances after approval
    {
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
            env.policy->set_minimum_valid_snapshot_id(p.snapshot_id() + 1u);
        });
        auto r = http_request(env.port, "GET", "/api/v2/dashboard/counts",
                              tok_u1, "X-PACS-Request-Ref: v24-stale\r\n");
        env.server->set_protected_post_approval_hook({});
        env.policy->set_minimum_valid_snapshot_id(0u);

        CHECK(r.status == 503);
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        CHECK(r.body.find("total_patients") == std::string::npos);
        auto rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->latest_delivery_state.value_or("") == "not_sent");
    }

    // 4. Serializer failure after approval (T055 -> 500, delivery=not_sent, 0 protected bytes)
    {
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
        });
        env.server->arm_protected_transport_fault(
            protected_transport_fault::serializer_failed_after_approval, true);
        auto r = http_request(env.port, "GET", "/api/v2/patients/" + p3_ref,
                              tok_u1, "X-PACS-Request-Ref: v24-t055\r\n");
        env.server->set_protected_post_approval_hook({});

        CHECK(r.status == 500);
        check_common_v2_headers(r, "v24-t055");
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        CHECK(r.body.find("INTERNAL_ERROR") != std::string::npos);
        CHECK(count_marker_hits(r.body, phi_markers) == 0u);
        auto rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->latest_delivery_state.value_or("") == "not_sent");
    }

    // 5. Direct unit check: single-use release_permit cannot be consumed twice
    {
        auto scoped = std::make_shared<scoped_patient_storage>(*env.db);
        auto stop_flag = std::make_shared<std::atomic<bool>>(false);
        protected_patient_read_service svc(
            make_pilot_protected_config(), scoped, env.policy, env.store,
            stop_flag);
        auto ctx = env.make_verified_ctx_for_ref("U1", "sess-permit-unit",
                                                 now + 3600);
        auto scope = env.policy->resolve_scope(ctx).value();
        auto counts = scoped->query_counts(scope).value();

        release_approval_request areq;
        areq.event_key = "ev-single-use-unit";
        areq.operation_ref = "req-unit";
        areq.attempt_id = "att-unit";
        areq.subject = "U1";
        areq.session_id = "sess-permit-unit";
        areq.recipient = "test_client";
        areq.purpose = "test_read";
        areq.policy_revision = "synthetic_1";
        areq.operation = release_operation_kind::counts;
        areq.snapshot_id = counts.snapshot_id;
        areq.expires_at_epoch_s = now + 3600;
        release_scope_target tgt;
        tgt.kind = release_target_kind::aggregate_counts;
        tgt.patient_count = counts.total_patients;
        tgt.study_count = counts.total_studies;
        tgt.field_mask = "total_patients,total_studies";
        areq.targets.push_back(tgt);
        auto receipt = env.store->record_approval(areq);
        REQUIRE(receipt.is_ok());

        auto permit = svc.make_permit_for_test(receipt.value(), areq);
        auto first = restricted_release_writer::write_counts(
            std::move(permit), ctx, scope, counts, 0u, 1024u);
        REQUIRE(first.is_ok());
        // Moved-from / already-consumed permit MUST be rejected on reuse
        auto second = restricted_release_writer::write_counts(
            std::move(permit), ctx, scope, counts, 0u, 1024u);
        CHECK(second.is_err());
    }

    // 6. Session revocation after approval rejects output and records not_sent
    {
        const std::string tok_rev =
            env.signer.make_token("U1", "sess-revoke-mid", now + 3600);
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
            env.policy->revoke_session("sess-revoke-mid");
        });
        auto r = http_request(env.port, "GET", "/api/v2/dashboard/counts",
                              tok_rev, "X-PACS-Request-Ref: v24-revoke\r\n");
        env.server->set_protected_post_approval_hook({});

        CHECK(r.status == 401);
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        auto rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->latest_delivery_state.value_or("") == "not_sent");
    }
}

// ============================================================================
// V25: Live T001-T064 matrix, HEAD, OPTIONS, CORS, and uniform safe 404
// ============================================================================

TEST_CASE("W08 V25: live T001-T064 contract matrix, HEAD/OPTIONS/CORS, and uniform safe 404",
          "[web][phi][w08][v25]") {
    live_pilot_env env("phi_w08_v25", "https://viewer.example.test");
    REQUIRE(env.server->is_running());

    const int64_t now = current_epoch_s();
    const std::string tok_u1 = env.signer.make_token("U1", "sess-u1", now + 3600);
    const std::string tok_u2 = env.signer.make_token("U2", "sess-u2", now + 3600);
    const std::string tok_u0 = env.signer.make_token("U0", "sess-u0", now + 3600);
    const std::string tok_ud = env.signer.make_token("UD", "sess-ud", now + 3600);
    const std::string tok_ua = env.signer.make_token("UA", "sess-ua", now + 3600);

    std::set<std::string> seen_release_refs;
    auto check_approved = [&](const parsed_http_response& r,
                              const std::string& req_ref) {
        REQUIRE(r.status == 200);
        check_common_v2_headers(r, req_ref);
        CHECK(r.header_count("x-pacs-release-ref") == 1u);
        const std::string rel = r.header("x-pacs-release-ref");
        CHECK_FALSE(rel.empty());
        CHECK(seen_release_refs.insert(rel).second);
        // Blocked keys never appear
        CHECK(r.body.find("\"pk\"") == std::string::npos);
        CHECK(r.body.find("\"other_ids\"") == std::string::npos);
        CHECK(r.body.find("\"ethnic_group\"") == std::string::npos);
        CHECK(r.body.find("\"comments\"") == std::string::npos);
    };

    // T001-T003, T005: U1 counts, list, details (P1, P3)
    auto t001 = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u1, "X-PACS-Request-Ref: T001\r\n");
    check_approved(t001, "T001");
    CHECK(t001.body == R"({"total_patients":2,"total_studies":3})");

    auto t002 = http_request(env.port, "GET", "/api/v2/patients", tok_u1, "X-PACS-Request-Ref: T002\r\n");
    check_approved(t002, "T002");
    CHECK(t002.body.find("TEST-001") != std::string::npos);
    CHECK(t002.body.find("TEST-003") != std::string::npos);
    CHECK(t002.body.find("TEST-002") == std::string::npos);
    CHECK(t002.body.find("birth_date") == std::string::npos);
    CHECK(t002.body.find(R"("count":2,"total":2)") != std::string::npos);
    const auto u1_refs = extract_all_patient_refs(t002.body);
    REQUIRE(u1_refs.size() == 2u);

    auto t003 = http_request(env.port, "GET", "/api/v2/patients/" + u1_refs[0], tok_u1, "X-PACS-Request-Ref: T003\r\n");
    check_approved(t003, "T003");
    CHECK(t003.body.find("TEST-001") != std::string::npos);
    CHECK(t003.body.find("20000101") != std::string::npos);
    CHECK(t003.body.find("\"sex\"") == std::string::npos);

    auto t005 = http_request(env.port, "GET", "/api/v2/patients/" + u1_refs[1], tok_u1, "X-PACS-Request-Ref: T005\r\n");
    check_approved(t005, "T005");
    CHECK(t005.body.find("TEST-003") != std::string::npos);
    CHECK(t005.body.find("\xED\x95\xA9\xEC\x84\xB1^\xEC\x8B\x9C\xED\x97\x98") != std::string::npos);

    // T006-T007, T009-T010: U2 counts, list (omits patient_name), details (P2, P3)
    auto t006 = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u2, "X-PACS-Request-Ref: T006\r\n");
    check_approved(t006, "T006");
    CHECK(t006.body == R"({"total_patients":2,"total_studies":1})");

    auto t007 = http_request(env.port, "GET", "/api/v2/patients", tok_u2, "X-PACS-Request-Ref: T007\r\n");
    check_approved(t007, "T007");
    CHECK(t007.body.find("TEST-002") != std::string::npos);
    CHECK(t007.body.find("TEST-003") != std::string::npos);
    CHECK(t007.body.find("TEST-001") == std::string::npos);
    CHECK(t007.body.find("patient_name") == std::string::npos);
    CHECK(t007.body.find("SAMPLE^A") == std::string::npos);
    const auto u2_refs = extract_all_patient_refs(t007.body);
    REQUIRE(u2_refs.size() == 2u);

    auto t009 = http_request(env.port, "GET", "/api/v2/patients/" + u2_refs[0], tok_u2, "X-PACS-Request-Ref: T009\r\n");
    check_approved(t009, "T009");
    CHECK(t009.body.find("TEST-002") != std::string::npos);
    CHECK(t009.body.find("patient_name") == std::string::npos);
    CHECK(t009.body.find("birth_date") == std::string::npos);

    auto t010 = http_request(env.port, "GET", "/api/v2/patients/" + u2_refs[1], tok_u2, "X-PACS-Request-Ref: T010\r\n");
    check_approved(t010, "T010");
    CHECK(t010.body.find("TEST-003") != std::string::npos);
    CHECK(t010.body.find("patient_name") == std::string::npos);

    // T011-T012: U0 empty counts and empty list (200 OK distinct from 403)
    auto t011 = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u0, "X-PACS-Request-Ref: T011\r\n");
    check_approved(t011, "T011");
    CHECK(t011.body == R"({"total_patients":0,"total_studies":0})");

    auto t012 = http_request(env.port, "GET", "/api/v2/patients", tok_u0, "X-PACS-Request-Ref: T012\r\n");
    check_approved(t012, "T012");
    CHECK(t012.body == R"({"data":[],"pagination":{"count":0,"total":0}})");

    // T016-T020: UD operation denied (403 Forbidden)
    CHECK(http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_ud).status == 403);
    CHECK(http_request(env.port, "GET", "/api/v2/patients", tok_ud).status == 403);
    CHECK(http_request(env.port, "GET", "/api/v2/patients/pref_unissued1", tok_ud).status == 403);
    CHECK(http_request(env.port, "GET", "/api/v2/patients/pref_unissued2", tok_ud).status == 403);
    CHECK(http_request(env.port, "GET", "/api/v2/patients/pref_unissued3", tok_ud).status == 403);

    // T021-T025: UA full access (3 patients, 4 studies, detail includes sex)
    auto t021 = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_ua, "X-PACS-Request-Ref: T021\r\n");
    check_approved(t021, "T021");
    CHECK(t021.body == R"({"total_patients":3,"total_studies":4})");

    auto t022 = http_request(env.port, "GET", "/api/v2/patients", tok_ua, "X-PACS-Request-Ref: T022\r\n");
    check_approved(t022, "T022");
    const auto ua_refs = extract_all_patient_refs(t022.body);
    REQUIRE(ua_refs.size() == 3u);
    for (std::size_t idx = 0; idx < 3u; ++idx) {
        auto det = http_request(env.port, "GET", "/api/v2/patients/" + ua_refs[idx], tok_ua);
        check_approved(det, "");
        CHECK(det.body.find(R"("sex":"O")") != std::string::npos);
    }

    // T026-T031: Pagination and filters
    auto t026 = http_request(env.port, "GET", "/api/v2/patients?limit=1&offset=0", tok_u1);
    check_approved(t026, "");
    CHECK(t026.body.find("TEST-001") != std::string::npos);
    CHECK(t026.body.find(R"("count":1,"total":2)") != std::string::npos);

    auto t027 = http_request(env.port, "GET", "/api/v2/patients?limit=1&offset=1", tok_u1);
    check_approved(t027, "");
    CHECK(t027.body.find("TEST-003") != std::string::npos);
    CHECK(t027.body.find(R"("count":1,"total":2)") != std::string::npos);

    auto t028 = http_request(env.port, "GET", "/api/v2/patients?limit=20&offset=2", tok_u1);
    check_approved(t028, "");
    CHECK(t028.body == R"({"data":[],"pagination":{"count":0,"total":2}})");

    auto t029 = http_request(env.port, "GET", "/api/v2/patients?patient_name=SAMPLE*", tok_u1);
    check_approved(t029, "");
    CHECK(t029.body.find("TEST-001") != std::string::npos);
    CHECK(t029.body.find(R"("count":1,"total":1)") != std::string::npos);

    auto t030 = http_request(env.port, "GET", "/api/v2/patients?patient_id=TEST-002", tok_u1);
    check_approved(t030, "");
    CHECK(t030.body == R"({"data":[],"pagination":{"count":0,"total":0}})");

    auto t031 = http_request(env.port, "GET", "/api/v2/patients?patient_id=TEST-003", tok_u2);
    check_approved(t031, "");
    CHECK(t031.body.find("TEST-003") != std::string::npos);
    CHECK(t031.body.find("patient_name") == std::string::npos);

    // T032-T037: Invalid query parameters -> 400 Bad Request, no release ref
    for (const std::string& bad_q : {
             std::string("/api/v2/patients?limit=0"),
             std::string("/api/v2/patients?limit=101"),
             std::string("/api/v2/patients?limit=many"),
             std::string("/api/v2/patients?offset=-1"),
             std::string("/api/v2/patients?offset=18446744073709551616"),
             std::string("/api/v2/patients?limit=10&limit=20"),
             std::string("/api/v2/patients?unknown_param=1")}) {
        auto r = http_request(env.port, "GET", bad_q, tok_u1);
        CHECK(r.status == 400);
        check_common_v2_headers(r);
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
    }

    // T038-T039: Unpermitted filter/sort -> 403 Forbidden
    CHECK(http_request(env.port, "GET", "/api/v2/patients?patient_name=SAMPLE*", tok_u2).status == 403);
    CHECK(http_request(env.port, "GET", "/api/v2/patients?sort_by=patient_name", tok_u2).status == 403);

    // T004, T008, T013-T015, T040-T043: ALL reference failure modes share identical safe 404 body
    auto ctx_u1 = env.make_verified_ctx_for_ref("U1", "sess-u1", now + 3600);
    const std::string u1_p2_removed_ref =
        env.server->issue_protected_patient_ref(ctx_u1, env.ids.p2);
    const std::string u1_p3_expired_ref =
        env.server->issue_protected_patient_ref(ctx_u1, env.ids.p3, now - 60);
    auto ctx_u2 = env.make_verified_ctx_for_ref("U2", "sess-u2", now + 3600);
    const std::string u2_p1_removed_ref =
        env.server->issue_protected_patient_ref(ctx_u2, env.ids.p1);
    auto ctx_u0 = env.make_verified_ctx_for_ref("U0", "sess-u0", now + 3600);
    const std::string u0_p1_ref =
        env.server->issue_protected_patient_ref(ctx_u0, env.ids.p1);

    auto r_t004 = http_request(env.port, "GET", "/api/v2/patients/" + u1_p2_removed_ref, tok_u1);
    auto r_t008 = http_request(env.port, "GET", "/api/v2/patients/" + u2_p1_removed_ref, tok_u2);
    auto r_t013 = http_request(env.port, "GET", "/api/v2/patients/" + u0_p1_ref, tok_u0);
    auto r_t040 = http_request(env.port, "GET", "/api/v2/patients/" + u2_refs[1], tok_u1);  // foreign session
    auto r_t041 = http_request(env.port, "GET", "/api/v2/patients/pref_deadbeef00000000", tok_u1);
    auto r_t042 = http_request(env.port, "GET", "/api/v2/patients/" + u1_p3_expired_ref, tok_u1);
    auto r_raw_id = http_request(env.port, "GET", "/api/v2/patients/TEST-001", tok_u1);
    auto r_raw_pk = http_request(env.port, "GET", "/api/v2/patients/1", tok_u1);

    // T043: deleted target after issuing valid current-session ref
    auto temp_p = env.db->upsert_patient("TEST-DEL", "SAMPLE^DEL", "19990101", "O");
    REQUIRE(temp_p.is_ok());
    const std::string del_ref =
        env.server->issue_protected_patient_ref(ctx_u1, temp_p.value());
    REQUIRE(env.db->delete_patient("TEST-DEL").is_ok());
    auto r_t043 = http_request(env.port, "GET", "/api/v2/patients/" + del_ref, tok_u1);

    const std::string canonical_404 = r_t041.body;
    for (const auto* r404 : {&r_t004, &r_t008, &r_t013, &r_t040, &r_t041,
                             &r_t042, &r_t043, &r_raw_id, &r_raw_pk}) {
        CHECK(r404->status == 404);
        CHECK(r404->body == canonical_404);
        CHECK(r404->body.size() == canonical_404.size());
        CHECK(r404->header_count("x-pacs-release-ref") == 0u);
        check_common_v2_headers(*r404);
    }

    // T044-T048: Auth, expiry, purpose, recipient, policy unavailable
    CHECK(http_request(env.port, "GET", "/api/v2/dashboard/counts").status == 401);
    const std::string tok_exp = env.signer.make_token("U1", "sess-exp", now - 3600);
    CHECK(http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_exp).status == 401);
    const std::string tok_badp = env.signer.make_token("U1", "sess-bp", now + 3600, "pacs.read", "export");
    CHECK(http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_badp).status == 403);
    const std::string tok_badr = env.signer.make_token("U1", "sess-br", now + 3600, "pacs.read", "test_read", "rogue");
    CHECK(http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_badr).status == 403);
    env.policy->set_unavailable(true);
    CHECK(http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u1).status == 503);
    env.policy->set_unavailable(false);

    // HEAD: zero sensitive length difference across P1, P3, and missing ref
    auto h_p1 = http_request(env.port, "HEAD", "/api/v2/patients/" + u1_refs[0], tok_u1);
    auto h_p3 = http_request(env.port, "HEAD", "/api/v2/patients/" + u1_refs[1], tok_u1);
    auto h_miss = http_request(env.port, "HEAD", "/api/v2/patients/pref_missing", tok_u1);
    auto h_cap = http_request(env.port, "HEAD", "/api/v2/capabilities", tok_u1);
    CHECK(h_p1.status == 405);
    CHECK(h_p3.status == 405);
    CHECK(h_miss.status == 405);
    CHECK(h_p1.header("content-length") == "0");
    CHECK(h_p1.header("content-length") == h_p3.header("content-length"));
    CHECK(h_p1.header("content-length") == h_miss.header("content-length"));
    CHECK(h_p1.body == h_p3.body);
    CHECK(h_p1.body == h_miss.body);
    CHECK(h_p1.body.find("SAMPLE^A") == std::string::npos);
    CHECK(h_p3.body.find("TEST-003") == std::string::npos);
    CHECK(h_p1.header_count("x-pacs-release-ref") == 0u);
    CHECK(h_cap.status == 200);
    CHECK(h_cap.body.empty());
    CHECK(h_cap.header_count("x-pacs-release-ref") == 0u);

    // OPTIONS & CORS: single reviewed origin echoed; untrusted Origin omitted
    auto opt = http_request(env.port, "OPTIONS", "/api/v2/patients", {},
                            "Origin: https://viewer.example.test\r\n");
    CHECK(opt.status < 300);
    check_common_v2_headers(opt);
    CHECK(opt.header("access-control-allow-origin") ==
          "https://viewer.example.test");
    CHECK(opt.header("access-control-allow-methods") == "GET, OPTIONS");
    CHECK(opt.header("access-control-expose-headers")
              .find("X-PACS-Release-Ref") != std::string::npos);
    CHECK(opt.header_count("x-pacs-release-ref") == 0u);

    auto cors_bad = http_request(env.port, "GET", "/api/v2/capabilities", tok_u1,
                                 "Origin: https://evil.example.test\r\n");
    CHECK(cors_bad.status == 200);
    CHECK(cors_bad.header("access-control-allow-origin").empty());
    CHECK(cors_bad.header("vary") == "Origin");

    // Oversized query (>2048) & oversized headers (>8192) -> 400 INVALID_PARAMETER
    const std::string big_q =
        "/api/v2/patients?patient_id=" + std::string(2100u, 'A');
    CHECK(http_request(env.port, "GET", big_q, tok_u1).status == 400);
    const std::string big_h =
        "X-PACS-Padding: " + std::string(8300u, 'B') + "\r\n";
    CHECK(http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u1, big_h).status == 400);

    // Wildcard '*' CORS must be suppressed on protected routes
    {
        live_pilot_env wild_env("phi_w08_v25_wild", "*");
        REQUIRE(wild_env.server->is_running());
        const std::string wtok =
            wild_env.signer.make_token("U1", "sess-wild", now + 3600);
        auto wr = http_request(wild_env.port, "GET", "/api/v2/capabilities",
                               wtok, "Origin: https://any.example.test\r\n");
        CHECK(wr.status == 200);
        CHECK(wr.header("access-control-allow-origin").empty());
    }

    // Consumer correlation checks (T058-T063) over live U2 detail response
    auto live_t058 = http_request(env.port, "GET", "/api/v2/patients/" + u2_refs[1],
                                  tok_u2, "X-PACS-Request-Ref: T058\r\n");
    check_approved(live_t058, "T058");
    std::set<std::string> consumer_seen;
    auto consumer_accept = [&](const parsed_http_response& resp,
                               const std::string& expected_req,
                               bool local_sync_ok,
                               bool same_session,
                               bool strip_rel_ref,
                               bool dup_rel_ref,
                               bool wrong_req_ref) -> int {
        if (resp.status != 200 || !local_sync_ok || !same_session) {
            return 0;
        }
        const std::string got_req =
            wrong_req_ref ? std::string("req-other")
                          : resp.header("x-pacs-request-ref");
        if (got_req != expected_req) {
            return 0;
        }
        const std::string rel =
            strip_rel_ref ? std::string{} : resp.header("x-pacs-release-ref");
        if (rel.empty() || dup_rel_ref || consumer_seen.count(rel) > 0u) {
            return 0;
        }
        consumer_seen.insert(rel);
        return 1;
    };
    CHECK(consumer_accept(live_t058, "T058", true, true, false, false, false) == 1);   // T058
    CHECK(consumer_accept(live_t058, "T058", false, true, false, false, false) == 0);  // T059
    CHECK(consumer_accept(live_t058, "T058", true, true, true, false, false) == 0);    // T060
    CHECK(consumer_accept(live_t058, "T058", true, true, false, true, false) == 0);    // T061
    CHECK(consumer_accept(live_t058, "T058", true, true, false, false, true) == 0);    // T062
    CHECK(consumer_accept(live_t058, "T058", true, false, false, false, false) == 0);  // T063
}

// ============================================================================
// V26: v1/v2 generation compatibility, capability stop (T064), closed routes
// ============================================================================

TEST_CASE("W08 V26: capability negotiation stops on legacy server and pilot closes legacy, study, and DICOMweb read routes",
          "[web][phi][w08][v26]") {
    const int64_t now = current_epoch_s();

    // 1. Legacy v1 server (protected_patient_read.enabled = false): T064 stops on 404 capabilities
    {
        const uint16_t v1_port = reserve_port();
        rest_server_config v1_cfg;
        v1_cfg.bind_address = "127.0.0.1";
        v1_cfg.port = v1_port;
        v1_cfg.concurrency = 2;
        v1_cfg.protected_patient_read.enabled = false;
        rest_server v1_srv(v1_cfg);
        v1_srv.start_async();
        REQUIRE(v1_srv.is_running());

        auto cap = http_request(v1_port, "GET", "/api/v2/capabilities");
        CHECK(cap.status == 404);
        // Contract v2 client MUST stop here: zero sensitive filter or /api/v1/patients requests sent
        const bool negotiated =
            cap.status == 200 &&
            cap.body.find(R"("protected_patient_reads":true)") != std::string::npos;
        CHECK_FALSE(negotiated);
        v1_srv.stop();
    }

    // 2. Pilot v2 server: capabilities advertises v2, and all unverified legacy/study/DICOMweb read routes are closed
    {
        live_pilot_env env("phi_w08_v26");
        REQUIRE(env.server->is_running());
        const std::string tok_u1 =
            env.signer.make_token("U1", "sess-u1-v26", now + 3600,
                                  "pacs.read pacs.admin dicomweb.read");

        auto cap = http_request(env.port, "GET", "/api/v2/capabilities", tok_u1,
                                "X-PACS-Request-Ref: v26-cap\r\n");
        REQUIRE(cap.status == 200);
        check_common_v2_headers(cap, "v26-cap");
        CHECK(cap.header_count("x-pacs-release-ref") == 0u);
        CHECK(cap.body.find(R"("contract_version":"2.0")") != std::string::npos);
        CHECK(cap.body.find(R"("protected_patient_reads":true)") != std::string::npos);
        CHECK(cap.body.find(R"("legacy_patient_routes_closed":true)") != std::string::npos);
        CHECK(cap.body.find(R"("direct_qido_closed":true)") != std::string::npos);

        const std::vector<std::string> closed_paths{
            "/api/v1/patients",
            "/api/v1/patients/TEST-001",
            "/api/v1/patients/TEST-001/studies",
            "/api/v1/studies",
            "/api/v1/studies/1.2.826.0.1.3680043.8.498.1",
            "/api/v1/series/1.2.3",
            "/api/v1/worklist",
            "/dicomweb/studies",
            "/dicomweb/series",
            "/dicomweb/instances",
            "/dicomweb/studies/1.2.826.0.1.3680043.8.498.1/metadata",
            "/wado?requestType=WADO&studyUID=1.2.3",
        };
        for (const auto& p : closed_paths) {
            auto r = http_request(env.port, "GET", p, tok_u1);
            CHECK(r.status == 403);
            CHECK(r.header("cache-control") == "no-store");
            CHECK(r.body.find("ROUTE_CLOSED") != std::string::npos);
            CHECK(r.body.find("SAMPLE^A") == std::string::npos);
            CHECK(r.body.find("TEST-001") == std::string::npos);
        }

        // Unconfigured approval_store fails closed on /api/v2/* even if allow_external_disclosure=true
        const uint16_t no_store_port = reserve_port();
        rest_server_config ncfg;
        ncfg.bind_address = "127.0.0.1";
        ncfg.port = no_store_port;
        ncfg.concurrency = 2;
        ncfg.protected_patient_read = make_pilot_protected_config();
        rest_server no_store_srv(ncfg);
        no_store_srv.set_database(env.db);
        no_store_srv.set_oauth2_middleware(env.oauth);
        no_store_srv.set_patient_disclosure_policy(env.policy);
        // Intentionally omit set_release_approval_store
        no_store_srv.start_async();
        REQUIRE(no_store_srv.is_running());

        auto cap_fail = http_request(no_store_port, "GET", "/api/v2/capabilities", tok_u1);
        auto cnt_fail = http_request(no_store_port, "GET", "/api/v2/dashboard/counts", tok_u1);
        CHECK(cap_fail.status == 503);
        CHECK(cnt_fail.status == 503);
        CHECK(cnt_fail.body.find("APPROVAL_UNAVAILABLE") != std::string::npos);
        no_store_srv.stop();
    }
}

#endif  // PACS_WITH_DIGITAL_SIGNATURES
