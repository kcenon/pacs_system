// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_read.cpp
 * @brief Implementation of immutable verified request context and narrow read service
 */

#include "kcenon/pacs/web/protected_patient_read.h"

#include "kcenon/pacs/web/auth/oauth2_middleware.h"

#include <atomic>
#include <chrono>
#include <utility>

namespace kcenon::pacs::web {
namespace {

using kcenon::common::make_error;
using kcenon::common::ok;
using namespace kcenon::pacs::error_codes;

[[nodiscard]] auto current_epoch_seconds() noexcept -> int64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] auto is_safe_request_ref(std::string_view raw) noexcept -> bool {
    if (raw.empty() || raw.size() > 128) {
        return false;
    }
    for (char c : raw) {
        const bool ok_char =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok_char) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] auto resolve_claim_or_header(std::string_view claim_val,
                                           std::string_view header_val,
                                           std::string& out_value) -> bool {
    if (!claim_val.empty() && !header_val.empty() && claim_val != header_val) {
        return false;
    }
    if (!claim_val.empty()) {
        out_value = std::string(claim_val);
    } else {
        out_value = std::string(header_val);
    }
    return true;
}

}  // namespace

verified_request_context::verified_request_context(
    gate_passkey,
    std::string subject,
    std::string session_id,
    int64_t expires_at_epoch_s,
    std::string organization,
    std::string purpose,
    std::string recipient,
    std::string policy_revision,
    std::string request_ref,
    std::vector<std::string> scopes)
    : subject_(std::move(subject)),
      session_id_(std::move(session_id)),
      expires_at_epoch_s_(expires_at_epoch_s),
      organization_(std::move(organization)),
      purpose_(std::move(purpose)),
      recipient_(std::move(recipient)),
      policy_revision_(std::move(policy_revision)),
      request_ref_(std::move(request_ref)),
      scopes_(std::move(scopes)) {}

verified_request_verifier::verified_request_verifier(
    const protected_patient_read_config& config,
    std::shared_ptr<patient_disclosure_policy> policy,
    std::shared_ptr<std::atomic<bool>> emergency_stopped)
    : config_(config),
      policy_(std::move(policy)),
      emergency_stopped_(std::move(emergency_stopped)) {}

auto verified_request_verifier::sanitize_or_generate_request_ref(
    std::string_view raw_ref) -> std::string {
    if (is_safe_request_ref(raw_ref)) {
        return std::string(raw_ref);
    }
    static std::atomic<uint64_t> counter{1};
    const uint64_t id = counter.fetch_add(1, std::memory_order_relaxed);
    return "req-" + std::to_string(id);
}

auto verified_request_verifier::verify(
    const request_verification_input& input) const
    -> std::variant<verified_request_bundle, verification_failure> {
    if (emergency_stopped_ &&
        emergency_stopped_->load(std::memory_order_acquire)) {
        return verification_failure{
            503, "PROTECTED_READS_STOPPED",
            "Protected patient reads are halted by emergency stop"};
    }

    if (!input.authenticated_claims.has_value()) {
        return verification_failure{401, "UNAUTHORIZED",
                                    "Authentication required"};
    }

    const auto& claims = *input.authenticated_claims;
    if (claims.sub.empty()) {
        return verification_failure{401, "UNAUTHORIZED",
                                    "Missing verified subject claim"};
    }
    if (claims.jti.empty()) {
        return verification_failure{401, "UNAUTHORIZED",
                                    "Missing verified session identifier"};
    }
    if (claims.exp <= 0) {
        return verification_failure{
            401, "UNAUTHORIZED",
            "Token expiration claim (exp > 0) is required"};
    }

    const int64_t now_s =
        input.now_epoch_s > 0 ? input.now_epoch_s : current_epoch_seconds();
    if (now_s > claims.exp + static_cast<int64_t>(input.clock_skew_seconds)) {
        return verification_failure{401, "SESSION_EXPIRED",
                                    "Session token has expired"};
    }

    const std::vector<std::string> required_scopes{
        std::string(auth::rest_scopes::read),
        std::string(auth::rest_scopes::write),
        std::string(auth::rest_scopes::admin)};
    if (!auth::jwt_validator::has_any_scope(claims, required_scopes)) {
        return verification_failure{403, "FORBIDDEN",
                                    "Insufficient scope for protected read"};
    }

    if (!policy_) {
        return verification_failure{503, "POLICY_UNAVAILABLE",
                                    "Disclosure policy evaluator unavailable"};
    }

    if (policy_->is_session_revoked(claims.jti, claims.sub)) {
        return verification_failure{401, "SESSION_EXPIRED",
                                    "Session has been revoked"};
    }

    const std::string active_rev = policy_->active_policy_revision();
    if (active_rev.empty() || config_.required_policy_revision.empty() ||
        active_rev != config_.required_policy_revision) {
        return verification_failure{503, "POLICY_UNAVAILABLE",
                                    "Active disclosure policy revision mismatch"};
    }

    std::string requested_rev;
    if (!resolve_claim_or_header(claims.policy_revision,
                                 input.header_policy_revision, requested_rev)) {
        return verification_failure{
            503, "POLICY_UNAVAILABLE",
            "Conflicting policy revision in token and request header"};
    }
    if (!requested_rev.empty() && requested_rev != active_rev) {
        return verification_failure{
            503, "POLICY_UNAVAILABLE",
            "Requested policy revision does not match active policy"};
    }

    std::string resolved_org;
    if (!resolve_claim_or_header(claims.org, input.header_organization,
                                 resolved_org)) {
        return verification_failure{403, "FORBIDDEN",
                                    "Conflicting organization metadata"};
    }
    if (!config_.required_organization.empty() &&
        resolved_org != config_.required_organization) {
        return verification_failure{403, "FORBIDDEN",
                                    "Organization is not permitted"};
    }

    std::string resolved_purpose;
    if (!resolve_claim_or_header(claims.purpose, input.header_purpose,
                                 resolved_purpose)) {
        return verification_failure{403, "FORBIDDEN",
                                    "Conflicting purpose metadata"};
    }
    if (config_.required_purpose.empty() ||
        resolved_purpose != config_.required_purpose) {
        return verification_failure{403, "FORBIDDEN",
                                    "Disclosure purpose is not permitted"};
    }

    std::string resolved_recipient;
    if (!resolve_claim_or_header(claims.recipient, input.header_recipient,
                                 resolved_recipient)) {
        return verification_failure{403, "FORBIDDEN",
                                    "Conflicting recipient metadata"};
    }
    if (config_.required_recipient.empty() ||
        resolved_recipient != config_.required_recipient) {
        return verification_failure{403, "FORBIDDEN",
                                    "Disclosure recipient is not permitted"};
    }

    std::string req_ref =
        sanitize_or_generate_request_ref(input.header_request_ref);

    verified_request_context ctx(
        verified_request_context::gate_passkey{}, claims.sub, claims.jti,
        claims.exp, std::move(resolved_org), std::move(resolved_purpose),
        std::move(resolved_recipient), active_rev, std::move(req_ref),
        claims.scopes);

    auto scope_res = policy_->resolve_scope(ctx);
    if (scope_res.is_err()) {
        if (scope_res.error().code == phi_access_denied) {
            return verification_failure{403, "FORBIDDEN",
                                        "Operation not permitted by policy"};
        }
        return verification_failure{503, "POLICY_UNAVAILABLE",
                                    "Policy scope evaluation unavailable"};
    }

    auto scope = std::move(scope_res.value());
    if (!scope.policy_revision.empty() && scope.policy_revision != active_rev) {
        return verification_failure{503, "POLICY_UNAVAILABLE",
                                    "Resolved scope policy revision mismatch"};
    }

    return verified_request_bundle{std::move(ctx), std::move(scope)};
}

protected_patient_read_service::protected_patient_read_service(
    protected_patient_read_config config,
    std::shared_ptr<storage::scoped_patient_storage> storage,
    std::shared_ptr<patient_disclosure_policy> policy,
    std::shared_ptr<storage::release_approval_store> approval_store,
    std::shared_ptr<std::atomic<bool>> emergency_stopped)
    : config_(std::move(config)),
      storage_(std::move(storage)),
      policy_(std::move(policy)),
      approval_store_(std::move(approval_store)),
      emergency_stopped_(std::move(emergency_stopped)) {}

auto protected_patient_read_service::is_stopped() const noexcept -> bool {
    return emergency_stopped_ &&
           emergency_stopped_->load(std::memory_order_acquire);
}

auto protected_patient_read_service::is_external_disclosure_enabled()
    const noexcept -> bool {
    return config_.enabled && config_.allow_external_disclosure && storage_ &&
           policy_ && approval_store_ && !is_stopped();
}

void protected_patient_read_service::set_context_observer(
    context_observer observer) {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    observer_ = std::move(observer);
}

void protected_patient_read_service::notify_observer(
    const verified_request_context& ctx,
    const storage::patient_access_scope& scope) const {
    context_observer copy;
    {
        std::lock_guard<std::mutex> lock(observer_mutex_);
        copy = observer_;
    }
    if (copy) {
        copy(ctx, scope);
    }
}

auto protected_patient_read_service::recheck_and_resolve_scope(
    const verified_request_context& ctx) const
    -> Result<storage::patient_access_scope> {
    if (is_stopped()) {
        return make_error<storage::patient_access_scope>(
            phi_protected_reads_stopped,
            "Protected patient reads are stopped", "web");
    }
    if (!storage_) {
        return make_error<storage::patient_access_scope>(
            database_connection_error, "Scoped patient storage not configured",
            "web");
    }
    if (!policy_) {
        return make_error<storage::patient_access_scope>(
            phi_policy_unavailable, "Disclosure policy evaluator unavailable",
            "web");
    }
    if (ctx.expires_at_epoch_s() <= 0 ||
        current_epoch_seconds() > ctx.expires_at_epoch_s()) {
        return make_error<storage::patient_access_scope>(
            phi_unauthorized, "Verified request context expired", "web");
    }
    if (policy_->is_session_revoked(ctx.session_id(), ctx.subject())) {
        return make_error<storage::patient_access_scope>(
            phi_unauthorized, "Session revoked before read", "web");
    }
    const std::string active_rev = policy_->active_policy_revision();
    if (active_rev.empty() || active_rev != ctx.policy_revision()) {
        return make_error<storage::patient_access_scope>(
            phi_policy_unavailable, "Policy revision changed during request",
            "web");
    }

    auto scope_res = policy_->resolve_scope(ctx);
    if (scope_res.is_err()) {
        return scope_res;
    }
    if (!scope_res.value().policy_revision.empty() &&
        scope_res.value().policy_revision != active_rev) {
        return make_error<storage::patient_access_scope>(
            phi_policy_unavailable, "Scope policy revision mismatch", "web");
    }
    return scope_res;
}

auto protected_patient_read_service::read_counts(
    const verified_request_context& ctx) const
    -> Result<storage::scoped_counts_result> {
    auto scope_res = recheck_and_resolve_scope(ctx);
    if (scope_res.is_err()) {
        return make_error<storage::scoped_counts_result>(
            scope_res.error().code, scope_res.error().message,
            scope_res.error().module);
    }
    notify_observer(ctx, scope_res.value());
    return storage_->query_counts(scope_res.value());
}

auto protected_patient_read_service::read_page(
    const verified_request_context& ctx,
    const storage::scoped_patient_query& query) const
    -> Result<storage::scoped_page_result> {
    auto scope_res = recheck_and_resolve_scope(ctx);
    if (scope_res.is_err()) {
        return make_error<storage::scoped_page_result>(
            scope_res.error().code, scope_res.error().message,
            scope_res.error().module);
    }
    notify_observer(ctx, scope_res.value());
    return storage_->query_page(scope_res.value(), query);
}

auto protected_patient_read_service::read_detail(
    const verified_request_context& ctx, int64_t patient_pk) const
    -> Result<storage::scoped_detail_result> {
    auto scope_res = recheck_and_resolve_scope(ctx);
    if (scope_res.is_err()) {
        return make_error<storage::scoped_detail_result>(
            scope_res.error().code, scope_res.error().message,
            scope_res.error().module);
    }
    notify_observer(ctx, scope_res.value());
    return storage_->query_detail_by_pk(scope_res.value(), patient_pk);
}

}  // namespace kcenon::pacs::web
