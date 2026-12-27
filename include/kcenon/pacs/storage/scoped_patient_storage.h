// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file scoped_patient_storage.h
 * @brief Single-snapshot scoped patient read queries with RAII lock release
 *
 * Implements W04 bounded patient counts, deterministic paginated reads,
 * and scoped patient detail lookup without materializing full patient tables
 * or exposing blocked demographic columns.
 *
 * @see kcenon/pacs_system#1390 (PHI W04)
 */

#pragma once

#include <kcenon/pacs/core/result.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace kcenon::pacs::storage {

class index_database;
#ifdef PACS_WITH_DATABASE_SYSTEM
class pacs_database_adapter;
#endif

namespace detail {
class sqlite_statement_cache;
struct sqlite_access_context;
}  // namespace detail

/// Default page limit for protected v2 patient reads
inline constexpr uint64_t kDefaultScopedPageLimit = 20;

/// Maximum allowed page limit for protected v2 patient reads
inline constexpr uint64_t kMaxScopedPageLimit = 100;

/**
 * @brief Permitted patient fields in protected v2 projections.
 *
 * Blocked keys (`pk`, `other_ids`, `ethnic_group`, `comments`) are
 * intentionally absent from this enum so they cannot be projected.
 */
enum class patient_field : uint8_t {
    none = 0,
    patient_id = 1u << 0,
    patient_name = 1u << 1,
    birth_date = 1u << 2,
    sex = 1u << 3
};

/// Bitmask of permitted `patient_field` flags
using patient_field_mask = uint8_t;

/// Combine two `patient_field` values into a mask
[[nodiscard]] constexpr auto operator|(patient_field lhs,
                                       patient_field rhs) noexcept
    -> patient_field_mask {
    return static_cast<patient_field_mask>(lhs) |
           static_cast<patient_field_mask>(rhs);
}

/// Combine a mask and a `patient_field` value
[[nodiscard]] constexpr auto operator|(patient_field_mask lhs,
                                       patient_field rhs) noexcept
    -> patient_field_mask {
    return lhs | static_cast<patient_field_mask>(rhs);
}

/// Check whether a `patient_field` bit is enabled in a mask
[[nodiscard]] constexpr auto has_field(patient_field_mask mask,
                                       patient_field field) noexcept -> bool {
    return (mask & static_cast<patient_field_mask>(field)) != 0;
}

/// Build canonical sorted comma-separated field names for approval scope digests
[[nodiscard]] auto canonical_field_mask_string(
    patient_field_mask mask, bool include_patient_ref = true) -> std::string;

/**
 * @brief Permitted filter fields for scoped patient search queries.
 */
enum class patient_filter_field : uint8_t {
    none = 0,
    patient_id = 1u << 0,
    patient_name = 1u << 1,
    birth_date = 1u << 2,
    birth_date_range = 1u << 3,
    sex = 1u << 4
};

/// Bitmask of permitted `patient_filter_field` flags
using patient_filter_mask = uint8_t;

/// Combine two `patient_filter_field` values into a mask
[[nodiscard]] constexpr auto operator|(patient_filter_field lhs,
                                       patient_filter_field rhs) noexcept
    -> patient_filter_mask {
    return static_cast<patient_filter_mask>(lhs) |
           static_cast<patient_filter_mask>(rhs);
}

/// Combine a mask and a `patient_filter_field` value
[[nodiscard]] constexpr auto operator|(patient_filter_mask lhs,
                                       patient_filter_field rhs) noexcept
    -> patient_filter_mask {
    return lhs | static_cast<patient_filter_mask>(rhs);
}

/// Check whether a filter field is permitted by the mask
[[nodiscard]] constexpr auto has_filter(patient_filter_mask mask,
                                        patient_filter_field field) noexcept
    -> bool {
    return (mask & static_cast<patient_filter_mask>(field)) != 0;
}

/**
 * @brief Deterministic sort ordering for protected patient list queries.
 */
enum class patient_sort_order : uint8_t {
    patient_id_asc,
    patient_name_asc
};

/**
 * @brief Parse `sort_by` query parameter strictly.
 *
 * Accepts empty string, `patient_id_asc`, `patient_id`, `patient_name_asc`,
 * and `patient_name`. All other values fail with `phi_invalid_parameter`.
 */
[[nodiscard]] auto parse_patient_sort_order(std::string_view raw)
    -> Result<patient_sort_order>;

/**
 * @brief Parse `limit` query parameter strictly using `std::from_chars`.
 *
 * Accepts unsigned decimal integers in `[1, 100]` without signs or whitespace.
 */
[[nodiscard]] auto parse_scoped_limit(std::string_view raw) -> Result<uint64_t>;

/**
 * @brief Parse `offset` query parameter strictly using `std::from_chars`.
 *
 * Accepts unsigned decimal integers in `[0, INT64_MAX]` without signs,
 * whitespace, or overflow.
 */
[[nodiscard]] auto parse_scoped_offset(std::string_view raw)
    -> Result<uint64_t>;

/**
 * @brief Principal-scoped visibility and projection authority.
 *
 * Defaults fail closed: every operation and visibility predicate is denied
 * unless explicitly granted by the disclosure policy evaluator.
 */
struct patient_access_scope {
    /// Policy revision that produced this scope
    std::string policy_revision;

    /// Operation-level permissions
    bool allow_counts{false};
    bool allow_list{false};
    bool allow_detail{false};

    /// Patient visibility predicates (fail closed when false and allowlists empty)
    bool allow_all_patients{false};
    std::vector<int64_t> allowed_patient_pks;
    std::vector<std::string> allowed_patient_ids;

    /// Independent study visibility predicates for dashboard counts
    bool allow_all_studies{false};
    std::vector<int64_t> allowed_study_pks;
    std::vector<std::string> allowed_study_uids;

    /// Permitted response fields for list and detail operations
    patient_field_mask list_fields{0};
    patient_field_mask detail_fields{0};

    /// Permitted search filter and sort fields
    patient_filter_mask allowed_filters{0};
    bool allow_sort_by_patient_name{false};
};

/**
 * @brief Bounded query parameters for scoped patient pagination.
 */
struct scoped_patient_query {
    std::optional<std::string> patient_id;
    std::optional<std::string> patient_name;
    std::optional<std::string> birth_date;
    std::optional<std::string> birth_date_from;
    std::optional<std::string> birth_date_to;
    std::optional<std::string> sex;

    patient_sort_order sort_by{patient_sort_order::patient_id_asc};
    uint64_t limit{kDefaultScopedPageLimit};
    uint64_t offset{0};
};

/**
 * @brief Minimized patient row returned by scoped storage queries.
 *
 * Unpermitted fields remain `std::nullopt`. `internal_patient_pk` is retained
 * strictly for session-bound `patient_ref` generation and `release_scopes`
 * persistence and must never be serialized in v2 HTTP responses.
 */
struct scoped_patient_row {
    int64_t internal_patient_pk{0};
    std::optional<std::string> patient_id;
    std::optional<std::string> patient_name;
    std::optional<std::string> birth_date;
    std::optional<std::string> sex;
};

/**
 * @brief Immutable single-snapshot result of scoped dashboard counts.
 */
struct scoped_counts_result {
    size_t total_patients{0};
    size_t total_studies{0};
    uint64_t snapshot_id{0};
    size_t materialized_patient_objects{0};
    bool lock_released_on_return{false};
};

/**
 * @brief Immutable single-snapshot result of a scoped patient page query.
 */
struct scoped_page_result {
    std::vector<scoped_patient_row> rows;
    size_t total_matching{0};
    uint64_t snapshot_id{0};
    bool lock_released_on_return{false};
};

/**
 * @brief Immutable single-snapshot result of a scoped patient detail lookup.
 */
struct scoped_detail_result {
    std::optional<scoped_patient_row> row;
    uint64_t snapshot_id{0};
    bool lock_released_on_return{false};
};

/**
 * @brief Abstract generic SQL row-mapper backend for non-native SQLite adapters.
 *
 * Separates connection errors, query errors, and string-to-integer conversion
 * errors from empty result sets.
 */
class generic_row_mapper {
public:
    using row_map = std::map<std::string, std::string>;

    virtual ~generic_row_mapper() = default;

    [[nodiscard]] virtual auto is_connected() const noexcept -> bool = 0;
    [[nodiscard]] virtual auto begin_read_snapshot() -> VoidResult = 0;
    virtual void end_read_snapshot() noexcept = 0;
    [[nodiscard]] virtual auto select_rows(const std::string& sql)
        -> Result<std::vector<row_map>> = 0;
};

/**
 * @brief Single-snapshot scoped patient storage service.
 *
 * Executes authorized counts, deterministic paginated lists, and detail
 * lookups inside a `BEGIN DEFERRED` read snapshot and releases all SQLite
 * read marks and mutexes via RAII before returning.
 */
class scoped_patient_storage {
public:
    /// Optional test hook invoked after the first query inside a read snapshot
    using mid_snapshot_hook = std::function<VoidResult()>;

    /**
     * @brief Construct scoped storage backed by an `index_database`
     */
    explicit scoped_patient_storage(index_database& db);

    /**
     * @brief Construct scoped storage backed by a plain SQLite handle
     */
    explicit scoped_patient_storage(sqlite3* plain_sqlite_db);

#ifdef PACS_WITH_DATABASE_SYSTEM
    /**
     * @brief Construct scoped storage backed by a `pacs_database_adapter`
     *
     * Uses the adapter's native SQLite context when active; otherwise wraps
     * the adapter in a generic row-mapper backend.
     */
    explicit scoped_patient_storage(
        std::shared_ptr<pacs_database_adapter> adapter);
#endif

    /**
     * @brief Construct scoped storage backed by a generic row mapper
     */
    explicit scoped_patient_storage(std::shared_ptr<generic_row_mapper> mapper);

    ~scoped_patient_storage();

    scoped_patient_storage(const scoped_patient_storage&) = delete;
    auto operator=(const scoped_patient_storage&)
        -> scoped_patient_storage& = delete;
    scoped_patient_storage(scoped_patient_storage&&) noexcept = delete;
    auto operator=(scoped_patient_storage&&) noexcept
        -> scoped_patient_storage& = delete;

    /**
     * @brief Count visible patients and studies in one read snapshot.
     *
     * Constructs zero `patient_record` or `scoped_patient_row` objects.
     */
    [[nodiscard]] auto query_counts(const patient_access_scope& scope) const
        -> Result<scoped_counts_result>;

    /**
     * @brief Fetch a bounded page and total matching count in one read snapshot.
     */
    [[nodiscard]] auto query_page(const patient_access_scope& scope,
                                  const scoped_patient_query& query) const
        -> Result<scoped_page_result>;

    /**
     * @brief Fetch one authorized patient detail projection by primary key.
     *
     * Returns `ok({std::nullopt, ...})` when missing or not visible, and
     * `err(...)` on connection, SQL, conversion, or permission failures.
     */
    [[nodiscard]] auto query_detail_by_pk(const patient_access_scope& scope,
                                          int64_t patient_pk) const
        -> Result<scoped_detail_result>;

    /**
     * @brief Return SQLite `EXPLAIN QUERY PLAN` lines for scoped counts.
     */
    [[nodiscard]] auto explain_counts_query_plan(
        const patient_access_scope& scope) const
        -> Result<std::vector<std::string>>;

    /**
     * @brief Check whether any read snapshot lock is currently active.
     */
    [[nodiscard]] auto has_active_read_lock() const noexcept -> bool;

    /**
     * @brief Install a test hook invoked mid-snapshot between read queries.
     */
    void set_mid_snapshot_hook_for_test(mid_snapshot_hook hook);

private:
    enum class backend_kind {
        index_db,
        plain_sqlite,
        adapter_sqlite,
        generic_mapper
    };

    backend_kind backend_{backend_kind::plain_sqlite};
    index_database* index_db_{nullptr};
    sqlite3* plain_sqlite_db_{nullptr};
    std::unique_ptr<detail::sqlite_statement_cache> plain_stmt_cache_;
#ifdef PACS_WITH_DATABASE_SYSTEM
    std::shared_ptr<pacs_database_adapter> adapter_;
#endif
    std::shared_ptr<generic_row_mapper> generic_mapper_;

    mutable std::atomic<size_t> active_locks_{0};
    mutable std::atomic<uint64_t> next_snapshot_id_{1};
    mid_snapshot_hook mid_snapshot_hook_;
};

}  // namespace kcenon::pacs::storage
