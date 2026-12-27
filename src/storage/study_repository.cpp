// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file study_repository.cpp
 * @brief Implementation of the study repository
 *
 * @see Issue #896 - Decompose index_database into metadata and lifecycle stores
 * @see Issue #912 - Part 1: Extract patient and study metadata repositories
 */

#include "kcenon/pacs/storage/study_repository.h"
#include "kcenon/pacs/storage/sql_literal.h"

#include "sqlite_statement_cache.h"

#include <kcenon/pacs/compat/format.h>
#include <kcenon/pacs/core/result.h>
#include <sqlite3.h>

#include <charconv>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <set>
#include <sstream>

namespace kcenon::pacs::storage {
namespace {

using kcenon::common::make_error;
using kcenon::common::ok;
using namespace kcenon::pacs::error_codes;

[[nodiscard]] auto study_to_like_pattern(std::string_view pattern)
    -> std::string {
    std::string result;
    result.reserve(pattern.size());
    for (char c : pattern) {
        if (c == '*') {
            result += '%';
        } else if (c == '?') {
            result += '_';
        } else if (c == '%' || c == '_') {
            result += '\\';
            result += c;
        } else {
            result += c;
        }
    }
    return result;
}

[[nodiscard]] auto parse_study_stmt_row(sqlite3_stmt* stmt) -> study_record {
    study_record record;
    record.pk = sqlite3_column_int64(stmt, 0);
    record.patient_pk = sqlite3_column_int64(stmt, 1);
    record.study_uid = detail::column_text(stmt, 2);
    record.study_id = detail::column_text(stmt, 3);
    record.study_date = detail::column_text(stmt, 4);
    record.study_time = detail::column_text(stmt, 5);
    record.accession_number = detail::column_text(stmt, 6);
    record.referring_physician = detail::column_text(stmt, 7);
    record.study_description = detail::column_text(stmt, 8);
    record.modalities_in_study = detail::column_text(stmt, 9);
    record.num_series = sqlite3_column_int(stmt, 10);
    record.num_instances = sqlite3_column_int(stmt, 11);
    record.created_at =
        detail::parse_utc_datetime(detail::column_text(stmt, 12).c_str());
    record.updated_at =
        detail::parse_utc_datetime(detail::column_text(stmt, 13).c_str());
    return record;
}

[[nodiscard]] auto sqlite_upsert_study(
    const detail::sqlite_access_context& ctx,
    const study_record& record) -> Result<int64_t> {
    if (record.study_uid.empty()) {
        return make_error<int64_t>(-1, "Study Instance UID is required",
                                   "storage");
    }
    if (record.study_uid.length() > 64) {
        return make_error<int64_t>(
            -1, "Study Instance UID exceeds maximum length of 64 characters",
            "storage");
    }
    if (record.patient_pk <= 0) {
        return make_error<int64_t>(-1, "Valid patient_pk is required",
                                   "storage");
    }
    if (ctx.writer_db == nullptr || ctx.writer_cache == nullptr) {
        return make_error<int64_t>(-1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = R"(
        INSERT INTO studies (
            patient_pk, study_uid, study_id, study_date, study_time,
            accession_number, referring_physician, study_description,
            updated_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, datetime('now'))
        ON CONFLICT(study_uid) DO UPDATE SET
            patient_pk = excluded.patient_pk,
            study_id = excluded.study_id,
            study_date = excluded.study_date,
            study_time = excluded.study_time,
            accession_number = excluded.accession_number,
            referring_physician = excluded.referring_physician,
            study_description = excluded.study_description,
            updated_at = datetime('now')
        RETURNING study_pk;
    )";

    auto [stmt, rc] = ctx.writer_cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<int64_t>(
            rc,
            kcenon::pacs::compat::format("Failed to prepare statement: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }

    stmt.bind_int64(1, record.patient_pk);
    stmt.bind_text_static(2, record.study_uid);
    stmt.bind_text_static(3, record.study_id);
    stmt.bind_text_static(4, record.study_date);
    stmt.bind_text_static(5, record.study_time);
    stmt.bind_text_static(6, record.accession_number);
    stmt.bind_text_static(7, record.referring_physician);
    stmt.bind_text_static(8, record.study_description);

    rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_ROW) {
        return make_error<int64_t>(
            rc,
            kcenon::pacs::compat::format("Failed to upsert study: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }

    return sqlite3_column_int64(stmt.get(), 0);
}

[[nodiscard]] auto sqlite_find_study(
    const detail::sqlite_access_context& ctx,
    std::string_view study_uid) -> std::optional<study_record> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return std::nullopt;
    }

    static constexpr std::string_view kSql = R"(
        SELECT study_pk, patient_pk, study_uid, study_id, study_date,
               study_time, accession_number, referring_physician,
               study_description, modalities_in_study, num_series,
               num_instances, created_at, updated_at
        FROM studies
        WHERE study_uid = ?;
    )";

    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return std::nullopt;
    }
    stmt.bind_text_static(1, study_uid);

    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }
    return parse_study_stmt_row(stmt.get());
}

[[nodiscard]] auto sqlite_find_study_by_pk(
    const detail::sqlite_access_context& ctx,
    int64_t pk) -> std::optional<study_record> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return std::nullopt;
    }

    static constexpr std::string_view kSql = R"(
        SELECT study_pk, patient_pk, study_uid, study_id, study_date,
               study_time, accession_number, referring_physician,
               study_description, modalities_in_study, num_series,
               num_instances, created_at, updated_at
        FROM studies
        WHERE study_pk = ?;
    )";

    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return std::nullopt;
    }
    stmt.bind_int64(1, pk);

    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }
    return parse_study_stmt_row(stmt.get());
}

[[nodiscard]] auto sqlite_search_studies(
    const detail::sqlite_access_context& ctx,
    const study_query& query) -> Result<std::vector<study_record>> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return make_error<std::vector<study_record>>(
            -1, "Database not connected", "storage");
    }

    std::string sql = R"(
        SELECT s.study_pk, s.patient_pk, s.study_uid, s.study_id, s.study_date,
               s.study_time, s.accession_number, s.referring_physician,
               s.study_description, s.modalities_in_study, s.num_series,
               s.num_instances, s.created_at, s.updated_at
        FROM studies s
        JOIN patients p ON s.patient_pk = p.patient_pk
        WHERE 1=1
    )";

    std::vector<std::string> params;
    params.reserve(12);
    if (query.patient_id.has_value()) {
        sql += " AND p.patient_id LIKE ? ESCAPE '\\'";
        params.push_back(study_to_like_pattern(*query.patient_id));
    }
    if (query.patient_name.has_value()) {
        sql += " AND p.patient_name LIKE ? ESCAPE '\\'";
        params.push_back(study_to_like_pattern(*query.patient_name));
    }
    if (query.study_uid.has_value()) {
        sql += " AND s.study_uid = ?";
        params.push_back(*query.study_uid);
    }
    if (query.study_id.has_value()) {
        sql += " AND s.study_id LIKE ? ESCAPE '\\'";
        params.push_back(study_to_like_pattern(*query.study_id));
    }
    if (query.study_date.has_value()) {
        sql += " AND s.study_date = ?";
        params.push_back(*query.study_date);
    }
    if (query.study_date_from.has_value()) {
        sql += " AND s.study_date >= ?";
        params.push_back(*query.study_date_from);
    }
    if (query.study_date_to.has_value()) {
        sql += " AND s.study_date <= ?";
        params.push_back(*query.study_date_to);
    }
    if (query.accession_number.has_value()) {
        sql += " AND s.accession_number LIKE ? ESCAPE '\\'";
        params.push_back(study_to_like_pattern(*query.accession_number));
    }
    if (query.modality.has_value()) {
        sql += " AND (s.modalities_in_study = ? OR "
               "s.modalities_in_study LIKE ? OR "
               "s.modalities_in_study LIKE ? OR "
               "s.modalities_in_study LIKE ?)";
        params.push_back(*query.modality);
        params.push_back(*query.modality + "\\%");
        params.push_back("%\\" + *query.modality);
        params.push_back("%\\" + *query.modality + "\\%");
    }
    if (query.referring_physician.has_value()) {
        sql += " AND s.referring_physician LIKE ? ESCAPE '\\'";
        params.push_back(study_to_like_pattern(*query.referring_physician));
    }
    if (query.study_description.has_value()) {
        sql += " AND s.study_description LIKE ? ESCAPE '\\'";
        params.push_back(study_to_like_pattern(*query.study_description));
    }

    sql += " ORDER BY s.study_date DESC, s.study_time DESC";

    if (query.limit > 0) {
        sql += " LIMIT ?";
    }
    if (query.offset > 0) {
        if (query.limit == 0) {
            sql += " LIMIT -1";
        }
        sql += " OFFSET ?";
    }

    auto [stmt, rc] = reader.cache->acquire(sql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<std::vector<study_record>>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to prepare query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }

    int idx = 1;
    for (const auto& p : params) {
        stmt.bind_text_static(idx++, p);
    }
    if (query.limit > 0) {
        stmt.bind_int64(idx++, static_cast<int64_t>(query.limit));
    }
    if (query.offset > 0) {
        stmt.bind_int64(idx++, static_cast<int64_t>(query.offset));
    }

    std::vector<study_record> results;
    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        results.push_back(parse_study_stmt_row(stmt.get()));
    }
    if (step_rc != SQLITE_DONE) {
        return make_error<std::vector<study_record>>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to execute query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }
    return ok(std::move(results));
}

[[nodiscard]] auto sqlite_delete_study(
    const detail::sqlite_access_context& ctx,
    std::string_view study_uid) -> VoidResult {
    if (ctx.writer_db == nullptr || ctx.writer_cache == nullptr) {
        return make_error<std::monostate>(
            -1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql =
        "DELETE FROM studies WHERE study_uid = ?;";
    auto [stmt, rc] = ctx.writer_cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<std::monostate>(
            rc,
            kcenon::pacs::compat::format("Failed to prepare delete: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }
    stmt.bind_text_static(1, study_uid);

    rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_DONE) {
        return make_error<std::monostate>(
            rc,
            kcenon::pacs::compat::format("Failed to delete study: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }
    return ok();
}

[[nodiscard]] auto sqlite_study_count(
    const detail::sqlite_access_context& ctx) -> Result<size_t> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return make_error<size_t>(-1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = "SELECT COUNT(*) FROM studies;";
    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to prepare query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }

    size_t count = 0;
    const int step_rc = sqlite3_step(stmt.get());
    if (step_rc == SQLITE_ROW) {
        count = static_cast<size_t>(sqlite3_column_int64(stmt.get(), 0));
    } else if (step_rc != SQLITE_DONE) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to execute query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }
    return ok(count);
}

[[nodiscard]] auto sqlite_study_count_for_patient(
    const detail::sqlite_access_context& ctx,
    int64_t patient_pk) -> Result<size_t> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return make_error<size_t>(-1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = R"(
        SELECT COUNT(*) FROM studies
        WHERE patient_pk = ?;
    )";
    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to prepare query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }
    stmt.bind_int64(1, patient_pk);

    size_t count = 0;
    const int step_rc = sqlite3_step(stmt.get());
    if (step_rc == SQLITE_ROW) {
        count = static_cast<size_t>(sqlite3_column_int64(stmt.get(), 0));
    } else if (step_rc != SQLITE_DONE) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to execute query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }
    return ok(count);
}

[[nodiscard]] auto sqlite_update_modalities_in_study(
    const detail::sqlite_access_context& ctx,
    int64_t study_pk) -> VoidResult {
    if (ctx.writer_db == nullptr || ctx.writer_cache == nullptr) {
        return make_error<std::monostate>(
            -1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = R"(
        UPDATE studies
        SET modalities_in_study = (
            SELECT GROUP_CONCAT(modality, '\')
            FROM (
                SELECT DISTINCT modality FROM series
                WHERE study_pk = ? AND modality IS NOT NULL AND modality != ''
            )
        ),
        updated_at = datetime('now')
        WHERE study_pk = ?;
    )";
    auto [stmt, rc] = ctx.writer_cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<std::monostate>(
            rc,
            kcenon::pacs::compat::format("Failed to prepare update: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }
    stmt.bind_int64(1, study_pk);
    stmt.bind_int64(2, study_pk);

    rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_DONE) {
        return make_error<std::monostate>(
            rc,
            kcenon::pacs::compat::format("Failed to update modalities: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }
    return ok();
}

}  // namespace
}  // namespace kcenon::pacs::storage

#ifdef PACS_WITH_DATABASE_SYSTEM

#include <kcenon/database/query_builder.h>
#include <kcenon/pacs/compat/format.h>

namespace kcenon::pacs::storage {

using kcenon::common::make_error;
using kcenon::common::ok;

// =============================================================================
// Constructor
// =============================================================================

study_repository::study_repository(std::shared_ptr<pacs_database_adapter> db)
    : base_repository(std::move(db), "studies", "study_pk") {}

// =============================================================================
// Timestamp Helpers
// =============================================================================

auto study_repository::parse_timestamp(const std::string& str) const
    -> std::chrono::system_clock::time_point {
    if (str.empty()) {
        return {};
    }

    std::tm tm{};
    if (std::sscanf(str.c_str(), "%d-%d-%d %d:%d:%d", &tm.tm_year, &tm.tm_mon,
                    &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) {
        return {};
    }

    tm.tm_year -= 1900;
    tm.tm_mon -= 1;

#ifdef _WIN32
    auto time = _mkgmtime(&tm);
#else
    auto time = timegm(&tm);
#endif

    return std::chrono::system_clock::from_time_t(time);
}

auto study_repository::format_timestamp(
    std::chrono::system_clock::time_point tp) const -> std::string {
    if (tp == std::chrono::system_clock::time_point{}) {
        return "";
    }

    auto time = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &time);
#else
    gmtime_r(&time, &tm);
#endif

    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

// =============================================================================
// Wildcard Pattern Helper
// =============================================================================

auto study_repository::to_like_pattern(std::string_view pattern)
    -> std::string {
    std::string result;
    result.reserve(pattern.size());

    for (char c : pattern) {
        if (c == '*') {
            result += '%';
        } else if (c == '?') {
            result += '_';
        } else if (c == '%' || c == '_') {
            result += '\\';
            result += c;
        } else {
            result += c;
        }
    }

    return result;
}

// =============================================================================
// Domain-Specific Operations
// =============================================================================

auto study_repository::upsert_study(int64_t patient_pk,
                                    std::string_view study_uid,
                                    std::string_view study_id,
                                    std::string_view study_date,
                                    std::string_view study_time,
                                    std::string_view accession_number,
                                    std::string_view referring_physician,
                                    std::string_view study_description)
    -> Result<int64_t> {
    study_record record;
    record.patient_pk = patient_pk;
    record.study_uid = std::string(study_uid);
    record.study_id = std::string(study_id);
    record.study_date = std::string(study_date);
    record.study_time = std::string(study_time);
    record.accession_number = std::string(accession_number);
    record.referring_physician = std::string(referring_physician);
    record.study_description = std::string(study_description);
    return upsert_study(record);
}

auto study_repository::upsert_study(const study_record& record)
    -> Result<int64_t> {
    if (record.study_uid.empty()) {
        return make_error<int64_t>(-1, "Study Instance UID is required",
                                   "storage");
    }

    if (record.study_uid.length() > 64) {
        return make_error<int64_t>(
            -1, "Study Instance UID exceeds maximum length of 64 characters",
            "storage");
    }

    if (record.patient_pk <= 0) {
        return make_error<int64_t>(-1, "Valid patient_pk is required",
                                   "storage");
    }

    if (!db() || !db()->is_connected()) {
        return make_error<int64_t>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_upsert_study(*ctx, record);
    }

    auto builder = query_builder();

    // Check if study exists
    auto check_sql = builder.select(std::vector<std::string>{"study_pk"})
                         .from("studies")
                         .where("study_uid", "=", record.study_uid)
                         .build();

    auto check_result = db()->select(check_sql);
    if (check_result.is_err()) {
        return make_error<int64_t>(
            -1,
            kcenon::pacs::compat::format("Failed to check study existence: {}",
                                check_result.error().message),
            "storage");
    }

    if (!check_result.value().empty()) {
        // Study exists - update
        auto existing = find_study(record.study_uid);
        if (!existing.has_value()) {
            return make_error<int64_t>(
                -1, "Study exists but could not retrieve record", "storage");
        }

        auto update_builder = db()->create_query_builder();
        auto update_sql =
            update_builder.update("studies")
                .set({{"patient_pk", std::to_string(record.patient_pk)},
                      {"study_id", record.study_id},
                      {"study_date", record.study_date},
                      {"study_time", record.study_time},
                      {"accession_number", record.accession_number},
                      {"referring_physician", record.referring_physician},
                      {"study_description", record.study_description},
                      {"updated_at", "datetime('now')"}})
                .where("study_uid", "=", record.study_uid)
                .build();

        auto update_result = db()->update(update_sql);
        if (update_result.is_err()) {
            return make_error<int64_t>(
                -1,
                kcenon::pacs::compat::format("Failed to update study: {}",
                                    update_result.error().message),
                "storage");
        }
        return existing->pk;
    } else {
        // Study doesn't exist - insert
        auto insert_builder = db()->create_query_builder();
        auto insert_sql =
            insert_builder.insert_into("studies")
                .values({{"patient_pk", std::to_string(record.patient_pk)},
                         {"study_uid", record.study_uid},
                         {"study_id", record.study_id},
                         {"study_date", record.study_date},
                         {"study_time", record.study_time},
                         {"accession_number", record.accession_number},
                         {"referring_physician", record.referring_physician},
                         {"study_description", record.study_description}})
                .build();

        auto insert_result = db()->insert(insert_sql);
        if (insert_result.is_err()) {
            return make_error<int64_t>(
                -1,
                kcenon::pacs::compat::format("Failed to insert study: {}",
                                    insert_result.error().message),
                "storage");
        }

        auto inserted = find_study(record.study_uid);
        if (!inserted.has_value()) {
            return make_error<int64_t>(
                -1, "Study inserted but could not retrieve record", "storage");
        }
        return inserted->pk;
    }
}

auto study_repository::find_study(std::string_view study_uid)
    -> std::optional<study_record> {
    if (!db() || !db()->is_connected()) {
        return std::nullopt;
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_find_study(*ctx, study_uid);
    }

    auto builder = query_builder();
    auto select_sql =
        builder
            .select(select_columns())
            .from("studies")
            .where("study_uid", "=", std::string(study_uid))
            .build();

    auto result = db()->select(select_sql);
    if (result.is_err() || result.value().empty()) {
        return std::nullopt;
    }

    return map_row_to_entity(result.value()[0]);
}

auto study_repository::find_study_by_pk(int64_t pk)
    -> std::optional<study_record> {
    if (!db() || !db()->is_connected()) {
        return std::nullopt;
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_find_study_by_pk(*ctx, pk);
    }

    auto builder = query_builder();
    auto select_sql =
        builder
            .select(select_columns())
            .from("studies")
            .where("study_pk", "=", pk)
            .build();

    auto result = db()->select(select_sql);
    if (result.is_err() || result.value().empty()) {
        return std::nullopt;
    }

    return map_row_to_entity(result.value()[0]);
}

auto study_repository::search_studies(const study_query& query)
    -> Result<std::vector<study_record>> {
    if (!db() || !db()->is_connected()) {
        return make_error<std::vector<study_record>>(
            -1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_search_studies(*ctx, query);
    }

    // Build SQL query with JOIN if patient filters are present
    std::string sql;
    std::vector<std::string> where_clauses;

    if (query.patient_id.has_value() || query.patient_name.has_value()) {
        sql = R"(
            SELECT s.study_pk, s.patient_pk, s.study_uid, s.study_id, s.study_date,
                   s.study_time, s.accession_number, s.referring_physician,
                   s.study_description, s.modalities_in_study, s.num_series,
                   s.num_instances, s.created_at, s.updated_at
            FROM studies s
            JOIN patients p ON s.patient_pk = p.patient_pk
        )";

        if (query.patient_id.has_value()) {
            where_clauses.push_back(
                kcenon::pacs::compat::format("p.patient_id LIKE {} ESCAPE '\\'",
                                   sql_literal(to_like_pattern(*query.patient_id))));
        }

        if (query.patient_name.has_value()) {
            where_clauses.push_back(
                kcenon::pacs::compat::format("p.patient_name LIKE {} ESCAPE '\\'",
                                   sql_literal(to_like_pattern(*query.patient_name))));
        }
    } else {
        sql = R"(
            SELECT study_pk, patient_pk, study_uid, study_id, study_date,
                   study_time, accession_number, referring_physician,
                   study_description, modalities_in_study, num_series,
                   num_instances, created_at, updated_at
            FROM studies
        )";
    }

    // Add study-specific filters
    std::string prefix = (query.patient_id.has_value() || query.patient_name.has_value()) ? "s." : "";

    if (query.study_uid.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("{}study_uid = {}", prefix, sql_literal(*query.study_uid)));
    }

    if (query.study_id.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("{}study_id LIKE {} ESCAPE '\\'", prefix,
                               sql_literal(to_like_pattern(*query.study_id))));
    }

    if (query.study_date.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("{}study_date = {}", prefix, sql_literal(*query.study_date)));
    }

    if (query.study_date_from.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("{}study_date >= {}", prefix, sql_literal(*query.study_date_from)));
    }

    if (query.study_date_to.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("{}study_date <= {}", prefix, sql_literal(*query.study_date_to)));
    }

    if (query.accession_number.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("{}accession_number LIKE {} ESCAPE '\\'", prefix,
                               sql_literal(to_like_pattern(*query.accession_number))));
    }

    if (query.referring_physician.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("{}referring_physician LIKE {} ESCAPE '\\'", prefix,
                               sql_literal(to_like_pattern(*query.referring_physician))));
    }

    if (query.study_description.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("{}study_description LIKE {} ESCAPE '\\'", prefix,
                               sql_literal(to_like_pattern(*query.study_description))));
    }

    if (query.modality.has_value()) {
        const auto& mod = *query.modality;
        where_clauses.push_back(kcenon::pacs::compat::format(
            "({}modalities_in_study = {} OR "
            "{}modalities_in_study LIKE {} OR "
            "{}modalities_in_study LIKE {} OR "
            "{}modalities_in_study LIKE {})",
            prefix, sql_literal(mod), prefix, sql_literal(mod+"\\%"), prefix, sql_literal("%\\"+mod), prefix,
            sql_literal("%\\"+mod+"\\%")));
    }

    // Build WHERE clause
    if (!where_clauses.empty()) {
        sql += " WHERE " + where_clauses[0];
        for (size_t i = 1; i < where_clauses.size(); ++i) {
            sql += " AND " + where_clauses[i];
        }
    }

    // Add ORDER BY
    sql += kcenon::pacs::compat::format(" ORDER BY {}study_date DESC, {}study_time DESC",
                               prefix, prefix);

    if (query.limit > 0) {
        sql += kcenon::pacs::compat::format(" LIMIT {}", query.limit);
    }

    if (query.offset > 0) {
        sql += kcenon::pacs::compat::format(" OFFSET {}", query.offset);
    }

    auto result = db()->select(sql);
    if (result.is_err()) {
        return make_error<std::vector<study_record>>(
            -1,
            kcenon::pacs::compat::format("Query failed: {}", result.error().message),
            "storage");
    }

    std::vector<study_record> results;
    results.reserve(result.value().size());
    for (const auto& row : result.value()) {
        results.push_back(map_row_to_entity(row));
    }
    return ok(std::move(results));
}

auto study_repository::delete_study(std::string_view study_uid) -> VoidResult {
    if (!db() || !db()->is_connected()) {
        return make_error<std::monostate>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_delete_study(*ctx, study_uid);
    }

    auto builder = query_builder();
    auto delete_sql = builder.delete_from("studies")
                          .where("study_uid", "=", std::string(study_uid))
                          .build();

    auto result = db()->remove(delete_sql);
    if (result.is_err()) {
        return make_error<std::monostate>(
            -1,
            kcenon::pacs::compat::format("Failed to delete study: {}",
                                 result.error().message),
            "storage");
    }
    return ok();
}

auto study_repository::study_count() -> Result<size_t> {
    if (!db() || !db()->is_connected()) {
        return make_error<size_t>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_study_count(*ctx);
    }

    auto result = db()->select("SELECT COUNT(*) AS count FROM studies;");
    if (result.is_err()) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Query failed: {}", result.error().message),
            "storage");
    }

    if (result.value().empty()) {
        return make_error<size_t>(
            database_query_error,
            "Missing count row in database result",
            "storage");
    }

    const auto& row = result.value()[0];
    auto it = row.find("count");
    if (it == row.end() && !row.empty()) {
        it = row.begin();
    }
    if (it == row.end() || it->second.empty()) {
        return make_error<size_t>(
            database_query_error,
            "Missing count value in query result",
            "storage");
    }

    const std::string_view sv = it->second;
    if (sv[0] == '+' || sv[0] == '-' || sv[0] == ' ' || sv[0] == '\t') {
        return make_error<size_t>(
            value_conversion_error,
            "Invalid numeric count value",
            "storage");
    }

    int64_t parsed = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() || parsed < 0) {
        return make_error<size_t>(
            value_conversion_error,
            "Invalid numeric count value",
            "storage");
    }

    return ok(static_cast<size_t>(parsed));
}

auto study_repository::study_count_for_patient(int64_t patient_pk)
    -> Result<size_t> {
    if (!db() || !db()->is_connected()) {
        return make_error<size_t>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_study_count_for_patient(*ctx, patient_pk);
    }

    auto result = db()->select(kcenon::pacs::compat::format(
        "SELECT COUNT(*) AS count FROM studies WHERE patient_pk = {};",
        patient_pk));
    if (result.is_err()) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Query failed: {}", result.error().message),
            "storage");
    }

    if (result.value().empty()) {
        return make_error<size_t>(
            database_query_error,
            "Missing count row in database result",
            "storage");
    }

    const auto& row = result.value()[0];
    auto it = row.find("count");
    if (it == row.end() && !row.empty()) {
        it = row.begin();
    }
    if (it == row.end() || it->second.empty()) {
        return make_error<size_t>(
            database_query_error,
            "Missing count value in query result",
            "storage");
    }

    const std::string_view sv = it->second;
    if (sv[0] == '+' || sv[0] == '-' || sv[0] == ' ' || sv[0] == '\t') {
        return make_error<size_t>(
            value_conversion_error,
            "Invalid numeric count value",
            "storage");
    }

    int64_t parsed = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec != std::errc{} || ptr != sv.data() + sv.size() || parsed < 0) {
        return make_error<size_t>(
            value_conversion_error,
            "Invalid numeric count value",
            "storage");
    }

    return ok(static_cast<size_t>(parsed));
}

auto study_repository::update_modalities_in_study(int64_t study_pk)
    -> VoidResult {
    if (!db() || !db()->is_connected()) {
        return make_error<std::monostate>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_update_modalities_in_study(*ctx, study_pk);
    }

    auto update_sql = kcenon::pacs::compat::format(
        R"(UPDATE studies
SET modalities_in_study = (
        SELECT GROUP_CONCAT(modality, '\')
        FROM (
            SELECT DISTINCT modality
            FROM series
            WHERE study_pk = {} AND modality IS NOT NULL AND modality != ''
        )
    ),
    updated_at = datetime('now')
WHERE study_pk = {};)",
        study_pk, study_pk);

    auto update_result = db()->update(update_sql);
    if (update_result.is_err()) {
        return make_error<std::monostate>(
            -1,
            kcenon::pacs::compat::format("Failed to update modalities: {}",
                                 update_result.error().message),
            "storage");
    }
    return ok();
}

// =============================================================================
// base_repository Overrides
// =============================================================================

auto study_repository::map_row_to_entity(const database_row& row) const
    -> study_record {
    study_record record;

    auto get_str = [&row](const std::string& key) -> std::string {
        auto it = row.find(key);
        return (it != row.end()) ? it->second : std::string{};
    };

    auto get_int64 = [&row](const std::string& key) -> int64_t {
        auto it = row.find(key);
        if (it != row.end() && !it->second.empty()) {
            try {
                return std::stoll(it->second);
            } catch (...) {
                return 0;
            }
        }
        return 0;
    };

    auto get_optional_int = [&row](const std::string& key) -> std::optional<int> {
        auto it = row.find(key);
        if (it != row.end() && !it->second.empty()) {
            try {
                return std::stoi(it->second);
            } catch (...) {
                return std::nullopt;
            }
        }
        return std::nullopt;
    };

    record.pk = get_int64("study_pk");
    record.patient_pk = get_int64("patient_pk");
    record.study_uid = get_str("study_uid");
    record.study_id = get_str("study_id");
    record.study_date = get_str("study_date");
    record.study_time = get_str("study_time");
    record.accession_number = get_str("accession_number");
    record.referring_physician = get_str("referring_physician");
    record.study_description = get_str("study_description");
    record.modalities_in_study = get_str("modalities_in_study");
    record.num_instances = get_optional_int("num_instances").value_or(0);
    record.num_series = get_optional_int("num_series").value_or(0);

    auto created_at_str = get_str("created_at");
    if (!created_at_str.empty()) {
        record.created_at = parse_timestamp(created_at_str);
    }

    auto updated_at_str = get_str("updated_at");
    if (!updated_at_str.empty()) {
        record.updated_at = parse_timestamp(updated_at_str);
    }

    return record;
}

auto study_repository::entity_to_row(const study_record& entity) const
    -> std::map<std::string, database_value> {
    std::map<std::string, database_value> row;

    row["patient_pk"] = std::to_string(entity.patient_pk);
    row["study_uid"] = entity.study_uid;
    row["study_id"] = entity.study_id;
    row["study_date"] = entity.study_date;
    row["study_time"] = entity.study_time;
    row["accession_number"] = entity.accession_number;
    row["referring_physician"] = entity.referring_physician;
    row["study_description"] = entity.study_description;
    row["modalities_in_study"] = entity.modalities_in_study;
    row["num_series"] = std::to_string(entity.num_series);
    row["num_instances"] = std::to_string(entity.num_instances);

    auto now = std::chrono::system_clock::now();
    if (entity.created_at != std::chrono::system_clock::time_point{}) {
        row["created_at"] = format_timestamp(entity.created_at);
    } else {
        row["created_at"] = format_timestamp(now);
    }

    if (entity.updated_at != std::chrono::system_clock::time_point{}) {
        row["updated_at"] = format_timestamp(entity.updated_at);
    } else {
        row["updated_at"] = format_timestamp(now);
    }

    return row;
}

auto study_repository::get_pk(const study_record& entity) const -> int64_t {
    return entity.pk;
}

auto study_repository::has_pk(const study_record& entity) const -> bool {
    return entity.pk > 0;
}

auto study_repository::select_columns() const -> std::vector<std::string> {
    return {"study_pk",        "patient_pk",         "study_uid",
            "study_id",        "study_date",         "study_time",
            "accession_number", "referring_physician", "study_description",
            "modalities_in_study", "num_series",     "num_instances",
            "created_at",      "updated_at"};
}

}  // namespace kcenon::pacs::storage

#else  // !PACS_WITH_DATABASE_SYSTEM

namespace kcenon::pacs::storage {

namespace {

[[nodiscard]] auto make_local_ctx(
    sqlite3* db,
    detail::sqlite_statement_cache* owned,
    const detail::sqlite_access_context* external) noexcept
    -> detail::sqlite_access_context {
    if (external != nullptr) {
        return *external;
    }
    return detail::sqlite_access_context{
        db, owned, nullptr, nullptr, nullptr, nullptr};
}

}  // namespace

study_repository::study_repository(sqlite3* db)
    : db_(db),
      owned_stmt_cache_(
          std::make_unique<detail::sqlite_statement_cache>(db, 64)) {}

study_repository::~study_repository() = default;

study_repository::study_repository(study_repository&&) noexcept = default;

auto study_repository::operator=(study_repository&&) noexcept
    -> study_repository& = default;

void study_repository::attach_sqlite_context(
    const detail::sqlite_access_context* ctx) noexcept {
    external_ctx_ = ctx;
}

auto study_repository::to_like_pattern(std::string_view pattern)
    -> std::string {
    return study_to_like_pattern(pattern);
}

auto study_repository::parse_study_row(void* stmt_ptr) const -> study_record {
    return parse_study_stmt_row(static_cast<sqlite3_stmt*>(stmt_ptr));
}

auto study_repository::upsert_study(int64_t patient_pk,
                                    std::string_view study_uid,
                                    std::string_view study_id,
                                    std::string_view study_date,
                                    std::string_view study_time,
                                    std::string_view accession_number,
                                    std::string_view referring_physician,
                                    std::string_view study_description)
    -> Result<int64_t> {
    study_record record;
    record.patient_pk = patient_pk;
    record.study_uid = std::string(study_uid);
    record.study_id = std::string(study_id);
    record.study_date = std::string(study_date);
    record.study_time = std::string(study_time);
    record.accession_number = std::string(accession_number);
    record.referring_physician = std::string(referring_physician);
    record.study_description = std::string(study_description);
    return upsert_study(record);
}

auto study_repository::upsert_study(const study_record& record)
    -> Result<int64_t> {
    return sqlite_upsert_study(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), record);
}

auto study_repository::find_study(std::string_view study_uid) const
    -> std::optional<study_record> {
    return sqlite_find_study(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), study_uid);
}

auto study_repository::find_study_by_pk(int64_t pk) const
    -> std::optional<study_record> {
    return sqlite_find_study_by_pk(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), pk);
}

auto study_repository::search_studies(const study_query& query) const
    -> Result<std::vector<study_record>> {
    return sqlite_search_studies(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), query);
}

auto study_repository::delete_study(std::string_view study_uid) -> VoidResult {
    return sqlite_delete_study(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), study_uid);
}

auto study_repository::study_count() const -> Result<size_t> {
    return sqlite_study_count(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_));
}

auto study_repository::study_count_for_patient(int64_t patient_pk) const
    -> Result<size_t> {
    return sqlite_study_count_for_patient(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), patient_pk);
}

auto study_repository::update_modalities_in_study(int64_t study_pk)
    -> VoidResult {
    return sqlite_update_modalities_in_study(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), study_pk);
}

}  // namespace kcenon::pacs::storage

#endif  // PACS_WITH_DATABASE_SYSTEM
