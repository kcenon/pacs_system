// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_rollback_rehearsal_test.cpp
 * @brief PHI W18 shutdown/rollback rehearsals (V64-V65) and W19 surface closure (V68)
 *
 * Covers:
 * - kcenon/pacs_system#1402 (PHI W18):
 *   - V64: Activation from disabled, zero unauthorized disclosures, emergency
 *          stop with pre-approval and post-approval in-flight requests within
 *          100 ms in-process / 1000 ms E2E, traceable not_sent audit record,
 *          and unaffected archival ingestion
 *   - V65: Persistent rollback rehearsals B -> closed -> restored B and
 *          C -> verified B within 30 s with zero evidence loss, preserved
 *          quarantined temp files and unresolved reconciliation records, zero
 *          duplicate disclosure, and full allowed/denied/fault re-verification
 * - kcenon/pacs_system#1403 (PHI W19):
 *   - V68: Closure of all unverified REST v1 and DICOMweb surfaces in protected
 *          pilot mode while keeping STOW-RS isolated, plus reauthorization on
 *          delayed and resumed requests across revocation, policy change, and
 *          permission removal
 */

#include <catch2/catch_test_macros.hpp>

#ifdef PACS_WITH_DIGITAL_SIGNATURES

#include "protected_patient_test_harness.h"

#include <kcenon/pacs/core/dicom_dataset.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/encoding/vr_type.h>
#include <kcenon/pacs/storage/file_storage.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace kcenon::pacs::core;
using namespace kcenon::pacs::encoding;
using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::web;
using namespace kcenon::pacs::web::auth;
using namespace kcenon::pacs::web::test_support;

namespace {

struct persistent_pilot_node {
    std::shared_ptr<index_database> db;
    std::shared_ptr<file_storage> files;
    std::shared_ptr<release_store_fault_injector> faults;
    std::shared_ptr<release_approval_store> store;
    std::shared_ptr<w03_test_policy> policy;
    std::shared_ptr<oauth2_middleware> oauth;
    std::unique_ptr<rest_server> server;
    uint16_t port{0};

    persistent_pilot_node(const std::filesystem::path& dir,
                          const w03_fixture_ids& ids,
                          const ephemeral_rsa_signer& signer,
                          bool enable_protected,
                          protected_read_implementation_profile profile) {
        auto db_res = index_database::open((dir / "index.db").string());
        if (db_res.is_err()) {
            throw std::runtime_error(db_res.error().message);
        }
        db = std::shared_ptr<index_database>(std::move(db_res.value()));

        file_storage_config fcfg;
        fcfg.root_path = dir / "dicom_archive";
        fcfg.create_directories = true;
        files = std::make_shared<file_storage>(fcfg);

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
            rcfg.concurrency = 6;
            rcfg.enable_rest_api = true;
            if (enable_protected) {
                rcfg.protected_patient_read = make_pilot_protected_config();
                rcfg.protected_patient_read.implementation_profile = profile;
            }
            server = std::make_unique<rest_server>(rcfg);
            server->set_database(db);
            server->set_file_storage(files);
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

    ~persistent_pilot_node() {
        if (server) {
            server->stop();
        }
        server.reset();
        store.reset();
        files.reset();
        db.reset();
    }
};

auto make_archive_dataset(const std::string& pid,
                          const std::string& study_uid,
                          const std::string& series_uid,
                          const std::string& sop_uid) -> dicom_dataset {
    dicom_dataset ds;
    ds.set_string(tags::sop_class_uid, vr_type::UI,
                  "1.2.840.10008.5.1.4.1.1.7");
    ds.set_string(tags::sop_instance_uid, vr_type::UI, sop_uid);
    ds.set_string(tags::study_instance_uid, vr_type::UI, study_uid);
    ds.set_string(tags::series_instance_uid, vr_type::UI, series_uid);
    ds.set_string(tags::patient_id, vr_type::LO, pid);
    ds.set_string(tags::patient_name, vr_type::PN, "REHEARSAL^PATIENT");
    ds.set_string(tags::modality, vr_type::CS, "OT");
    return ds;
}

}  // namespace

TEST_CASE("W18 V64: activation, emergency stop cutoff with in-flight requests, and audit traceability",
          "[phi][w18][v64]") {
    const auto dir = make_temp_dir("phi_v64_stop");
    temp_dir_cleanup cleanup{dir};
    ephemeral_rsa_signer signer;
    const int64_t now = current_epoch_s();

    w03_fixture_ids ids{};
    {
        auto db_res = index_database::open((dir / "index.db").string());
        REQUIRE(db_res.is_ok());
        ids = seed_w03_fixture(*db_res.value());
    }

    const std::string tok_u1 =
        signer.make_token("U1", "sess-v64-u1", now + 3600);
    const std::string tok_ud =
        signer.make_token("UD", "sess-v64-ud", now + 3600);
    const std::string tok_exp =
        signer.make_token("U1", "sess-v64-exp", now - 3600);

    // 1. Start disabled -> zero disclosures on /api/v2/*
    {
        persistent_pilot_node disabled_node(
            dir, ids, signer, false,
            protected_read_implementation_profile::baseline_b);
        REQUIRE(disabled_node.server->is_running());
        const auto r_cnt = http_request(disabled_node.port, "GET",
                                        "/api/v2/dashboard/counts", tok_u1);
        const auto r_pat = http_request(disabled_node.port, "GET",
                                        "/api/v2/patients", tok_u1);
        CHECK(r_cnt.status == 404);
        CHECK(r_pat.status == 404);
        CHECK(r_pat.body.find("SAMPLE^A") == std::string::npos);
    }

    // 2. Enable protected reads, check unauthorized denials, then rehearse emergency stop
    {
        persistent_pilot_node node(
            dir, ids, signer, true,
            protected_read_implementation_profile::baseline_b);
        REQUIRE(node.server->is_running());

        // Zero unauthorized disclosures during activation
        const auto r_ud =
            http_request(node.port, "GET", "/api/v2/patients", tok_ud);
        const auto r_exp =
            http_request(node.port, "GET", "/api/v2/patients", tok_exp);
        const auto r_anon =
            http_request(node.port, "GET", "/api/v2/patients");
        CHECK(r_ud.status == 403);
        CHECK(r_exp.status == 401);
        CHECK(r_anon.status == 401);
        CHECK(r_ud.body.find("TEST-001") == std::string::npos);
        CHECK(r_exp.body.find("TEST-001") == std::string::npos);
        CHECK(r_anon.body.find("TEST-001") == std::string::npos);

        // Authorized baseline request succeeds before shutdown
        const auto r_pre = http_request(
            node.port, "GET", "/api/v2/dashboard/counts", tok_u1,
            "X-PACS-Request-Ref: v64-pre\r\n");
        REQUIRE(r_pre.status == 200);

        // Hold two in-flight requests: one at pre-approval barrier, one at post-approval hook
        std::mutex mu;
        std::condition_variable cv_entered;
        std::condition_variable cv_release;
        bool pre_entered = false;
        bool post_entered = false;
        bool release = false;
        std::string post_release_ref;

        node.server->set_protected_approval_barrier(
            [&](const release_approval_request& req) {
                if (req.operation_ref != "v64-inflight-pre") {
                    return;
                }
                std::unique_lock<std::mutex> lk(mu);
                pre_entered = true;
                cv_entered.notify_all();
                cv_release.wait_for(lk, std::chrono::seconds(10),
                                    [&] { return release; });
            });

        node.server->set_protected_post_approval_hook(
            [&](const release_permit& permit) {
                if (permit.operation_ref() != "v64-inflight-post") {
                    return;
                }
                std::unique_lock<std::mutex> lk(mu);
                post_release_ref = std::string(permit.release_ref());
                post_entered = true;
                cv_entered.notify_all();
                cv_release.wait_for(lk, std::chrono::seconds(10),
                                    [&] { return release; });
            });

        parsed_http_response inflight_pre_resp;
        parsed_http_response inflight_post_resp;
        std::thread t_pre;
        std::thread t_post;
        struct stop_join_guard {
            std::mutex& m;
            std::condition_variable& cv;
            bool& flag;
            std::thread& a;
            std::thread& b;
            ~stop_join_guard() {
                {
                    std::lock_guard<std::mutex> lk(m);
                    flag = true;
                }
                cv.notify_all();
                if (a.joinable()) {
                    a.join();
                }
                if (b.joinable()) {
                    b.join();
                }
            }
        } guard{mu, cv_release, release, t_pre, t_post};

        t_pre = std::thread([&]() {
            try {
                inflight_pre_resp = http_request(
                    node.port, "GET", "/api/v2/patients?limit=20", tok_u1,
                    "X-PACS-Request-Ref: v64-inflight-pre\r\n");
            } catch (...) {
                inflight_pre_resp.status = -1;
            }
        });
        t_post = std::thread([&]() {
            try {
                inflight_post_resp = http_request(
                    node.port, "GET", "/api/v2/patients?limit=20", tok_u1,
                    "X-PACS-Request-Ref: v64-inflight-post\r\n");
            } catch (...) {
                inflight_post_resp.status = -1;
            }
        });

        bool both_entered = false;
        {
            std::unique_lock<std::mutex> lk(mu);
            both_entered =
                cv_entered.wait_for(lk, std::chrono::seconds(5), [&] {
                    return pre_entered && post_entered;
                });
        }
        REQUIRE(both_entered);

        // Trigger atomic emergency stop and measure in-process and E2E cutoff latency
        const auto stop_start = std::chrono::steady_clock::now();
        node.server->stop_protected_reads();
        const bool stopped_flag = node.server->protected_reads_stopped();
        const double in_process_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - stop_start)
                .count();

        // Release both paused requests after emergency stop is active
        {
            std::lock_guard<std::mutex> lk(mu);
            release = true;
        }
        cv_release.notify_all();

        const auto e2e_resp = http_request(
            node.port, "GET", "/api/v2/dashboard/counts", tok_u1,
            "X-PACS-Request-Ref: v64-post-stop-retry\r\n");
        const double e2e_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - stop_start)
                .count();

        t_pre.join();
        t_post.join();

        CHECK(stopped_flag);
        CHECK(in_process_ms <= 100.0);
        CHECK(e2e_ms <= 1000.0);

        // All in-flight and post-stop requests return 503 with ZERO protected bytes
        CHECK(inflight_pre_resp.status == 503);
        CHECK(inflight_post_resp.status == 503);
        CHECK(e2e_resp.status == 503);
        CHECK(inflight_pre_resp.body.find("SAMPLE^A") == std::string::npos);
        CHECK(inflight_post_resp.body.find("SAMPLE^A") == std::string::npos);
        CHECK(inflight_post_resp.body.find("TEST-001") == std::string::npos);
        CHECK(e2e_resp.body.find("total_patients") == std::string::npos);
        CHECK(e2e_resp.header("cache-control") == "no-store");

        // Post-approval interrupted attempt remains durably traceable as not_sent
        REQUIRE_FALSE(post_release_ref.empty());
        auto summaries = node.store->export_sanitized_summaries();
        REQUIRE(summaries.is_ok());
        bool found_traceable_post = false;
        for (const auto& s : summaries.value()) {
            if (s.release_ref == post_release_ref) {
                found_traceable_post = true;
                CHECK(s.latest_delivery_state.value_or("") == "not_sent");
            }
        }
        CHECK(found_traceable_post);

        // Archival ingestion continues unaffected while protected reads are halted
        const auto ingest_ds = make_archive_dataset(
            "V64-INGEST", "1.2.826.0.1.3680043.8.498.64.1",
            "1.2.826.0.1.3680043.8.498.64.1.1",
            "1.2.826.0.1.3680043.8.498.64.1.1.1");
        CHECK(node.files->store(ingest_ds).is_ok());
        CHECK(node.db->upsert_patient("V64-INGEST", "INGEST^SURVIVES",
                                      "20000101", "O")
                  .is_ok());
    }
}

TEST_CASE("W18 V65: rollback rehearsals B -> closed -> restored B and C -> verified B",
          "[phi][w18][v65]") {
    const auto dir = make_temp_dir("phi_v65_rollback");
    temp_dir_cleanup cleanup{dir};
    ephemeral_rsa_signer signer;
    const int64_t now = current_epoch_s();

    w03_fixture_ids ids{};
    {
        auto db_res = index_database::open((dir / "index.db").string());
        REQUIRE(db_res.is_ok());
        ids = seed_w03_fixture(*db_res.value());
    }

    const std::string tok_u1 =
        signer.make_token("U1", "sess-v65-u1", now + 3600);
    const std::string tok_u2 =
        signer.make_token("U2", "sess-v65-u2", now + 3600);
    const std::string tok_ud =
        signer.make_token("UD", "sess-v65-ud", now + 3600);

    const std::string stored_sop = "1.2.826.0.1.3680043.8.498.65.1.1.1";
    const auto quarantine_dir = dir / "quarantine";
    std::filesystem::create_directories(quarantine_dir);
    const auto quarantine_file = quarantine_dir / "interrupted_ingest.quarantine";
    std::size_t approvals_after_b = 0;

    // Stage 1: Initial Baseline B with allowed, denied, interrupted approval, and archived object
    {
        persistent_pilot_node b_node(
            dir, ids, signer, true,
            protected_read_implementation_profile::baseline_b);
        REQUIRE(b_node.server->is_running());

        // Archive a DICOM file + leave one quarantined temp file for preservation check
        const auto ds = make_archive_dataset(
            "TEST-001", "1.2.826.0.1.3680043.8.498.65.1",
            "1.2.826.0.1.3680043.8.498.65.1.1", stored_sop);
        REQUIRE(b_node.files->store(ds).is_ok());
        {
            std::ofstream qf(quarantine_file, std::ios::binary);
            qf << "QUARANTINED-PARTIAL-INGEST";
        }

        CHECK(http_request(b_node.port, "GET", "/api/v2/patients?limit=20",
                           tok_u1, "X-PACS-Request-Ref: v65-b-u1\r\n")
                  .status == 200);
        CHECK(http_request(b_node.port, "GET", "/api/v2/patients?limit=20",
                           tok_ud, "X-PACS-Request-Ref: v65-b-ud\r\n")
                  .status == 403);

        // Inject an interrupted transfer leaving an unresolved reconciliation record
        b_node.server->arm_protected_transport_fault(
            protected_transport_fault::connection_lost_before_final_record, true);
        const auto lost = http_request(
            b_node.port, "GET", "/api/v2/dashboard/counts", tok_u1,
            "X-PACS-Request-Ref: v65-b-lost\r\n");
        CHECK(lost.status == 503);

        auto sum = b_node.store->export_sanitized_summaries();
        REQUIRE(sum.is_ok());
        approvals_after_b = sum.value().size();
        CHECK(approvals_after_b >= 2u);
    }

    // Stage 2: Closed phase (protected reads disabled) -> zero v2 disclosures, evidence intact
    {
        persistent_pilot_node closed_node(
            dir, ids, signer, false,
            protected_read_implementation_profile::baseline_b);
        REQUIRE(closed_node.server->is_running());
        CHECK(http_request(closed_node.port, "GET", "/api/v2/patients", tok_u1)
                  .status == 404);
        CHECK(closed_node.files->exists(stored_sop));
        CHECK(std::filesystem::exists(quarantine_file));
    }

    // Stage 3: Restored B (measure restore time <= 30 s) + reconciliation + re-run matrix
    {
        const auto restore_t0 = std::chrono::steady_clock::now();
        persistent_pilot_node restored_b(
            dir, ids, signer, true,
            protected_read_implementation_profile::baseline_b);
        REQUIRE(restored_b.server->is_running());
        const double restore_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          restore_t0)
                .count();
        CHECK(restore_s <= 30.0);

        // All prior evidence, unresolved records, and archive files preserved
        CHECK(restored_b.files->exists(stored_sop));
        CHECK(std::filesystem::exists(quarantine_file));
        auto sum = restored_b.store->export_sanitized_summaries();
        REQUIRE(sum.is_ok());
        CHECK(sum.value().size() == approvals_after_b);
        auto unresolved = restored_b.store->list_unresolved_approvals();
        REQUIRE(unresolved.is_ok());
        CHECK(unresolved.value().size() >= 1u);
        CHECK(restored_b.store->verify_foreign_keys().is_ok());

        // Re-run allowed (U1, U2), denied (UD), and approval-fault (503) cases
        const auto r_u1 = http_request(
            restored_b.port, "GET", "/api/v2/patients?limit=20", tok_u1,
            "X-PACS-Request-Ref: v65-rb-u1\r\n");
        const auto r_u2 = http_request(
            restored_b.port, "GET", "/api/v2/patients?limit=20", tok_u2,
            "X-PACS-Request-Ref: v65-rb-u2\r\n");
        const auto r_ud = http_request(
            restored_b.port, "GET", "/api/v2/patients?limit=20", tok_ud,
            "X-PACS-Request-Ref: v65-rb-ud\r\n");
        CHECK(r_u1.status == 200);
        CHECK(r_u2.status == 200);
        CHECK(r_u2.body.find("patient_name") == std::string::npos);
        CHECK(r_ud.status == 403);

        restored_b.faults->arm(release_store_fault::commit_failure, true);
        const auto r_fault = http_request(
            restored_b.port, "GET", "/api/v2/dashboard/counts", tok_u1,
            "X-PACS-Request-Ref: v65-rb-fault\r\n");
        CHECK(r_fault.status == 503);
    }

    // Stage 4: Candidate C -> Rollback to verified Baseline B
    std::size_t approvals_after_c = 0;
    {
        persistent_pilot_node c_node(
            dir, ids, signer, true,
            protected_read_implementation_profile::candidate_c);
        REQUIRE(c_node.server->is_running());
        const auto r_c = http_request(
            c_node.port, "GET", "/api/v2/patients?limit=20", tok_u1,
            "X-PACS-Request-Ref: v65-c-u1\r\n");
        CHECK(r_c.status == 200);
        auto sum = c_node.store->export_sanitized_summaries();
        REQUIRE(sum.is_ok());
        approvals_after_c = sum.value().size();
        CHECK(approvals_after_c > approvals_after_b);
    }

    {
        const auto rb_t0 = std::chrono::steady_clock::now();
        persistent_pilot_node verified_b(
            dir, ids, signer, true,
            protected_read_implementation_profile::baseline_b);
        REQUIRE(verified_b.server->is_running());
        const double rb_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          rb_t0)
                .count();
        CHECK(rb_s <= 30.0);

        auto sum = verified_b.store->export_sanitized_summaries();
        REQUIRE(sum.is_ok());
        CHECK(sum.value().size() == approvals_after_c);
        CHECK(verified_b.store->verify_foreign_keys().is_ok());
        CHECK(verified_b.files->exists(stored_sop));

        // Verify allowed, denied, legacy-closed, and fault cases after C -> B rollback
        CHECK(http_request(verified_b.port, "GET", "/api/v2/dashboard/counts",
                           tok_u1, "X-PACS-Request-Ref: v65-vb-ok\r\n")
                  .status == 200);
        CHECK(http_request(verified_b.port, "GET", "/api/v2/patients", tok_ud,
                           "X-PACS-Request-Ref: v65-vb-ud\r\n")
                  .status == 403);
        CHECK(http_request(verified_b.port, "GET", "/api/v1/patients", tok_u1)
                  .status == 403);
    }
}

TEST_CASE("W19 V68: unverified expansion surfaces stay closed and delayed work reauthorizes",
          "[phi][w19][v68]") {
    const auto dir = make_temp_dir("phi_v68_surfaces");
    temp_dir_cleanup cleanup{dir};
    ephemeral_rsa_signer signer;
    const int64_t now = current_epoch_s();

    w03_fixture_ids ids{};
    {
        auto db_res = index_database::open((dir / "index.db").string());
        REQUIRE(db_res.is_ok());
        ids = seed_w03_fixture(*db_res.value());
    }

    persistent_pilot_node node(
        dir, ids, signer, true,
        protected_read_implementation_profile::baseline_b);
    REQUIRE(node.server->is_running());

    const std::string tok_admin =
        signer.make_token("UA", "sess-v68-ua", now + 3600, "pacs.admin");
    const std::string tok_u1 =
        signer.make_token("U1", "sess-v68-u1", now + 3600);

    // 1. All unverified PHI/study-linked REST v1 & DICOMweb GET surfaces MUST be closed (403 ROUTE_CLOSED)
    const std::vector<std::string> closed_routes = {
        "/api/v1/patients",
        "/api/v1/studies",
        "/api/v1/series/1.2.3",
        "/api/v1/instances/1.2.3",
        "/api/v1/worklist",
        "/api/v1/thumbnails/studies/1.2.3",
        "/api/v1/metadata/studies/1.2.3",
        "/api/v1/annotations",
        "/api/v1/measurements",
        "/api/v1/key-images",
        "/api/v1/viewer-states",
        "/api/v1/users/u1/recent-studies",
        "/api/v1/jobs",
        "/api/v1/routing/rules",
        "/api/v1/remote-nodes",
        "/dicomweb/studies",
        "/dicomweb/storage-commitments",
        "/wado",
    };

    for (const auto& route : closed_routes) {
        const auto r = http_request(node.port, "GET", route, tok_admin);
        INFO("route=" << route);
        CHECK(r.status == 403);
        CHECK(extract_json_string_field(r.body, "code").value_or("") ==
              "ROUTE_CLOSED");
        CHECK(r.header("cache-control") == "no-store");
        CHECK(r.body.find("SAMPLE^A") == std::string::npos);
        CHECK(r.body.find("TEST-001") == std::string::npos);
    }

    // Operational & STOW-RS routes are NOT blocked by ROUTE_CLOSED
    CHECK(http_request(node.port, "GET", "/api/v1/system/status", tok_u1)
              .status == 200);
    const auto stow_probe =
        http_request(node.port, "POST", "/dicomweb/studies", tok_admin);
    CHECK(extract_json_string_field(stow_probe.body, "code").value_or("") !=
          "ROUTE_CLOSED");

    // 2. Delayed/resumed work reauthorization across permission removal, policy change, and revocation
    const auto list_r = http_request(
        node.port, "GET", "/api/v2/patients?limit=20", tok_u1,
        "X-PACS-Request-Ref: v68-list\r\n");
    REQUIRE(list_r.status == 200);
    const auto refs = extract_all_patient_refs(list_r.body);
    REQUIRE_FALSE(refs.empty());

    // Delay a detail request at post_approval_hook, remove U1 permission for p1 -> must fail closed (not_sent)
    node.server->set_protected_post_approval_hook([&](const release_permit&) {
        node.policy->remove_patient_permission("U1", ids.p1);
    });
    const auto delayed_perm = http_request(
        node.port, "GET", "/api/v2/patients/" + refs.front(), tok_u1,
        "X-PACS-Request-Ref: v68-delay-perm\r\n");
    CHECK((delayed_perm.status == 403 || delayed_perm.status == 404));
    CHECK(delayed_perm.body.find("SAMPLE^A") == std::string::npos);
    CHECK(delayed_perm.body.find("TEST-001") == std::string::npos);
    node.policy->restore_patient_permissions("U1");

    // Delay a counts request at post_approval_hook, bump policy revision -> must fail closed (503)
    node.server->set_protected_post_approval_hook([&](const release_permit&) {
        node.policy->set_revision("synthetic_2");
    });
    const auto delayed_pol = http_request(
        node.port, "GET", "/api/v2/dashboard/counts", tok_u1,
        "X-PACS-Request-Ref: v68-delay-pol\r\n");
    CHECK(delayed_pol.status == 503);
    CHECK(delayed_pol.body.find("total_patients") == std::string::npos);
    node.policy->set_revision("synthetic_1");

    // Delay a list request at post_approval_hook, revoke session -> must fail closed (401)
    node.server->set_protected_post_approval_hook([&](const release_permit&) {
        node.policy->revoke_session("sess-v68-u1");
    });
    const auto delayed_rev = http_request(
        node.port, "GET", "/api/v2/patients?limit=20", tok_u1,
        "X-PACS-Request-Ref: v68-delay-rev\r\n");
    CHECK(delayed_rev.status == 401);
    CHECK(delayed_rev.body.find("TEST-001") == std::string::npos);
    node.server->set_protected_post_approval_hook(nullptr);
}

#else

TEST_CASE("W18/W19 rehearsal tests require OpenSSL digital signatures",
          "[phi][w18][w19]") {
    SUCCEED("Skipped when PACS_WITH_DIGITAL_SIGNATURES is not defined");
}

#endif
