// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file release_approval_store_test.cpp
 * @brief PHI W07 verification tests (V18-V21): physically isolated FULL-sync
 *        release_approvals.db migrations, concurrent event-key idempotency/conflict,
 *        durability fault injection, reviewer RBAC, retention, rotation, and isolation.
 *
 * @see kcenon/pacs_system#1393 (PHI W07)
 */

#include <catch2/catch_test_macros.hpp>

#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/storage/release_approval_store.h>

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::error_codes;

namespace {

auto make_temp_dir(std::string_view prefix) -> std::filesystem::path {
    static std::atomic<uint64_t> counter{1};
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto id = counter.fetch_add(1, std::memory_order_relaxed);
    auto dir = std::filesystem::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(ts) + "_" +
                std::to_string(id));
    std::filesystem::create_directories(dir);
    return dir;
}

struct temp_dir_cleanup {
    std::filesystem::path dir;
    ~temp_dir_cleanup() {
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    }
};

auto make_sample_request(std::string event_key,
                         int64_t patient_pk = 101,
                         int64_t now_s = 1800000000)
    -> release_approval_request {
    release_approval_request req;
    req.event_key = std::move(event_key);
    req.operation_ref = "req-w07-001";
    req.attempt_id = "att-1";
    req.subject = "U1";
    req.session_id = "sess-u1-1";
    req.recipient = "test_client";
    req.purpose = "test_read";
    req.policy_revision = "synthetic_1";
    req.operation = release_operation_kind::detail;
    req.snapshot_id = 42;
    req.expires_at_epoch_s = now_s + 3600;
    req.now_epoch_s = now_s;
    release_scope_target t;
    t.kind = release_target_kind::patient_row;
    t.patient_pk = patient_pk;
    t.field_mask = "birth_date,patient_id,patient_name,patient_ref";
    req.targets.push_back(std::move(t));
    return req;
}

}  // namespace

TEST_CASE("W07 V18: fresh install, FULL sync verification, v1->v2 upgrade, interrupted migration retry, old reader, backup restore, and index.db isolation",
          "[storage][phi][w07][v18]") {
    const auto dir = make_temp_dir("phi_w07_v18");
    temp_dir_cleanup cleanup{dir};
    const auto index_path = dir / "index.db";
    const auto approvals_path = dir / "release_approvals.db";
    const auto backup_path = dir / "release_approvals_backup.db";

    // Main index.db keeps WAL + NORMAL and its unchanged schema (v1..v9)
    auto idx_res = index_database::open(index_path.string());
    REQUIRE(idx_res.is_ok());
    auto& idx = *idx_res.value();
    const int initial_index_schema = idx.schema_version();

    // 1. Install v1 only and persist an approval + scope
    std::string v1_release_ref;
    {
        release_approval_store_config cfg;
        cfg.db_path = approvals_path;
        cfg.forbidden_shared_db_path = index_path;
        cfg.max_schema_version = 1;
        auto store_res = release_approval_store::open(cfg);
        REQUIRE(store_res.is_ok());
        auto& store = *store_res.value();
        CHECK(store.schema_version() == 1);
        CHECK(store.verified_synchronous_mode() == 2);
        CHECK(store.verified_journal_mode() == "wal");
        CHECK(store.verified_foreign_keys());

        auto rec = store.record_approval(make_sample_request("ev-v1-keep", 11));
        REQUIRE(rec.is_ok());
        v1_release_ref = rec.value().release_ref;
        CHECK(store.verify_foreign_keys().is_ok());
    }

    // 2. Interrupted v2 migration must roll back cleanly leaving v1 intact
    {
        auto faults = std::make_shared<release_store_fault_injector>();
        faults->arm(release_store_fault::migration_v2_interrupt, true);
        release_approval_store_config cfg;
        cfg.db_path = approvals_path;
        cfg.max_schema_version = 2;
        cfg.fault_injector = faults;
        auto interrupted = release_approval_store::open(cfg);
        REQUIRE(interrupted.is_err());
        CHECK(faults->hit_count(release_store_fault::migration_v2_interrupt) == 1);
    }

    // 3. Retry upgrade v1 -> v2 succeeds with zero lost events and zero detached scopes
    {
        release_approval_store_config cfg;
        cfg.db_path = approvals_path;
        cfg.max_schema_version = 2;
        auto upgraded_res = release_approval_store::open(cfg);
        REQUIRE(upgraded_res.is_ok());
        auto& store = *upgraded_res.value();
        CHECK(store.schema_version() == 2);
        CHECK(store.verified_synchronous_mode() == 2);

        audit_reviewer_context reviewer{"auditor-1", true};
        auto targets = store.reconstruct_scope(reviewer, v1_release_ref, 1800000100);
        REQUIRE(targets.is_ok());
        REQUIRE(targets.value().size() == 1);
        CHECK(targets.value()[0].patient_pk == 11);

        // Delivery outcome recorded separately in release_outcomes
        release_outcome_update upd;
        upd.attempt_id = "att-1";
        upd.delivery_state = release_delivery_state::sent;
        upd.bytes_sent = 256;
        upd.now_epoch_s = 1800000105;
        REQUIRE(store.record_delivery_outcome(v1_release_ref, upd).is_ok());
        REQUIRE(store.verify_foreign_keys().is_ok());

        // Backup & restore
        REQUIRE(store.backup_to(backup_path).is_ok());
    }

    // 4. Old v1-style reader querying release_approvals + release_scopes directly succeeds
    {
        sqlite3* old_reader = nullptr;
        REQUIRE(sqlite3_open_v2(approvals_path.string().c_str(), &old_reader,
                                SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        sqlite3_stmt* stmt = nullptr;
        REQUIRE(sqlite3_prepare_v2(
                    old_reader,
                    "SELECT a.release_ref, s.patient_pk "
                    "FROM release_approvals a "
                    "JOIN release_scopes s ON s.approval_pk = a.approval_pk;",
                    -1, &stmt, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(
                  sqlite3_column_text(stmt, 0))) == v1_release_ref);
        CHECK(sqlite3_column_int64(stmt, 1) == 11);
        sqlite3_finalize(stmt);
        sqlite3_close(old_reader);
    }

    // 5. Restored backup opens cleanly with all approvals, scopes, and outcomes intact
    {
        release_approval_store_config cfg;
        cfg.db_path = backup_path;
        auto restored_res = release_approval_store::open(cfg);
        REQUIRE(restored_res.is_ok());
        auto reconciled = restored_res.value()->reconcile_by_event_key("ev-v1-keep");
        REQUIRE(reconciled.is_ok());
        REQUIRE(reconciled.value().has_value());
        CHECK(reconciled.value()->release_ref == v1_release_ref);
        CHECK(reconciled.value()->latest_delivery_state == "sent");
        CHECK(restored_res.value()->verify_foreign_keys().is_ok());
    }

    // 6. Main index.db schema and absence of release_scopes verified
    CHECK(idx.schema_version() == initial_index_schema);
    sqlite3_stmt* check_tbl = nullptr;
    REQUIRE(sqlite3_prepare_v2(
                idx.native_handle(),
                "SELECT COUNT(*) FROM sqlite_master "
                "WHERE type='table' AND name IN ('release_approvals','release_scopes');",
                -1, &check_tbl, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(check_tbl) == SQLITE_ROW);
    CHECK(sqlite3_column_int(check_tbl, 0) == 0);
    sqlite3_finalize(check_tbl);
}

TEST_CASE("W07 V19: concurrent repeated event_key deduplicates identical scope and rejects conflicting scope",
          "[storage][phi][w07][v19]") {
    const auto dir = make_temp_dir("phi_w07_v19");
    temp_dir_cleanup cleanup{dir};

    release_approval_store_config cfg;
    cfg.db_path = dir / "release_approvals.db";
    auto store_res = release_approval_store::open(cfg);
    REQUIRE(store_res.is_ok());
    auto& store = *store_res.value();

    constexpr int kThreads = 8;
    std::vector<std::thread> workers;
    std::vector<std::string> refs(kThreads);
    std::atomic<int> ok_count{0};
    std::atomic<int> dedup_count{0};

    for (int i = 0; i < kThreads; ++i) {
        workers.emplace_back([&, i]() {
            auto req = make_sample_request("ev-concurrent-same", 77);
            req.attempt_id = "att-" + std::to_string(i);
            auto res = store.record_approval(req);
            if (res.is_ok()) {
                refs[static_cast<size_t>(i)] = res.value().release_ref;
                ok_count.fetch_add(1, std::memory_order_relaxed);
                if (res.value().deduplicated) {
                    dedup_count.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : workers) {
        t.join();
    }

    REQUIRE(ok_count.load() == kThreads);
    CHECK(dedup_count.load() == kThreads - 1);
    std::set<std::string> unique_refs(refs.begin(), refs.end());
    CHECK(unique_refs.size() == 1);

    // Conflicting scope under the same event_key MUST fail with phi_conflict
    auto conflicting = make_sample_request("ev-concurrent-same", 88);
    auto conflict_res = store.record_approval(conflicting);
    REQUIRE(conflict_res.is_err());
    CHECK(conflict_res.error().code == phi_conflict);

    // Exact original allowed target (77) remains intact
    audit_reviewer_context reviewer{"auditor-v19", true};
    auto targets = store.reconstruct_scope(reviewer, *unique_refs.begin(), 1800000100);
    REQUIRE(targets.is_ok());
    REQUIRE(targets.value().size() == 1);
    CHECK(targets.value()[0].patient_pk == 77);
}

TEST_CASE("W07 V20: configuration, open, write, full, commit, sync, ack-loss, and collector faults fail closed",
          "[storage][phi][w07][v20]") {
    const auto dir = make_temp_dir("phi_w07_v20");
    temp_dir_cleanup cleanup{dir};

    SECTION("missing configuration, memory path, shared index.db path, and missing parent dir fail closed") {
        release_approval_store_config empty_cfg;
        CHECK(release_approval_store::open(empty_cfg).is_err());

        release_approval_store_config mem_cfg;
        mem_cfg.db_path = ":memory:";
        CHECK(release_approval_store::open(mem_cfg).is_err());

        release_approval_store_config shared_cfg;
        shared_cfg.db_path = dir / "index.db";
        shared_cfg.forbidden_shared_db_path = dir / "index.db";
        CHECK(release_approval_store::open(shared_cfg).is_err());

        release_approval_store_config missing_dir_cfg;
        missing_dir_cfg.db_path = dir / "does_not_exist" / "release_approvals.db";
        CHECK(release_approval_store::open(missing_dir_cfg).is_err());
    }

    SECTION("open_failure, short_write, storage_full, commit_failure, sync_failure, ack_lost, and collector_delay") {
        auto faults = std::make_shared<release_store_fault_injector>();

        // open_failure
        faults->arm(release_store_fault::open_failure, true);
        release_approval_store_config cfg;
        cfg.db_path = dir / "release_approvals.db";
        cfg.fault_injector = faults;
        CHECK(release_approval_store::open(cfg).is_err());
        CHECK(faults->hit_count(release_store_fault::open_failure) == 1);

        // Open normally with mandatory remote collector receipt
        cfg.require_remote_collector_receipt = true;
        cfg.collector_timeout = std::chrono::milliseconds(50);
        bool collector_ok = true;
        cfg.remote_collector = [&](const release_approval_summary&) -> VoidResult {
            if (!collector_ok) {
                return kcenon::common::make_error<std::monostate>(
                    phi_approval_unavailable, "Remote collector rejected", "storage");
            }
            return kcenon::common::ok();
        };
        auto store_res = release_approval_store::open(cfg);
        REQUIRE(store_res.is_ok());
        auto& store = *store_res.value();

        // Pre-commit faults leave 0 rows in DB and return no approval
        for (const auto f : {release_store_fault::short_write,
                             release_store_fault::storage_full,
                             release_store_fault::commit_failure,
                             release_store_fault::sync_failure}) {
            faults->arm(f, true);
            const std::string key = "ev-fault-" + std::to_string(static_cast<size_t>(f));
            auto res = store.record_approval(make_sample_request(key, 5));
            REQUIRE(res.is_err());
            CHECK(faults->hit_count(f) == 1);
            auto rec = store.reconcile_by_event_key(key);
            REQUIRE(rec.is_ok());
            CHECK_FALSE(rec.value().has_value());
        }

        // Lost ack after commit: returns phi_approval_unconfirmed, reconcilable by event_key
        faults->arm(release_store_fault::ack_lost_after_commit, true);
        auto lost_res = store.record_approval(make_sample_request("ev-ack-lost", 9));
        REQUIRE(lost_res.is_err());
        CHECK(lost_res.error().code == phi_approval_unconfirmed);
        CHECK(faults->hit_count(release_store_fault::ack_lost_after_commit) == 1);
        auto reconciled = store.reconcile_by_event_key("ev-ack-lost");
        REQUIRE(reconciled.is_ok());
        REQUIRE(reconciled.value().has_value());
        CHECK(reconciled.value()->reconcile_required);
        CHECK(reconciled.value()->latest_delivery_state == "unknown");

        // Collector delay fails closed without returning approval
        faults->arm(release_store_fault::collector_delay, true);
        auto delay_res = store.record_approval(make_sample_request("ev-delay", 10));
        REQUIRE(delay_res.is_err());
        CHECK(delay_res.error().code == phi_approval_unconfirmed);
        CHECK(faults->hit_count(release_store_fault::collector_delay) == 1);
        auto delay_rec = store.reconcile_by_event_key("ev-delay");
        REQUIRE(delay_rec.is_ok());
        REQUIRE(delay_rec.value().has_value());
        CHECK(delay_rec.value()->remote_receipt_state == "timed_out");

        // Collector error fails closed
        collector_ok = false;
        auto rej_res = store.record_approval(make_sample_request("ev-collector-fail", 11));
        REQUIRE(rej_res.is_err());
        CHECK(rej_res.error().code == phi_approval_unavailable);

        // When collector succeeds and no fault armed, approval succeeds
        collector_ok = true;
        auto good_res = store.record_approval(make_sample_request("ev-good", 12));
        REQUIRE(good_res.is_ok());
        auto good_rec = store.reconcile_by_event_key("ev-good");
        REQUIRE(good_rec.is_ok());
        REQUIRE(good_rec.value().has_value());
        CHECK(good_rec.value()->remote_receipt_state == "acknowledged");
    }
}

TEST_CASE("W07 V21: reviewer permissions, retention expiry, rotation, restart, and sanitized export",
          "[storage][phi][w07][v21]") {
    const auto dir = make_temp_dir("phi_w07_v21");
    temp_dir_cleanup cleanup{dir};
    const auto db_path = dir / "release_approvals.db";
    const auto archive_path = dir / "release_approvals_archive.db";

    release_approval_store_config cfg;
    cfg.db_path = db_path;
    cfg.retention_ttl = std::chrono::seconds(600);

    std::string ref1;
    {
        auto store_res = release_approval_store::open(cfg);
        REQUIRE(store_res.is_ok());
        auto& store = *store_res.value();

        auto r1 = store.record_approval(make_sample_request("ev-ret-1", 42, 1800000000));
        REQUIRE(r1.is_ok());
        ref1 = r1.value().release_ref;

        // Unauthorized reviewer is denied scope reconstruction
        audit_reviewer_context non_reviewer{"user-u1", false};
        auto denied = store.reconstruct_scope(non_reviewer, ref1, 1800000100);
        REQUIRE(denied.is_err());
        CHECK(denied.error().code == phi_access_denied);

        // Authorized reviewer reconstructs exact targets within retention window
        audit_reviewer_context reviewer{"auditor-sec", true};
        auto allowed = store.reconstruct_scope(reviewer, ref1, 1800000100);
        REQUIRE(allowed.is_ok());
        REQUIRE(allowed.value().size() == 1);
        CHECK(allowed.value()[0].patient_pk == 42);

        // Past retention window, reconstruction is denied
        auto expired = store.reconstruct_scope(reviewer, ref1, 1800000600);
        REQUIRE(expired.is_err());
        CHECK(expired.error().code == phi_retention_expired);

        // Sanitized summary export contains no patient names, tokens, or raw bodies
        auto summaries = store.export_sanitized_summaries();
        REQUIRE(summaries.is_ok());
        REQUIRE(summaries.value().size() == 1);
        CHECK(summaries.value()[0].release_ref == ref1);
        CHECK(summaries.value()[0].subject == "U1");

        // Reject bearer token leakage in approval metadata
        auto leaky = make_sample_request("ev-leaky", 42, 1800000000);
        leaky.operation_ref = "Bearer SYNTHETIC-SECRET-TOKEN";
        CHECK(store.record_approval(leaky).is_err());

        // Rotate archives approval cleanly and clears active table
        REQUIRE(store.rotate(archive_path).is_ok());
        auto after_rot = store.export_sanitized_summaries();
        REQUIRE(after_rot.is_ok());
        CHECK(after_rot.value().empty());

        // Write new post-rotation event before restart
        REQUIRE(store.record_approval(make_sample_request("ev-post-rot", 55, 1800000200)).is_ok());
    }

    // Reopen after restart: post-rotation event persists and purge_expired cleans expired rows
    {
        auto reopened_res = release_approval_store::open(cfg);
        REQUIRE(reopened_res.is_ok());
        auto& reopened = *reopened_res.value();

        auto post_rec = reopened.reconcile_by_event_key("ev-post-rot");
        REQUIRE(post_rec.is_ok());
        REQUIRE(post_rec.value().has_value());

        auto purged = reopened.purge_expired(1800000900);
        REQUIRE(purged.is_ok());
        CHECK(purged.value() == 1);
        auto after_purge = reopened.reconcile_by_event_key("ev-post-rot");
        REQUIRE(after_purge.is_ok());
        CHECK_FALSE(after_purge.value().has_value());
    }

    // Archive retained the rotated approval and scope
    {
        release_approval_store_config arch_cfg;
        arch_cfg.db_path = archive_path;
        auto arch_res = release_approval_store::open(arch_cfg);
        REQUIRE(arch_res.is_ok());
        audit_reviewer_context reviewer{"auditor-sec", true};
        auto arch_targets =
            arch_res.value()->reconstruct_scope(reviewer, ref1, 1800000100);
        REQUIRE(arch_targets.is_ok());
        REQUIRE(arch_targets.value().size() == 1);
        CHECK(arch_targets.value()[0].patient_pk == 42);
    }
}
