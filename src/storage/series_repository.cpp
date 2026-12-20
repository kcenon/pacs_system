// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file series_repository.cpp
 * @brief Implementation of the series repository
 *
 * @see Issue #896 - Decompose index_database into metadata and lifecycle stores
 * @see Issue #913 - Part 2: Extract series and instance metadata repositories
 */

#include "kcenon/pacs/storage/series_repository.h"
#include "kcenon/pacs/storage/sql_literal.h"

#include "sqlite_statement_cache.h"

#include <kcenon/pacs/compat/format.h>
#include <kcenon/pacs/core/result.h>
#include <sqlite3.h>

#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace kcenon::pacs::storage {
namespace {

using kcenon::common::make_error;
using kcenon::common::ok;
using namespace kcenon::pacs::error_codes;

[[nodiscard]] auto series_to_like_pattern(std::string_view pattern)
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

[[nodiscard]] auto parse_series_stmt_row(sqlite3_stmt* stmt) -> series_record {
    series_record record;
    record.pk = sqlite3_column_int64(stmt, 0);
    record.study_pk = sqlite3_column_int64(stmt, 1);
    record.series_uid = detail::column_text(stmt, 2);
    record.modality = detail::column_text(stmt, 3);
    if (sqlite3_column_type(stmt, 4) != SQLITE_NULL) {
        record.series_number = sqlite3_column_int(stmt, 4);
    }
    record.series_description = detail::column_text(stmt, 5);
    record.body_part_examined = detail::column_text(stmt, 6);
    record.station_name = detail::column_text(stmt, 7);
    record.num_instances = sqlite3_column_int(stmt, 8);
    record.created_at =
        detail::parse_utc_datetime(detail::column_text(stmt, 9).c_str());
    record.updated_at =
        detail::parse_utc_datetime(detail::column_text(stmt, 10).c_str());
    return record;
}

[[nodiscard]] auto sqlite_upsert_series(
    const detail::sqlite_access_context& ctx,
    const series_record& record) -> Result<int64_t> {
    if (record.series_uid.empty()) {
        return make_error<int64_t>(-1, "Series Instance UID is required",
                                   "storage");
    }
    if (record.series_uid.length() > 64) {
        return make_error<int64_t>(
            -1, "Series Instance UID exceeds maximum length of 64 characters",
            "storage");
    }
    if (record.study_pk <= 0) {
        return make_error<int64_t>(-1, "Valid study_pk is required", "storage");
    }
    if (ctx.writer_db == nullptr || ctx.writer_cache == nullptr) {
        return make_error<int64_t>(-1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = R"(
        INSERT INTO series (
            study_pk, series_uid, modality, series_number,
            series_description, body_part_examined, station_name,
            updated_at
        ) VALUES (?, ?, ?, ?, ?, ?, ?, datetime('now'))
        ON CONFLICT(series_uid) DO UPDATE SET
            study_pk = excluded.study_pk,
            modality = excluded.modality,
            series_number = excluded.series_number,
            series_description = excluded.series_description,
            body_part_examined = excluded.body_part_examined,
            station_name = excluded.station_name,
            updated_at = datetime('now')
        RETURNING series_pk;
    )";

    auto [stmt, rc] = ctx.writer_cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<int64_t>(
            rc,
            kcenon::pacs::compat::format("Failed to prepare statement: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }

    stmt.bind_int64(1, record.study_pk);
    stmt.bind_text_static(2, record.series_uid);
    stmt.bind_text_static(3, record.modality);
    stmt.bind_opt_int(4, record.series_number);
    stmt.bind_text_static(5, record.series_description);
    stmt.bind_text_static(6, record.body_part_examined);
    stmt.bind_text_static(7, record.station_name);

    rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_ROW) {
        return make_error<int64_t>(
            rc,
            kcenon::pacs::compat::format("Failed to upsert series: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }

    return sqlite3_column_int64(stmt.get(), 0);
}

[[nodiscard]] auto sqlite_find_series(
    const detail::sqlite_access_context& ctx,
    std::string_view series_uid) -> std::optional<series_record> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return std::nullopt;
    }

    static constexpr std::string_view kSql = R"(
        SELECT series_pk, study_pk, series_uid, modality, series_number,
               series_description, body_part_examined, station_name,
               num_instances, created_at, updated_at
        FROM series
        WHERE series_uid = ?;
    )";

    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return std::nullopt;
    }
    stmt.bind_text_static(1, series_uid);

    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }
    return parse_series_stmt_row(stmt.get());
}

[[nodiscard]] auto sqlite_find_series_by_pk(
    const detail::sqlite_access_context& ctx,
    int64_t pk) -> std::optional<series_record> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return std::nullopt;
    }

    static constexpr std::string_view kSql = R"(
        SELECT series_pk, study_pk, series_uid, modality, series_number,
               series_description, body_part_examined, station_name,
               num_instances, created_at, updated_at
        FROM series
        WHERE series_pk = ?;
    )";

    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return std::nullopt;
    }
    stmt.bind_int64(1, pk);

    if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }
    return parse_series_stmt_row(stmt.get());
}

[[nodiscard]] auto sqlite_list_series(
    const detail::sqlite_access_context& ctx,
    std::string_view study_uid) -> Result<std::vector<series_record>> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return make_error<std::vector<series_record>>(
            -1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = R"(
        SELECT se.series_pk, se.study_pk, se.series_uid, se.modality,
               se.series_number, se.series_description, se.body_part_examined,
               se.station_name, se.num_instances, se.created_at, se.updated_at
        FROM series se
        JOIN studies st ON se.study_pk = st.study_pk
        WHERE st.study_uid = ?
        ORDER BY se.series_number ASC, se.series_uid ASC;
    )";

    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<std::vector<series_record>>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to prepare query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }
    stmt.bind_text_static(1, study_uid);

    std::vector<series_record> results;
    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        results.push_back(parse_series_stmt_row(stmt.get()));
    }
    if (step_rc != SQLITE_DONE) {
        return make_error<std::vector<series_record>>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to execute query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }
    return ok(std::move(results));
}

[[nodiscard]] auto sqlite_search_series(
    const detail::sqlite_access_context& ctx,
    const series_query& query) -> Result<std::vector<series_record>> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return make_error<std::vector<series_record>>(
            -1, "Database not connected", "storage");
    }

    std::string sql = R"(
        SELECT se.series_pk, se.study_pk, se.series_uid, se.modality,
               se.series_number, se.series_description, se.body_part_examined,
               se.station_name, se.num_instances, se.created_at, se.updated_at
        FROM series se
        JOIN studies st ON se.study_pk = st.study_pk
        WHERE 1=1
    )";

    std::vector<std::string> params;
    params.reserve(6);
    if (query.study_uid.has_value()) {
        sql += " AND st.study_uid = ?";
        params.push_back(*query.study_uid);
    }
    if (query.series_uid.has_value()) {
        sql += " AND se.series_uid = ?";
        params.push_back(*query.series_uid);
    }
    if (query.modality.has_value()) {
        sql += " AND se.modality = ?";
        params.push_back(*query.modality);
    }
    if (query.series_description.has_value()) {
        sql += " AND se.series_description LIKE ? ESCAPE '\\'";
        params.push_back(series_to_like_pattern(*query.series_description));
    }
    if (query.body_part_examined.has_value()) {
        sql += " AND se.body_part_examined = ?";
        params.push_back(*query.body_part_examined);
    }
    if (query.series_number.has_value()) {
        sql += " AND se.series_number = ?";
    }

    sql += " ORDER BY se.series_number ASC, se.series_uid ASC";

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
        return make_error<std::vector<series_record>>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to prepare query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }

    int idx = 1;
    for (const auto& p : params) {
        stmt.bind_text_static(idx++, p);
    }
    if (query.series_number.has_value()) {
        stmt.bind_int(idx++, *query.series_number);
    }
    if (query.limit > 0) {
        stmt.bind_int64(idx++, static_cast<int64_t>(query.limit));
    }
    if (query.offset > 0) {
        stmt.bind_int64(idx++, static_cast<int64_t>(query.offset));
    }

    std::vector<series_record> results;
    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        results.push_back(parse_series_stmt_row(stmt.get()));
    }
    if (step_rc != SQLITE_DONE) {
        return make_error<std::vector<series_record>>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to execute query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }
    return ok(std::move(results));
}

[[nodiscard]] auto sqlite_delete_series(
    const detail::sqlite_access_context& ctx,
    std::string_view series_uid) -> VoidResult {
    if (ctx.writer_db == nullptr || ctx.writer_cache == nullptr) {
        return make_error<std::monostate>(
            -1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql =
        "DELETE FROM series WHERE series_uid = ?;";
    auto [stmt, rc] = ctx.writer_cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<std::monostate>(
            rc,
            kcenon::pacs::compat::format("Failed to prepare delete: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }
    stmt.bind_text_static(1, series_uid);

    rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_DONE) {
        return make_error<std::monostate>(
            rc,
            kcenon::pacs::compat::format("Failed to delete series: {}",
                                 sqlite3_errmsg(ctx.writer_db)),
            "storage");
    }
    return ok();
}

[[nodiscard]] auto sqlite_series_count(
    const detail::sqlite_access_context& ctx) -> Result<size_t> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return make_error<size_t>(-1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = "SELECT COUNT(*) FROM series;";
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

[[nodiscard]] auto sqlite_series_count_for_study(
    const detail::sqlite_access_context& ctx,
    std::string_view study_uid) -> Result<size_t> {
    auto reader = ctx.acquire_reader();
    if (reader.db == nullptr || reader.cache == nullptr) {
        return make_error<size_t>(-1, "Database not connected", "storage");
    }

    static constexpr std::string_view kSql = R"(
        SELECT COUNT(*) FROM series se
        JOIN studies st ON se.study_pk = st.study_pk
        WHERE st.study_uid = ?;
    )";
    auto [stmt, rc] = reader.cache->acquire(kSql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to prepare query: {}",
                                 sqlite3_errmsg(reader.db)),
            "storage");
    }
    stmt.bind_text_static(1, study_uid);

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

series_repository::series_repository(std::shared_ptr<pacs_database_adapter> db)
    : base_repository(std::move(db), "series", "series_pk") {}

auto series_repository::parse_timestamp(const std::string& str) const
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

auto series_repository::format_timestamp(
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

auto series_repository::to_like_pattern(std::string_view pattern)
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

auto series_repository::upsert_series(int64_t study_pk,
                                      std::string_view series_uid,
                                      std::string_view modality,
                                      std::optional<int> series_number,
                                      std::string_view series_description,
                                      std::string_view body_part_examined,
                                      std::string_view station_name)
    -> Result<int64_t> {
    series_record record;
    record.study_pk = study_pk;
    record.series_uid = std::string(series_uid);
    record.modality = std::string(modality);
    record.series_number = series_number;
    record.series_description = std::string(series_description);
    record.body_part_examined = std::string(body_part_examined);
    record.station_name = std::string(station_name);
    return upsert_series(record);
}

auto series_repository::upsert_series(const series_record& record)
    -> Result<int64_t> {
    if (record.series_uid.empty()) {
        return make_error<int64_t>(-1, "Series Instance UID is required",
                                   "storage");
    }

    if (record.series_uid.length() > 64) {
        return make_error<int64_t>(
            -1, "Series Instance UID exceeds maximum length of 64 characters",
            "storage");
    }

    if (record.study_pk <= 0) {
        return make_error<int64_t>(-1, "Valid study_pk is required", "storage");
    }

    if (!db() || !db()->is_connected()) {
        return make_error<int64_t>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_upsert_series(*ctx, record);
    }

    auto builder = query_builder();
    auto check_sql = builder.select(std::vector<std::string>{"series_pk"})
                         .from("series")
                         .where("series_uid", "=", record.series_uid)
                         .build();

    auto check_result = db()->select(check_sql);
    if (check_result.is_err()) {
        return make_error<int64_t>(
            -1,
            kcenon::pacs::compat::format("Failed to check series existence: {}",
                                 check_result.error().message),
            "storage");
    }

    if (!check_result.value().empty()) {
        auto existing = find_series(record.series_uid);
        if (!existing.has_value()) {
            return make_error<int64_t>(
                -1, "Series exists but could not retrieve record", "storage");
        }

        std::map<std::string, database::core::database_value> update_data{
            {"study_pk", std::to_string(record.study_pk)},
            {"modality", record.modality},
            {"series_description", record.series_description},
            {"body_part_examined", record.body_part_examined},
            {"station_name", record.station_name},
            {"updated_at", std::string("datetime('now')")}};
        if (record.series_number.has_value()) {
            update_data["series_number"] =
                std::to_string(*record.series_number);
        }

        database::query_builder update_builder(database::database_types::sqlite);
        auto update_sql = update_builder.update("series")
                              .set(update_data)
                              .where("series_uid", "=", record.series_uid)
                              .build();
        auto update_result = db()->update(update_sql);
        if (update_result.is_err()) {
            return make_error<int64_t>(
                -1,
                kcenon::pacs::compat::format("Failed to update series: {}",
                                     update_result.error().message),
                "storage");
        }

        return existing->pk;
    }

    std::map<std::string, database::core::database_value> insert_data{
        {"study_pk", std::to_string(record.study_pk)},
        {"series_uid", record.series_uid},
        {"modality", record.modality},
        {"series_description", record.series_description},
        {"body_part_examined", record.body_part_examined},
        {"station_name", record.station_name}};
    if (record.series_number.has_value()) {
        insert_data["series_number"] = std::to_string(*record.series_number);
    }

    database::query_builder insert_builder(database::database_types::sqlite);
    insert_builder.insert_into("series").values(insert_data);

    auto insert_result = db()->insert(insert_builder.build());
    if (insert_result.is_err()) {
        return make_error<int64_t>(
            -1,
            kcenon::pacs::compat::format("Failed to insert series: {}",
                                 insert_result.error().message),
            "storage");
    }

    auto inserted = find_series(record.series_uid);
    if (!inserted.has_value()) {
        return make_error<int64_t>(
            -1, "Series inserted but could not retrieve record", "storage");
    }

    return inserted->pk;
}

auto series_repository::find_series(std::string_view series_uid)
    -> std::optional<series_record> {
    if (!db() || !db()->is_connected()) {
        return std::nullopt;
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_find_series(*ctx, series_uid);
    }

    auto builder = query_builder();
    auto select_sql =
        builder.select(select_columns())
            .from(table_name())
            .where("series_uid", "=", std::string(series_uid))
            .build();

    auto result = db()->select(select_sql);
    if (result.is_err() || result.value().empty()) {
        return std::nullopt;
    }

    return map_row_to_entity(result.value()[0]);
}

auto series_repository::find_series_by_pk(int64_t pk)
    -> std::optional<series_record> {
    if (db()) {
        if (const auto* ctx = db()->sqlite_context()) {
            return sqlite_find_series_by_pk(*ctx, pk);
        }
    }
    auto result = find_by_id(pk);
    if (result.is_err()) {
        return std::nullopt;
    }
    return result.value();
}

auto series_repository::list_series(std::string_view study_uid)
    -> Result<std::vector<series_record>> {
    if (!db() || !db()->is_connected()) {
        return make_error<std::vector<series_record>>(
            -1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_list_series(*ctx, study_uid);
    }

    auto sql = kcenon::pacs::compat::format(
        "SELECT se.series_pk, se.study_pk, se.series_uid, se.modality, "
        "se.series_number, se.series_description, se.body_part_examined, "
        "se.station_name, se.num_instances, se.created_at, se.updated_at "
        "FROM series se "
        "JOIN studies st ON se.study_pk = st.study_pk "
        "WHERE st.study_uid = {} "
        "ORDER BY se.series_number ASC, se.series_uid ASC;",
        sql_literal(study_uid));

    auto result = db()->select(sql);
    if (result.is_err()) {
        return make_error<std::vector<series_record>>(
            -1,
            kcenon::pacs::compat::format("Failed to list series: {}",
                                 result.error().message),
            "storage");
    }

    std::vector<series_record> records;
    records.reserve(result.value().size());
    for (const auto& row : result.value()) {
        records.push_back(map_row_to_entity(row));
    }

    return ok(std::move(records));
}

auto series_repository::search_series(const series_query& query)
    -> Result<std::vector<series_record>> {
    if (!db() || !db()->is_connected()) {
        return make_error<std::vector<series_record>>(
            -1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_search_series(*ctx, query);
    }

    std::vector<std::string> where_clauses;

    if (query.study_uid.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("st.study_uid = {}", sql_literal(*query.study_uid)));
    }
    if (query.series_uid.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("se.series_uid = {}", sql_literal(*query.series_uid)));
    }
    if (query.modality.has_value()) {
        where_clauses.push_back(
            kcenon::pacs::compat::format("se.modality = {}", sql_literal(*query.modality)));
    }
    if (query.series_description.has_value()) {
        where_clauses.push_back(kcenon::pacs::compat::format(
            "se.series_description LIKE {} ESCAPE '\\'",
            sql_literal(to_like_pattern(*query.series_description))));
    }
    if (query.body_part_examined.has_value()) {
        where_clauses.push_back(kcenon::pacs::compat::format(
            "se.body_part_examined = {}", sql_literal(*query.body_part_examined)));
    }
    if (query.series_number.has_value()) {
        where_clauses.push_back(kcenon::pacs::compat::format(
            "se.series_number = {}", *query.series_number));
    }

    std::string sql =
        "SELECT se.series_pk, se.study_pk, se.series_uid, se.modality, "
        "se.series_number, se.series_description, se.body_part_examined, "
        "se.station_name, se.num_instances, se.created_at, se.updated_at "
        "FROM series se "
        "JOIN studies st ON se.study_pk = st.study_pk";

    if (!where_clauses.empty()) {
        sql += " WHERE " + where_clauses.front();
        for (size_t i = 1; i < where_clauses.size(); ++i) {
            sql += " AND " + where_clauses[i];
        }
    }

    sql += " ORDER BY se.series_number ASC, se.series_uid ASC";

    if (query.limit > 0) {
        sql += kcenon::pacs::compat::format(" LIMIT {}", query.limit);
    }
    if (query.offset > 0) {
        sql += kcenon::pacs::compat::format(" OFFSET {}", query.offset);
    }

    auto result = db()->select(sql);
    if (result.is_err()) {
        return make_error<std::vector<series_record>>(
            -1,
            kcenon::pacs::compat::format("Failed to search series: {}",
                                 result.error().message),
            "storage");
    }

    std::vector<series_record> records;
    records.reserve(result.value().size());
    for (const auto& row : result.value()) {
        records.push_back(map_row_to_entity(row));
    }

    return ok(std::move(records));
}

auto series_repository::delete_series(std::string_view series_uid)
    -> VoidResult {
    if (!db() || !db()->is_connected()) {
        return make_error<std::monostate>(-1, "Database not connected",
                                          "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_delete_series(*ctx, series_uid);
    }

    auto builder = query_builder();
    auto delete_sql =
        builder.delete_from(table_name())
            .where("series_uid", "=", std::string(series_uid))
            .build();

    auto result = db()->remove(delete_sql);
    if (result.is_err()) {
        return make_error<std::monostate>(
            -1,
            kcenon::pacs::compat::format("Failed to delete series: {}",
                                 result.error().message),
            "storage");
    }

    return ok();
}

auto series_repository::series_count() -> Result<size_t> {
    if (db()) {
        if (const auto* ctx = db()->sqlite_context()) {
            return sqlite_series_count(*ctx);
        }
    }
    return count();
}

auto series_repository::series_count(std::string_view study_uid)
    -> Result<size_t> {
    if (!db() || !db()->is_connected()) {
        return make_error<size_t>(-1, "Database not connected", "storage");
    }

    if (const auto* ctx = db()->sqlite_context()) {
        return sqlite_series_count_for_study(*ctx, study_uid);
    }

    auto sql = kcenon::pacs::compat::format(
        "SELECT COUNT(*) AS cnt "
        "FROM series se "
        "JOIN studies st ON se.study_pk = st.study_pk "
        "WHERE st.study_uid = {};",
        sql_literal(study_uid));

    auto result = db()->select(sql);
    if (result.is_err()) {
        return make_error<size_t>(
            -1,
            kcenon::pacs::compat::format("Failed to count series: {}",
                                 result.error().message),
            "storage");
    }

    if (result.value().empty()) {
        return ok(static_cast<size_t>(0));
    }

    const auto& row = result.value()[0];
    auto it = row.find("cnt");
    if (it == row.end() && !row.empty()) {
        it = row.begin();
    }
    if (it == row.end() || it->second.empty()) {
        return ok(static_cast<size_t>(0));
    }

    try {
        return ok(static_cast<size_t>(std::stoull(it->second)));
    } catch (...) {
        return ok(static_cast<size_t>(0));
    }
}

auto series_repository::map_row_to_entity(const database_row& row) const
    -> series_record {
    series_record record;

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

    record.pk = get_int64("series_pk");
    record.study_pk = get_int64("study_pk");
    record.series_uid = get_str("series_uid");
    record.modality = get_str("modality");
    record.series_number = get_optional_int("series_number");
    record.series_description = get_str("series_description");
    record.body_part_examined = get_str("body_part_examined");
    record.station_name = get_str("station_name");
    record.num_instances = get_optional_int("num_instances").value_or(0);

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

auto series_repository::entity_to_row(const series_record& entity) const
    -> std::map<std::string, database_value> {
    std::map<std::string, database_value> row;

    row["study_pk"] = std::to_string(entity.study_pk);
    row["series_uid"] = entity.series_uid;
    row["modality"] = entity.modality;
    if (entity.series_number.has_value()) {
        row["series_number"] = std::to_string(*entity.series_number);
    }
    row["series_description"] = entity.series_description;
    row["body_part_examined"] = entity.body_part_examined;
    row["station_name"] = entity.station_name;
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

auto series_repository::get_pk(const series_record& entity) const -> int64_t {
    return entity.pk;
}

auto series_repository::has_pk(const series_record& entity) const -> bool {
    return entity.pk > 0;
}

auto series_repository::select_columns() const -> std::vector<std::string> {
    return {"series_pk",          "study_pk",          "series_uid",
            "modality",           "series_number",     "series_description",
            "body_part_examined", "station_name",      "num_instances",
            "created_at",         "updated_at"};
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

series_repository::series_repository(sqlite3* db)
    : db_(db),
      owned_stmt_cache_(
          std::make_unique<detail::sqlite_statement_cache>(db, 64)) {}

series_repository::~series_repository() = default;

series_repository::series_repository(series_repository&&) noexcept = default;

auto series_repository::operator=(series_repository&&) noexcept
    -> series_repository& = default;

void series_repository::attach_sqlite_context(
    const detail::sqlite_access_context* ctx) noexcept {
    external_ctx_ = ctx;
}

auto series_repository::to_like_pattern(std::string_view pattern)
    -> std::string {
    return series_to_like_pattern(pattern);
}

auto series_repository::parse_timestamp(const std::string& str)
    -> std::chrono::system_clock::time_point {
    return detail::parse_utc_datetime(str.c_str());
}

auto series_repository::parse_series_row(void* stmt_ptr) const -> series_record {
    return parse_series_stmt_row(static_cast<sqlite3_stmt*>(stmt_ptr));
}

auto series_repository::upsert_series(int64_t study_pk,
                                      std::string_view series_uid,
                                      std::string_view modality,
                                      std::optional<int> series_number,
                                      std::string_view series_description,
                                      std::string_view body_part_examined,
                                      std::string_view station_name)
    -> Result<int64_t> {
    series_record record;
    record.study_pk = study_pk;
    record.series_uid = std::string(series_uid);
    record.modality = std::string(modality);
    record.series_number = series_number;
    record.series_description = std::string(series_description);
    record.body_part_examined = std::string(body_part_examined);
    record.station_name = std::string(station_name);
    return upsert_series(record);
}

auto series_repository::upsert_series(const series_record& record)
    -> Result<int64_t> {
    return sqlite_upsert_series(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), record);
}

auto series_repository::find_series(std::string_view series_uid) const
    -> std::optional<series_record> {
    return sqlite_find_series(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), series_uid);
}

auto series_repository::find_series_by_pk(int64_t pk) const
    -> std::optional<series_record> {
    return sqlite_find_series_by_pk(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), pk);
}

auto series_repository::list_series(std::string_view study_uid) const
    -> Result<std::vector<series_record>> {
    return sqlite_list_series(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), study_uid);
}

auto series_repository::search_series(const series_query& query) const
    -> Result<std::vector<series_record>> {
    return sqlite_search_series(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), query);
}

auto series_repository::delete_series(std::string_view series_uid)
    -> VoidResult {
    return sqlite_delete_series(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), series_uid);
}

auto series_repository::series_count() const -> Result<size_t> {
    return sqlite_series_count(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_));
}

auto series_repository::series_count(std::string_view study_uid) const
    -> Result<size_t> {
    return sqlite_series_count_for_study(
        make_local_ctx(db_, owned_stmt_cache_.get(), external_ctx_), study_uid);
}

}  // namespace kcenon::pacs::storage

#endif  // PACS_WITH_DATABASE_SYSTEM
