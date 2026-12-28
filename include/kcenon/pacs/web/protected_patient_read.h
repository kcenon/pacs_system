// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_read.h
 * @brief Immutable verified request context, single-use release permit, and Baseline B read service
 *
 * Implements W05 per-request authority binding and W08/W09 pre-transfer
 * approval release gating: `rest_gate` validates tokens, mandatory `exp > 0`,
 * revocation, organization, purpose, recipient, and policy revision to produce
 * an immutable `verified_request_context` without retaining the raw bearer
 * token. Protected handlers receive only the narrow
 * `protected_patient_read_service` injected via `rest_server::impl`, which
 * binds each approved disclosure to a move-only single-use `release_permit`
 * consumed strictly once by `restricted_release_writer`.
 *
 * @see kcenon/pacs_system#1391 (PHI W05)
 * @see kcenon/pacs_system#1394 (PHI W08)
 * @see kcenon/pacs_system#1395 (PHI W09)
 */

#pragma once

#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/storage/release_approval_store.h>
#include <kcenon/pacs/storage/scoped_patient_storage.h>
#include <kcenon/pacs/web/auth/jwt_validator.h>
#include <kcenon/pacs/web/rest_config.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace kcenon::pacs::web {

class verified_request_verifier;
class protected_patient_read_service;
class restricted_release_writer;

/**
 * @brief Immutable per-request verified authority context for protected reads.
 *
 * Constructible only through `verified_request_verifier` via a private passkey.
 * Never retains the raw Authorization header or bearer token.
 */
class verified_request_context {
public:
    /// Private passkey restricting construction to verified gate paths
    class gate_passkey {
        friend class verified_request_verifier;
        gate_passkey() = default;
    };

    verified_request_context(gate_passkey,
                             std::string subject,
                             std::string session_id,
                             int64_t expires_at_epoch_s,
                             std::string organization,
                             std::string purpose,
                             std::string recipient,
                             std::string policy_revision,
                             std::string request_ref,
                             std::vector<std::string> scopes);

    /// Verified subject identifier (`sub`)
    [[nodiscard]] auto subject() const noexcept -> std::string_view {
        return subject_;
    }

    /// Verified session identifier (`jti`)
    [[nodiscard]] auto session_id() const noexcept -> std::string_view {
        return session_id_;
    }

    /// Mandatory positive expiration timestamp (Unix epoch seconds)
    [[nodiscard]] auto expires_at_epoch_s() const noexcept -> int64_t {
        return expires_at_epoch_s_;
    }

    /// Verified organization/tenant claim or header
    [[nodiscard]] auto organization() const noexcept -> std::string_view {
        return organization_;
    }

    /// Verified disclosure purpose
    [[nodiscard]] auto purpose() const noexcept -> std::string_view {
        return purpose_;
    }

    /// Verified downstream recipient
    [[nodiscard]] auto recipient() const noexcept -> std::string_view {
        return recipient_;
    }

    /// Active policy revision bound at request entry
    [[nodiscard]] auto policy_revision() const noexcept -> std::string_view {
        return policy_revision_;
    }

    /// Sanitized correlation identifier emitted in `X-PACS-Request-Ref`
    [[nodiscard]] auto request_ref() const noexcept -> std::string_view {
        return request_ref_;
    }

    /// Verified OAuth 2.0 scopes granted to the token
    [[nodiscard]] auto scopes() const noexcept
        -> const std::vector<std::string>& {
        return scopes_;
    }

private:
    std::string subject_;
    std::string session_id_;
    int64_t expires_at_epoch_s_{0};
    std::string organization_;
    std::string purpose_;
    std::string recipient_;
    std::string policy_revision_;
    std::string request_ref_;
    std::vector<std::string> scopes_;
};

/**
 * @brief Disclosure policy evaluator interface for protected patient reads.
 */
class patient_disclosure_policy {
public:
    virtual ~patient_disclosure_policy() = default;

    /// Return the currently active policy revision string
    [[nodiscard]] virtual auto active_policy_revision() const
        -> std::string = 0;

    /// Check whether a session or subject token has been revoked
    [[nodiscard]] virtual auto is_session_revoked(
        std::string_view session_id, std::string_view subject) const -> bool {
        (void)session_id;
        (void)subject;
        return false;
    }

    /// Minimum snapshot identifier still considered fresh for output (V24)
    [[nodiscard]] virtual auto minimum_valid_snapshot_id() const noexcept
        -> uint64_t {
        return 0;
    }

    /// Resolve principal-scoped patient/study visibility and field permissions
    [[nodiscard]] virtual auto resolve_scope(
        const verified_request_context& ctx) const
        -> Result<storage::patient_access_scope> = 0;
};

/**
 * @brief Request attributes supplied to `verified_request_verifier`.
 */
struct request_verification_input {
    /// Claims decoded and signature-verified by OAuth 2.0 middleware
    std::optional<auth::jwt_claims> authenticated_claims;

    /// Optional HTTP header values for policy metadata
    std::string header_organization;
    std::string header_purpose;
    std::string header_recipient;
    std::string header_policy_revision;
    std::string header_request_ref;

    /// Evaluation timestamp in Unix epoch seconds (0 = current system clock)
    int64_t now_epoch_s{0};

    /// Clock skew allowance in seconds for expiration checks
    uint64_t clock_skew_seconds{60};
};

/**
 * @brief Normalized HTTP error returned when request verification fails closed.
 */
struct verification_failure {
    uint16_t http_status{401};
    std::string error_code;
    std::string message;
};

/**
 * @brief Verified immutable context paired with its resolved access scope.
 */
struct verified_request_bundle {
    verified_request_context context;
    storage::patient_access_scope scope;
};

/**
 * @brief Fail-closed request verifier executed by `rest_gate` for `/api/v2`.
 */
class verified_request_verifier {
public:
    verified_request_verifier(
        const protected_patient_read_config& config,
        std::shared_ptr<patient_disclosure_policy> policy,
        std::shared_ptr<std::atomic<bool>> emergency_stopped = nullptr);

    /// Validate authentication, mandatory `exp > 0`, revocation, and policy metadata
    [[nodiscard]] auto verify(const request_verification_input& input) const
        -> std::variant<verified_request_bundle, verification_failure>;

    /// Sanitize a caller-supplied `X-PACS-Request-Ref` or generate an opaque ref
    [[nodiscard]] static auto sanitize_or_generate_request_ref(
        std::string_view raw_ref) -> std::string;

private:
    const protected_patient_read_config& config_;
    std::shared_ptr<patient_disclosure_policy> policy_;
    std::shared_ptr<std::atomic<bool>> emergency_stopped_;
};

/**
 * @brief Bounded thread-safe registry for session-bound opaque `patient_ref` tokens.
 *
 * Tokens are bound to `(session_id, subject, policy_revision, patient_pk,
 * expires_at_epoch_s)`. Foreign sessions, unissued tokens, expired tokens,
 * raw `patient_id`, and raw numeric primary keys never resolve.
 */
class session_patient_ref_registry {
public:
    explicit session_patient_ref_registry(std::size_t max_entries = 65536);

    /// Issue (or reuse within the same session) an opaque `patient_ref`
    [[nodiscard]] auto issue(const verified_request_context& ctx,
                             int64_t patient_pk,
                             int64_t override_expires_at_epoch_s = 0)
        -> std::string;

    /// Resolve a `patient_ref` strictly within the caller's verified session
    [[nodiscard]] auto resolve(const verified_request_context& ctx,
                               std::string_view patient_ref,
                               int64_t now_epoch_s = 0) const
        -> std::optional<int64_t>;

    /// Clear all registered session references
    void clear();

private:
    struct entry {
        std::string session_id;
        std::string subject;
        std::string policy_revision;
        int64_t patient_pk{0};
        int64_t expires_at_epoch_s{0};
    };

    void evict_expired_locked(int64_t now_epoch_s);
    [[nodiscard]] auto make_token_locked(
        std::string_view session_id,
        std::string_view subject,
        std::string_view policy_revision,
        int64_t patient_pk,
        int64_t expires_at_epoch_s) const -> std::string;

    std::size_t max_entries_{65536};
    std::array<uint8_t, 32> secret_{};
    mutable std::mutex mutex_;
    std::unordered_map<std::string, entry> token_to_entry_;
    std::unordered_map<std::string, std::string> binding_to_token_;
};

/**
 * @brief Move-only single-use permit bound to a durable pre-transfer approval.
 *
 * Constructible only after confirmed `release_approval_store::record_approval`
 * and consumable strictly once by `restricted_release_writer`.
 */
class release_permit {
public:
    class permit_passkey {
        friend class protected_patient_read_service;
        permit_passkey() = default;
    };

    class writer_passkey {
        friend class restricted_release_writer;
        writer_passkey() = default;
    };

    release_permit(permit_passkey,
                   std::string release_ref,
                   std::string event_key,
                   std::string operation_ref,
                   std::string attempt_id,
                   std::string subject,
                   std::string session_id,
                   std::string recipient,
                   std::string purpose,
                   std::string policy_revision,
                   storage::release_operation_kind operation,
                   uint64_t snapshot_id,
                   std::vector<storage::release_scope_target> approved_targets,
                   std::string scope_digest,
                   int64_t expires_at_epoch_s);

    release_permit(const release_permit&) = delete;
    auto operator=(const release_permit&) -> release_permit& = delete;

    release_permit(release_permit&& other) noexcept;
    auto operator=(release_permit&& other) noexcept -> release_permit&;

    [[nodiscard]] auto release_ref() const noexcept -> std::string_view {
        return release_ref_;
    }
    [[nodiscard]] auto event_key() const noexcept -> std::string_view {
        return event_key_;
    }
    [[nodiscard]] auto operation_ref() const noexcept -> std::string_view {
        return operation_ref_;
    }
    [[nodiscard]] auto attempt_id() const noexcept -> std::string_view {
        return attempt_id_;
    }
    [[nodiscard]] auto subject() const noexcept -> std::string_view {
        return subject_;
    }
    [[nodiscard]] auto session_id() const noexcept -> std::string_view {
        return session_id_;
    }
    [[nodiscard]] auto recipient() const noexcept -> std::string_view {
        return recipient_;
    }
    [[nodiscard]] auto purpose() const noexcept -> std::string_view {
        return purpose_;
    }
    [[nodiscard]] auto policy_revision() const noexcept -> std::string_view {
        return policy_revision_;
    }
    [[nodiscard]] auto operation() const noexcept
        -> storage::release_operation_kind {
        return operation_;
    }
    [[nodiscard]] auto snapshot_id() const noexcept -> uint64_t {
        return snapshot_id_;
    }
    [[nodiscard]] auto approved_targets() const noexcept
        -> const std::vector<storage::release_scope_target>& {
        return approved_targets_;
    }
    [[nodiscard]] auto scope_digest() const noexcept -> std::string_view {
        return scope_digest_;
    }
    [[nodiscard]] auto expires_at_epoch_s() const noexcept -> int64_t {
        return expires_at_epoch_s_;
    }
    [[nodiscard]] auto is_consumed() const noexcept -> bool {
        return consumed_;
    }

    /// Consume this permit strictly once (restricted to `restricted_release_writer`)
    [[nodiscard]] auto consume(writer_passkey) noexcept -> bool;

private:
    std::string release_ref_;
    std::string event_key_;
    std::string operation_ref_;
    std::string attempt_id_;
    std::string subject_;
    std::string session_id_;
    std::string recipient_;
    std::string purpose_;
    std::string policy_revision_;
    storage::release_operation_kind operation_{
        storage::release_operation_kind::counts};
    uint64_t snapshot_id_{0};
    std::vector<storage::release_scope_target> approved_targets_;
    std::string scope_digest_;
    int64_t expires_at_epoch_s_{0};
    bool consumed_{false};
};

/**
 * @brief Single restricted Baseline B serializer consuming a `release_permit`.
 */
class restricted_release_writer {
public:
    struct output_payload {
        std::string json_body;
        std::string release_ref;
    };

    [[nodiscard]] static auto write_counts(
        release_permit&& permit,
        const verified_request_context& ctx,
        const storage::patient_access_scope& rechecked_scope,
        const storage::scoped_counts_result& counts,
        uint64_t minimum_valid_snapshot_id,
        std::size_t max_body_bytes,
        bool inject_serializer_failure = false) -> Result<output_payload>;

    [[nodiscard]] static auto write_page(
        release_permit&& permit,
        const verified_request_context& ctx,
        const storage::patient_access_scope& rechecked_scope,
        const storage::scoped_page_result& page,
        const std::vector<std::string>& row_refs,
        uint64_t minimum_valid_snapshot_id,
        std::size_t max_body_bytes,
        bool inject_serializer_failure = false) -> Result<output_payload>;

    [[nodiscard]] static auto write_detail(
        release_permit&& permit,
        const verified_request_context& ctx,
        const storage::patient_access_scope& rechecked_scope,
        const storage::scoped_detail_result& detail,
        std::string_view patient_ref,
        uint64_t minimum_valid_snapshot_id,
        std::size_t max_body_bytes,
        bool inject_serializer_failure = false) -> Result<output_payload>;
};

/**
 * @brief Injectable transport/serializer faults for W08/W09 live recovery tests.
 */
enum class protected_transport_fault : uint8_t {
    none = 0,
    interrupt_before_approval = 1,
    interrupt_after_approval_before_first_byte = 2,
    serializer_failed_after_approval = 3,
    interrupt_after_first_bytes = 4,
    connection_lost_before_final_record = 5,
    interrupt_before_outcome_persistence = 6
};

/**
 * @brief Normalized HTTP response produced by `protected_patient_read_service`.
 */
struct protected_http_response {
    uint16_t status_code{503};
    std::string body;
    std::optional<std::string> release_ref;
    bool truncate_connection{false};
    bool drop_connection_without_response{false};
};

/**
 * @brief Narrow protected patient read service injected privately by `rest_server::impl`.
 *
 * Exposes only scoped read and pre-transfer-approved HTTP release methods over
 * `scoped_patient_storage` and `release_approval_store`, never granting
 * handlers access to `rest_server_context`, raw `index_database`, or raw
 * `patient_record` tables.
 */
class protected_patient_read_service {
public:
    /// Diagnostic observer invoked with each verified per-request context (V15)
    using context_observer = std::function<void(
        const verified_request_context&, const storage::patient_access_scope&)>;

    /// Test barrier invoked immediately before durable approval commit (V22)
    using approval_barrier_hook =
        std::function<void(const storage::release_approval_request&)>;

    /// Test hook invoked immediately after durable approval commit and before output (V24)
    using post_approval_hook =
        std::function<void(const release_permit&)>;

    protected_patient_read_service(
        protected_patient_read_config config,
        std::shared_ptr<storage::scoped_patient_storage> storage,
        std::shared_ptr<patient_disclosure_policy> policy,
        std::shared_ptr<storage::release_approval_store> approval_store,
        std::shared_ptr<std::atomic<bool>> emergency_stopped);

    /// Return whether emergency shutdown (`stop_protected_reads()`) is active
    [[nodiscard]] auto is_stopped() const noexcept -> bool;

    /// Return whether external HTTP disclosure is explicitly enabled and wired
    [[nodiscard]] auto is_external_disclosure_enabled() const noexcept -> bool;

    /// Access immutable protected read configuration
    [[nodiscard]] auto config() const noexcept
        -> const protected_patient_read_config& {
        return config_;
    }

    /// Execute scoped dashboard counts for a verified request context
    [[nodiscard]] auto read_counts(const verified_request_context& ctx) const
        -> Result<storage::scoped_counts_result>;

    /// Execute scoped paginated patient list for a verified request context
    [[nodiscard]] auto read_page(
        const verified_request_context& ctx,
        const storage::scoped_patient_query& query) const
        -> Result<storage::scoped_page_result>;

    /// Execute scoped patient detail lookup for a verified request context
    [[nodiscard]] auto read_detail(const verified_request_context& ctx,
                                   int64_t patient_pk) const
        -> Result<storage::scoped_detail_result>;

    /// Issue a session-bound `patient_ref` (used by list serialization and contract tests)
    [[nodiscard]] auto issue_patient_ref(
        const verified_request_context& ctx,
        int64_t patient_pk,
        int64_t override_expires_at_epoch_s = 0) -> std::string;

    /// Handle `GET /api/v2/capabilities` (does not create a patient release approval)
    [[nodiscard]] auto handle_capabilities(
        const verified_request_context& ctx,
        std::string_view raw_url,
        std::size_t header_bytes) -> protected_http_response;

    /// Handle `GET /api/v2/dashboard/counts` with pre-transfer approval and single-use permit
    [[nodiscard]] auto handle_counts(
        const verified_request_context& ctx,
        std::string_view raw_url,
        std::size_t header_bytes) -> protected_http_response;

    /// Handle `GET /api/v2/patients` with strict query parsing, pre-transfer approval, and permit
    [[nodiscard]] auto handle_list(
        const verified_request_context& ctx,
        std::string_view raw_url,
        std::size_t header_bytes) -> protected_http_response;

    /// Handle `GET /api/v2/patients/{patient_ref}` with session binding and uniform safe 404
    [[nodiscard]] auto handle_detail(
        const verified_request_context& ctx,
        std::string_view patient_ref,
        std::string_view raw_url,
        std::size_t header_bytes) -> protected_http_response;

    /// Expose underlying read-lock observation for V30 verification
    [[nodiscard]] auto has_active_storage_read_lock() const noexcept -> bool;

    /// Register an optional context observer for concurrent isolation testing
    void set_context_observer(context_observer observer);

    /// Register an optional pre-approval barrier hook for V22 ordering verification
    void set_approval_barrier_hook(approval_barrier_hook hook);

    /// Register an optional post-approval hook for V24 binding & revocation tests
    void set_post_approval_hook(post_approval_hook hook);

    /// Arm a deterministic transport/serializer fault (one-shot by default)
    void arm_transport_fault(protected_transport_fault fault,
                             bool one_shot = true) noexcept;

    /// Clear any armed transport/serializer fault
    void clear_transport_fault() noexcept;

    /// Notify registered observer with the current request's verified context
    void notify_observer(const verified_request_context& ctx,
                         const storage::patient_access_scope& scope) const;

    /// Issue a test-accessible permit directly from a verified approval receipt (V24 unit tests)
    [[nodiscard]] auto make_permit_for_test(
        const storage::release_approval_receipt& receipt,
        const storage::release_approval_request& req) const -> release_permit;

private:
    struct inflight_slot_guard {
        std::atomic<std::size_t>* active_reads{nullptr};
        std::atomic<std::size_t>* active_bytes{nullptr};
        std::size_t reserved_bytes{0};

        inflight_slot_guard() = default;
        inflight_slot_guard(std::atomic<std::size_t>* reads,
                            std::atomic<std::size_t>* bytes,
                            std::size_t reserved) noexcept
            : active_reads(reads),
              active_bytes(bytes),
              reserved_bytes(reserved) {}
        inflight_slot_guard(const inflight_slot_guard&) = delete;
        auto operator=(const inflight_slot_guard&)
            -> inflight_slot_guard& = delete;
        inflight_slot_guard(inflight_slot_guard&& other) noexcept
            : active_reads(other.active_reads),
              active_bytes(other.active_bytes),
              reserved_bytes(other.reserved_bytes) {
            other.active_reads = nullptr;
            other.active_bytes = nullptr;
            other.reserved_bytes = 0u;
        }
        auto operator=(inflight_slot_guard&& other) noexcept
            -> inflight_slot_guard& {
            if (this != &other) {
                release();
                active_reads = other.active_reads;
                active_bytes = other.active_bytes;
                reserved_bytes = other.reserved_bytes;
                other.active_reads = nullptr;
                other.active_bytes = nullptr;
                other.reserved_bytes = 0u;
            }
            return *this;
        }

        void release() noexcept;
        ~inflight_slot_guard();
    };

    [[nodiscard]] auto acquire_inflight_slot() const
        -> std::optional<inflight_slot_guard>;

    [[nodiscard]] auto consume_transport_fault() const noexcept
        -> protected_transport_fault;

    [[nodiscard]] auto validate_transport_bounds(
        std::string_view raw_url, std::size_t header_bytes) const
        -> std::optional<protected_http_response>;

    [[nodiscard]] auto recheck_and_resolve_scope(
        const verified_request_context& ctx) const
        -> Result<storage::patient_access_scope>;

    [[nodiscard]] auto next_attempt_sequence() const noexcept -> uint64_t;

    protected_patient_read_config config_;
    std::shared_ptr<storage::scoped_patient_storage> storage_;
    std::shared_ptr<patient_disclosure_policy> policy_;
    std::shared_ptr<storage::release_approval_store> approval_store_;
    std::shared_ptr<std::atomic<bool>> emergency_stopped_;
    session_patient_ref_registry ref_registry_;
    mutable std::atomic<std::size_t> active_reads_{0};
    mutable std::atomic<std::size_t> active_inflight_bytes_{0};
    mutable std::atomic<uint64_t> attempt_counter_{1};
    mutable std::atomic<uint8_t> armed_transport_fault_{0};
    mutable std::atomic<bool> transport_fault_one_shot_{true};
    mutable std::mutex observer_mutex_;
    context_observer observer_;
    approval_barrier_hook approval_barrier_;
    post_approval_hook post_approval_hook_;
};

}  // namespace kcenon::pacs::web
