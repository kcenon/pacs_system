// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file scoped_patient_storage_test.cpp
 * @brief PHI W04 verification tests (V08-V12): scoped counts, paging, filters,
 *        single-snapshot WAL isolation, RAII lock release, and multi-backend error separation.
 *
 * @see kcenon/pacs_system#1390 (PHI W04)
 */

#include <catch2/catch_test_macros.hpp>

#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/storage/migration_runner.h>
#include <kcenon/pacs/storage/patient_repository.h>
#include <kcenon/pacs/storage/scoped_patient_storage.h>
#include <kcenon/pacs/storage/study_repository.h>

#ifdef PACS_WITH_DATABASE_SYSTEM
#include <kcenon/pacs/storage/pacs_database_adapter.h>
#endif

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::error_codes;

namespace {

auto make_temp_db_path(std::string_view prefix) -> std::filesystem::path {
    static std::atomic<uint64_t> counter{1};
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto id = counter.fetch_add(1, std::memory_order_relaxed);
    return std::filesystem::temp_directory_path() /
           (std::string(prefix) + "_" + std::to_string(ts) + "_" +
            std::to_string(id) + ".sqlite");
}

struct temp_db_cleanup {
    std::filesystem::path path;
    ~temp_db_cleanup() {
        if (path.empty()) {
            return;
        }
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(path.string() + "-wal", ec);
        std::filesystem::remove(path.string() + "-shm", ec);
    }
};

struct w03_fixture_pks {
    int64_t p1{0};
    int64_t p2{0};
    int64_t p3{0};
    int64_t s1{0};
    int64_t s2{0};
    int64_t s3{0};
    int64_t s4{0};
};

auto seed_w03_fixture(index_database& db) -> w03_fixture_pks {
    w03_fixture_pks pks;

    auto r1 = db.upsert_patient("TEST-001", "SAMPLE^A", "20000101", "O");
    REQUIRE(r1.is_ok());
    pks.p1 = r1.value();

    auto r2 = db.upsert_patient("TEST-002", "SAMPLE^A", "20010202", "O");
    REQUIRE(r2.is_ok());
    pks.p2 = r2.value();

    auto r3 = db.upsert_patient("TEST-003", "\xED\x95\xA9\xEC\x84\xB1^\xEC\x8B\x9C\xED\x97\x98",
                                "20020303", "O");
    REQUIRE(r3.is_ok());
    pks.p3 = r3.value();

    auto rs1 = db.upsert_study(pks.p1, "1.2.826.0.1.3680043.8.498.1");
    auto rs2 = db.upsert_study(pks.p1, "1.2.826.0.1.3680043.8.498.2");
    auto rs3 = db.upsert_study(pks.p2, "1.2.826.0.1.3680043.8.498.3");
    auto rs4 = db.upsert_study(pks.p3, "1.2.826.0.1.3680043.8.498.4");
    REQUIRE(rs1.is_ok());
    REQUIRE(rs2.is_ok());
    REQUIRE(rs3.is_ok());
    REQUIRE(rs4.is_ok());
    pks.s1 = rs1.value();
    pks.s2 = rs2.value();
    pks.s3 = rs3.value();
    pks.s4 = rs4.value();
    return pks;
}

auto make_u1_scope(const w03_fixture_pks& pks) -> patient_access_scope {
    patient_access_scope s;
    s.policy_revision = "synthetic_1";
    s.allow_counts = true;
    s.allow_list = true;
    s.allow_detail = true;
    s.allowed_patient_pks = {pks.p1, pks.p3};
    s.allowed_study_pks = {pks.s1, pks.s2, pks.s4};
    s.list_fields = patient_field::patient_id | patient_field::patient_name;
    s.detail_fields = patient_field::patient_id | patient_field::patient_name |
                      patient_field::birth_date;
    s.allowed_filters = patient_filter_field::patient_id |
                        patient_filter_field::patient_name |
                        patient_filter_field::birth_date |
                        patient_filter_field::birth_date_range;
    s.allow_sort_by_patient_name = true;
    return s;
}

auto make_u2_scope(const w03_fixture_pks& pks) -> patient_access_scope {
    patient_access_scope s;
    s.policy_revision = "synthetic_1";
    s.allow_counts = true;
    s.allow_list = true;
    s.allow_detail = true;
    s.allowed_patient_pks = {pks.p2, pks.p3};
    s.allowed_study_pks = {pks.s3};
    s.list_fields = static_cast<patient_field_mask>(patient_field::patient_id);
    s.detail_fields = static_cast<patient_field_mask>(patient_field::patient_id);
    s.allowed_filters =
        static_cast<patient_filter_mask>(patient_filter_field::patient_id);
    s.allow_sort_by_patient_name = false;
    return s;
}

/// Connected generic SQL row mapper backed by live SQLite with optional fault injection
class live_sqlite_generic_mapper final : public generic_row_mapper {
public:
    explicit live_sqlite_generic_mapper(sqlite3* db) : db_(db) {}

    void set_connected(bool c) noexcept { connected_ = c; }
    void set_fail_next_select(bool f) noexcept { fail_next_select_ = f; }
    void set_corrupt_count_value(std::optional<std::string> v) {
        corrupt_count_ = std::move(v);
    }
    void set_corrupt_pk_value(std::optional<std::string> v) {
        corrupt_pk_ = std::move(v);
    }
    [[nodiscard]] auto executed_queries() const noexcept -> size_t {
        return query_count_;
    }

    [[nodiscard]] auto is_connected() const noexcept -> bool override {
        return connected_ && db_ != nullptr;
    }

    [[nodiscard]] auto begin_read_snapshot() -> VoidResult override {
        if (!is_connected()) {
            return kcenon::common::make_error<std::monostate>(
                database_connection_error, "Generic mapper disconnected",
                "storage");
        }
        if (sqlite3_get_autocommit(db_) != 0) {
            if (sqlite3_exec(db_, "BEGIN DEFERRED;", nullptr, nullptr,
                             nullptr) != SQLITE_OK) {
                return kcenon::common::make_error<std::monostate>(
                    database_transaction_error, sqlite3_errmsg(db_), "storage");
            }
            owns_tx_ = true;
        }
        return kcenon::common::ok();
    }

    void end_read_snapshot() noexcept override {
        if (owns_tx_ && db_ != nullptr) {
            (void)sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
            owns_tx_ = false;
        }
    }

    [[nodiscard]] auto select_rows(const std::string& sql)
        -> Result<std::vector<row_map>> override {
        ++query_count_;
        if (!is_connected()) {
            return kcenon::common::make_error<std::vector<row_map>>(
                database_connection_error, "Generic mapper disconnected",
                "storage");
        }
        if (fail_next_select_) {
            fail_next_select_ = false;
            return kcenon::common::make_error<std::vector<row_map>>(
                database_query_error, "Injected generic query error",
                "storage");
        }
        if (corrupt_count_.has_value() &&
            sql.find("COUNT(*)") != std::string::npos) {
            row_map r;
            r["count"] = *corrupt_count_;
            return kcenon::common::ok(std::vector<row_map>{std::move(r)});
        }

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) !=
            SQLITE_OK) {
            return kcenon::common::make_error<std::vector<row_map>>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }

        std::vector<row_map> rows;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            row_map row;
            const int cols = sqlite3_column_count(stmt);
            for (int i = 0; i < cols; ++i) {
                const char* name = sqlite3_column_name(stmt, i);
                const auto* txt =
                    reinterpret_cast<const char*>(sqlite3_column_text(stmt, i));
                row[name ? name : ""] = txt ? std::string(txt) : std::string{};
            }
            if (corrupt_pk_.has_value() && row.count("patient_pk") > 0) {
                row["patient_pk"] = *corrupt_pk_;
            }
            rows.push_back(std::move(row));
        }
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) {
            return kcenon::common::make_error<std::vector<row_map>>(
                database_query_error, sqlite3_errmsg(db_), "storage");
        }
        return kcenon::common::ok(std::move(rows));
    }

private:
    sqlite3* db_{nullptr};
    bool connected_{true};
    bool owns_tx_{false};
    bool fail_next_select_{false};
    std::optional<std::string> corrupt_count_;
    std::optional<std::string> corrupt_pk_;
    size_t query_count_{0};
};

}  // namespace

TEST_CASE("W04 V08: scoped counts return exact principal totals with zero patient materialization",
          "[storage][phi][w04][v08]") {
    const auto path = make_temp_db_path("phi_w04_v08");
    temp_db_cleanup cleanup{path};

    auto db_res = index_database::open(path.string());
    REQUIRE(db_res.is_ok());
    auto& db = *db_res.value();
    const auto pks = seed_w03_fixture(db);

    scoped_patient_storage storage(db);
    const auto u1 = make_u1_scope(pks);
    const auto u2 = make_u2_scope(pks);

    patient_access_scope u0;
    u0.policy_revision = "synthetic_1";
    u0.allow_counts = true;
    u0.allow_list = true;
    u0.allow_detail = true;

    patient_access_scope ud;
    ud.policy_revision = "synthetic_1";

    patient_access_scope ua;
    ua.policy_revision = "synthetic_1";
    ua.allow_counts = true;
    ua.allow_list = true;
    ua.allow_detail = true;
    ua.allow_all_patients = true;
    ua.allow_all_studies = true;

    auto c_u1 = storage.query_counts(u1);
    REQUIRE(c_u1.is_ok());
    CHECK(c_u1.value().total_patients == 2);
    CHECK(c_u1.value().total_studies == 3);
    CHECK(c_u1.value().materialized_patient_objects == 0);
    CHECK(c_u1.value().lock_released_on_return);

    auto c_u2 = storage.query_counts(u2);
    REQUIRE(c_u2.is_ok());
    CHECK(c_u2.value().total_patients == 2);
    CHECK(c_u2.value().total_studies == 1);
    CHECK(c_u2.value().materialized_patient_objects == 0);

    auto c_u0 = storage.query_counts(u0);
    REQUIRE(c_u0.is_ok());
    CHECK(c_u0.value().total_patients == 0);
    CHECK(c_u0.value().total_studies == 0);

    auto c_ua = storage.query_counts(ua);
    REQUIRE(c_ua.is_ok());
    CHECK(c_ua.value().total_patients == 3);
    CHECK(c_ua.value().total_studies == 4);

    auto c_ud = storage.query_counts(ud);
    REQUIRE(c_ud.is_err());
    CHECK(c_ud.error().code == phi_access_denied);

    // Adding an invisible patient + study leaves U1 and U2 authorized data unchanged
    auto inv_p = db.upsert_patient("TEST-999", "INVISIBLE^ROW", "19991231", "M");
    REQUIRE(inv_p.is_ok());
    REQUIRE(db.upsert_study(inv_p.value(), "1.2.826.0.1.3680043.8.498.99").is_ok());

    auto c_u1_after = storage.query_counts(u1);
    auto c_u2_after = storage.query_counts(u2);
    REQUIRE(c_u1_after.is_ok());
    REQUIRE(c_u2_after.is_ok());
    CHECK(c_u1_after.value().total_patients == 2);
    CHECK(c_u1_after.value().total_studies == 3);
    CHECK(c_u2_after.value().total_patients == 2);
    CHECK(c_u2_after.value().total_studies == 1);

    auto plan = storage.explain_counts_query_plan(u1);
    REQUIRE(plan.is_ok());
    CHECK(plan.value().size() >= 2);
    CHECK_FALSE(storage.has_active_read_lock());
}

TEST_CASE("W04 V09: 207 ordered patients expose 104 odd positions exactly once across limits 1, 20, 100",
          "[storage][phi][w04][v09]") {
    const auto path = make_temp_db_path("phi_w04_v09");
    temp_db_cleanup cleanup{path};

    auto db_res = index_database::open(path.string());
    REQUIRE(db_res.is_ok());
    auto& db = *db_res.value();

    patient_access_scope odd_scope;
    odd_scope.policy_revision = "synthetic_1";
    odd_scope.allow_counts = true;
    odd_scope.allow_list = true;
    odd_scope.allow_detail = true;
    odd_scope.list_fields =
        patient_field::patient_id | patient_field::patient_name;
    odd_scope.allowed_filters =
        static_cast<patient_filter_mask>(patient_filter_field::patient_id);

    std::vector<std::string> expected_odd_ids;
    expected_odd_ids.reserve(104);

    for (int i = 1; i <= 207; ++i) {
        std::ostringstream id_ss;
        id_ss << "PAT-" << std::setw(4) << std::setfill('0') << i;
        const std::string pid = id_ss.str();
        auto pk_res = db.upsert_patient(pid, "SYNTHETIC^P" + std::to_string(i),
                                        "19900101", "O");
        REQUIRE(pk_res.is_ok());
        if (i % 2 == 1) {
            odd_scope.allowed_patient_pks.push_back(pk_res.value());
            expected_odd_ids.push_back(pid);
        }
    }
    REQUIRE(expected_odd_ids.size() == 104);

    scoped_patient_storage storage(db);

    for (const uint64_t page_size : {uint64_t{1}, uint64_t{20}, uint64_t{100}}) {
        std::vector<std::string> seen;
        uint64_t offset = 0;
        size_t last_non_empty_count = 0;

        while (true) {
            scoped_patient_query q;
            q.limit = page_size;
            q.offset = offset;
            auto page = storage.query_page(odd_scope, q);
            REQUIRE(page.is_ok());
            CHECK(page.value().total_matching == 104);
            CHECK(page.value().lock_released_on_return);

            if (page.value().rows.empty()) {
                break;
            }
            last_non_empty_count = page.value().rows.size();
            for (const auto& r : page.value().rows) {
                REQUIRE(r.patient_id.has_value());
                seen.push_back(*r.patient_id);
            }
            offset += page_size;
        }

        CHECK(seen == expected_odd_ids);
        if (page_size == 100) {
            CHECK(last_non_empty_count == 4);
        }
    }

    // Empty page past end preserves exact total (104)
    scoped_patient_query empty_q;
    empty_q.limit = 20;
    empty_q.offset = 500;
    auto empty_page = storage.query_page(odd_scope, empty_q);
    REQUIRE(empty_page.is_ok());
    CHECK(empty_page.value().rows.empty());
    CHECK(empty_page.value().total_matching == 104);

    // Offset 101 with limit 20 returns exactly 3 rows (indices 101, 102, 103)
    scoped_patient_query tail_q;
    tail_q.limit = 20;
    tail_q.offset = 101;
    auto tail_page = storage.query_page(odd_scope, tail_q);
    REQUIRE(tail_page.is_ok());
    CHECK(tail_page.value().total_matching == 104);
    REQUIRE(tail_page.value().rows.size() == 3);
    CHECK(*tail_page.value().rows[0].patient_id == expected_odd_ids[101]);
    CHECK(*tail_page.value().rows[2].patient_id == expected_odd_ids[103]);
}

TEST_CASE("W04 V10: filters, date ranges, prefix searches, denied fields, and strict bounds",
          "[storage][phi][w04][v10]") {
    const auto path = make_temp_db_path("phi_w04_v10");
    temp_db_cleanup cleanup{path};

    auto db_res = index_database::open(path.string());
    REQUIRE(db_res.is_ok());
    auto& db = *db_res.value();
    const auto pks = seed_w03_fixture(db);

    scoped_patient_storage storage(db);
    const auto u1 = make_u1_scope(pks);
    const auto u2 = make_u2_scope(pks);

    SECTION("strict limit and offset parsers reject malformed and out-of-range inputs") {
        CHECK(parse_scoped_limit("1").is_ok());
        CHECK(parse_scoped_limit("20").value() == 20);
        CHECK(parse_scoped_limit("100").value() == 100);
        CHECK(parse_scoped_limit("0").is_err());
        CHECK(parse_scoped_limit("101").is_err());
        CHECK(parse_scoped_limit("-1").is_err());
        CHECK(parse_scoped_limit("many").is_err());
        CHECK(parse_scoped_limit("+10").is_err());
        CHECK(parse_scoped_limit("10abc").is_err());
        CHECK(parse_scoped_limit("").is_err());

        CHECK(parse_scoped_offset("0").value() == 0);
        CHECK(parse_scoped_offset("101").value() == 101);
        CHECK(parse_scoped_offset("-1").is_err());
        CHECK(parse_scoped_offset("18446744073709551616").is_err());
        CHECK(parse_scoped_offset("bad").is_err());

        CHECK(parse_patient_sort_order("").value() ==
              patient_sort_order::patient_id_asc);
        CHECK(parse_patient_sort_order("patient_id_asc").value() ==
              patient_sort_order::patient_id_asc);
        CHECK(parse_patient_sort_order("patient_name").value() ==
              patient_sort_order::patient_name_asc);
        CHECK(parse_patient_sort_order("unknown_col").is_err());
    }

    SECTION("invalid query limits 0 and 101 rejected by query_page") {
        scoped_patient_query q0;
        q0.limit = 0;
        auto r0 = storage.query_page(u1, q0);
        REQUIRE(r0.is_err());
        CHECK(r0.error().code == phi_invalid_parameter);

        scoped_patient_query q101;
        q101.limit = 101;
        auto r101 = storage.query_page(u1, q101);
        REQUIRE(r101.is_err());
        CHECK(r101.error().code == phi_invalid_parameter);
    }

    SECTION("prefix search, date range, and field omission work deterministically") {
        scoped_patient_query prefix_q;
        prefix_q.patient_name = "SAMPLE*";
        auto r_prefix = storage.query_page(u1, prefix_q);
        REQUIRE(r_prefix.is_ok());
        CHECK(r_prefix.value().total_matching == 1);
        REQUIRE(r_prefix.value().rows.size() == 1);
        CHECK(*r_prefix.value().rows[0].patient_id == "TEST-001");
        CHECK(r_prefix.value().rows[0].patient_name.has_value());
        CHECK_FALSE(r_prefix.value().rows[0].birth_date.has_value());
        CHECK_FALSE(r_prefix.value().rows[0].sex.has_value());

        scoped_patient_query range_q;
        range_q.birth_date_from = "20010101";
        range_q.birth_date_to = "20030101";
        auto r_range = storage.query_page(u1, range_q);
        REQUIRE(r_range.is_ok());
        CHECK(r_range.value().total_matching == 1);
        REQUIRE(r_range.value().rows.size() == 1);
        CHECK(*r_range.value().rows[0].patient_id == "TEST-003");

        // U2 list omits patient_name, birth_date, sex
        scoped_patient_query u2_q;
        auto r_u2 = storage.query_page(u2, u2_q);
        REQUIRE(r_u2.is_ok());
        REQUIRE(r_u2.value().rows.size() == 2);
        CHECK_FALSE(r_u2.value().rows[0].patient_name.has_value());
        CHECK_FALSE(r_u2.value().rows[0].birth_date.has_value());
        CHECK_FALSE(r_u2.value().rows[0].sex.has_value());
    }

    SECTION("unpermitted filter or sort field returns phi_access_denied") {
        scoped_patient_query denied_filter;
        denied_filter.patient_name = "SAMPLE*";
        auto rf = storage.query_page(u2, denied_filter);
        REQUIRE(rf.is_err());
        CHECK(rf.error().code == phi_access_denied);

        scoped_patient_query denied_sort;
        denied_sort.sort_by = patient_sort_order::patient_name_asc;
        auto rs = storage.query_page(u2, denied_sort);
        REQUIRE(rs.is_err());
        CHECK(rs.error().code == phi_access_denied);
    }
}

TEST_CASE("W04 V11: single-snapshot WAL isolation under concurrent edits and policy change, RAII lock release",
          "[storage][phi][w04][v11]") {
    const auto path = make_temp_db_path("phi_w04_v11");
    temp_db_cleanup cleanup{path};

    auto db_res = index_database::open(path.string());
    REQUIRE(db_res.is_ok());
    auto& db = *db_res.value();
    (void)seed_w03_fixture(db);

    scoped_patient_storage storage(db);
    patient_access_scope ua;
    ua.policy_revision = "synthetic_1";
    ua.allow_counts = true;
    ua.allow_list = true;
    ua.allow_detail = true;
    ua.allow_all_patients = true;
    ua.allow_all_studies = true;
    ua.list_fields = patient_field::patient_id | patient_field::patient_name;

    SECTION("mid-snapshot writer commit does not break consistency between total and page") {
        bool hook_ran = false;
        storage.set_mid_snapshot_hook_for_test([&]() -> VoidResult {
            hook_ran = true;
            // Mutate database on writer connection while reader holds BEGIN DEFERRED WAL snapshot
            auto inserted = db.upsert_patient("TEST-004", "MID^SNAPSHOT",
                                              "20040404", "F");
            REQUIRE(inserted.is_ok());
            REQUIRE(db.delete_patient("TEST-001").is_ok());
            return kcenon::common::ok();
        });

        scoped_patient_query q;
        q.limit = 20;
        q.offset = 0;
        auto page = storage.query_page(ua, q);
        REQUIRE(page.is_ok());
        CHECK(hook_ran);
        // Snapshot still observes the pre-edit 3 patients consistently
        CHECK(page.value().total_matching == 3);
        REQUIRE(page.value().rows.size() == 3);
        CHECK(*page.value().rows[0].patient_id == "TEST-001");
        CHECK(page.value().lock_released_on_return);
        CHECK_FALSE(storage.has_active_read_lock());

        // Subsequent read observes the post-edit state and WAL checkpoint is unblocked
        storage.set_mid_snapshot_hook_for_test(nullptr);
        auto ckpt = db.checkpoint(true);
        CHECK(ckpt.is_ok());
        auto next_page = storage.query_page(ua, q);
        REQUIRE(next_page.is_ok());
        CHECK(next_page.value().total_matching == 3);
        CHECK(*next_page.value().rows[0].patient_id == "TEST-002");
        CHECK(*next_page.value().rows[2].patient_id == "TEST-004");
    }

    SECTION("mid-snapshot policy change aborts cleanly and releases read lock") {
        storage.set_mid_snapshot_hook_for_test([]() -> VoidResult {
            return kcenon::common::make_error<std::monostate>(
                phi_policy_unavailable,
                "Policy revision changed during snapshot", "storage");
        });

        auto counts = storage.query_counts(ua);
        REQUIRE(counts.is_err());
        CHECK(counts.error().code == phi_policy_unavailable);
        CHECK_FALSE(storage.has_active_read_lock());
        CHECK(db.checkpoint(true).is_ok());
    }
}

TEST_CASE("W04 V12: plain SQLite, adapter SQLite path, and connected generic mapper separate errors from empty results",
          "[storage][phi][w04][v12]") {
    const auto path = make_temp_db_path("phi_w04_v12");
    temp_db_cleanup cleanup{path};

    // Prepare real SQLite database with schema + live writes
    sqlite3* raw_db = nullptr;
    REQUIRE(sqlite3_open(path.string().c_str(), &raw_db) == SQLITE_OK);
    REQUIRE(sqlite3_exec(raw_db, "PRAGMA journal_mode=WAL; PRAGMA foreign_keys=ON;",
                         nullptr, nullptr, nullptr) == SQLITE_OK);
    migration_runner runner;
    REQUIRE(runner.run_migrations(raw_db).is_ok());

    REQUIRE(sqlite3_exec(
                raw_db,
                "INSERT INTO patients (patient_id, patient_name, birth_date, sex) "
                "VALUES ('TEST-001', 'SAMPLE^A', '20000101', 'O');",
                nullptr, nullptr, nullptr) == SQLITE_OK);
    const int64_t pk1 = sqlite3_last_insert_rowid(raw_db);

    patient_access_scope scope;
    scope.policy_revision = "synthetic_1";
    scope.allow_counts = true;
    scope.allow_list = true;
    scope.allow_detail = true;
    scope.allow_all_patients = true;
    scope.allow_all_studies = true;
    scope.list_fields = patient_field::patient_id | patient_field::patient_name;
    scope.detail_fields =
        patient_field::patient_id | patient_field::patient_name;

    SECTION("Path 1: plain SQLite backend") {
        scoped_patient_storage plain(raw_db);
        auto c = plain.query_counts(scope);
        REQUIRE(c.is_ok());
        CHECK(c.value().total_patients == 1);

        auto d_hit = plain.query_detail_by_pk(scope, pk1);
        REQUIRE(d_hit.is_ok());
        REQUIRE(d_hit.value().row.has_value());
        CHECK(*d_hit.value().row->patient_id == "TEST-001");

        auto d_miss = plain.query_detail_by_pk(scope, 999999);
        REQUIRE(d_miss.is_ok());
        CHECK_FALSE(d_miss.value().row.has_value());

        // Null handle returns connection error, NEVER ok(0) or ok(nullopt)
        scoped_patient_storage disconnected(static_cast<sqlite3*>(nullptr));
        auto c_err = disconnected.query_counts(scope);
        REQUIRE(c_err.is_err());
        CHECK(c_err.error().code == database_connection_error);
        auto d_err = disconnected.query_detail_by_pk(scope, pk1);
        REQUIRE(d_err.is_err());
        CHECK(d_err.error().code == database_connection_error);
    }

#ifdef PACS_WITH_DATABASE_SYSTEM
    SECTION("Path 2: file-backed pacs_database_adapter SQLite path") {
        auto adapter = std::make_shared<pacs_database_adapter>(path);
        REQUIRE(adapter->connect().is_ok());
        REQUIRE(adapter->sqlite_context() != nullptr);

        patient_repository prepo(adapter);
        auto pk2_res = prepo.upsert_patient("TEST-002", "SAMPLE^B", "20010202", "F");
        REQUIRE(pk2_res.is_ok());
        auto pcount = prepo.patient_count();
        REQUIRE(pcount.is_ok());
        CHECK(pcount.value() == 2);

        scoped_patient_storage adapted(adapter);
        auto c = adapted.query_counts(scope);
        REQUIRE(c.is_ok());
        CHECK(c.value().total_patients == 2);

        auto d_hit = adapted.query_detail_by_pk(scope, pk2_res.value());
        REQUIRE(d_hit.is_ok());
        REQUIRE(d_hit.value().row.has_value());
        CHECK(*d_hit.value().row->patient_id == "TEST-002");

        // Disconnecting adapter must fail with connection error, never empty ok
        REQUIRE(adapter->disconnect().is_ok());
        auto d_err = adapted.query_detail_by_pk(scope, pk2_res.value());
        REQUIRE(d_err.is_err());
        CHECK(d_err.error().code == database_connection_error);
    }
#endif

    SECTION("Path 3: connected generic row mapper separates conversion and query faults from empty/zero") {
        auto mapper = std::make_shared<live_sqlite_generic_mapper>(raw_db);
        scoped_patient_storage generic(mapper);

        auto c = generic.query_counts(scope);
        REQUIRE(c.is_ok());
        CHECK(c.value().total_patients == 1);
        CHECK(mapper->executed_queries() >= 2);

        auto d_hit = generic.query_detail_by_pk(scope, pk1);
        REQUIRE(d_hit.is_ok());
        REQUIRE(d_hit.value().row.has_value());
        CHECK(*d_hit.value().row->patient_id == "TEST-001");

        auto d_miss = generic.query_detail_by_pk(scope, 888888);
        REQUIRE(d_miss.is_ok());
        CHECK_FALSE(d_miss.value().row.has_value());

        // Malformed count string must return value_conversion_error, never ok(0)
        mapper->set_corrupt_count_value("not_a_number");
        auto bad_cnt = generic.query_counts(scope);
        REQUIRE(bad_cnt.is_err());
        CHECK(bad_cnt.error().code == value_conversion_error);

        mapper->set_corrupt_count_value("-5");
        auto neg_cnt = generic.query_counts(scope);
        REQUIRE(neg_cnt.is_err());
        CHECK(neg_cnt.error().code == value_conversion_error);
        mapper->set_corrupt_count_value(std::nullopt);

        // Malformed pk string on detail must return value_conversion_error, never ok(nullopt)
        mapper->set_corrupt_pk_value("99999999999999999999999999");
        auto bad_pk = generic.query_detail_by_pk(scope, pk1);
        REQUIRE(bad_pk.is_err());
        CHECK(bad_pk.error().code == value_conversion_error);
        mapper->set_corrupt_pk_value(std::nullopt);

        // Query failure must return error, never ok(nullopt)
        mapper->set_fail_next_select(true);
        auto q_err = generic.query_detail_by_pk(scope, pk1);
        REQUIRE(q_err.is_err());
        CHECK(q_err.error().code == database_query_error);

        // Disconnection must return connection error, never ok(nullopt)
        mapper->set_connected(false);
        auto conn_err = generic.query_detail_by_pk(scope, pk1);
        REQUIRE(conn_err.is_err());
        CHECK(conn_err.error().code == database_connection_error);
    }

    sqlite3_close(raw_db);
}
