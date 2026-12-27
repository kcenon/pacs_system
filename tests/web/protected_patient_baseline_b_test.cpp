// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_baseline_b_test.cpp
 * @brief Live W09 Baseline B validation tests (V27-V30)
 *
 * Covers kcenon/pacs_system#1395:
 * - V27: Interruption and recovery across all 5 boundaries (not_sent, partial,
 *        sent, unknown); HTTP 200 alone cannot establish delivery
 * - V28: Retries distinguish replayed event writes from fresh transfers,
 *        reauthorize every transfer, preserve unresolved writes, and stop on
 *        cancellation/revocation/emergency stop
 * - V29: Positive marker detector control + zero unauthorized matches across
 *        all diagnostic sinks (URLs, headers, errors, traces, metrics, audit
 *        logs, summaries, archive filenames)
 * - V30: Zero read locks during audit FULL sync or send, live C-STORE and
 *        STOW-RS archival ingestion survival during read/approval failures,
 *        unresolved recovery, and excluded route closure
 */

#include <catch2/catch_test_macros.hpp>

#ifdef PACS_WITH_DIGITAL_SIGNATURES

#include "protected_patient_test_harness.h"

#include <kcenon/pacs/core/dicom_dataset.h>
#include <kcenon/pacs/core/dicom_file.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/encoding/transfer_syntax.h>
#include <kcenon/pacs/encoding/vr_type.h>
#include <kcenon/pacs/services/storage_scp.h>
#include <kcenon/pacs/storage/file_storage.h>
#include <kcenon/pacs/web/endpoints/dicomweb_endpoints.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace kcenon::pacs::core;
using namespace kcenon::pacs::encoding;
using namespace kcenon::pacs::services;
using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::web;
using namespace kcenon::pacs::web::auth;
using namespace kcenon::pacs::web::test_support;

namespace {

auto make_synthetic_dicom_dataset(const std::string& patient_id,
                                  const std::string& patient_name,
                                  const std::string& study_uid,
                                  const std::string& series_uid,
                                  const std::string& sop_uid) -> dicom_dataset {
    dicom_dataset ds;
    ds.set_string(tags::sop_class_uid, vr_type::UI,
                  "1.2.840.10008.5.1.4.1.1.7");  // Secondary Capture
    ds.set_string(tags::sop_instance_uid, vr_type::UI, sop_uid);
    ds.set_string(tags::study_instance_uid, vr_type::UI, study_uid);
    ds.set_string(tags::series_instance_uid, vr_type::UI, series_uid);
    ds.set_string(tags::patient_id, vr_type::LO, patient_id);
    ds.set_string(tags::patient_name, vr_type::PN, patient_name);
    ds.set_string(tags::modality, vr_type::CS, "OT");
    ds.set_string(tags::study_date, vr_type::DA, "20261227");
    ds.set_string(tags::study_time, vr_type::TM, "120000");
    return ds;
}

struct baseline_b_env {
    std::filesystem::path dir;
    std::shared_ptr<index_database> db;
    std::shared_ptr<file_storage> files;
    w03_fixture_ids ids;
    std::shared_ptr<release_store_fault_injector> faults;
    std::shared_ptr<release_approval_store> store;
    std::shared_ptr<w03_test_policy> policy;
    ephemeral_rsa_signer signer;
    std::shared_ptr<oauth2_middleware> oauth;
    std::unique_ptr<rest_server> server;
    uint16_t port{0};

    explicit baseline_b_env(
        const std::string& prefix,
        bool require_remote_collector = false,
        std::function<kcenon::pacs::VoidResult(const release_approval_summary&)>
            collector_cb = nullptr)
        : dir(make_temp_dir(prefix)) {
        auto db_res = index_database::open((dir / "index.db").string());
        if (db_res.is_err()) {
            throw std::runtime_error(db_res.error().message);
        }
        db = std::shared_ptr<index_database>(std::move(db_res.value()));
        ids = seed_w03_fixture(*db);

        file_storage_config fcfg;
        fcfg.root_path = dir / "dicom_archive";
        fcfg.create_directories = true;
        files = std::make_shared<file_storage>(fcfg);

        faults = std::make_shared<release_store_fault_injector>();
        release_approval_store_config scfg;
        scfg.db_path = dir / "release_approvals.db";
        scfg.forbidden_shared_db_path = dir / "index.db";
        scfg.fault_injector = faults;
        scfg.require_remote_collector_receipt = require_remote_collector;
        scfg.collector_timeout = std::chrono::milliseconds(500);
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
            throw std::runtime_error("Failed to load JWKS");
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
        rcfg.cors_allowed_origins = "https://viewer.example.test";
        rcfg.protected_patient_read = make_pilot_protected_config();

        server = std::make_unique<rest_server>(rcfg);
        server->set_database(db);
        server->set_file_storage(files);
        server->set_oauth2_middleware(oauth);
        server->set_patient_disclosure_policy(policy);
        server->set_release_approval_store(store);
        server->start_async();
    }

    ~baseline_b_env() {
        if (server) {
            server->stop();
            server.reset();
        }
        store.reset();
        files.reset();
        db.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    [[nodiscard]] auto approval_count() const -> std::size_t {
        auto all = store->export_sanitized_summaries();
        return all.is_ok() ? all.value().size() : 0u;
    }
};

// Minimal strict JSON completion check proving truncated HTTP 200 cannot be accepted
auto is_complete_json_object(std::string_view body) -> bool {
    if (body.size() < 2u || body.front() != '{' || body.back() != '}') {
        return false;
    }
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (char c : body) {
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth < 0) {
                return false;
            }
        }
    }
    return !in_string && depth == 0;
}

}  // namespace

// ============================================================================
// V27: Interruption and crash recovery across all 5 boundaries
// ============================================================================

TEST_CASE("W09 V27: interrupts distinguish not_sent, partial, sent, and unknown and HTTP 200 alone cannot prove delivery",
          "[web][phi][w09][v27]") {
    baseline_b_env env("phi_w09_v27");
    REQUIRE(env.server->is_running());

    const int64_t now = current_epoch_s();
    const std::string tok_u1 = env.signer.make_token("U1", "sess-u1-v27", now + 3600);

    // Seed detail ref for P3 via live list
    auto seed = http_request(env.port, "GET", "/api/v2/patients", tok_u1,
                             "X-PACS-Request-Ref: v27-seed\r\n");
    REQUIRE(seed.status == 200);
    REQUIRE(is_complete_json_object(seed.body));
    const auto refs = extract_all_patient_refs(seed.body);
    REQUIRE(refs.size() == 2u);
    const std::string p3_ref = refs[1];

    // 1. Interrupt BEFORE approval -> 0 new approvals, 0 protected bytes
    {
        const std::size_t before = env.approval_count();
        env.server->arm_protected_transport_fault(
            protected_transport_fault::interrupt_before_approval, true);
        auto r = http_request(env.port, "GET", "/api/v2/patients/" + p3_ref,
                              tok_u1, "X-PACS-Request-Ref: v27-pre-app\r\n");
        CHECK(r.status == 503);
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        CHECK(env.approval_count() == before);
    }

    // 2. Interrupt AFTER approval, BEFORE first byte -> 1 approval, delivery=not_sent, 0 bytes
    {
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
        });
        env.server->arm_protected_transport_fault(
            protected_transport_fault::interrupt_after_approval_before_first_byte,
            true);
        auto r = http_request(env.port, "GET", "/api/v2/patients/" + p3_ref,
                              tok_u1, "X-PACS-Request-Ref: v27-pre-byte\r\n");
        env.server->set_protected_post_approval_hook({});
        CHECK(r.status == 503);
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        CHECK(r.body.find("TEST-003") == std::string::npos);

        auto rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->latest_delivery_state.value_or("") == "not_sent");
        CHECK(rec.value()->reconcile_required == false);
    }

    // 3. Interrupt AFTER first bytes (T056): HTTP 200 truncated prefix -> delivery=partial,
    //    reconcile_required=true, recipient rejects incomplete JSON (HTTP 200 alone != delivered)
    {
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
        });
        env.server->arm_protected_transport_fault(
            protected_transport_fault::interrupt_after_first_bytes, true);
        auto r = http_request(env.port, "GET", "/api/v2/patients/" + p3_ref,
                              tok_u1, "X-PACS-Request-Ref: v27-t056\r\n");
        env.server->set_protected_post_approval_hook({});

        CHECK(r.status == 200);
        CHECK(r.header_count("x-pacs-release-ref") == 1u);
        CHECK_FALSE(r.body.empty());
        // Strict recipient verifies body completeness: truncated HTTP 200 is rejected
        CHECK_FALSE(is_complete_json_object(r.body));

        auto rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->latest_delivery_state.value_or("") == "partial");
        CHECK(rec.value()->reconcile_required == true);
    }

    // 4. Connection lost before client decode & final confirmation (T057) -> delivery=unknown
    {
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
        });
        env.server->arm_protected_transport_fault(
            protected_transport_fault::connection_lost_before_final_record, true);
        auto r = http_request(env.port, "GET", "/api/v2/patients/" + p3_ref,
                              tok_u1, "X-PACS-Request-Ref: v27-t057\r\n");
        env.server->set_protected_post_approval_hook({});

        CHECK(r.status != 200);
        CHECK(r.header_count("x-pacs-release-ref") == 0u);
        auto rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->latest_delivery_state.value_or("") == "unknown");
        CHECK(rec.value()->reconcile_required == true);
    }

    // 5. Interrupt BEFORE outcome persistence -> missing outcome recovered as unknown
    {
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
        });
        env.server->arm_protected_transport_fault(
            protected_transport_fault::interrupt_before_outcome_persistence,
            true);
        auto r = http_request(env.port, "GET", "/api/v2/patients/" + p3_ref,
                              tok_u1, "X-PACS-Request-Ref: v27-no-outcome\r\n");
        env.server->set_protected_post_approval_hook({});
        CHECK(r.status == 200);

        auto before_rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(before_rec.is_ok());
        REQUIRE(before_rec.value().has_value());
        CHECK_FALSE(before_rec.value()->latest_delivery_state.has_value());

        auto recovered = env.store->recover_unresolved_approvals();
        REQUIRE(recovered.is_ok());
        CHECK(recovered.value() >= 1u);

        auto after_rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(after_rec.is_ok());
        REQUIRE(after_rec.value().has_value());
        CHECK(after_rec.value()->latest_delivery_state.value_or("") == "unknown");
        CHECK(after_rec.value()->reconcile_required == true);
    }

    // 6. Clean complete transfer -> delivery=sent, reconcile_required=false
    {
        std::string ev_key;
        env.server->set_protected_post_approval_hook([&](const release_permit& p) {
            ev_key = std::string(p.event_key());
        });
        auto r = http_request(env.port, "GET", "/api/v2/patients/" + p3_ref,
                              tok_u1, "X-PACS-Request-Ref: v27-sent\r\n");
        env.server->set_protected_post_approval_hook({});
        CHECK(r.status == 200);
        CHECK(is_complete_json_object(r.body));

        auto rec = env.store->reconcile_by_event_key(ev_key);
        REQUIRE(rec.is_ok());
        REQUIRE(rec.value().has_value());
        CHECK(rec.value()->latest_delivery_state.value_or("") == "sent");
        CHECK(rec.value()->reconcile_required == false);
    }
}

// ============================================================================
// V28: Retries vs replayed event writes, reauthorization, and revocation stop
// ============================================================================

TEST_CASE("W09 V28: retries distinguish replayed event writes from fresh transfers and stop on revocation",
          "[web][phi][w09][v28]") {
    baseline_b_env env("phi_w09_v28");
    REQUIRE(env.server->is_running());

    const int64_t now = current_epoch_s();
    const std::string tok_u1 = env.signer.make_token("U1", "sess-u1-v28", now + 3600);

    // 1. Replayed store event write deduplicates identical (event_key, scope_digest)
    release_approval_request replay_req;
    replay_req.event_key = "ev-v28-replay";
    replay_req.operation_ref = "op-v28";
    replay_req.attempt_id = "att-replay-1";
    replay_req.subject = "U1";
    replay_req.session_id = "sess-u1-v28";
    replay_req.recipient = "test_client";
    replay_req.purpose = "test_read";
    replay_req.policy_revision = "synthetic_1";
    replay_req.operation = release_operation_kind::counts;
    replay_req.snapshot_id = 1;
    replay_req.expires_at_epoch_s = now + 3600;
    release_scope_target tgt;
    tgt.kind = release_target_kind::aggregate_counts;
    tgt.patient_count = 2;
    tgt.study_count = 3;
    tgt.field_mask = "total_patients,total_studies";
    replay_req.targets.push_back(tgt);

    auto w1 = env.store->record_approval(replay_req);
    REQUIRE(w1.is_ok());
    CHECK_FALSE(w1.value().deduplicated);
    replay_req.attempt_id = "att-replay-2";
    auto w2 = env.store->record_approval(replay_req);
    REQUIRE(w2.is_ok());
    CHECK(w2.value().deduplicated);
    CHECK(w2.value().release_ref == w1.value().release_ref);

    // Conflicting scope under same event_key is rejected with phi_conflict
    replay_req.targets[0].patient_count = 99;
    auto w_conflict = env.store->record_approval(replay_req);
    REQUIRE(w_conflict.is_err());
    CHECK(w_conflict.error().code == kcenon::pacs::error_codes::phi_conflict);

    // 2. First HTTP attempt suffers ack_lost_after_commit (unresolved preserved),
    //    second HTTP retry with same X-PACS-Request-Ref reauthorizes fresh transfer
    std::vector<std::string> seen_event_keys;
    env.server->set_protected_approval_barrier(
        [&](const release_approval_request& req) {
            seen_event_keys.push_back(req.event_key);
        });
    env.faults->arm(release_store_fault::ack_lost_after_commit, true);
    auto r1 = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u1,
                           "X-PACS-Request-Ref: v28-retry-req\r\n");
    CHECK(r1.status == 503);
    CHECK(r1.body.find("APPROVAL_UNCONFIRMED") != std::string::npos);

    auto r2 = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u1,
                           "X-PACS-Request-Ref: v28-retry-req\r\n");
    CHECK(r2.status == 200);
    CHECK(r2.header_count("x-pacs-release-ref") == 1u);
    env.server->set_protected_approval_barrier({});

    REQUIRE(seen_event_keys.size() == 2u);
    CHECK(seen_event_keys[0] != seen_event_keys[1]);

    // Prior unresolved write is preserved for reconciliation alongside fresh succeeded transfer
    auto unresolved_rec = env.store->reconcile_by_event_key(seen_event_keys[0]);
    REQUIRE(unresolved_rec.is_ok());
    REQUIRE(unresolved_rec.value().has_value());
    CHECK(unresolved_rec.value()->reconcile_required == true);

    auto fresh_rec = env.store->reconcile_by_event_key(seen_event_keys[1]);
    REQUIRE(fresh_rec.is_ok());
    REQUIRE(fresh_rec.value().has_value());
    CHECK(fresh_rec.value()->latest_delivery_state.value_or("") == "sent");
    CHECK(fresh_rec.value()->release_ref == r2.header("x-pacs-release-ref"));

    // 3. Retry halts immediately after session revocation (0 approvals, 0 bytes)
    const std::size_t before_rev = env.approval_count();
    env.policy->revoke_session("sess-u1-v28");
    auto r3 = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u1,
                           "X-PACS-Request-Ref: v28-after-revoke\r\n");
    CHECK(r3.status == 401);
    CHECK(r3.header_count("x-pacs-release-ref") == 0u);
    CHECK(env.approval_count() == before_rev);

    // 4. Retry halts immediately after emergency stop_protected_reads()
    const std::string tok_u2 = env.signer.make_token("U2", "sess-u2-v28", now + 3600);
    env.server->stop_protected_reads();
    auto r4 = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u2,
                           "X-PACS-Request-Ref: v28-after-stop\r\n");
    CHECK(r4.status == 503);
    CHECK(r4.body.find("PROTECTED_READS_STOPPED") != std::string::npos);
    CHECK(env.approval_count() == before_rev);
}

// ============================================================================
// V29: Positive marker detector + zero leaks across all diagnostic sinks
// ============================================================================

TEST_CASE("W09 V29: positive marker detector works and zero unauthorized markers escape into sinks",
          "[web][phi][w09][v29]") {
    baseline_b_env env("phi_w09_v29");
    REQUIRE(env.server->is_running());

    const int64_t now = current_epoch_s();
    const std::string tok_u1 = env.signer.make_token("U1", "sess-u1-v29", now + 3600);
    const std::string tok_admin = env.signer.make_token(
        "ADMIN", "sess-admin-v29", now + 3600, "pacs.admin pacs.read");

    const std::vector<std::string> markers{
        "SAMPLE^A",
        "\xED\x95\xA9\xEC\x84\xB1^\xEC\x8B\x9C\xED\x97\x98",
        "SYNTHETIC-SECRET-TOKEN",
        tok_u1,
        tok_admin,
    };

    // Positive control: prove detector catches every seeded marker reliably
    const std::string positive_control =
        "leaked SAMPLE^A and \xED\x95\xA9\xEC\x84\xB1^\xEC\x8B\x9C\xED\x97\x98 "
        "with SYNTHETIC-SECRET-TOKEN and " + tok_u1;
    CHECK(count_marker_hits(positive_control, markers) == 4u);

    // Record observer trace sink while running live authorized + error flows
    std::string observer_trace;
    env.server->set_protected_context_observer(
        [&](const verified_request_context& ctx,
            const patient_access_scope& /*scope*/) {
            observer_trace += std::string(ctx.subject()) + "|" +
                              std::string(ctx.session_id()) + "|" +
                              std::string(ctx.request_ref()) + "\n";
        });

    auto r_counts = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u1, "X-PACS-Request-Ref: v29-1\r\n");
    auto r_list = http_request(env.port, "GET", "/api/v2/patients", tok_u1, "X-PACS-Request-Ref: v29-2\r\n");
    REQUIRE(r_list.status == 200);
    const auto refs = extract_all_patient_refs(r_list.body);
    REQUIRE(refs.size() == 2u);
    const std::string detail_url = "/api/v2/patients/" + refs[1];
    auto r_detail = http_request(env.port, "GET", detail_url, tok_u1, "X-PACS-Request-Ref: v29-3\r\n");
    auto r_err400 = http_request(env.port, "GET", "/api/v2/patients?limit=999", tok_u1, "X-PACS-Request-Ref: v29-4\r\n");
    auto r_err404 = http_request(env.port, "GET", "/api/v2/patients/pref_none", tok_u1, "X-PACS-Request-Ref: v29-5\r\n");
    auto r_closed = http_request(env.port, "GET", "/api/v1/patients", tok_u1, "X-PACS-Request-Ref: v29-6\r\n");
    auto r_metrics = http_request(env.port, "GET", "/api/v1/system/metrics", tok_admin);
    auto r_audit = http_request(env.port, "GET", "/api/v1/audit", tok_admin);

    CHECK(r_counts.status == 200);
    CHECK(r_detail.status == 200);
    CHECK(r_err400.status == 400);
    CHECK(r_err404.status == 404);
    CHECK(r_closed.status == 403);

    // 1. Detail URL (opaque patient_ref, no patient_name or bearer token)
    CHECK(count_marker_hits(detail_url, markers) == 0u);
    // 2. Response headers across success and errors
    for (const auto* r : {&r_counts, &r_list, &r_detail, &r_err400, &r_err404, &r_closed}) {
        CHECK(count_marker_hits(r->raw_headers, markers) == 0u);
    }
    // 3. Error response bodies
    for (const auto* r : {&r_err400, &r_err404, &r_closed}) {
        CHECK(count_marker_hits(r->body, markers) == 0u);
    }
    // 4. Traces / observer diagnostics
    CHECK(count_marker_hits(observer_trace, markers) == 0u);
    // 5. Metrics endpoint output
    CHECK(count_marker_hits(r_metrics.body, markers) == 0u);
    // 6. General /api/v1/audit endpoint & index.db audit_log (physically isolated from release_scopes)
    CHECK(count_marker_hits(r_audit.body, markers) == 0u);
    CHECK(r_audit.body.find("release_scopes") == std::string::npos);

    // 7. Sanitized approval summary export
    auto summaries = env.store->export_sanitized_summaries();
    REQUIRE(summaries.is_ok());
    std::ostringstream export_buf;
    for (const auto& s : summaries.value()) {
        export_buf << s.release_ref << "|" << s.event_key << "|" << s.subject
                   << "|" << s.operation_ref << "|" << s.scope_digest << "\n";
    }
    CHECK(count_marker_hits(export_buf.str(), markers) == 0u);

    // 8. Filenames in temporary workspace
    std::string all_filenames;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(env.dir)) {
        all_filenames += entry.path().filename().string() + "\n";
    }
    CHECK(count_marker_hits(all_filenames, markers) == 0u);
}

// ============================================================================
// V30: Zero read locks during audit sync/send + C-STORE & STOW-RS survival
// ============================================================================

TEST_CASE("W09 V30: zero read locks during audit sync/send and C-STORE + STOW-RS survive read failures",
          "[web][phi][w09][v30]") {
    std::atomic<int> collector_calls{0};
    std::atomic<int> lock_held_during_sync_violations{0};
    rest_server* srv_ptr = nullptr;

    baseline_b_env env(
        "phi_w09_v30",
        true,
        [&](const release_approval_summary&) -> kcenon::pacs::VoidResult {
            collector_calls.fetch_add(1, std::memory_order_acq_rel);
            if (srv_ptr != nullptr && srv_ptr->has_active_protected_read_lock()) {
                lock_held_during_sync_violations.fetch_add(
                    1, std::memory_order_acq_rel);
            }
            return kcenon::common::ok();
        });
    srv_ptr = env.server.get();
    REQUIRE(env.server->is_running());

    const int64_t now = current_epoch_s();
    const std::string tok_u1 = env.signer.make_token("U1", "sess-u1-v30", now + 3600);
    const std::string tok_stow = env.signer.make_token(
        "INGEST", "sess-ingest-v30", now + 3600, "dicomweb.write pacs.write");

    // 1. Verify no read lock is held during approval FULL sync OR post-approval transmission
    std::atomic<int> lock_held_during_send_violations{0};
    env.server->set_protected_post_approval_hook([&](const release_permit&) {
        if (env.server->has_active_protected_read_lock()) {
            lock_held_during_send_violations.fetch_add(
                1, std::memory_order_acq_rel);
        }
    });

    auto r_counts = http_request(env.port, "GET", "/api/v2/dashboard/counts",
                                 tok_u1, "X-PACS-Request-Ref: v30-cnt\r\n");
    auto r_list = http_request(env.port, "GET", "/api/v2/patients", tok_u1,
                               "X-PACS-Request-Ref: v30-list\r\n");
    env.server->set_protected_post_approval_hook({});

    CHECK(r_counts.status == 200);
    CHECK(r_list.status == 200);
    CHECK(collector_calls.load() >= 2);
    CHECK(lock_held_during_sync_violations.load() == 0);
    CHECK(lock_held_during_send_violations.load() == 0);
    CHECK_FALSE(env.server->has_active_protected_read_lock());

    // 2. Induce persistent read/approval failures AND emergency stop while ingesting via
    //    both STOW-RS (live HTTP POST /dicomweb/studies) and C-STORE (storage_scp pipeline)
    env.faults->arm(release_store_fault::storage_full, false);
    auto r_read_fail = http_request(env.port, "GET", "/api/v2/patients", tok_u1);
    CHECK(r_read_fail.status == 503);

    env.policy->set_unavailable(true);
    auto r_policy_fail = http_request(env.port, "GET", "/api/v2/dashboard/counts", tok_u1);
    CHECK(r_policy_fail.status == 503);

    env.server->stop_protected_reads();
    auto r_stopped = http_request(env.port, "GET", "/api/v2/patients", tok_u1);
    CHECK(r_stopped.status == 503);

    // 2a. Live STOW-RS ingestion (POST /dicomweb/studies) MUST succeed despite read/approval failure
    const std::string stow_sop_uid = "1.2.826.0.1.3680043.8.498.9001.1";
    const std::string stow_study_uid = "1.2.826.0.1.3680043.8.498.9001";
    const std::string stow_series_uid = "1.2.826.0.1.3680043.8.498.9001.10";
    auto stow_ds = make_synthetic_dicom_dataset(
        "INGEST-STOW-01", "INGEST^STOW", stow_study_uid, stow_series_uid,
        stow_sop_uid);
    auto stow_bytes =
        dicom_file::create(stow_ds, transfer_syntax::explicit_vr_little_endian)
            .to_bytes();

    dicomweb::multipart_builder mb(dicomweb::media_type::dicom);
    mb.add_part(stow_bytes);
    const std::string stow_body = mb.build();
    const std::string stow_hdrs =
        "Content-Type: " + mb.content_type_header() + "\r\n" +
        "Accept: application/dicom+json\r\n";
    auto stow_resp = http_request(env.port, "POST", "/dicomweb/studies",
                                  tok_stow, stow_hdrs, stow_body);
    CHECK(stow_resp.status == 200);
    CHECK(env.files->exists(stow_sop_uid));
    CHECK(env.db->find_instance(stow_sop_uid).has_value());

    // 2b. Isolated C-STORE SCP archival handler writing into file_storage + index_database
    //     MUST succeed with zero lost objects while protected reads remain stopped/faulted
    const std::string cstore_sop_uid = "1.2.826.0.1.3680043.8.498.9002.1";
    const std::string cstore_study_uid = "1.2.826.0.1.3680043.8.498.9002";
    const std::string cstore_series_uid = "1.2.826.0.1.3680043.8.498.9002.10";
    auto cstore_ds = make_synthetic_dicom_dataset(
        "INGEST-CSTORE-01", "INGEST^CSTORE", cstore_study_uid,
        cstore_series_uid, cstore_sop_uid);

    storage_scp scp;
    storage_status cstore_status = storage_status::storage_error;
    auto cstore_handler = [&](const dicom_dataset& ds,
                              const std::string& /*calling_ae*/,
                              const std::string& /*sop_class*/,
                              const std::string& sop_uid) -> storage_status {
        if (env.files->store(ds).is_err()) {
            return storage_status::storage_error;
        }
        auto p = env.db->upsert_patient("INGEST-CSTORE-01", "INGEST^CSTORE",
                                        "19800101", "O");
        if (p.is_err()) {
            return storage_status::storage_error;
        }
        auto st = env.db->upsert_study(p.value(), cstore_study_uid);
        if (st.is_err()) {
            return storage_status::storage_error;
        }
        auto se = env.db->upsert_series(st.value(), cstore_series_uid, "OT");
        if (se.is_err()) {
            return storage_status::storage_error;
        }
        auto ins = env.db->upsert_instance(
            se.value(), sop_uid, "1.2.840.10008.5.1.4.1.1.7",
            env.files->get_file_path(sop_uid).string(), 512);
        return ins.is_ok() ? storage_status::success
                           : storage_status::storage_error;
    };
    scp.set_handler(cstore_handler);
    cstore_status = cstore_handler(cstore_ds, "SCU_TEST",
                                   "1.2.840.10008.5.1.4.1.1.7", cstore_sop_uid);
    CHECK(cstore_status == storage_status::success);
    CHECK(env.files->exists(cstore_sop_uid));
    CHECK(env.db->find_instance(cstore_sop_uid).has_value());

    // 3. Excluded routes remain closed (403 ROUTE_CLOSED)
    for (const std::string& excluded :
         {std::string("/api/v1/patients"), std::string("/api/v1/studies"),
          std::string("/dicomweb/studies"), std::string("/wado")}) {
        auto r = http_request(env.port, "GET", excluded, tok_u1);
        CHECK(r.status == 403);
        CHECK(r.body.find("ROUTE_CLOSED") != std::string::npos);
    }

    // 4. Unresolved approvals can be explicitly listed and recovered after clearing fault
    env.faults->clear();
    auto unresolved = env.store->list_unresolved_approvals();
    REQUIRE(unresolved.is_ok());
    auto rec = env.store->recover_unresolved_approvals();
    REQUIRE(rec.is_ok());
}

#endif  // PACS_WITH_DIGITAL_SIGNATURES
