// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file patient_repository.cpp
 * @brief Implementation of the patient repository
 *
 * @see Issue #896 - Decompose index_database into metadata and lifecycle stores
 * @see Issue #912 - Part 1: Extract patient and study metadata repositories
 */

#include "kcenon/pacs/storage/patient_repository.h"

#include "sqlite_statement_cache.h"

#include <kcenon/pacs/compat/format.h>
#include <kcenon/pacs/core/result.h>
#include <sqlite3.h>

#include <charconv>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace kcenon::pacs::storage {
namespace {

using kcenon::common::make_error;
using kcenon::common::ok;
using namespace kcenon::pacs::error_codes;

[[nodiscard]] auto patient_to_like_pattern(std::string_view pattern)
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

[[nodiscard]] auto parse_patient_stmt_row(sqlite3_stmt* stmt)
    -> patient_record {
    patient_record record;
    record.pk = sqlite3_column_int64(stmt, 0);
    record.patient_id = detail::column_text(stmt, 1);
    record.patient_name = detail::column_text(stmt, 2);
    record.birth_date = detail::column_text(stmt, 3);
    record.sex = detail::column_text(stmt, 4);
    record.other_ids = detail::column_text(stmt, 5);
    record.ethnic_group = detail::column_text(stmt, 6);
    record.comments = detail::column_text(stmt, 7);
    record.created_at =
        detail::parse_utc_datetime(detail::column_text(stmt, 8).c_str());
    record.updated_at =
        detail::parse_utc_datetime(detail::column_text(stmt, 9).c_str());
    return record;
}

[[nodiscard]] auto sqlite_upsert_patient(
    const detail::sqlite_access_context& ctx,
    const patient_record& record) -> Result<int64_t> {
    if (record.patient_id.empty()) {
        return make_error<int64_t>(-1, "Patient ID is required", "storage");
    }
    if (record.patient_id.length() > 64) {
        return make_error<int64_t>(
            -1, "Patient ID exceeds maximum length of 64 characters",
            "storage");
    }
    if (!record.sex.empty() && record.sex != "M" && record.sex != "F" &&
        record.sex != "O") {
        return make_error<int64_t>(
            -1, "Invalid sex value. Must be M, F, or O", "storage");
    }
    if (ctx.writer_db == nullptr || ctx.writer_cache == nullptr) {
        return make_error<int64_t>(-1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = R"(
        INSERT INTO patients (
            patient_id, patient_name, birth_date, sex,
            other_ids, ethnic_group, comments, updated_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, datetime('now'))
        ON CONFLICT(patient_id) DO UPDATE SET
            patient_name = excluded.patient_name,
            birth_date = excluded.birth_date,
            sex = excluded.sex,
            other_ids = excluded.other_ids,
            ethnic_group = excluded.ethnic_group,
            comments = excluded.comments,
            updated_at = datetime('now')
        RETURNING patient_pk;
    )";

    auto [stmt, rc] = ctx.writer_cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<int64_t>(
            rc,
            kcenon::pacs::compat::format("Failed to prepare statement: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }

    stmt.bind_text_static(1, record.patient_id);
    stmt.bind_text_static(2, record.patient_name);
    stmt.bind_text_static(3, record.birth_date);
    stmt.bind_text_static(4, record.sex);
    stmt.bind_text_static(5, record.other_ids);
    stmt.bind_text_static(6, record.ethnic_group);
    stmt.bind_text_static(7, record.comments);

    rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_ROW) {
        return make_error<int64_t>(
            rc,
            kcenon::pacs::compat::format("Failed to upsert patient: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }

    return sqlite3_column_int64(stmt.get(), 0);
}

[[nodiscard]] auto sqlite_find_patient(
    const detail::sqlite_access_context& ctx,
    std::string_view patient_id) -> std::optional<patient_record> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return std::nullopt;
    }

    static constexpr std::string_view kSql = R"(
        SELECT patient_pk, patient_id, patient_name, birth_date, sex,
               other_ids, ethnic_group, comments, created_at, updated_at
        FROM patients
        WHERE patient_id = ?;
    )";

    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return std::nullopt;
    }
    stmt.bind_text_static(1, patient_id);

    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }
    return parse_patient_stmt_row(stmt.get());
}

[[nodiscard]] auto sqlite_find_patient_by_pk(
    const detail::sqlite_access_context& ctx,
    int64_t pk) -> std::optional<patient_record> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return std::nullopt;
    }

    static constexpr std::string_view kSql = R"(
        SELECT patient_pk, patient_id, patient_name, birth_date, sex,
               other_ids, ethnic_group, comments, created_at, updated_at
        FROM patients
        WHERE patient_pk = ?;
    )";

    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return std::nullopt;
    }
    stmt.bind_int64(1, pk);

    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }
    return parse_patient_stmt_row(stmt.get());
}

[[nodiscard]] auto sqlite_search_patients(
    const detail::sqlite_access_context& ctx,
    const patient_query& query) -> Result<std::vector<patient_record>> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return make_error<std::vector<patient_record>>(
            -1, "Database not connected", "storage");
    }

    std::string sql = R"(
        SELECT patient_pk, patient_id, patient_name, birth_date, sex,
               other_ids, ethnic_group, comments, created_at, updated_at
        FROM patients
        WHERE 1=1
    )";

    std::vector<std::string> params;
    params.reserve(6);
    if (query.patient_id.has_value()) {
        sql += " AND patient_id LIKE ? ESCAPE '\\'";
        params.push_back(patient_to_like_pattern(*query.patient_id));
    }
    if (query.patient_name.has_value()) {
        sql += " AND patient_name LIKE ? ESCAPE '\\'";
        params.push_back(patient_to_like_pattern(*query.patient_name));
    }
    if (query.birth_date.has_value()) {
        sql += " AND birth_date = ?";
        params.push_back(*query.birth_date);
    }
    if (query.birth_date_from.has_value()) {
        sql += " AND birth_date >= ?";
        params.push_back(*query.birth_date_from);
    }
    if (query.birth_date_to.has_value()) {
        sql += " AND birth_date <= ?";
        params.push_back(*query.birth_date_to);
    }
    if (query.sex.has_value()) {
        sql += " AND sex = ?";
        params.push_back(*query.sex);
    }

    sql += " ORDER BY patient_name, patient_id";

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
        return make_error<std::vector<patient_record>>(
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

    std::vector<patient_record> results;
    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        results.push_back(parse_patient_stmt_row(stmt.get()));
    }
    if (step_rc != SQLITE_DONE) {
        return make_error<std::vector<patient_record>>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to execute query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }
    return ok(std::move(results));
}

[[nodiscard]] auto sqlite_delete_patient(
    const detail::sqlite_access_context& ctx,
    std::string_view patient_id) -> VoidResult {
    if (ctx.writer_db == nullptr || ctx.writer_cache == nullptr) {
        return make_error<std::monostate>(
            -1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql =
        "DELETE FROM patients WHERE patient_id = ?;";
    auto [stmt, rc] = ctx.writer_cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<std::monostate>(
            rc,
            kcenon::pacs::compat::format("Failed to prepare delete: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }
    stmt.bind_text_static(1, patient_id);

    rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_DONE) {
        return make_error<std::monostate>(
            rc,
            kcenon::pacs::compat::format("Failed to delete patient: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }
    return ok();
}

[[nodiscard]] auto sqlite_patient_count(
    const detail::sqlite_access_context& ctx) -> Result<size_t> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return make_error<size_t>(-1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = "SELECT COUNT(*) FROM patients;";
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

patient_repository::patient_repository(
    std::shared_ptr<pacs_database_adapter> db)
    : base_repository(std::move(db), "patients", "patient_pk") {}

// =============================================================================
// Timestamp Helpers
// =============================================================================

auto patient_repository::parse_timestamp(const std::string& str) const
    -> std::chrono::system_clock::time_point {
    if (str.empty()) {
        return {};
    }

    std::tm tm{};
    std::istringstream ss(str);
    ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
    if (ss.fail()) {
        return {};
    }

#ifdef _WIN32
    auto time = _mkgmtime(&tm);
#else
    auto time = timegm(&tm);
#endif

    return std::chrono::system_clock::from_time_t(time);
}

auto patient_repository::format_timestamp(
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

auto patient_repository::to_like_pattern(std::string_view pattern)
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

auto patient_repository::upsert_patient(std::string_view patient_id,
                                        std::string_view patient_name,
                                        std::string_view birth_date,
                                        std::string_view sex)
    -> Result<int64_t> {
    patient_record record;
    record.patient_id = std::string(patient_id);
    record.patient_name = std::string(patient_name);
    record.birth_date = std::string(birth_date);
    record.sex = std::string(sex);
    return upsert_patient(record);
}

auto patient_repository::upsert_patient(const patient_record& record)
    -> Result<int64_t> {
    if (record.patient_id.empty()) {
        return make_error<int64_t>(-1, "Patient ID is required", "storage");
    }

    if (record.patient_id.length() > 64) {
        return make_error<int64_t>(
            -1, "Patient ID exceeds maximum length of 64 characters",
            "storage");
    }

    if (!record.sex.empty() && record.sex != "M" && record.sex != "F" &&
        record.sex != "O") {
        return make_error<int64_t>(
            -1, "Invalid sex value. Must be M, F, or O", "storage");
    }

    if (!db() || !db()->is_connected()) {
        return make_error<int64_t>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_upsert_patient(*ctx, record);
    }

    auto builder = query_builder();

    // Check if patient exists
    auto check_sql = builder.select(std::vector<std::string>{"patient_pk"})
                         .from("patients")
                         .where("patient_id", "=", record.patient_id)
                         .build();

    auto check_result = db()->select(check_sql);
    if (check_result.is_err()) {
        return make_error<int64_t>(
            -1,
            kcenon::pacs::compat::format("Failed to check patient existence: {}",
                                check_result.error().message),
            "storage");
    }

    if (!check_result.value().empty()) {
        // Patient exists - update
        auto existing = find_patient(record.patient_id);
        if (!existing.has_value()) {
            return make_error<int64_t>(
                -1, "Patient exists but could not retrieve record", "storage");
        }

        database::query_builder update_builder(database::database_types::sqlite);
        auto update_sql =
            update_builder.update("patients")
                .set({{"patient_name", record.patient_name},
                      {"birth_date", record.birth_date},
                      {"sex", record.sex},
                      {"other_ids", record.other_ids},
                      {"ethnic_group", record.ethnic_group},
                      {"comments", record.comments},
                      {"updated_at", "datetime('now')"}})
                .where("patient_id", "=", record.patient_id)
                .build();

        auto update_result = db()->update(update_sql);
        if (update_result.is_err()) {
            return make_error<int64_t>(
                -1,
                kcenon::pacs::compat::format("Failed to update patient: {}",
                                    update_result.error().message),
                "storage");
        }

        return existing->pk;
    } else {
        // Patient doesn't exist - insert
        database::query_builder insert_builder(database::database_types::sqlite);
        auto insert_sql =
            insert_builder.insert_into("patients")
                .values({{"patient_id", record.patient_id},
                         {"patient_name", record.patient_name},
                         {"birth_date", record.birth_date},
                         {"sex", record.sex},
                         {"other_ids", record.other_ids},
                         {"ethnic_group", record.ethnic_group},
                         {"comments", record.comments}})
                .build();

        auto insert_result = db()->insert(insert_sql);
        if (insert_result.is_err()) {
            return make_error<int64_t>(
                -1,
                kcenon::pacs::compat::format("Failed to insert patient: {}",
                                    insert_result.error().message),
                "storage");
        }

        // Retrieve the inserted patient to get pk
        auto inserted = find_patient(record.patient_id);
        if (!inserted.has_value()) {
            return make_error<int64_t>(
                -1, "Patient inserted but could not retrieve record", "storage");
        }

        return inserted->pk;
    }
}

auto patient_repository::find_patient(std::string_view patient_id)
    -> std::optional<patient_record> {
    if (!db() || !db()->is_connected()) {
        return std::nullopt;
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_find_patient(*ctx, patient_id);
    }

    auto builder = query_builder();
    auto select_sql =
        builder
            .select(select_columns())
            .from("patients")
            .where("patient_id", "=", std::string(patient_id))
            .build();

    auto result = db()->select(select_sql);
    if (result.is_err() || result.value().empty()) {
        return std::nullopt;
    }

    return map_row_to_entity(result.value()[0]);
}

auto patient_repository::find_patient_by_pk(int64_t pk)
    -> std::optional<patient_record> {
    if (!db() || !db()->is_connected()) {
        return std::nullopt;
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_find_patient_by_pk(*ctx, pk);
    }

    auto builder = query_builder();
    auto select_sql =
        builder
            .select(select_columns())
            .from("patients")
            .where("patient_pk", "=", pk)
            .build();

    auto result = db()->select(select_sql);
    if (result.is_err() || result.value().empty()) {
        return std::nullopt;
    }

    return map_row_to_entity(result.value()[0]);
}

auto patient_repository::search_patients(const patient_query& query)
    -> Result<std::vector<patient_record>> {
    if (!db() || !db()->is_connected()) {
        return make_error<std::vector<patient_record>>(
            -1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_search_patients(*ctx, query);
    }

    auto builder = query_builder();
    builder.select(select_columns());
    builder.from("patients");

    if (query.patient_id.has_value()) {
        builder.where("patient_id", "LIKE", to_like_pattern(*query.patient_id));
    }

    if (query.patient_name.has_value()) {
        builder.where("patient_name", "LIKE", to_like_pattern(*query.patient_name));
    }

    if (query.birth_date.has_value()) {
        builder.where("birth_date", "=", *query.birth_date);
    }

    if (query.birth_date_from.has_value()) {
        builder.where("birth_date", ">=", *query.birth_date_from);
    }

    if (query.birth_date_to.has_value()) {
        builder.where("birth_date", "<=", *query.birth_date_to);
    }

    if (query.sex.has_value()) {
        builder.where("sex", "=", *query.sex);
    }

    builder.order_by("patient_name");
    builder.order_by("patient_id");

    if (query.limit > 0) {
        builder.limit(static_cast<int>(query.limit));
    }

    if (query.offset > 0) {
        builder.offset(static_cast<int>(query.offset));
    }

    auto select_sql = builder.build();
    auto result = db()->select(select_sql);
    if (result.is_err()) {
        return make_error<std::vector<patient_record>>(
            -1,
            kcenon::pacs::compat::format("Query failed: {}", result.error().message),
            "storage");
    }

    std::vector<patient_record> results;
    results.reserve(result.value().size());
    for (const auto& row : result.value()) {
        results.push_back(map_row_to_entity(row));
    }
    return ok(std::move(results));
}

auto patient_repository::delete_patient(std::string_view patient_id)
    -> VoidResult {
    if (!db() || !db()->is_connected()) {
        return make_error<std::monostate>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_delete_patient(*ctx, patient_id);
    }

    auto builder = query_builder();
    auto delete_sql = builder.delete_from("patients")
                          .where("patient_id", "=", std::string(patient_id))
                          .build();

    auto result = db()->remove(delete_sql);
    if (result.is_err()) {
        return make_error<std::monostate>(
            -1,
            kcenon::pacs::compat::format("Failed to delete patient: {}",
                                 result.error().message),
            "storage");
    }
    return ok();
}

auto patient_repository::patient_count() -> Result<size_t> {
    if (!db() || !db()->is_connected()) {
        return make_error<size_t>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_patient_count(*ctx);
    }

    auto result = db()->select("SELECT COUNT(*) AS count FROM patients;");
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

// =============================================================================
// base_repository Overrides
// =============================================================================

auto patient_repository::map_row_to_entity(const database_row& row) const
    -> patient_record {
    patient_record record;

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

    record.pk = get_int64("patient_pk");
    record.patient_id = get_str("patient_id");
    record.patient_name = get_str("patient_name");
    record.birth_date = get_str("birth_date");
    record.sex = get_str("sex");
    record.other_ids = get_str("other_ids");
    record.ethnic_group = get_str("ethnic_group");
    record.comments = get_str("comments");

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

auto patient_repository::entity_to_row(const patient_record& entity) const
    -> std::map<std::string, database_value> {
    std::map<std::string, database_value> row;

    row["patient_id"] = entity.patient_id;
    row["patient_name"] = entity.patient_name;
    row["birth_date"] = entity.birth_date;
    row["sex"] = entity.sex;
    row["other_ids"] = entity.other_ids;
    row["ethnic_group"] = entity.ethnic_group;
    row["comments"] = entity.comments;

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

auto patient_repository::get_pk(const patient_record& entity) const
    -> int64_t {
    return entity.pk;
}

auto patient_repository::has_pk(const patient_record& entity) const -> bool {
    return entity.pk > 0;
}

auto patient_repository::select_columns() const -> std::vector<std::string> {
    return {"patient_pk", "patient_id",   "patient_name", "birth_date",
            "sex",        "other_ids",    "ethnic_group", "comments",
            "created_at", "updated_at"};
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

patient_repository::patient_repository(sqlite3* db)
    : db_(db),
      owned_stmt_cache_(
          std::make_unique<detail::sqlite_statement_cache>(db, 64)) {}

patient_repository::~patient_repository() = default;

patient_repository::patient_repository(patient_repository&&) noexcept = default;

auto patient_repository::operator=(patient_repository&&) noexcept
    -> patient_repository& = default;

void patient_repository::attach_sqlite_context(
    const detail::sqlite_access_context* ctx) noexcept {
    external_ctx_ = ctx;
}

auto patient_repository::to_like_pattern(std::string_view pattern)
    -> std::string {
    return patient_to_like_pattern(pattern);
}

auto patient_repository::parse_patient_row(void* stmt_ptr) const
    -> patient_record {
    return parse_patient_stmt_row(static_cast<sqlite3_stmt*>(stmt_ptr));
}

auto patient_repository::upsert_patient(std::string_view patient_id,
                                        std::string_view patient_name,
                                        std::string_view birth_date,
                                        std::string_view sex)
    -> Result<int64_t> {
    patient_record record;
    record.patient_id = std::string(patient_id);
    record.patient_name = std::string(patient_name);
    record.birth_date = std::string(birth_date);
    record.sex = std::string(sex);
    return upsert_patient(record);
}

auto patient_repository::upsert_patient(const patient_record& record)
    -> Result<int64_t> {
    return sqlite_upsert_patient(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), record);
}

auto patient_repository::find_patient(std::string_view patient_id) const
    -> std::optional<patient_record> {
    return sqlite_find_patient(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), patient_id);
}

auto patient_repository::find_patient_by_pk(int64_t pk) const
    -> std::optional<patient_record> {
    return sqlite_find_patient_by_pk(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), pk);
}

auto patient_repository::search_patients(const patient_query& query) const
    -> Result<std::vector<patient_record>> {
    return sqlite_search_patients(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), query);
}

auto patient_repository::delete_patient(std::string_view patient_id)
    -> VoidResult {
    return sqlite_delete_patient(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), patient_id);
}

auto patient_repository::patient_count() const -> Result<size_t> {
    return sqlite_patient_count(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_));
}

}  // namespace kcenon::pacs::storage

#endif  // PACS_WITH_DATABASE_SYSTEM
