// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_read.h
 * @brief Immutable verified request context, policy evaluator, and narrow read service
 *
 * Implements W05 per-request authority binding: `rest_gate` validates tokens,
 * mandatory `exp > 0`, revocation, organization, purpose, recipient, and policy
 * revision to produce an immutable `verified_request_context` without retaining
 * the raw bearer token. Protected handlers receive only the narrow
 * `protected_patient_read_service` injected via `rest_server::impl`.
 *
 * @see kcenon/pacs_system#1391 (PHI W05)
 */

#pragma once

#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/storage/release_approval_store.h>
#include <kcenon/pacs/storage/scoped_patient_storage.h>
#include <kcenon/pacs/web/auth/jwt_validator.h>
#include <kcenon/pacs/web/rest_config.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace kcenon::pacs::web {

class verified_request_verifier;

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
 * @brief Narrow protected patient read service injected privately by `rest_server::impl`.
 *
 * Exposes only scoped read methods over `scoped_patient_storage` and never
 * grants handlers access to `rest_server_context`, raw `index_database`, or
 * raw `patient_record` tables.
 */
class protected_patient_read_service {
public:
    /// Diagnostic observer invoked with each verified per-request context (V15)
    using context_observer = std::function<void(
        const verified_request_context&, const storage::patient_access_scope&)>;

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

    /// Register an optional context observer for concurrent isolation testing
    void set_context_observer(context_observer observer);

    /// Notify registered observer with the current request's verified context
    void notify_observer(const verified_request_context& ctx,
                         const storage::patient_access_scope& scope) const;

private:
    [[nodiscard]] auto recheck_and_resolve_scope(
        const verified_request_context& ctx) const
        -> Result<storage::patient_access_scope>;

    protected_patient_read_config config_;
    std::shared_ptr<storage::scoped_patient_storage> storage_;
    std::shared_ptr<patient_disclosure_policy> policy_;
    std::shared_ptr<storage::release_approval_store> approval_store_;
    std::shared_ptr<std::atomic<bool>> emergency_stopped_;
    mutable std::mutex observer_mutex_;
    context_observer observer_;
};

}  // namespace kcenon::pacs::web
