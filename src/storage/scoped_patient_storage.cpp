// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file scoped_patient_storage.cpp
 * @brief Implementation of single-snapshot scoped patient read queries
 */

#include "kcenon/pacs/storage/scoped_patient_storage.h"

#include "kcenon/pacs/storage/index_database.h"
#include "kcenon/pacs/storage/sql_literal.h"
#include "sqlite_statement_cache.h"

#ifdef PACS_WITH_DATABASE_SYSTEM
#include "kcenon/pacs/storage/pacs_database_adapter.h"
#endif

#include <kcenon/pacs/compat/format.h>
#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace kcenon::pacs::storage {
namespace {

using kcenon::common::make_error;
using kcenon::common::ok;
using namespace kcenon::pacs::error_codes;

[[nodiscard]] auto parse_strict_uint64_impl(std::string_view raw,
                                            uint64_t max_value)
    -> Result<uint64_t> {
    if (raw.empty()) {
        return make_error<uint64_t>(
            phi_invalid_parameter, "Numeric parameter must not be empty",
            "storage");
    }
    for (char c : raw) {
        if (c < '0' || c > '9') {
            return make_error<uint64_t>(
                phi_invalid_parameter,
                "Numeric parameter must contain unsigned decimal digits only",
                "storage");
        }
    }

    uint64_t parsed = 0;
    const auto [ptr, ec] =
        std::from_chars(raw.data(), raw.data() + raw.size(), parsed);
    if (ec != std::errc{} || ptr != raw.data() + raw.size() ||
        parsed > max_value) {
        return make_error<uint64_t>(
            phi_invalid_parameter, "Numeric parameter out of range", "storage");
    }
    return ok(parsed);
}

[[nodiscard]] auto parse_db_int64(std::string_view raw) -> Result<int64_t> {
    if (raw.empty() || raw[0] == '+' || raw[0] == ' ' || raw[0] == '\t') {
        return make_error<int64_t>(
            value_conversion_error, "Invalid integer column value", "storage");
    }
    int64_t parsed = 0;
    const auto [ptr, ec] =
        std::from_chars(raw.data(), raw.data() + raw.size(), parsed);
    if (ec != std::errc{} || ptr != raw.data() + raw.size()) {
        return make_error<int64_t>(
            value_conversion_error, "Invalid integer column value", "storage");
    }
    return ok(parsed);
}

[[nodiscard]] auto parse_db_non_negative_count(std::string_view raw)
    -> Result<size_t> {
    auto parsed = parse_db_int64(raw);
    if (parsed.is_err()) {
        return make_error<size_t>(parsed.error().code, parsed.error().message,
                                  parsed.error().module);
    }
    if (parsed.value() < 0) {
        return make_error<size_t>(
            value_conversion_error, "Negative count value in database result",
            "storage");
    }
    return ok(static_cast<size_t>(parsed.value()));
}

[[nodiscard]] auto to_like_pattern(std::string_view pattern) -> std::string {
    std::string result;
    result.reserve(pattern.size());
    for (char c : pattern) {
        if (c == '*') {
            result += '%';
        } else if (c == '?') {
            result += '_';
        } else if (c == '%' || c == '_' || c == '\\') {
            result += '\\';
            result += c;
        } else {
            result += c;
        }
    }
    return result;
}

[[nodiscard]] auto is_valid_dicom_date(std::string_view value) -> bool {
    if (value.size() != 8) {
        return false;
    }
    return std::all_of(value.begin(), value.end(),
                       [](char c) { return c >= '0' && c <= '9'; });
}

struct sql_bind_value {
    enum class kind { text, int64 } type{kind::text};
    std::string text_value;
    int64_t int_value{0};

    static auto text(std::string v) -> sql_bind_value {
        return sql_bind_value{kind::text, std::move(v), 0};
    }

    static auto integer(int64_t v) -> sql_bind_value {
        return sql_bind_value{kind::int64, {}, v};
    }
};

struct built_predicate {
    std::string where_sql;
    std::vector<sql_bind_value> bindings;
};

[[nodiscard]] auto build_patient_visibility_clause(
    const patient_access_scope& scope,
    std::vector<sql_bind_value>& bindings,
    bool inline_literals) -> std::string {
    const bool has_pks = !scope.allowed_patient_pks.empty();
    const bool has_ids = !scope.allowed_patient_ids.empty();

    if (scope.allow_all_patients && !has_pks && !has_ids) {
        return "1=1";
    }
    if (!has_pks && !has_ids) {
        return "0=1";
    }

    std::vector<std::string> parts;
    if (has_pks) {
        std::string clause = "patient_pk IN (";
        for (size_t i = 0; i < scope.allowed_patient_pks.size(); ++i) {
            if (i > 0) {
                clause += ",";
            }
            if (inline_literals) {
                clause += std::to_string(scope.allowed_patient_pks[i]);
            } else {
                clause += "?";
                bindings.push_back(
                    sql_bind_value::integer(scope.allowed_patient_pks[i]));
            }
        }
        clause += ")";
        parts.push_back(std::move(clause));
    }

    if (has_ids) {
        std::string clause = "patient_id IN (";
        for (size_t i = 0; i < scope.allowed_patient_ids.size(); ++i) {
            if (i > 0) {
                clause += ",";
            }
            if (inline_literals) {
                clause += sql_literal(scope.allowed_patient_ids[i]);
            } else {
                clause += "?";
                bindings.push_back(
                    sql_bind_value::text(scope.allowed_patient_ids[i]));
            }
        }
        clause += ")";
        parts.push_back(std::move(clause));
    }

    if (parts.size() == 1) {
        return parts[0];
    }
    return "(" + parts[0] + " OR " + parts[1] + ")";
}

[[nodiscard]] auto build_study_visibility_clause(
    const patient_access_scope& scope,
    std::vector<sql_bind_value>& bindings,
    bool inline_literals) -> std::string {
    const bool has_pks = !scope.allowed_study_pks.empty();
    const bool has_uids = !scope.allowed_study_uids.empty();

    if (scope.allow_all_studies && !has_pks && !has_uids) {
        return "1=1";
    }
    if (!has_pks && !has_uids) {
        return "0=1";
    }

    std::vector<std::string> parts;
    if (has_pks) {
        std::string clause = "study_pk IN (";
        for (size_t i = 0; i < scope.allowed_study_pks.size(); ++i) {
            if (i > 0) {
                clause += ",";
            }
            if (inline_literals) {
                clause += std::to_string(scope.allowed_study_pks[i]);
            } else {
                clause += "?";
                bindings.push_back(
                    sql_bind_value::integer(scope.allowed_study_pks[i]));
            }
        }
        clause += ")";
        parts.push_back(std::move(clause));
    }

    if (has_uids) {
        std::string clause = "study_uid IN (";
        for (size_t i = 0; i < scope.allowed_study_uids.size(); ++i) {
            if (i > 0) {
                clause += ",";
            }
            if (inline_literals) {
                clause += sql_literal(scope.allowed_study_uids[i]);
            } else {
                clause += "?";
                bindings.push_back(
                    sql_bind_value::text(scope.allowed_study_uids[i]));
            }
        }
        clause += ")";
        parts.push_back(std::move(clause));
    }

    if (parts.size() == 1) {
        return parts[0];
    }
    return "(" + parts[0] + " OR " + parts[1] + ")";
}

[[nodiscard]] auto validate_page_request(const patient_access_scope& scope,
                                         const scoped_patient_query& query)
    -> VoidResult {
    if (!scope.allow_list) {
        return make_error<std::monostate>(
            phi_access_denied, "Patient list read is not permitted", "storage");
    }
    if (query.limit < 1 || query.limit > kMaxScopedPageLimit) {
        return make_error<std::monostate>(
            phi_invalid_parameter,
            "Page limit must be between 1 and 100", "storage");
    }
    if (query.offset >
        static_cast<uint64_t>((std::numeric_limits<int64_t>::max)())) {
        return make_error<std::monostate>(
            phi_invalid_parameter, "Page offset out of range", "storage");
    }
    if (query.sort_by == patient_sort_order::patient_name_asc &&
        (!scope.allow_sort_by_patient_name ||
         !has_field(scope.list_fields, patient_field::patient_name))) {
        return make_error<std::monostate>(
            phi_access_denied, "Sorting by patient_name is not permitted",
            "storage");
    }

    if (query.patient_id.has_value() &&
        !has_filter(scope.allowed_filters, patient_filter_field::patient_id)) {
        return make_error<std::monostate>(
            phi_access_denied, "Filtering by patient_id is not permitted",
            "storage");
    }
    if (query.patient_name.has_value() &&
        (!has_filter(scope.allowed_filters, patient_filter_field::patient_name) ||
         !has_field(scope.list_fields, patient_field::patient_name))) {
        return make_error<std::monostate>(
            phi_access_denied, "Filtering by patient_name is not permitted",
            "storage");
    }
    if (query.birth_date.has_value()) {
        if (!has_filter(scope.allowed_filters, patient_filter_field::birth_date)) {
            return make_error<std::monostate>(
                phi_access_denied, "Filtering by birth_date is not permitted",
                "storage");
        }
        if (!is_valid_dicom_date(*query.birth_date)) {
            return make_error<std::monostate>(
                phi_invalid_parameter, "Invalid birth_date format (expected YYYYMMDD)",
                "storage");
        }
    }
    if (query.birth_date_from.has_value() || query.birth_date_to.has_value()) {
        if (!has_filter(scope.allowed_filters,
                        patient_filter_field::birth_date_range)) {
            return make_error<std::monostate>(
                phi_access_denied,
                "Filtering by birth_date range is not permitted", "storage");
        }
        if (query.birth_date_from.has_value() &&
            !is_valid_dicom_date(*query.birth_date_from)) {
            return make_error<std::monostate>(
                phi_invalid_parameter,
                "Invalid birth_date_from format (expected YYYYMMDD)", "storage");
        }
        if (query.birth_date_to.has_value() &&
            !is_valid_dicom_date(*query.birth_date_to)) {
            return make_error<std::monostate>(
                phi_invalid_parameter,
                "Invalid birth_date_to format (expected YYYYMMDD)", "storage");
        }
        if (query.birth_date_from.has_value() &&
            query.birth_date_to.has_value() &&
            *query.birth_date_from > *query.birth_date_to) {
            return make_error<std::monostate>(
                phi_invalid_parameter,
                "birth_date_from must not exceed birth_date_to", "storage");
        }
    }
    if (query.sex.has_value()) {
        if (!has_filter(scope.allowed_filters, patient_filter_field::sex)) {
            return make_error<std::monostate>(
                phi_access_denied, "Filtering by sex is not permitted",
                "storage");
        }
        if (*query.sex != "M" && *query.sex != "F" && *query.sex != "O") {
            return make_error<std::monostate>(
                phi_invalid_parameter, "Invalid sex filter value", "storage");
        }
    }

    return ok();
}

[[nodiscard]] auto build_patient_filter_predicate(
    const patient_access_scope& scope,
    const scoped_patient_query& query,
    bool inline_literals) -> built_predicate {
    built_predicate pred;
    pred.where_sql =
        build_patient_visibility_clause(scope, pred.bindings, inline_literals);

    auto append_like = [&](std::string_view column, std::string_view raw) {
        const auto pattern = to_like_pattern(raw);
        if (inline_literals) {
            pred.where_sql += kcenon::pacs::compat::format(
                " AND {} LIKE {} ESCAPE '\\'", column, sql_literal(pattern));
        } else {
            pred.where_sql += kcenon::pacs::compat::format(
                " AND {} LIKE ? ESCAPE '\\'", column);
            pred.bindings.push_back(sql_bind_value::text(pattern));
        }
    };

    auto append_cmp = [&](std::string_view column, std::string_view op,
                          const std::string& val) {
        if (inline_literals) {
            pred.where_sql += kcenon::pacs::compat::format(
                " AND {} {} {}", column, op, sql_literal(val));
        } else {
            pred.where_sql +=
                kcenon::pacs::compat::format(" AND {} {} ?", column, op);
            pred.bindings.push_back(sql_bind_value::text(val));
        }
    };

    if (query.patient_id.has_value()) {
        append_like("patient_id", *query.patient_id);
    }
    if (query.patient_name.has_value()) {
        append_like("patient_name", *query.patient_name);
    }
    if (query.birth_date.has_value()) {
        append_cmp("birth_date", "=", *query.birth_date);
    }
    if (query.birth_date_from.has_value()) {
        append_cmp("birth_date", ">=", *query.birth_date_from);
    }
    if (query.birth_date_to.has_value()) {
        append_cmp("birth_date", "<=", *query.birth_date_to);
    }
    if (query.sex.has_value()) {
        append_cmp("sex", "=", *query.sex);
    }

    return pred;
}

[[nodiscard]] auto build_select_projection_sql(patient_field_mask mask)
    -> std::string {
    std::string cols = "patient_pk";
    if (has_field(mask, patient_field::patient_id)) {
        cols += ", patient_id";
    }
    if (has_field(mask, patient_field::patient_name)) {
        cols += ", patient_name";
    }
    if (has_field(mask, patient_field::birth_date)) {
        cols += ", birth_date";
    }
    if (has_field(mask, patient_field::sex)) {
        cols += ", sex";
    }
    return cols;
}

[[nodiscard]] auto build_order_by_sql(patient_sort_order order)
    -> std::string_view {
    switch (order) {
        case patient_sort_order::patient_id_asc:
            return " ORDER BY patient_id ASC, patient_pk ASC";
        case patient_sort_order::patient_name_asc:
            return " ORDER BY patient_name ASC, patient_id ASC, patient_pk ASC";
    }
    return " ORDER BY patient_id ASC, patient_pk ASC";
}

[[nodiscard]] auto parse_sqlite_projected_row(sqlite3_stmt* stmt,
                                              patient_field_mask mask)
    -> scoped_patient_row {
    scoped_patient_row row;
    int col = 0;
    row.internal_patient_pk = sqlite3_column_int64(stmt, col++);
    if (has_field(mask, patient_field::patient_id)) {
        row.patient_id = detail::column_text(stmt, col++);
    }
    if (has_field(mask, patient_field::patient_name)) {
        row.patient_name = detail::column_text(stmt, col++);
    }
    if (has_field(mask, patient_field::birth_date)) {
        row.birth_date = detail::column_text(stmt, col++);
    }
    if (has_field(mask, patient_field::sex)) {
        row.sex = detail::column_text(stmt, col++);
    }
    return row;
}

[[nodiscard]] auto parse_generic_projected_row(
    const generic_row_mapper::row_map& row,
    patient_field_mask mask) -> Result<scoped_patient_row> {
    auto pk_it = row.find("patient_pk");
    if (pk_it == row.end()) {
        return make_error<scoped_patient_row>(
            database_query_error,
            "Missing patient_pk column in generic row result", "storage");
    }
    auto pk_res = parse_db_int64(pk_it->second);
    if (pk_res.is_err()) {
        return make_error<scoped_patient_row>(
            pk_res.error().code, pk_res.error().message, pk_res.error().module);
    }

    scoped_patient_row out;
    out.internal_patient_pk = pk_res.value();

    auto read_col = [&](const char* name) -> Result<std::string> {
        auto it = row.find(name);
        if (it == row.end()) {
            return make_error<std::string>(
                database_query_error,
                kcenon::pacs::compat::format(
                    "Missing {} column in generic row result", name),
                "storage");
        }
        return ok(it->second);
    };

    if (has_field(mask, patient_field::patient_id)) {
        auto v = read_col("patient_id");
        if (v.is_err()) {
            return make_error<scoped_patient_row>(
                v.error().code, v.error().message, v.error().module);
        }
        out.patient_id = std::move(v.value());
    }
    if (has_field(mask, patient_field::patient_name)) {
        auto v = read_col("patient_name");
        if (v.is_err()) {
            return make_error<scoped_patient_row>(
                v.error().code, v.error().message, v.error().module);
        }
        out.patient_name = std::move(v.value());
    }
    if (has_field(mask, patient_field::birth_date)) {
        auto v = read_col("birth_date");
        if (v.is_err()) {
            return make_error<scoped_patient_row>(
                v.error().code, v.error().message, v.error().module);
        }
        out.birth_date = std::move(v.value());
    }
    if (has_field(mask, patient_field::sex)) {
        auto v = read_col("sex");
        if (v.is_err()) {
            return make_error<scoped_patient_row>(
                v.error().code, v.error().message, v.error().module);
        }
        out.sex = std::move(v.value());
    }
    return ok(std::move(out));
}

auto bind_values(detail::sqlite_statement_cache::cached_statement& stmt,
                 const std::vector<sql_bind_value>& bindings,
                 int start_index = 1) -> int {
    int idx = start_index;
    for (const auto& b : bindings) {
        const int rc = (b.type == sql_bind_value::kind::int64)
                           ? stmt.bind_int64(idx++, b.int_value)
                           : stmt.bind_text_static(idx++, b.text_value);
        if (rc != SQLITE_OK) {
            return rc;
        }
    }
    return SQLITE_OK;
}

class sqlite_read_snapshot_guard {
public:
    sqlite_read_snapshot_guard(const detail::sqlite_access_context& ctx,
                               std::atomic<size_t>& active_locks)
        : active_locks_(active_locks) {
        active_locks_.fetch_add(1, std::memory_order_acq_rel);
        lock_counted_ = true;
        reader_ = ctx.acquire_reader();
    }

    ~sqlite_read_snapshot_guard() { release(); }

    sqlite_read_snapshot_guard(const sqlite_read_snapshot_guard&) = delete;
    auto operator=(const sqlite_read_snapshot_guard&)
        -> sqlite_read_snapshot_guard& = delete;

    [[nodiscard]] auto begin() -> VoidResult {
        if (reader_.db == nullptr || reader_.cache == nullptr) {
            return make_error<std::monostate>(
                database_connection_error, "Database not connected", "storage");
        }
        if (sqlite3_get_autocommit(reader_.db) != 0) {
            char* err = nullptr;
            const int rc = sqlite3_exec(reader_.db, "BEGIN DEFERRED;", nullptr,
                                        nullptr, &err);
            if (rc != SQLITE_OK) {
                const std::string msg =
                    err != nullptr ? std::string(err)
                                   : std::string(sqlite3_errmsg(reader_.db));
                sqlite3_free(err);
                return make_error<std::monostate>(
                    database_transaction_error,
                    kcenon::pacs::compat::format(
                        "Failed to begin read snapshot: {}", msg),
                    "storage");
            }
            owns_transaction_ = true;

            // Anchor WAL read snapshot mark immediately so concurrent commits
            // on writer connections do not leak into subsequent snapshot reads.
            {
                auto [anchor_stmt, prep_rc] = reader_.cache->acquire(
                    "SELECT 1 FROM sqlite_master LIMIT 1;");
                if (prep_rc != SQLITE_OK || !anchor_stmt) {
                    return make_error<std::monostate>(
                        database_query_error,
                        kcenon::pacs::compat::format(
                            "Failed to anchor read snapshot: {}",
                            sqlite3_errmsg(reader_.db)),
                        "storage");
                }
                const int step_rc = sqlite3_step(anchor_stmt.get());
                if (step_rc != SQLITE_ROW && step_rc != SQLITE_DONE) {
                    return make_error<std::monostate>(
                        database_query_error,
                        kcenon::pacs::compat::format(
                            "Failed to step read snapshot anchor: {}",
                            sqlite3_errmsg(reader_.db)),
                        "storage");
                }
            }
        }
        return ok();
    }

    void release() noexcept {
        if (owns_transaction_ && reader_.db != nullptr) {
            (void)sqlite3_exec(reader_.db, "COMMIT;", nullptr, nullptr,
                               nullptr);
            if (sqlite3_get_autocommit(reader_.db) == 0) {
                (void)sqlite3_exec(reader_.db, "ROLLBACK;", nullptr, nullptr,
                                   nullptr);
            }
            owns_transaction_ = false;
        }
        reader_.pooled.reset();
        reader_.db = nullptr;
        reader_.cache = nullptr;
        if (lock_counted_) {
            active_locks_.fetch_sub(1, std::memory_order_acq_rel);
            lock_counted_ = false;
        }
    }

    [[nodiscard]] auto db() const noexcept -> sqlite3* { return reader_.db; }
    [[nodiscard]] auto cache() const noexcept
        -> detail::sqlite_statement_cache* {
        return reader_.cache;
    }

private:
    std::atomic<size_t>& active_locks_;
    detail::sqlite_access_context::read_handle reader_{};
    bool owns_transaction_{false};
    bool lock_counted_{false};
};

class generic_read_snapshot_guard {
public:
    generic_read_snapshot_guard(generic_row_mapper& mapper,
                                std::atomic<size_t>& active_locks)
        : mapper_(mapper), active_locks_(active_locks) {
        active_locks_.fetch_add(1, std::memory_order_acq_rel);
        lock_counted_ = true;
    }

    ~generic_read_snapshot_guard() { release(); }

    generic_read_snapshot_guard(const generic_read_snapshot_guard&) = delete;
    auto operator=(const generic_read_snapshot_guard&)
        -> generic_read_snapshot_guard& = delete;

    [[nodiscard]] auto begin() -> VoidResult {
        if (!mapper_.is_connected()) {
            return make_error<std::monostate>(
                database_connection_error, "Generic row mapper not connected",
                "storage");
        }
        auto res = mapper_.begin_read_snapshot();
        if (res.is_ok()) {
            active_ = true;
        }
        return res;
    }

    void release() noexcept {
        if (active_) {
            mapper_.end_read_snapshot();
            active_ = false;
        }
        if (lock_counted_) {
            active_locks_.fetch_sub(1, std::memory_order_acq_rel);
            lock_counted_ = false;
        }
    }

private:
    generic_row_mapper& mapper_;
    std::atomic<size_t>& active_locks_;
    bool active_{false};
    bool lock_counted_{false};
};

#ifdef PACS_WITH_DATABASE_SYSTEM
class adapter_generic_row_mapper final : public generic_row_mapper {
public:
    explicit adapter_generic_row_mapper(
        std::shared_ptr<pacs_database_adapter> adapter)
        : adapter_(std::move(adapter)) {}

    [[nodiscard]] auto is_connected() const noexcept -> bool override {
        return adapter_ && adapter_->is_connected();
    }

    [[nodiscard]] auto begin_read_snapshot() -> VoidResult override {
        if (!is_connected()) {
            return make_error<std::monostate>(
                database_connection_error, "Database adapter not connected",
                "storage");
        }
        if (!adapter_->in_transaction()) {
            auto res = adapter_->begin_transaction();
            if (res.is_err()) {
                return res;
            }
            owns_tx_ = true;
        }
        return ok();
    }

    void end_read_snapshot() noexcept override {
        if (owns_tx_ && adapter_) {
            if (adapter_->commit().is_err()) {
                (void)adapter_->rollback();
            }
            owns_tx_ = false;
        }
    }

    [[nodiscard]] auto select_rows(const std::string& sql)
        -> Result<std::vector<row_map>> override {
        if (!is_connected()) {
            return make_error<std::vector<row_map>>(
                database_connection_error, "Database adapter not connected",
                "storage");
        }
        auto res = adapter_->select(sql);
        if (res.is_err()) {
            return make_error<std::vector<row_map>>(
                database_query_error, res.error().message, "storage");
        }
        return ok(std::move(res.value().rows));
    }

private:
    std::shared_ptr<pacs_database_adapter> adapter_;
    bool owns_tx_{false};
};
#endif

[[nodiscard]] auto execute_sqlite_count(
    sqlite_read_snapshot_guard& snap,
    const std::string& sql,
    const std::vector<sql_bind_value>& bindings) -> Result<size_t> {
    auto [stmt, rc] = snap.cache()->acquire(sql);
    if (rc != SQLITE_OK || !stmt) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to prepare count query: {}",
                                         sqlite3_errmsg(snap.db())),
            "storage");
    }
    if (bind_values(stmt, bindings) != SQLITE_OK) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to bind count query: {}",
                                         sqlite3_errmsg(snap.db())),
            "storage");
    }
    const int step_rc = sqlite3_step(stmt.get());
    if (step_rc != SQLITE_ROW) {
        return make_error<size_t>(
            database_query_error,
            kcenon::pacs::compat::format("Failed to execute count query: {}",
                                         sqlite3_errmsg(snap.db())),
            "storage");
    }
    const int col_type = sqlite3_column_type(stmt.get(), 0);
    if (col_type == SQLITE_INTEGER) {
        const int64_t val = sqlite3_column_int64(stmt.get(), 0);
        if (val < 0) {
            return make_error<size_t>(
                value_conversion_error, "Negative count value", "storage");
        }
        return ok(static_cast<size_t>(val));
    }
    return parse_db_non_negative_count(detail::column_text(stmt.get(), 0));
}

[[nodiscard]] auto execute_generic_count(generic_row_mapper& mapper,
                                         const std::string& sql)
    -> Result<size_t> {
    auto rows_res = mapper.select_rows(sql);
    if (rows_res.is_err()) {
        return make_error<size_t>(
            rows_res.error().code, rows_res.error().message,
            rows_res.error().module);
    }
    const auto& rows = rows_res.value();
    if (rows.empty()) {
        return make_error<size_t>(
            database_query_error, "Missing count row in generic query result",
            "storage");
    }
    const auto& row = rows[0];
    auto it = row.find("count");
    if (it == row.end() && !row.empty()) {
        it = row.begin();
    }
    if (it == row.end() || it->second.empty()) {
        return make_error<size_t>(
            database_query_error, "Missing count value in generic query result",
            "storage");
    }
    return parse_db_non_negative_count(it->second);
}

}  // namespace

auto canonical_field_mask_string(patient_field_mask mask,
                                 bool include_patient_ref) -> std::string {
    std::vector<std::string_view> fields;
    if (has_field(mask, patient_field::birth_date)) {
        fields.emplace_back("birth_date");
    }
    if (has_field(mask, patient_field::patient_id)) {
        fields.emplace_back("patient_id");
    }
    if (has_field(mask, patient_field::patient_name)) {
        fields.emplace_back("patient_name");
    }
    if (include_patient_ref) {
        fields.emplace_back("patient_ref");
    }
    if (has_field(mask, patient_field::sex)) {
        fields.emplace_back("sex");
    }
    std::sort(fields.begin(), fields.end());

    std::string out;
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i > 0) {
            out += ',';
        }
        out += fields[i];
    }
    return out;
}

auto parse_patient_sort_order(std::string_view raw)
    -> Result<patient_sort_order> {
    if (raw.empty() || raw == "patient_id_asc" || raw == "patient_id") {
        return ok(patient_sort_order::patient_id_asc);
    }
    if (raw == "patient_name_asc" || raw == "patient_name") {
        return ok(patient_sort_order::patient_name_asc);
    }
    return make_error<patient_sort_order>(
        phi_invalid_parameter, "Unsupported sort_by parameter", "storage");
}

auto parse_scoped_limit(std::string_view raw) -> Result<uint64_t> {
    auto parsed = parse_strict_uint64_impl(raw, kMaxScopedPageLimit);
    if (parsed.is_err()) {
        return parsed;
    }
    if (parsed.value() < 1) {
        return make_error<uint64_t>(
            phi_invalid_parameter, "limit must be >= 1", "storage");
    }
    return parsed;
}

auto parse_scoped_offset(std::string_view raw) -> Result<uint64_t> {
    return parse_strict_uint64_impl(
        raw, static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()));
}

scoped_patient_storage::scoped_patient_storage(index_database& db)
    : backend_(backend_kind::index_db), index_db_(&db) {}

scoped_patient_storage::scoped_patient_storage(sqlite3* plain_sqlite_db)
    : backend_(backend_kind::plain_sqlite),
      plain_sqlite_db_(plain_sqlite_db),
      plain_stmt_cache_(std::make_unique<detail::sqlite_statement_cache>(
          plain_sqlite_db, 64)) {}

#ifdef PACS_WITH_DATABASE_SYSTEM
scoped_patient_storage::scoped_patient_storage(
    std::shared_ptr<pacs_database_adapter> adapter)
    : adapter_(std::move(adapter)) {
    if (adapter_ && adapter_->sqlite_context() != nullptr) {
        backend_ = backend_kind::adapter_sqlite;
    } else {
        backend_ = backend_kind::generic_mapper;
        if (adapter_) {
            generic_mapper_ =
                std::make_shared<adapter_generic_row_mapper>(adapter_);
        }
    }
}
#endif

scoped_patient_storage::scoped_patient_storage(
    std::shared_ptr<generic_row_mapper> mapper)
    : backend_(backend_kind::generic_mapper),
      generic_mapper_(std::move(mapper)) {}

scoped_patient_storage::~scoped_patient_storage() = default;

auto scoped_patient_storage::has_active_read_lock() const noexcept -> bool {
    return active_locks_.load(std::memory_order_acquire) > 0;
}

void scoped_patient_storage::set_mid_snapshot_hook_for_test(
    mid_snapshot_hook hook) {
    mid_snapshot_hook_ = std::move(hook);
}

auto scoped_patient_storage::query_counts(
    const patient_access_scope& scope) const -> Result<scoped_counts_result> {
    if (!scope.allow_counts) {
        return make_error<scoped_counts_result>(
            phi_access_denied, "Dashboard counts read is not permitted",
            "storage");
    }

    const uint64_t snap_id =
        next_snapshot_id_.fetch_add(1, std::memory_order_relaxed);
    scoped_counts_result result;
    result.snapshot_id = snap_id;
    result.materialized_patient_objects = 0;

    if (backend_ == backend_kind::generic_mapper) {
        if (!generic_mapper_) {
            return make_error<scoped_counts_result>(
                database_connection_error, "Generic row mapper not configured",
                "storage");
        }
        generic_read_snapshot_guard snap(*generic_mapper_, active_locks_);
        if (auto b = snap.begin(); b.is_err()) {
            return make_error<scoped_counts_result>(
                b.error().code, b.error().message, b.error().module);
        }

        std::vector<sql_bind_value> unused_bindings;
        const std::string p_where =
            build_patient_visibility_clause(scope, unused_bindings, true);
        const std::string s_where =
            build_study_visibility_clause(scope, unused_bindings, true);

        auto p_count = execute_generic_count(
            *generic_mapper_,
            "SELECT COUNT(*) AS count FROM patients WHERE " + p_where + ";");
        if (p_count.is_err()) {
            return make_error<scoped_counts_result>(
                p_count.error().code, p_count.error().message,
                p_count.error().module);
        }

        if (mid_snapshot_hook_) {
            if (auto hook_res = mid_snapshot_hook_(); hook_res.is_err()) {
                return make_error<scoped_counts_result>(
                    hook_res.error().code, hook_res.error().message,
                    hook_res.error().module);
            }
        }

        auto s_count = execute_generic_count(
            *generic_mapper_,
            "SELECT COUNT(*) AS count FROM studies WHERE " + s_where + ";");
        if (s_count.is_err()) {
            return make_error<scoped_counts_result>(
                s_count.error().code, s_count.error().message,
                s_count.error().module);
        }

        result.total_patients = p_count.value();
        result.total_studies = s_count.value();
        snap.release();
        result.lock_released_on_return = !has_active_read_lock();
        return ok(result);
    }

    detail::sqlite_access_context local_ctx{};
    const detail::sqlite_access_context* ctx = nullptr;
    if (backend_ == backend_kind::index_db) {
        if (index_db_ == nullptr || !index_db_->is_open()) {
            return make_error<scoped_counts_result>(
                database_connection_error, "Index database is not open",
                "storage");
        }
        ctx = index_db_->sqlite_read_context();
    } else if (backend_ == backend_kind::plain_sqlite) {
        if (plain_sqlite_db_ == nullptr || !plain_stmt_cache_) {
            return make_error<scoped_counts_result>(
                database_connection_error, "SQLite handle is null", "storage");
        }
        local_ctx.writer_db = plain_sqlite_db_;
        local_ctx.writer_cache = plain_stmt_cache_.get();
        ctx = &local_ctx;
    }
#ifdef PACS_WITH_DATABASE_SYSTEM
    else if (backend_ == backend_kind::adapter_sqlite) {
        if (!adapter_ || !adapter_->is_connected()) {
            return make_error<scoped_counts_result>(
                database_connection_error, "Database adapter not connected",
                "storage");
        }
        ctx = adapter_->sqlite_context();
    }
#endif

    if (ctx == nullptr) {
        return make_error<scoped_counts_result>(
            database_connection_error, "SQLite context unavailable", "storage");
    }

    sqlite_read_snapshot_guard snap(*ctx, active_locks_);
    if (auto b = snap.begin(); b.is_err()) {
        return make_error<scoped_counts_result>(
            b.error().code, b.error().message, b.error().module);
    }

    std::vector<sql_bind_value> p_bindings;
    const std::string p_where =
        build_patient_visibility_clause(scope, p_bindings, false);
    auto p_count = execute_sqlite_count(
        snap, "SELECT COUNT(*) AS count FROM patients WHERE " + p_where + ";",
        p_bindings);
    if (p_count.is_err()) {
        return make_error<scoped_counts_result>(
            p_count.error().code, p_count.error().message,
            p_count.error().module);
    }

    if (mid_snapshot_hook_) {
        if (auto hook_res = mid_snapshot_hook_(); hook_res.is_err()) {
            return make_error<scoped_counts_result>(
                hook_res.error().code, hook_res.error().message,
                hook_res.error().module);
        }
    }

    std::vector<sql_bind_value> s_bindings;
    const std::string s_where =
        build_study_visibility_clause(scope, s_bindings, false);
    auto s_count = execute_sqlite_count(
        snap, "SELECT COUNT(*) AS count FROM studies WHERE " + s_where + ";",
        s_bindings);
    if (s_count.is_err()) {
        return make_error<scoped_counts_result>(
            s_count.error().code, s_count.error().message,
            s_count.error().module);
    }

    result.total_patients = p_count.value();
    result.total_studies = s_count.value();
    snap.release();
    result.lock_released_on_return = !has_active_read_lock();
    return ok(result);
}

auto scoped_patient_storage::query_page(
    const patient_access_scope& scope,
    const scoped_patient_query& query) const -> Result<scoped_page_result> {
    if (auto v = validate_page_request(scope, query); v.is_err()) {
        return make_error<scoped_page_result>(
            v.error().code, v.error().message, v.error().module);
    }

    const uint64_t snap_id =
        next_snapshot_id_.fetch_add(1, std::memory_order_relaxed);
    scoped_page_result result;
    result.snapshot_id = snap_id;

    const std::string projection = build_select_projection_sql(scope.list_fields);
    const std::string_view order_by = build_order_by_sql(query.sort_by);

    if (backend_ == backend_kind::generic_mapper) {
        if (!generic_mapper_) {
            return make_error<scoped_page_result>(
                database_connection_error, "Generic row mapper not configured",
                "storage");
        }
        generic_read_snapshot_guard snap(*generic_mapper_, active_locks_);
        if (auto b = snap.begin(); b.is_err()) {
            return make_error<scoped_page_result>(
                b.error().code, b.error().message, b.error().module);
        }

        auto pred = build_patient_filter_predicate(scope, query, true);
        auto total_res = execute_generic_count(
            *generic_mapper_,
            "SELECT COUNT(*) AS count FROM patients WHERE " + pred.where_sql +
                ";");
        if (total_res.is_err()) {
            return make_error<scoped_page_result>(
                total_res.error().code, total_res.error().message,
                total_res.error().module);
        }

        if (mid_snapshot_hook_) {
            if (auto hook_res = mid_snapshot_hook_(); hook_res.is_err()) {
                return make_error<scoped_page_result>(
                    hook_res.error().code, hook_res.error().message,
                    hook_res.error().module);
            }
        }

        const std::string page_sql = kcenon::pacs::compat::format(
            "SELECT {} FROM patients WHERE {}{} LIMIT {} OFFSET {};",
            projection, pred.where_sql, order_by, query.limit, query.offset);
        auto rows_res = generic_mapper_->select_rows(page_sql);
        if (rows_res.is_err()) {
            return make_error<scoped_page_result>(
                rows_res.error().code, rows_res.error().message,
                rows_res.error().module);
        }

        result.total_matching = total_res.value();
        result.rows.reserve(rows_res.value().size());
        for (const auto& raw_row : rows_res.value()) {
            auto mapped = parse_generic_projected_row(raw_row, scope.list_fields);
            if (mapped.is_err()) {
                return make_error<scoped_page_result>(
                    mapped.error().code, mapped.error().message,
                    mapped.error().module);
            }
            result.rows.push_back(std::move(mapped.value()));
        }

        snap.release();
        result.lock_released_on_return = !has_active_read_lock();
        return ok(std::move(result));
    }

    detail::sqlite_access_context local_ctx{};
    const detail::sqlite_access_context* ctx = nullptr;
    if (backend_ == backend_kind::index_db) {
        if (index_db_ == nullptr || !index_db_->is_open()) {
            return make_error<scoped_page_result>(
                database_connection_error, "Index database is not open",
                "storage");
        }
        ctx = index_db_->sqlite_read_context();
    } else if (backend_ == backend_kind::plain_sqlite) {
        if (plain_sqlite_db_ == nullptr || !plain_stmt_cache_) {
            return make_error<scoped_page_result>(
                database_connection_error, "SQLite handle is null", "storage");
        }
        local_ctx.writer_db = plain_sqlite_db_;
        local_ctx.writer_cache = plain_stmt_cache_.get();
        ctx = &local_ctx;
    }
#ifdef PACS_WITH_DATABASE_SYSTEM
    else if (backend_ == backend_kind::adapter_sqlite) {
        if (!adapter_ || !adapter_->is_connected()) {
            return make_error<scoped_page_result>(
                database_connection_error, "Database adapter not connected",
                "storage");
        }
        ctx = adapter_->sqlite_context();
    }
#endif

    if (ctx == nullptr) {
        return make_error<scoped_page_result>(
            database_connection_error, "SQLite context unavailable", "storage");
    }

    sqlite_read_snapshot_guard snap(*ctx, active_locks_);
    if (auto b = snap.begin(); b.is_err()) {
        return make_error<scoped_page_result>(
            b.error().code, b.error().message, b.error().module);
    }

    auto pred = build_patient_filter_predicate(scope, query, false);
    auto total_res = execute_sqlite_count(
        snap,
        "SELECT COUNT(*) AS count FROM patients WHERE " + pred.where_sql + ";",
        pred.bindings);
    if (total_res.is_err()) {
        return make_error<scoped_page_result>(
            total_res.error().code, total_res.error().message,
            total_res.error().module);
    }

    if (mid_snapshot_hook_) {
        if (auto hook_res = mid_snapshot_hook_(); hook_res.is_err()) {
            return make_error<scoped_page_result>(
                hook_res.error().code, hook_res.error().message,
                hook_res.error().module);
        }
    }

    result.total_matching = total_res.value();

    {
        const std::string page_sql = kcenon::pacs::compat::format(
            "SELECT {} FROM patients WHERE {}{} LIMIT ? OFFSET ?;", projection,
            pred.where_sql, order_by);
        auto [stmt, rc] = snap.cache()->acquire(page_sql);
        if (rc != SQLITE_OK || !stmt) {
            return make_error<scoped_page_result>(
                database_query_error,
                kcenon::pacs::compat::format("Failed to prepare page query: {}",
                                             sqlite3_errmsg(snap.db())),
                "storage");
        }

        if (bind_values(stmt, pred.bindings) != SQLITE_OK) {
            return make_error<scoped_page_result>(
                database_query_error,
                kcenon::pacs::compat::format("Failed to bind page query: {}",
                                             sqlite3_errmsg(snap.db())),
                "storage");
        }

        const int limit_idx = static_cast<int>(pred.bindings.size()) + 1;
        if (stmt.bind_int64(limit_idx, static_cast<int64_t>(query.limit)) !=
                SQLITE_OK ||
            stmt.bind_int64(limit_idx + 1,
                            static_cast<int64_t>(query.offset)) != SQLITE_OK) {
            return make_error<scoped_page_result>(
                database_query_error,
                kcenon::pacs::compat::format(
                    "Failed to bind pagination bounds: {}",
                    sqlite3_errmsg(snap.db())),
                "storage");
        }

        int step_rc = SQLITE_OK;
        while ((step_rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            result.rows.push_back(
                parse_sqlite_projected_row(stmt.get(), scope.list_fields));
        }
        if (step_rc != SQLITE_DONE) {
            return make_error<scoped_page_result>(
                database_query_error,
                kcenon::pacs::compat::format("Failed to step page query: {}",
                                             sqlite3_errmsg(snap.db())),
                "storage");
        }
    }

    snap.release();
    result.lock_released_on_return = !has_active_read_lock();
    return ok(std::move(result));
}

auto scoped_patient_storage::query_detail_by_pk(
    const patient_access_scope& scope,
    int64_t patient_pk) const -> Result<scoped_detail_result> {
    if (!scope.allow_detail) {
        return make_error<scoped_detail_result>(
            phi_access_denied, "Patient detail read is not permitted",
            "storage");
    }

    const uint64_t snap_id =
        next_snapshot_id_.fetch_add(1, std::memory_order_relaxed);
    scoped_detail_result result;
    result.snapshot_id = snap_id;

    if (patient_pk <= 0) {
        result.lock_released_on_return = !has_active_read_lock();
        return ok(std::move(result));
    }

    const std::string projection =
        build_select_projection_sql(scope.detail_fields);

    if (backend_ == backend_kind::generic_mapper) {
        if (!generic_mapper_) {
            return make_error<scoped_detail_result>(
                database_connection_error, "Generic row mapper not configured",
                "storage");
        }
        generic_read_snapshot_guard snap(*generic_mapper_, active_locks_);
        if (auto b = snap.begin(); b.is_err()) {
            return make_error<scoped_detail_result>(
                b.error().code, b.error().message, b.error().module);
        }

        std::vector<sql_bind_value> unused;
        const std::string vis =
            build_patient_visibility_clause(scope, unused, true);
        const std::string sql = kcenon::pacs::compat::format(
            "SELECT {} FROM patients WHERE patient_pk = {} AND ({}) LIMIT 1;",
            projection, patient_pk, vis);
        auto rows_res = generic_mapper_->select_rows(sql);
        if (rows_res.is_err()) {
            return make_error<scoped_detail_result>(
                rows_res.error().code, rows_res.error().message,
                rows_res.error().module);
        }

        if (mid_snapshot_hook_) {
            if (auto hook_res = mid_snapshot_hook_(); hook_res.is_err()) {
                return make_error<scoped_detail_result>(
                    hook_res.error().code, hook_res.error().message,
                    hook_res.error().module);
            }
        }

        if (!rows_res.value().empty()) {
            auto mapped = parse_generic_projected_row(rows_res.value()[0],
                                                      scope.detail_fields);
            if (mapped.is_err()) {
                return make_error<scoped_detail_result>(
                    mapped.error().code, mapped.error().message,
                    mapped.error().module);
            }
            result.row = std::move(mapped.value());
        }

        snap.release();
        result.lock_released_on_return = !has_active_read_lock();
        return ok(std::move(result));
    }

    detail::sqlite_access_context local_ctx{};
    const detail::sqlite_access_context* ctx = nullptr;
    if (backend_ == backend_kind::index_db) {
        if (index_db_ == nullptr || !index_db_->is_open()) {
            return make_error<scoped_detail_result>(
                database_connection_error, "Index database is not open",
                "storage");
        }
        ctx = index_db_->sqlite_read_context();
    } else if (backend_ == backend_kind::plain_sqlite) {
        if (plain_sqlite_db_ == nullptr || !plain_stmt_cache_) {
            return make_error<scoped_detail_result>(
                database_connection_error, "SQLite handle is null", "storage");
        }
        local_ctx.writer_db = plain_sqlite_db_;
        local_ctx.writer_cache = plain_stmt_cache_.get();
        ctx = &local_ctx;
    }
#ifdef PACS_WITH_DATABASE_SYSTEM
    else if (backend_ == backend_kind::adapter_sqlite) {
        if (!adapter_ || !adapter_->is_connected()) {
            return make_error<scoped_detail_result>(
                database_connection_error, "Database adapter not connected",
                "storage");
        }
        ctx = adapter_->sqlite_context();
    }
#endif

    if (ctx == nullptr) {
        return make_error<scoped_detail_result>(
            database_connection_error, "SQLite context unavailable", "storage");
    }

    sqlite_read_snapshot_guard snap(*ctx, active_locks_);
    if (auto b = snap.begin(); b.is_err()) {
        return make_error<scoped_detail_result>(
            b.error().code, b.error().message, b.error().module);
    }

    std::vector<sql_bind_value> bindings;
    bindings.push_back(sql_bind_value::integer(patient_pk));
    const std::string vis =
        build_patient_visibility_clause(scope, bindings, false);

    {
        const std::string sql = kcenon::pacs::compat::format(
            "SELECT {} FROM patients WHERE patient_pk = ? AND ({}) LIMIT 1;",
            projection, vis);
        auto [stmt, rc] = snap.cache()->acquire(sql);
        if (rc != SQLITE_OK || !stmt) {
            return make_error<scoped_detail_result>(
                database_query_error,
                kcenon::pacs::compat::format(
                    "Failed to prepare detail query: {}",
                    sqlite3_errmsg(snap.db())),
                "storage");
        }
        if (bind_values(stmt, bindings) != SQLITE_OK) {
            return make_error<scoped_detail_result>(
                database_query_error,
                kcenon::pacs::compat::format("Failed to bind detail query: {}",
                                             sqlite3_errmsg(snap.db())),
                "storage");
        }

        const int step_rc = sqlite3_step(stmt.get());
        if (step_rc == SQLITE_ROW) {
            result.row =
                parse_sqlite_projected_row(stmt.get(), scope.detail_fields);
        } else if (step_rc != SQLITE_DONE) {
            return make_error<scoped_detail_result>(
                database_query_error,
                kcenon::pacs::compat::format("Failed to step detail query: {}",
                                             sqlite3_errmsg(snap.db())),
                "storage");
        }
    }

    if (mid_snapshot_hook_) {
        if (auto hook_res = mid_snapshot_hook_(); hook_res.is_err()) {
            return make_error<scoped_detail_result>(
                hook_res.error().code, hook_res.error().message,
                hook_res.error().module);
        }
    }

    snap.release();
    result.lock_released_on_return = !has_active_read_lock();
    return ok(std::move(result));
}

auto scoped_patient_storage::explain_counts_query_plan(
    const patient_access_scope& scope) const
    -> Result<std::vector<std::string>> {
    if (!scope.allow_counts) {
        return make_error<std::vector<std::string>>(
            phi_access_denied, "Dashboard counts read is not permitted",
            "storage");
    }

    detail::sqlite_access_context local_ctx{};
    const detail::sqlite_access_context* ctx = nullptr;
    if (backend_ == backend_kind::index_db && index_db_ != nullptr) {
        ctx = index_db_->sqlite_read_context();
    } else if (backend_ == backend_kind::plain_sqlite &&
               plain_sqlite_db_ != nullptr && plain_stmt_cache_) {
        local_ctx.writer_db = plain_sqlite_db_;
        local_ctx.writer_cache = plain_stmt_cache_.get();
        ctx = &local_ctx;
    }
#ifdef PACS_WITH_DATABASE_SYSTEM
    else if (backend_ == backend_kind::adapter_sqlite && adapter_) {
        ctx = adapter_->sqlite_context();
    }
#endif

    if (ctx == nullptr) {
        return make_error<std::vector<std::string>>(
            database_connection_error,
            "SQLite query plan inspection requires a SQLite backend",
            "storage");
    }

    sqlite_read_snapshot_guard snap(*ctx, active_locks_);
    if (auto b = snap.begin(); b.is_err()) {
        return make_error<std::vector<std::string>>(
            b.error().code, b.error().message, b.error().module);
    }

    std::vector<std::string> plan_lines;
    auto collect_plan = [&](std::string_view label, const std::string& sql,
                            const std::vector<sql_bind_value>& bindings)
        -> VoidResult {
        auto [stmt, rc] = snap.cache()->acquire("EXPLAIN QUERY PLAN " + sql);
        if (rc != SQLITE_OK || !stmt) {
            return make_error<std::monostate>(
                database_query_error,
                kcenon::pacs::compat::format("Failed to prepare EXPLAIN: {}",
                                             sqlite3_errmsg(snap.db())),
                "storage");
        }
        if (bind_values(stmt, bindings) != SQLITE_OK) {
            return make_error<std::monostate>(
                database_query_error,
                kcenon::pacs::compat::format("Failed to bind EXPLAIN: {}",
                                             sqlite3_errmsg(snap.db())),
                "storage");
        }
        int step_rc = SQLITE_OK;
        while ((step_rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
            plan_lines.push_back(std::string(label) + ": " +
                                 detail::column_text(stmt.get(), 3));
        }
        if (step_rc != SQLITE_DONE) {
            return make_error<std::monostate>(
                database_query_error, "Failed to step EXPLAIN QUERY PLAN",
                "storage");
        }
        return ok();
    };

    std::vector<sql_bind_value> p_bindings;
    const std::string p_where =
        build_patient_visibility_clause(scope, p_bindings, false);
    if (auto r = collect_plan(
            "patients_count",
            "SELECT COUNT(*) AS count FROM patients WHERE " + p_where + ";",
            p_bindings);
        r.is_err()) {
        return make_error<std::vector<std::string>>(
            r.error().code, r.error().message, r.error().module);
    }

    std::vector<sql_bind_value> s_bindings;
    const std::string s_where =
        build_study_visibility_clause(scope, s_bindings, false);
    if (auto r = collect_plan(
            "studies_count",
            "SELECT COUNT(*) AS count FROM studies WHERE " + s_where + ";",
            s_bindings);
        r.is_err()) {
        return make_error<std::vector<std::string>>(
            r.error().code, r.error().message, r.error().module);
    }

    snap.release();
    return ok(std::move(plan_lines));
}

}  // namespace kcenon::pacs::storage
