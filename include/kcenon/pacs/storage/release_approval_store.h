// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file release_approval_store.h
 * @brief Physically isolated FULL-sync SQLite store for PHI release approvals
 *
 * Persists pre-transfer release approvals, restricted release target scopes,
 * and post-transfer delivery outcomes in a dedicated `release_approvals.db`
 * database configured with `WAL + synchronous = FULL + foreign_keys = ON`.
 *
 * The main `index.db` schema (`v1..v9`) and `/api/v1/audit` endpoints have
 * no connection or reference to this store, isolating DICOM archival ingestion
 * and preventing general audit APIs from reconstructing `release_scopes`.
 *
 * @see kcenon/pacs_system#1393 (PHI W07)
 */

#pragma once

#include <kcenon/pacs/core/result.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace kcenon::pacs::storage {

/**
 * @brief Operation kind recorded in a durable release approval.
 */
enum class release_operation_kind : uint8_t {
    counts,
    list,
    detail
};

/// Convert `release_operation_kind` to canonical database string
[[nodiscard]] auto to_string(release_operation_kind kind) noexcept
    -> std::string_view;

/**
 * @brief Target classification stored inside restricted `release_scopes`.
 */
enum class release_target_kind : uint8_t {
    aggregate_counts,
    patient_row,
    empty_page
};

/// Convert `release_target_kind` to canonical database string
[[nodiscard]] auto to_string(release_target_kind kind) noexcept
    -> std::string_view;

/**
 * @brief Delivery state recorded separately in `release_outcomes`.
 */
enum class release_delivery_state : uint8_t {
    not_sent,
    partial,
    sent,
    unknown
};

/// Convert `release_delivery_state` to canonical database string
[[nodiscard]] auto to_string(release_delivery_state state) noexcept
    -> std::string_view;

/**
 * @brief Immutable scope entry linking an approval to exact authorized targets.
 *
 * Stores only primary keys, aggregate counts, and canonical field masks — never
 * `patient_name`, bearer tokens, raw queries, or serialized response bodies.
 */
struct release_scope_target {
    release_target_kind kind{release_target_kind::patient_row};
    std::optional<int64_t> patient_pk;
    std::optional<uint64_t> patient_count;
    std::optional<uint64_t> study_count;
    std::string field_mask;
};

/**
 * @brief Request payload to durably approve a protected patient disclosure.
 */
struct release_approval_request {
    /// Deterministic idempotency & reconciliation key
    std::string event_key;

    /// Logical operation correlation reference (`X-PACS-Request-Ref`)
    std::string operation_ref;

    /// Unique identifier for this release attempt
    std::string attempt_id;

    /// Verified subject identifier
    std::string subject;

    /// Verified session identifier
    std::string session_id;

    /// Verified downstream recipient
    std::string recipient;

    /// Verified disclosure purpose
    std::string purpose;

    /// Active policy revision bound to this approval
    std::string policy_revision;

    /// Operation kind (`counts`, `list`, or `detail`)
    release_operation_kind operation{release_operation_kind::counts};

    /// Monotonic read snapshot identifier
    uint64_t snapshot_id{0};

    /// Session/permit expiration timestamp (Unix epoch seconds)
    int64_t expires_at_epoch_s{0};

    /// Optional override timestamp for deterministic tests (0 = current clock)
    int64_t now_epoch_s{0};

    /// Exact target scope entries (must contain at least 1 entry)
    std::vector<release_scope_target> targets;
};

/**
 * @brief Durable acknowledgement returned after `FULL`-sync approval commit.
 */
struct release_approval_receipt {
    int64_t approval_pk{0};
    std::string release_ref;
    std::string event_key;
    std::string scope_digest;
    bool deduplicated{false};
};

/**
 * @brief Sanitized summary of a release approval (excludes `release_scopes`).
 *
 * Safe for general audit summaries and exports: contains no patient names,
 * patient IDs, bearer tokens, raw query parameters, or response bodies.
 */
struct release_approval_summary {
    int64_t approval_pk{0};
    std::string release_ref;
    std::string event_key;
    std::string operation_ref;
    std::string attempt_id;
    std::string subject;
    std::string session_id;
    std::string recipient;
    std::string purpose;
    std::string policy_revision;
    std::string operation_kind;
    uint64_t snapshot_id{0};
    std::string scope_digest;
    int64_t created_at_epoch_s{0};
    int64_t expires_at_epoch_s{0};
    int64_t retention_until_epoch_s{0};
    std::string remote_receipt_state;
    std::optional<std::string> latest_delivery_state;
    bool reconcile_required{false};
};

/**
 * @brief Delivery outcome recorded after transfer attempt.
 */
struct release_outcome_update {
    std::string attempt_id;
    release_delivery_state delivery_state{release_delivery_state::sent};
    bool reconcile_required{false};
    uint64_t bytes_sent{0};
    std::string outcome_note;
    int64_t now_epoch_s{0};
};

/**
 * @brief Reviewer authority required to reconstruct restricted `release_scopes`.
 */
struct audit_reviewer_context {
    std::string reviewer_id;
    bool has_scope_review_permission{false};
};

/**
 * @brief Injectable storage durability and collector faults for V18/V20 tests.
 */
enum class release_store_fault : size_t {
    none = 0,
    open_failure = 1,
    migration_v2_interrupt = 2,
    short_write = 3,
    storage_full = 4,
    commit_failure = 5,
    sync_failure = 6,
    ack_lost_after_commit = 7,
    collector_delay = 8,
    outcome_write_failure = 9,
    count = 10
};

/**
 * @brief Deterministic fault injector with hit counters proving fault execution.
 */
class release_store_fault_injector {
public:
    release_store_fault_injector() = default;

    /// Arm a single fault (either one-shot or persistent until cleared)
    void arm(release_store_fault fault, bool one_shot = true) noexcept;

    /// Disarm all faults
    void clear() noexcept;

    /// Check if `fault` is armed, increment its hit counter, and consume if one-shot
    [[nodiscard]] auto hit(release_store_fault fault) noexcept -> bool;

    /// Return how many times `fault` was actually triggered
    [[nodiscard]] auto hit_count(release_store_fault fault) const noexcept
        -> size_t;

private:
    std::atomic<size_t> armed_fault_{0};
    std::atomic<bool> one_shot_{true};
    std::array<std::atomic<size_t>, static_cast<size_t>(release_store_fault::count)>
        hit_counts_{};
};

/**
 * @brief Configuration for opening `release_approvals.db`.
 */
struct release_approval_store_config {
    /// Dedicated path for `release_approvals.db` (required, non-empty, not `:memory:`)
    std::filesystem::path db_path;

    /// Optional `index.db` path that `db_path` must not alias
    std::filesystem::path forbidden_shared_db_path;

    /// SQLite busy timeout in milliseconds
    int busy_timeout_ms{5000};

    /// Retention duration for approvals and `release_scopes`
    std::chrono::seconds retention_ttl{std::chrono::hours(24 * 30)};

    /// Maximum schema version to migrate to (default 2; set to 1 for upgrade tests)
    int max_schema_version{2};

    /// Require synchronous remote collector acknowledgement before granting approval
    bool require_remote_collector_receipt{false};

    /// Maximum wait duration accepted for remote collector acknowledgement
    std::chrono::milliseconds collector_timeout{std::chrono::milliseconds(500)};

    /// Optional remote collector callback invoked when remote receipt is required
    std::function<VoidResult(const release_approval_summary&)> remote_collector;

    /// Optional fault injector for V18/V20 verification
    std::shared_ptr<release_store_fault_injector> fault_injector;
};

/**
 * @brief Dedicated physically isolated `FULL`-sync store for PHI release approvals.
 *
 * Thread-safe: internal mutex and SQLite `FULLMUTEX` + `BEGIN IMMEDIATE`
 * serialize concurrent writers cleanly.
 */
class release_approval_store {
public:
    /// Latest additive schema version managed by this store
    static constexpr int kLatestSchemaVersion = 2;

    /**
     * @brief Open or create a dedicated `release_approvals.db` store.
     *
     * Verifies `WAL`, `PRAGMA synchronous == 2` (`FULL`), and
     * `PRAGMA foreign_keys == 1` before returning.
     */
    [[nodiscard]] static auto open(const release_approval_store_config& config)
        -> Result<std::unique_ptr<release_approval_store>>;

    ~release_approval_store();

    release_approval_store(const release_approval_store&) = delete;
    auto operator=(const release_approval_store&)
        -> release_approval_store& = delete;
    release_approval_store(release_approval_store&&) = delete;
    auto operator=(release_approval_store&&) -> release_approval_store& = delete;

    /**
     * @brief Atomically persist a release approval and its `release_scopes`.
     *
     * Deduplicates identical `event_key` + `scope_digest` retries and rejects
     * conflicting scopes for the same `event_key` with `phi_conflict`.
     */
    [[nodiscard]] auto record_approval(const release_approval_request& request)
        -> Result<release_approval_receipt>;

    /**
     * @brief Record a post-transfer delivery outcome in `release_outcomes`.
     */
    [[nodiscard]] auto record_delivery_outcome(
        std::string_view release_ref,
        const release_outcome_update& update) -> VoidResult;

    /**
     * @brief Reconcile an approval by `event_key` (including unconfirmed writes).
     */
    [[nodiscard]] auto reconcile_by_event_key(std::string_view event_key) const
        -> Result<std::optional<release_approval_summary>>;

    /**
     * @brief List approvals requiring reconciliation or missing a delivery outcome.
     */
    [[nodiscard]] auto list_unresolved_approvals() const
        -> Result<std::vector<release_approval_summary>>;

    /**
     * @brief Mark committed approvals lacking any `release_outcomes` row as `unknown`.
     *
     * Used during startup or crash recovery when an interruption occurred after
     * durable approval commit and before outcome persistence (`V27`, `V30`).
     */
    [[nodiscard]] auto recover_unresolved_approvals(int64_t now_epoch_s = 0)
        -> Result<size_t>;

    /**
     * @brief Reconstruct restricted `release_scopes` for an authorized reviewer.
     *
     * Denies non-reviewers (`phi_access_denied`) and expired approvals
     * (`phi_retention_expired`).
     */
    [[nodiscard]] auto reconstruct_scope(
        const audit_reviewer_context& reviewer,
        std::string_view release_ref,
        int64_t now_epoch_s = 0) const
        -> Result<std::vector<release_scope_target>>;

    /**
     * @brief Purge expired approvals and cascade-delete their scopes and outcomes.
     */
    [[nodiscard]] auto purge_expired(int64_t now_epoch_s = 0) -> Result<size_t>;

    /**
     * @brief Create a consistent SQLite online backup of `release_approvals.db`.
     */
    [[nodiscard]] auto backup_to(const std::filesystem::path& backup_path) const
        -> VoidResult;

    /**
     * @brief Checkpoint WAL, archive current approvals to `archive_path`, and rotate.
     */
    [[nodiscard]] auto rotate(const std::filesystem::path& archive_path)
        -> VoidResult;

    /**
     * @brief Export sanitized summaries containing zero `release_scopes` or PHI.
     */
    [[nodiscard]] auto export_sanitized_summaries() const
        -> Result<std::vector<release_approval_summary>>;

    /**
     * @brief Verify foreign key integrity (`PRAGMA foreign_key_check`).
     */
    [[nodiscard]] auto verify_foreign_keys() const -> VoidResult;

    /// Verified SQLite `PRAGMA synchronous` value (`2` == `FULL`)
    [[nodiscard]] auto verified_synchronous_mode() const noexcept -> int;

    /// Verified SQLite `PRAGMA journal_mode` value (`"wal"`)
    [[nodiscard]] auto verified_journal_mode() const -> std::string;

    /// Verified SQLite `PRAGMA foreign_keys` value (`true`)
    [[nodiscard]] auto verified_foreign_keys() const noexcept -> bool;

    /// Active additive schema version (`1` or `2`)
    [[nodiscard]] auto schema_version() const noexcept -> int;

    /// Backing file path
    [[nodiscard]] auto db_path() const noexcept -> const std::filesystem::path&;

    /// Compute canonical deterministic SHA-256 scope digest
    [[nodiscard]] static auto compute_scope_digest(
        const release_approval_request& request) -> std::string;

private:
    release_approval_store(sqlite3* db,
                           release_approval_store_config config,
                           int sync_mode,
                           std::string journal_mode,
                           bool fk_enabled,
                           int schema_ver);

    [[nodiscard]] auto query_summary_locked(std::string_view where_col,
                                            std::string_view value) const
        -> Result<std::optional<release_approval_summary>>;

    mutable std::mutex mutex_;
    sqlite3* db_{nullptr};
    release_approval_store_config config_;
    int verified_sync_mode_{0};
    std::string verified_journal_mode_;
    bool verified_fk_{false};
    int schema_version_{0};
    std::atomic<uint64_t> ref_counter_{1};
};

}  // namespace kcenon::pacs::storage
