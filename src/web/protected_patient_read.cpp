// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_read.cpp
 * @brief Implementation of verified request context, single-use permit, and Baseline B read service
 */

#include "kcenon/pacs/web/protected_patient_read.h"

#include "phi_patient_model.h"

#include "kcenon/pacs/web/auth/oauth2_middleware.h"
#include "kcenon/pacs/web/rest_types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <random>
#include <set>
#include <sstream>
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

// Self-contained RFC 6234 SHA-256 + HMAC-SHA256 for session-bound patient_ref tokens
// (portable even when built without OpenSSL).
struct sha256_state {
    static constexpr std::array<uint32_t, 64> kK = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
        0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
        0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
        0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
        0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
        0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
        0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
        0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

    static constexpr auto rotr(uint32_t x, uint32_t n) noexcept -> uint32_t {
        return (x >> n) | (x << (32u - n));
    }

    static auto digest(const uint8_t* data, std::size_t len)
        -> std::array<uint8_t, 32> {
        std::array<uint32_t, 8> h = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                                     0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                                     0x1f83d9abu, 0x5be0cd19u};

        const uint64_t bit_len = static_cast<uint64_t>(len) * 8u;
        const std::size_t padded_len = ((len + 9u + 63u) / 64u) * 64u;
        std::vector<uint8_t> buf(padded_len, 0u);
        if (len > 0) {
            std::memcpy(buf.data(), data, len);
        }
        buf[len] = 0x80u;
        for (int i = 0; i < 8; ++i) {
            buf[padded_len - 1u - static_cast<std::size_t>(i)] =
                static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu);
        }

        for (std::size_t chunk = 0; chunk < padded_len; chunk += 64u) {
            std::array<uint32_t, 64> w{};
            for (std::size_t i = 0; i < 16u; ++i) {
                const std::size_t off = chunk + i * 4u;
                w[i] = (static_cast<uint32_t>(buf[off]) << 24u) |
                       (static_cast<uint32_t>(buf[off + 1u]) << 16u) |
                       (static_cast<uint32_t>(buf[off + 2u]) << 8u) |
                       static_cast<uint32_t>(buf[off + 3u]);
            }
            for (std::size_t i = 16u; i < 64u; ++i) {
                const uint32_t s0 =
                    rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
                const uint32_t s1 =
                    rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
                w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
            }

            uint32_t a = h[0];
            uint32_t b = h[1];
            uint32_t c = h[2];
            uint32_t d = h[3];
            uint32_t e = h[4];
            uint32_t f = h[5];
            uint32_t g = h[6];
            uint32_t hh = h[7];

            for (std::size_t i = 0; i < 64u; ++i) {
                const uint32_t s1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
                const uint32_t ch = (e & f) ^ ((~e) & g);
                const uint32_t temp1 = hh + s1 + ch + kK[i] + w[i];
                const uint32_t s0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
                const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                const uint32_t temp2 = s0 + maj;

                hh = g;
                g = f;
                f = e;
                e = d + temp1;
                d = c;
                c = b;
                b = a;
                a = temp1 + temp2;
            }

            h[0] += a;
            h[1] += b;
            h[2] += c;
            h[3] += d;
            h[4] += e;
            h[5] += f;
            h[6] += g;
            h[7] += hh;
        }

        std::array<uint8_t, 32> out{};
        for (std::size_t i = 0; i < 8u; ++i) {
            out[i * 4u] = static_cast<uint8_t>((h[i] >> 24u) & 0xFFu);
            out[i * 4u + 1u] = static_cast<uint8_t>((h[i] >> 16u) & 0xFFu);
            out[i * 4u + 2u] = static_cast<uint8_t>((h[i] >> 8u) & 0xFFu);
            out[i * 4u + 3u] = static_cast<uint8_t>(h[i] & 0xFFu);
        }
        return out;
    }

    static auto hmac(const std::array<uint8_t, 32>& key, std::string_view msg)
        -> std::array<uint8_t, 32> {
        std::array<uint8_t, 64> ipad{};
        std::array<uint8_t, 64> opad{};
        ipad.fill(0x36u);
        opad.fill(0x5cu);
        for (std::size_t i = 0; i < key.size(); ++i) {
            ipad[i] ^= key[i];
            opad[i] ^= key[i];
        }

        std::vector<uint8_t> inner;
        inner.reserve(64u + msg.size());
        inner.insert(inner.end(), ipad.begin(), ipad.end());
        inner.insert(inner.end(),
                     reinterpret_cast<const uint8_t*>(msg.data()),
                     reinterpret_cast<const uint8_t*>(msg.data()) + msg.size());
        const auto inner_hash = digest(inner.data(), inner.size());

        std::array<uint8_t, 96> outer{};
        std::memcpy(outer.data(), opad.data(), 64u);
        std::memcpy(outer.data() + 64u, inner_hash.data(), 32u);
        return digest(outer.data(), outer.size());
    }
};

[[nodiscard]] auto hex_encode(const uint8_t* bytes, std::size_t len)
    -> std::string {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2u);
    for (std::size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(bytes[i] >> 4u) & 0x0Fu]);
        out.push_back(kHex[bytes[i] & 0x0Fu]);
    }
    return out;
}

[[nodiscard]] auto strict_json_escape(std::string_view s) -> std::string {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() + 8u);
    for (unsigned char c : s) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20u) {
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4u) & 0x0Fu]);
                    out.push_back(kHex[c & 0x0Fu]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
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

[[nodiscard]] auto hex_nibble(char c) noexcept -> int {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

[[nodiscard]] auto strict_url_decode(std::string_view raw)
    -> std::optional<std::string> {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '+') {
            out.push_back(' ');
        } else if (c == '%') {
            if (i + 2u >= raw.size()) {
                return std::nullopt;
            }
            const int hi = hex_nibble(raw[i + 1u]);
            const int lo = hex_nibble(raw[i + 2u]);
            if (hi < 0 || lo < 0) {
                return std::nullopt;
            }
            const char decoded = static_cast<char>((hi << 4) | lo);
            if (decoded == '\0') {
                return std::nullopt;
            }
            out.push_back(decoded);
            i += 2u;
        } else if (c == '\0') {
            return std::nullopt;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

[[nodiscard]] auto extract_query_string(std::string_view raw_url) noexcept
    -> std::string_view {
    const auto qpos = raw_url.find('?');
    if (qpos == std::string_view::npos) {
        return {};
    }
    std::string_view qs = raw_url.substr(qpos + 1u);
    const auto fpos = qs.find('#');
    if (fpos != std::string_view::npos) {
        qs = qs.substr(0, fpos);
    }
    return qs;
}

[[nodiscard]] auto make_uniform_not_found() -> protected_http_response {
    return protected_http_response{
        404,
        make_error_json("NOT_FOUND", "Requested resource not found"),
        std::nullopt,
        false,
        false};
}

[[nodiscard]] auto make_error_response(uint16_t status,
                                       std::string_view code,
                                       std::string_view message)
    -> protected_http_response {
    return protected_http_response{
        status, make_error_json(code, message), std::nullopt, false, false};
}

[[nodiscard]] auto map_scope_error_to_http(const kcenon::common::error_info& err)
    -> protected_http_response {
    switch (err.code) {
        case phi_invalid_parameter:
            return make_error_response(400, "INVALID_PARAMETER",
                                       "Invalid query parameter");
        case phi_unauthorized:
            return make_error_response(401, "SESSION_EXPIRED",
                                       "Verified session is no longer valid");
        case phi_access_denied:
            return make_error_response(403, "FORBIDDEN",
                                       "Operation not permitted by policy");
        case phi_not_found:
            return make_uniform_not_found();
        case phi_protected_reads_stopped:
            return make_error_response(
                503, "PROTECTED_READS_STOPPED",
                "Protected patient reads are halted by emergency stop");
        case phi_policy_unavailable:
            return make_error_response(503, "POLICY_UNAVAILABLE",
                                       "Disclosure policy unavailable");
        case phi_approval_unconfirmed:
            return make_error_response(
                503, "APPROVAL_UNCONFIRMED",
                "Release approval confirmation status is unknown");
        case phi_approval_unavailable:
            return make_error_response(503, "APPROVAL_UNAVAILABLE",
                                       "Release approval store unavailable");
        case phi_disclosure_disabled:
            return make_error_response(
                503, "DISCLOSURE_DISABLED",
                "External protected patient disclosure is disabled");
        default:
            return make_error_response(503, "SERVICE_UNAVAILABLE",
                                       "Protected patient read unavailable");
    }
}

[[nodiscard]] auto is_patient_visible_in_scope(
    const storage::patient_access_scope& scope,
    const storage::scoped_patient_row& row) noexcept -> bool {
    if (scope.allow_all_patients) {
        return true;
    }
    if (std::find(scope.allowed_patient_pks.begin(),
                  scope.allowed_patient_pks.end(),
                  row.internal_patient_pk) != scope.allowed_patient_pks.end()) {
        return true;
    }
    if (row.patient_id.has_value() &&
        std::find(scope.allowed_patient_ids.begin(),
                  scope.allowed_patient_ids.end(),
                  *row.patient_id) != scope.allowed_patient_ids.end()) {
        return true;
    }
    return false;
}

void serialize_patient_object(std::ostringstream& oss,
                              std::string_view patient_ref,
                              const storage::scoped_patient_row& row,
                              storage::patient_field_mask allowed_fields) {
    oss << "{\"patient_ref\":\"" << strict_json_escape(patient_ref) << '"';
    if (storage::has_field(allowed_fields, storage::patient_field::patient_id) &&
        row.patient_id.has_value()) {
        oss << ",\"patient_id\":\"" << strict_json_escape(*row.patient_id)
            << '"';
    }
    if (storage::has_field(allowed_fields,
                           storage::patient_field::patient_name) &&
        row.patient_name.has_value()) {
        oss << ",\"patient_name\":\"" << strict_json_escape(*row.patient_name)
            << '"';
    }
    if (storage::has_field(allowed_fields, storage::patient_field::birth_date) &&
        row.birth_date.has_value()) {
        oss << ",\"birth_date\":\"" << strict_json_escape(*row.birth_date)
            << '"';
    }
    if (storage::has_field(allowed_fields, storage::patient_field::sex) &&
        row.sex.has_value()) {
        oss << ",\"sex\":\"" << strict_json_escape(*row.sex) << '"';
    }
    oss << '}';
}

[[nodiscard]] auto parse_strict_list_query(
    std::string_view raw_url, storage::scoped_patient_query& out_query)
    -> std::optional<protected_http_response> {
    const std::string_view qs = extract_query_string(raw_url);
    if (qs.empty()) {
        return std::nullopt;
    }

    std::set<std::string> seen_keys;
    std::size_t pos = 0;
    while (pos <= qs.size()) {
        const std::size_t amp = qs.find('&', pos);
        const std::string_view pair =
            amp == std::string_view::npos ? qs.substr(pos)
                                          : qs.substr(pos, amp - pos);
        if (pair.empty()) {
            return make_error_response(400, "INVALID_PARAMETER",
                                       "Malformed empty query segment");
        }
        const std::size_t eq = pair.find('=');
        if (eq == std::string_view::npos || eq == 0u) {
            return make_error_response(400, "INVALID_PARAMETER",
                                       "Malformed query parameter");
        }
        const auto key_opt = strict_url_decode(pair.substr(0, eq));
        const auto val_opt = strict_url_decode(pair.substr(eq + 1u));
        if (!key_opt.has_value() || !val_opt.has_value() || key_opt->empty()) {
            return make_error_response(400, "INVALID_PARAMETER",
                                       "Malformed percent-encoding in query");
        }
        const std::string& key = *key_opt;
        const std::string& val = *val_opt;

        if (!seen_keys.insert(key).second) {
            return make_error_response(400, "INVALID_PARAMETER",
                                       "Duplicate query parameter");
        }

        if (key == "limit") {
            auto parsed = storage::parse_scoped_limit(val);
            if (parsed.is_err()) {
                return make_error_response(400, "INVALID_PARAMETER",
                                           "Invalid limit parameter");
            }
            out_query.limit = parsed.value();
        } else if (key == "offset") {
            auto parsed = storage::parse_scoped_offset(val);
            if (parsed.is_err()) {
                return make_error_response(400, "INVALID_PARAMETER",
                                           "Invalid offset parameter");
            }
            out_query.offset = parsed.value();
        } else if (key == "sort_by") {
            auto parsed = storage::parse_patient_sort_order(val);
            if (parsed.is_err()) {
                return make_error_response(400, "INVALID_PARAMETER",
                                           "Invalid sort_by parameter");
            }
            out_query.sort_by = parsed.value();
        } else if (key == "patient_id") {
            if (!val.empty()) {
                out_query.patient_id = val;
            }
        } else if (key == "patient_name") {
            if (!val.empty()) {
                out_query.patient_name = val;
            }
        } else if (key == "birth_date") {
            if (!val.empty()) {
                out_query.birth_date = val;
            }
        } else if (key == "birth_date_from") {
            if (!val.empty()) {
                out_query.birth_date_from = val;
            }
        } else if (key == "birth_date_to") {
            if (!val.empty()) {
                out_query.birth_date_to = val;
            }
        } else if (key == "sex") {
            if (!val.empty()) {
                out_query.sex = val;
            }
        } else {
            return make_error_response(400, "INVALID_PARAMETER",
                                       "Unsupported query parameter");
        }

        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1u;
    }

    return std::nullopt;
}

[[nodiscard]] auto build_check_approval_request(
    const release_permit& permit,
    const verified_request_context& ctx,
    uint64_t snapshot_id,
    std::vector<storage::release_scope_target> targets)
    -> storage::release_approval_request {
    storage::release_approval_request req;
    req.event_key = std::string(permit.event_key());
    req.operation_ref = std::string(permit.operation_ref());
    req.attempt_id = std::string(permit.attempt_id());
    req.subject = std::string(ctx.subject());
    req.session_id = std::string(ctx.session_id());
    req.recipient = std::string(ctx.recipient());
    req.purpose = std::string(ctx.purpose());
    req.policy_revision = std::string(ctx.policy_revision());
    req.operation = permit.operation();
    req.snapshot_id = snapshot_id;
    req.expires_at_epoch_s = permit.expires_at_epoch_s();
    req.targets = std::move(targets);
    return req;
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

// ============================================================================
// session_patient_ref_registry
// ============================================================================

session_patient_ref_registry::session_patient_ref_registry(
    std::size_t max_entries)
    : max_entries_(max_entries > 0 ? max_entries : 65536u) {
    std::random_device rd;
    for (std::size_t i = 0; i < secret_.size(); i += 4u) {
        const uint32_t v = rd();
        secret_[i] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
        secret_[i + 1u] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
        secret_[i + 2u] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
        secret_[i + 3u] = static_cast<uint8_t>(v & 0xFFu);
    }
}

void session_patient_ref_registry::evict_expired_locked(int64_t now_epoch_s) {
    for (auto it = token_to_entry_.begin(); it != token_to_entry_.end();) {
        if (now_epoch_s > it->second.expires_at_epoch_s) {
            const std::string binding =
                it->second.session_id + "|" + it->second.subject + "|" +
                it->second.policy_revision + "|" +
                std::to_string(it->second.patient_pk) + "|" +
                std::to_string(it->second.expires_at_epoch_s);
            binding_to_token_.erase(binding);
            it = token_to_entry_.erase(it);
        } else {
            ++it;
        }
    }
}

auto session_patient_ref_registry::make_token_locked(
    std::string_view session_id,
    std::string_view subject,
    std::string_view policy_revision,
    int64_t patient_pk,
    int64_t expires_at_epoch_s) const -> std::string {
    const std::string payload =
        std::string(session_id) + "|" + std::string(subject) + "|" +
        std::string(policy_revision) + "|" + std::to_string(patient_pk) + "|" +
        std::to_string(expires_at_epoch_s);
    const auto mac = sha256_state::hmac(secret_, payload);
    return "pref_" + hex_encode(mac.data(), 16u);
}

auto session_patient_ref_registry::issue(
    const verified_request_context& ctx,
    int64_t patient_pk,
    int64_t override_expires_at_epoch_s) -> std::string {
    const int64_t exp_s = override_expires_at_epoch_s != 0
                              ? override_expires_at_epoch_s
                              : ctx.expires_at_epoch_s();
    const std::string binding =
        std::string(ctx.session_id()) + "|" + std::string(ctx.subject()) + "|" +
        std::string(ctx.policy_revision()) + "|" + std::to_string(patient_pk) +
        "|" + std::to_string(exp_s);

    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = binding_to_token_.find(binding);
        it != binding_to_token_.end()) {
        return it->second;
    }

    if (token_to_entry_.size() >= max_entries_) {
        evict_expired_locked(current_epoch_seconds());
    }
    if (token_to_entry_.size() >= max_entries_ && !token_to_entry_.empty()) {
        auto victim = token_to_entry_.begin();
        const std::string vbind =
            victim->second.session_id + "|" + victim->second.subject + "|" +
            victim->second.policy_revision + "|" +
            std::to_string(victim->second.patient_pk) + "|" +
            std::to_string(victim->second.expires_at_epoch_s);
        binding_to_token_.erase(vbind);
        token_to_entry_.erase(victim);
    }

    std::string token = make_token_locked(
        ctx.session_id(), ctx.subject(), ctx.policy_revision(), patient_pk,
        exp_s);
    entry e;
    e.session_id = std::string(ctx.session_id());
    e.subject = std::string(ctx.subject());
    e.policy_revision = std::string(ctx.policy_revision());
    e.patient_pk = patient_pk;
    e.expires_at_epoch_s = exp_s;
    binding_to_token_.emplace(binding, token);
    token_to_entry_.emplace(token, std::move(e));
    return token;
}

auto session_patient_ref_registry::resolve(
    const verified_request_context& ctx,
    std::string_view patient_ref,
    int64_t now_epoch_s) const -> std::optional<int64_t> {
    if (patient_ref.empty() || patient_ref.size() > 128u ||
        patient_ref.substr(0, 5) != "pref_") {
        return std::nullopt;
    }
    const int64_t now_s =
        now_epoch_s > 0 ? now_epoch_s : current_epoch_seconds();

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = token_to_entry_.find(std::string(patient_ref));
    if (it == token_to_entry_.end()) {
        return std::nullopt;
    }
    const auto& e = it->second;
    if (e.session_id != ctx.session_id() || e.subject != ctx.subject() ||
        e.policy_revision != ctx.policy_revision()) {
        return std::nullopt;
    }
    if (now_s > e.expires_at_epoch_s) {
        return std::nullopt;
    }
    return e.patient_pk;
}

void session_patient_ref_registry::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    token_to_entry_.clear();
    binding_to_token_.clear();
}

// ============================================================================
// release_permit
// ============================================================================

release_permit::release_permit(
    permit_passkey,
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
    int64_t expires_at_epoch_s)
    : release_ref_(std::move(release_ref)),
      event_key_(std::move(event_key)),
      operation_ref_(std::move(operation_ref)),
      attempt_id_(std::move(attempt_id)),
      subject_(std::move(subject)),
      session_id_(std::move(session_id)),
      recipient_(std::move(recipient)),
      purpose_(std::move(purpose)),
      policy_revision_(std::move(policy_revision)),
      operation_(operation),
      snapshot_id_(snapshot_id),
      approved_targets_(std::move(approved_targets)),
      scope_digest_(std::move(scope_digest)),
      expires_at_epoch_s_(expires_at_epoch_s),
      consumed_(false) {}

release_permit::release_permit(release_permit&& other) noexcept
    : release_ref_(std::move(other.release_ref_)),
      event_key_(std::move(other.event_key_)),
      operation_ref_(std::move(other.operation_ref_)),
      attempt_id_(std::move(other.attempt_id_)),
      subject_(std::move(other.subject_)),
      session_id_(std::move(other.session_id_)),
      recipient_(std::move(other.recipient_)),
      purpose_(std::move(other.purpose_)),
      policy_revision_(std::move(other.policy_revision_)),
      operation_(other.operation_),
      snapshot_id_(other.snapshot_id_),
      approved_targets_(std::move(other.approved_targets_)),
      scope_digest_(std::move(other.scope_digest_)),
      expires_at_epoch_s_(other.expires_at_epoch_s_),
      consumed_(other.consumed_) {
    other.consumed_ = true;
}

auto release_permit::operator=(release_permit&& other) noexcept
    -> release_permit& {
    if (this != &other) {
        release_ref_ = std::move(other.release_ref_);
        event_key_ = std::move(other.event_key_);
        operation_ref_ = std::move(other.operation_ref_);
        attempt_id_ = std::move(other.attempt_id_);
        subject_ = std::move(other.subject_);
        session_id_ = std::move(other.session_id_);
        recipient_ = std::move(other.recipient_);
        purpose_ = std::move(other.purpose_);
        policy_revision_ = std::move(other.policy_revision_);
        operation_ = other.operation_;
        snapshot_id_ = other.snapshot_id_;
        approved_targets_ = std::move(other.approved_targets_);
        scope_digest_ = std::move(other.scope_digest_);
        expires_at_epoch_s_ = other.expires_at_epoch_s_;
        consumed_ = other.consumed_;
        other.consumed_ = true;
    }
    return *this;
}

auto release_permit::consume(writer_passkey) noexcept -> bool {
    if (consumed_ || release_ref_.empty()) {
        return false;
    }
    consumed_ = true;
    return true;
}

// ============================================================================
// restricted_release_writer
// ============================================================================

auto restricted_release_writer::write_counts(
    release_permit&& permit,
    const verified_request_context& ctx,
    const storage::patient_access_scope& rechecked_scope,
    const storage::scoped_counts_result& counts,
    uint64_t minimum_valid_snapshot_id,
    std::size_t max_body_bytes,
    bool inject_serializer_failure) -> Result<output_payload> {
    if (!permit.consume(release_permit::writer_passkey{})) {
        return make_error<output_payload>(
            phi_conflict, "Release permit already consumed or invalid", "web");
    }
    if (permit.operation() != storage::release_operation_kind::counts ||
        !rechecked_scope.allow_counts) {
        return make_error<output_payload>(
            phi_access_denied, "Counts disclosure no longer permitted", "web");
    }
    if (permit.recipient() != ctx.recipient() ||
        permit.subject() != ctx.subject() ||
        permit.session_id() != ctx.session_id() ||
        permit.policy_revision() != ctx.policy_revision()) {
        return make_error<output_payload>(
            phi_access_denied, "Permit authority binding mismatch", "web");
    }
    if (current_epoch_seconds() > permit.expires_at_epoch_s()) {
        return make_error<output_payload>(
            phi_unauthorized, "Release permit expired before output", "web");
    }
    if (counts.snapshot_id != permit.snapshot_id() ||
        counts.snapshot_id < minimum_valid_snapshot_id) {
        return make_error<output_payload>(
            phi_policy_unavailable, "Stale snapshot rejected before output",
            "web");
    }

    storage::release_scope_target t;
    t.kind = storage::release_target_kind::aggregate_counts;
    t.patient_count = counts.total_patients;
    t.study_count = counts.total_studies;
    t.field_mask = "total_patients,total_studies";
    const auto check_req = build_check_approval_request(
        permit, ctx, counts.snapshot_id, {std::move(t)});
    if (storage::release_approval_store::compute_scope_digest(check_req) !=
        permit.scope_digest()) {
        return make_error<output_payload>(
            phi_conflict, "Approved scope digest mismatch for counts output",
            "web");
    }

    if (inject_serializer_failure) {
        return make_error<output_payload>(
            internal_error, "Serializer failure after durable approval", "web");
    }

    std::ostringstream oss;
    oss << "{\"total_patients\":" << counts.total_patients
        << ",\"total_studies\":" << counts.total_studies << '}';
    std::string body = oss.str();
    if (body.size() > max_body_bytes) {
        return make_error<output_payload>(
            internal_error, "Serialized response exceeds maximum payload size",
            "web");
    }

    return ok(output_payload{std::move(body),
                             std::string(permit.release_ref())});
}

auto restricted_release_writer::write_page(
    release_permit&& permit,
    const verified_request_context& ctx,
    const storage::patient_access_scope& rechecked_scope,
    const storage::scoped_page_result& page,
    const std::vector<std::string>& row_refs,
    uint64_t minimum_valid_snapshot_id,
    std::size_t max_body_bytes,
    bool inject_serializer_failure) -> Result<output_payload> {
    if (!permit.consume(release_permit::writer_passkey{})) {
        return make_error<output_payload>(
            phi_conflict, "Release permit already consumed or invalid", "web");
    }
    if (permit.operation() != storage::release_operation_kind::list ||
        !rechecked_scope.allow_list) {
        return make_error<output_payload>(
            phi_access_denied, "Patient list disclosure no longer permitted",
            "web");
    }
    if (permit.recipient() != ctx.recipient() ||
        permit.subject() != ctx.subject() ||
        permit.session_id() != ctx.session_id() ||
        permit.policy_revision() != ctx.policy_revision()) {
        return make_error<output_payload>(
            phi_access_denied, "Permit authority binding mismatch", "web");
    }
    if (current_epoch_seconds() > permit.expires_at_epoch_s()) {
        return make_error<output_payload>(
            phi_unauthorized, "Release permit expired before output", "web");
    }
    if (page.snapshot_id != permit.snapshot_id() ||
        page.snapshot_id < minimum_valid_snapshot_id) {
        return make_error<output_payload>(
            phi_policy_unavailable, "Stale snapshot rejected before output",
            "web");
    }
    if (row_refs.size() != page.rows.size()) {
        return make_error<output_payload>(
            internal_error, "Session patient_ref count mismatch", "web");
    }

    const std::string field_mask =
        storage::canonical_field_mask_string(rechecked_scope.list_fields, true);
    std::vector<storage::release_scope_target> targets;
    if (page.rows.empty()) {
        storage::release_scope_target empty_t;
        empty_t.kind = storage::release_target_kind::empty_page;
        empty_t.patient_count = page.total_matching;
        empty_t.field_mask = field_mask;
        targets.push_back(std::move(empty_t));
    } else {
        targets.reserve(page.rows.size());
        for (const auto& row : page.rows) {
            if (!is_patient_visible_in_scope(rechecked_scope, row)) {
                return make_error<output_payload>(
                    phi_access_denied,
                    "Row visibility revoked before output", "web");
            }
            storage::release_scope_target t;
            t.kind = storage::release_target_kind::patient_row;
            t.patient_pk = row.internal_patient_pk;
            t.field_mask = field_mask;
            targets.push_back(std::move(t));
        }
    }

    const auto check_req = build_check_approval_request(
        permit, ctx, page.snapshot_id, std::move(targets));
    if (storage::release_approval_store::compute_scope_digest(check_req) !=
        permit.scope_digest()) {
        return make_error<output_payload>(
            phi_conflict, "Approved scope digest mismatch for page output",
            "web");
    }

    if (inject_serializer_failure) {
        return make_error<output_payload>(
            internal_error, "Serializer failure after durable approval", "web");
    }

    std::ostringstream oss;
    oss << "{\"data\":[";
    for (std::size_t i = 0; i < page.rows.size(); ++i) {
        if (i > 0u) {
            oss << ',';
        }
        serialize_patient_object(oss, row_refs[i], page.rows[i],
                                 rechecked_scope.list_fields);
    }
    oss << "],\"pagination\":{\"count\":" << page.rows.size()
        << ",\"total\":" << page.total_matching << "}}";
    std::string body = oss.str();
    if (body.size() > max_body_bytes) {
        return make_error<output_payload>(
            internal_error, "Serialized response exceeds maximum payload size",
            "web");
    }

    return ok(output_payload{std::move(body),
                             std::string(permit.release_ref())});
}

auto restricted_release_writer::write_detail(
    release_permit&& permit,
    const verified_request_context& ctx,
    const storage::patient_access_scope& rechecked_scope,
    const storage::scoped_detail_result& detail,
    std::string_view patient_ref,
    uint64_t minimum_valid_snapshot_id,
    std::size_t max_body_bytes,
    bool inject_serializer_failure) -> Result<output_payload> {
    if (!permit.consume(release_permit::writer_passkey{})) {
        return make_error<output_payload>(
            phi_conflict, "Release permit already consumed or invalid", "web");
    }
    if (permit.operation() != storage::release_operation_kind::detail ||
        !rechecked_scope.allow_detail) {
        return make_error<output_payload>(
            phi_access_denied, "Patient detail disclosure no longer permitted",
            "web");
    }
    if (!detail.row.has_value()) {
        return make_error<output_payload>(
            phi_not_found, "Detail row unavailable before output", "web");
    }
    if (permit.recipient() != ctx.recipient() ||
        permit.subject() != ctx.subject() ||
        permit.session_id() != ctx.session_id() ||
        permit.policy_revision() != ctx.policy_revision()) {
        return make_error<output_payload>(
            phi_access_denied, "Permit authority binding mismatch", "web");
    }
    if (current_epoch_seconds() > permit.expires_at_epoch_s()) {
        return make_error<output_payload>(
            phi_unauthorized, "Release permit expired before output", "web");
    }
    if (detail.snapshot_id != permit.snapshot_id() ||
        detail.snapshot_id < minimum_valid_snapshot_id) {
        return make_error<output_payload>(
            phi_policy_unavailable, "Stale snapshot rejected before output",
            "web");
    }
    if (!is_patient_visible_in_scope(rechecked_scope, *detail.row)) {
        return make_error<output_payload>(
            phi_access_denied, "Target patient access revoked before output",
            "web");
    }

    storage::release_scope_target t;
    t.kind = storage::release_target_kind::patient_row;
    t.patient_pk = detail.row->internal_patient_pk;
    t.field_mask = storage::canonical_field_mask_string(
        rechecked_scope.detail_fields, true);
    const auto check_req = build_check_approval_request(
        permit, ctx, detail.snapshot_id, {std::move(t)});
    if (storage::release_approval_store::compute_scope_digest(check_req) !=
        permit.scope_digest()) {
        return make_error<output_payload>(
            phi_conflict, "Approved scope digest mismatch for detail output",
            "web");
    }

    if (inject_serializer_failure) {
        return make_error<output_payload>(
            internal_error, "Serializer failure after durable approval", "web");
    }

    std::ostringstream oss;
    serialize_patient_object(oss, patient_ref, *detail.row,
                             rechecked_scope.detail_fields);
    std::string body = oss.str();
    if (body.size() > max_body_bytes) {
        return make_error<output_payload>(
            internal_error, "Serialized response exceeds maximum payload size",
            "web");
    }

    return ok(output_payload{std::move(body),
                             std::string(permit.release_ref())});
}

// ============================================================================
// candidate_c_release_writer (Private Candidate C phi<std::string> writer)
// ============================================================================

auto candidate_c_release_writer::write_page(
    release_permit&& permit,
    const verified_request_context& ctx,
    const storage::patient_access_scope& rechecked_scope,
    phi_page_result&& page,
    const std::vector<std::string>& row_refs,
    uint64_t minimum_valid_snapshot_id,
    std::size_t max_body_bytes,
    bool inject_serializer_failure,
    const char** out_first_consumed_name_data_ptr)
    -> Result<restricted_release_writer::output_payload> {
    using output_payload = restricted_release_writer::output_payload;

    const bool name_field_allowed = storage::has_field(
        rechecked_scope.list_fields, storage::patient_field::patient_name);

    // Reject moved-from or invalidated phi values before any permit output
    if (name_field_allowed) {
        for (auto& row : page.rows) {
            if (row.patient_name.has_value() &&
                !row.patient_name->is_present()) {
                auto rejected = std::move(*row.patient_name)
                                    .consume_for_output(
                                        phi<std::string>::approved_writer_passkey{});
                return make_error<output_payload>(
                    rejected.is_err() ? rejected.error().code : phi_conflict,
                    "Moved-from or invalidated phi value cannot be disclosed",
                    "web");
            }
        }
    }

    const bool prechecks_ok =
        !permit.is_consumed() &&
        permit.operation() == storage::release_operation_kind::list &&
        rechecked_scope.allow_list &&
        permit.recipient() == ctx.recipient() &&
        permit.subject() == ctx.subject() &&
        permit.session_id() == ctx.session_id() &&
        permit.policy_revision() == ctx.policy_revision() &&
        current_epoch_seconds() <= permit.expires_at_epoch_s() &&
        page.snapshot_id == permit.snapshot_id() &&
        page.snapshot_id >= minimum_valid_snapshot_id &&
        row_refs.size() == page.rows.size() && !inject_serializer_failure;

    storage::scoped_page_result bridge;
    bridge.total_matching = page.total_matching;
    bridge.snapshot_id = page.snapshot_id;
    bridge.lock_released_on_return = page.lock_released_on_return;
    bridge.rows.reserve(page.rows.size());

    bool recorded_first_ptr = false;
    for (auto& row : page.rows) {
        storage::scoped_patient_row b_row;
        b_row.internal_patient_pk = row.internal_patient_pk;
        b_row.patient_id = std::move(row.patient_id);
        b_row.birth_date = std::move(row.birth_date);
        b_row.sex = std::move(row.sex);
        if (prechecks_ok && name_field_allowed &&
            row.patient_name.has_value()) {
            auto consumed =
                std::move(*row.patient_name)
                    .consume_for_output(
                        phi<std::string>::approved_writer_passkey{});
            if (consumed.is_err()) {
                for (auto& prev : bridge.rows) {
                    if (prev.patient_name.has_value()) {
                        detail::scrub_owned_storage(*prev.patient_name);
                    }
                }
                return make_error<output_payload>(consumed.error());
            }
            if (out_first_consumed_name_data_ptr != nullptr &&
                !recorded_first_ptr) {
                *out_first_consumed_name_data_ptr = consumed.value().data();
                recorded_first_ptr = true;
            }
            b_row.patient_name = std::move(consumed.value());
        }
        bridge.rows.push_back(std::move(b_row));
    }

    auto result = restricted_release_writer::write_page(
        std::move(permit), ctx, rechecked_scope, bridge, row_refs,
        minimum_valid_snapshot_id, max_body_bytes, inject_serializer_failure);

    for (auto& b_row : bridge.rows) {
        if (b_row.patient_name.has_value()) {
            detail::scrub_owned_storage(*b_row.patient_name);
        }
    }
    return result;
}

auto candidate_c_release_writer::write_detail(
    release_permit&& permit,
    const verified_request_context& ctx,
    const storage::patient_access_scope& rechecked_scope,
    phi_detail_result&& detail,
    std::string_view patient_ref,
    uint64_t minimum_valid_snapshot_id,
    std::size_t max_body_bytes,
    bool inject_serializer_failure,
    const char** out_consumed_name_data_ptr)
    -> Result<restricted_release_writer::output_payload> {
    using output_payload = restricted_release_writer::output_payload;

    const bool name_field_allowed = storage::has_field(
        rechecked_scope.detail_fields, storage::patient_field::patient_name);

    if (name_field_allowed && detail.row.has_value() &&
        detail.row->patient_name.has_value() &&
        !detail.row->patient_name->is_present()) {
        auto rejected = std::move(*detail.row->patient_name)
                            .consume_for_output(
                                phi<std::string>::approved_writer_passkey{});
        return make_error<output_payload>(
            rejected.is_err() ? rejected.error().code : phi_conflict,
            "Moved-from or invalidated phi value cannot be disclosed", "web");
    }

    const bool prechecks_ok =
        !permit.is_consumed() &&
        permit.operation() == storage::release_operation_kind::detail &&
        rechecked_scope.allow_detail && detail.row.has_value() &&
        permit.recipient() == ctx.recipient() &&
        permit.subject() == ctx.subject() &&
        permit.session_id() == ctx.session_id() &&
        permit.policy_revision() == ctx.policy_revision() &&
        current_epoch_seconds() <= permit.expires_at_epoch_s() &&
        detail.snapshot_id == permit.snapshot_id() &&
        detail.snapshot_id >= minimum_valid_snapshot_id &&
        !inject_serializer_failure;

    storage::scoped_detail_result bridge;
    bridge.snapshot_id = detail.snapshot_id;
    bridge.lock_released_on_return = detail.lock_released_on_return;
    if (detail.row.has_value()) {
        storage::scoped_patient_row b_row;
        b_row.internal_patient_pk = detail.row->internal_patient_pk;
        b_row.patient_id = std::move(detail.row->patient_id);
        b_row.birth_date = std::move(detail.row->birth_date);
        b_row.sex = std::move(detail.row->sex);
        if (prechecks_ok && name_field_allowed &&
            detail.row->patient_name.has_value()) {
            auto consumed =
                std::move(*detail.row->patient_name)
                    .consume_for_output(
                        phi<std::string>::approved_writer_passkey{});
            if (consumed.is_err()) {
                return make_error<output_payload>(consumed.error());
            }
            if (out_consumed_name_data_ptr != nullptr) {
                *out_consumed_name_data_ptr = consumed.value().data();
            }
            b_row.patient_name = std::move(consumed.value());
        }
        bridge.row.emplace(std::move(b_row));
    }

    auto result = restricted_release_writer::write_detail(
        std::move(permit), ctx, rechecked_scope, bridge, patient_ref,
        minimum_valid_snapshot_id, max_body_bytes, inject_serializer_failure);

    if (bridge.row.has_value() && bridge.row->patient_name.has_value()) {
        detail::scrub_owned_storage(*bridge.row->patient_name);
    }
    return result;
}

// ============================================================================
// protected_patient_read_service
// ============================================================================

void protected_patient_read_service::inflight_slot_guard::release() noexcept {
    if (active_reads != nullptr) {
        active_reads->fetch_sub(1u, std::memory_order_acq_rel);
        active_reads = nullptr;
    }
    if (active_bytes != nullptr && reserved_bytes > 0u) {
        active_bytes->fetch_sub(reserved_bytes, std::memory_order_acq_rel);
        reserved_bytes = 0u;
    }
    active_bytes = nullptr;
}

protected_patient_read_service::inflight_slot_guard::~inflight_slot_guard() {
    release();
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
      emergency_stopped_(std::move(emergency_stopped)),
      ref_registry_(config_.max_session_refs) {}

auto protected_patient_read_service::is_stopped() const noexcept -> bool {
    return emergency_stopped_ &&
           emergency_stopped_->load(std::memory_order_acquire);
}

auto protected_patient_read_service::is_external_disclosure_enabled()
    const noexcept -> bool {
    return config_.enabled && config_.allow_external_disclosure && storage_ &&
           policy_ && approval_store_ && !is_stopped();
}

auto protected_patient_read_service::has_active_storage_read_lock()
    const noexcept -> bool {
    return storage_ && storage_->has_active_read_lock();
}

void protected_patient_read_service::set_context_observer(
    context_observer observer) {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    observer_ = std::move(observer);
}

void protected_patient_read_service::set_approval_barrier_hook(
    approval_barrier_hook hook) {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    approval_barrier_ = std::move(hook);
}

void protected_patient_read_service::set_post_approval_hook(
    post_approval_hook hook) {
    std::lock_guard<std::mutex> lock(observer_mutex_);
    post_approval_hook_ = std::move(hook);
}

void protected_patient_read_service::arm_transport_fault(
    protected_transport_fault fault, bool one_shot) noexcept {
    transport_fault_one_shot_.store(one_shot, std::memory_order_release);
    armed_transport_fault_.store(static_cast<uint8_t>(fault),
                                 std::memory_order_release);
}

void protected_patient_read_service::clear_transport_fault() noexcept {
    armed_transport_fault_.store(
        static_cast<uint8_t>(protected_transport_fault::none),
        std::memory_order_release);
}

auto protected_patient_read_service::consume_transport_fault() const noexcept
    -> protected_transport_fault {
    const uint8_t cur = armed_transport_fault_.load(std::memory_order_acquire);
    if (cur == static_cast<uint8_t>(protected_transport_fault::none)) {
        return protected_transport_fault::none;
    }
    if (transport_fault_one_shot_.load(std::memory_order_acquire)) {
        uint8_t expected = cur;
        if (!armed_transport_fault_.compare_exchange_strong(
                expected,
                static_cast<uint8_t>(protected_transport_fault::none),
                std::memory_order_acq_rel)) {
            return protected_transport_fault::none;
        }
    }
    return static_cast<protected_transport_fault>(cur);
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

auto protected_patient_read_service::acquire_inflight_slot() const
    -> std::optional<inflight_slot_guard> {
    const std::size_t max_reads =
        config_.max_concurrent_reads > 0u ? config_.max_concurrent_reads : 64u;
    const std::size_t prev =
        active_reads_.fetch_add(1u, std::memory_order_acq_rel);
    if (prev >= max_reads) {
        active_reads_.fetch_sub(1u, std::memory_order_acq_rel);
        return std::nullopt;
    }
    return inflight_slot_guard{&active_reads_, &active_inflight_bytes_, 0u};
}

auto protected_patient_read_service::validate_transport_bounds(
    std::string_view raw_url, std::size_t header_bytes) const
    -> std::optional<protected_http_response> {
    if (header_bytes > config_.max_header_bytes) {
        return make_error_response(400, "INVALID_PARAMETER",
                                   "Request headers exceed maximum size");
    }
    if (raw_url.size() > config_.max_query_bytes) {
        return make_error_response(400, "INVALID_PARAMETER",
                                   "Request target exceeds maximum size");
    }
    return std::nullopt;
}

auto protected_patient_read_service::next_attempt_sequence() const noexcept
    -> uint64_t {
    return attempt_counter_.fetch_add(1u, std::memory_order_relaxed);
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

auto protected_patient_read_service::issue_patient_ref(
    const verified_request_context& ctx,
    int64_t patient_pk,
    int64_t override_expires_at_epoch_s) -> std::string {
    return ref_registry_.issue(ctx, patient_pk, override_expires_at_epoch_s);
}

auto protected_patient_read_service::make_permit_for_test(
    const storage::release_approval_receipt& receipt,
    const storage::release_approval_request& req) const -> release_permit {
    return release_permit(
        release_permit::permit_passkey{}, receipt.release_ref,
        receipt.event_key, req.operation_ref, req.attempt_id, req.subject,
        req.session_id, req.recipient, req.purpose, req.policy_revision,
        req.operation, req.snapshot_id, req.targets, receipt.scope_digest,
        req.expires_at_epoch_s);
}

auto protected_patient_read_service::handle_capabilities(
    const verified_request_context& ctx,
    std::string_view raw_url,
    std::size_t header_bytes) -> protected_http_response {
    if (auto bad = validate_transport_bounds(raw_url, header_bytes);
        bad.has_value()) {
        return *bad;
    }
    if (!extract_query_string(raw_url).empty() ||
        raw_url.find('?') != std::string_view::npos) {
        return make_error_response(400, "INVALID_PARAMETER",
                                   "Capabilities endpoint accepts no query");
    }
    if (is_stopped()) {
        return make_error_response(
            503, "PROTECTED_READS_STOPPED",
            "Protected patient reads are halted by emergency stop");
    }
    if (!config_.allow_external_disclosure) {
        return make_error_response(
            503, "DISCLOSURE_DISABLED",
            "External protected patient disclosure requires pre-transfer approval");
    }
    if (!approval_store_) {
        return make_error_response(503, "APPROVAL_UNAVAILABLE",
                                   "Release approval store unavailable");
    }
    auto scope_res = recheck_and_resolve_scope(ctx);
    if (scope_res.is_err()) {
        return map_scope_error_to_http(scope_res.error());
    }
    notify_observer(ctx, scope_res.value());

    const std::string closed_flag =
        config_.close_legacy_patient_routes ? "true" : "false";
    std::ostringstream oss;
    oss << "{\"contract_version\":\"2.0\","
        << "\"protected_patient_reads\":true,"
        << "\"endpoints\":["
        << "\"/api/v2/capabilities\","
        << "\"/api/v2/dashboard/counts\","
        << "\"/api/v2/patients\","
        << "\"/api/v2/patients/{patient_ref}\"],"
        << "\"max_limit\":" << storage::kMaxScopedPageLimit << ","
        << "\"default_limit\":" << storage::kDefaultScopedPageLimit << ","
        << "\"supported_sorts\":[\"patient_id_asc\",\"patient_name_asc\"],"
        << "\"supported_filters\":[\"patient_id\",\"patient_name\","
        << "\"birth_date\",\"birth_date_from\",\"birth_date_to\",\"sex\"],"
        << "\"legacy_patient_routes_closed\":" << closed_flag << ","
        << "\"direct_qido_closed\":" << closed_flag << "}";
    return protected_http_response{200, oss.str(), std::nullopt, false, false};
}

auto protected_patient_read_service::handle_counts(
    const verified_request_context& ctx,
    std::string_view raw_url,
    std::size_t header_bytes) -> protected_http_response {
    if (auto bad = validate_transport_bounds(raw_url, header_bytes);
        bad.has_value()) {
        return *bad;
    }
    if (!extract_query_string(raw_url).empty() ||
        raw_url.find('?') != std::string_view::npos) {
        return make_error_response(400, "INVALID_PARAMETER",
                                   "Counts endpoint accepts no query");
    }
    if (is_stopped()) {
        return make_error_response(
            503, "PROTECTED_READS_STOPPED",
            "Protected patient reads are halted by emergency stop");
    }
    if (!config_.allow_external_disclosure) {
        return make_error_response(
            503, "DISCLOSURE_DISABLED",
            "External protected patient disclosure requires pre-transfer approval");
    }
    if (!approval_store_) {
        return make_error_response(503, "APPROVAL_UNAVAILABLE",
                                   "Release approval store unavailable");
    }

    auto slot = acquire_inflight_slot();
    if (!slot.has_value()) {
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Concurrent protected read limit reached");
    }

    auto scope_res = recheck_and_resolve_scope(ctx);
    if (scope_res.is_err()) {
        return map_scope_error_to_http(scope_res.error());
    }
    const auto& scope = scope_res.value();
    notify_observer(ctx, scope);
    if (!scope.allow_counts) {
        return make_error_response(403, "FORBIDDEN",
                                   "Counts operation denied by policy");
    }

    auto counts_res = storage_->query_counts(scope);
    if (counts_res.is_err()) {
        return map_scope_error_to_http(counts_res.error());
    }
    const auto& counts = counts_res.value();

    const auto fault = consume_transport_fault();
    if (fault == protected_transport_fault::interrupt_before_approval) {
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Transfer interrupted before release approval");
    }

    const uint64_t seq = next_attempt_sequence();
    storage::release_approval_request app_req;
    app_req.event_key = "ev-" + std::string(ctx.request_ref()) + "-" +
                        std::to_string(seq);
    app_req.operation_ref = std::string(ctx.request_ref());
    app_req.attempt_id = "att-" + std::to_string(seq);
    app_req.subject = std::string(ctx.subject());
    app_req.session_id = std::string(ctx.session_id());
    app_req.recipient = std::string(ctx.recipient());
    app_req.purpose = std::string(ctx.purpose());
    app_req.policy_revision = std::string(ctx.policy_revision());
    app_req.operation = storage::release_operation_kind::counts;
    app_req.snapshot_id = counts.snapshot_id;
    app_req.expires_at_epoch_s = ctx.expires_at_epoch_s();

    storage::release_scope_target target;
    target.kind = storage::release_target_kind::aggregate_counts;
    target.patient_count = counts.total_patients;
    target.study_count = counts.total_studies;
    target.field_mask = "total_patients,total_studies";
    app_req.targets.push_back(std::move(target));

    approval_barrier_hook barrier;
    post_approval_hook post_hook;
    {
        std::lock_guard<std::mutex> lock(observer_mutex_);
        barrier = approval_barrier_;
        post_hook = post_approval_hook_;
    }
    if (barrier) {
        barrier(app_req);
    }
    if (is_stopped()) {
        return make_error_response(
            503, "PROTECTED_READS_STOPPED",
            "Protected patient reads are halted by emergency stop");
    }

    auto receipt_res = approval_store_->record_approval(app_req);
    if (receipt_res.is_err()) {
        return map_scope_error_to_http(receipt_res.error());
    }

    release_permit permit(
        release_permit::permit_passkey{}, receipt_res.value().release_ref,
        receipt_res.value().event_key, app_req.operation_ref,
        app_req.attempt_id, app_req.subject, app_req.session_id,
        app_req.recipient, app_req.purpose, app_req.policy_revision,
        app_req.operation, app_req.snapshot_id, app_req.targets,
        receipt_res.value().scope_digest, app_req.expires_at_epoch_s);

    const std::string release_ref_copy(permit.release_ref());
    const std::string attempt_id_copy(permit.attempt_id());

    if (post_hook) {
        post_hook(permit);
    }

    auto record_unsent = [&](std::string_view note) {
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::not_sent;
        upd.reconcile_required = false;
        upd.bytes_sent = 0u;
        upd.outcome_note = std::string(note);
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
    };

    if (fault ==
        protected_transport_fault::interrupt_after_approval_before_first_byte) {
        record_unsent("interrupted_before_first_byte");
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Transfer interrupted before first byte");
    }

    auto recheck_res = recheck_and_resolve_scope(ctx);
    if (recheck_res.is_err()) {
        record_unsent("pre_output_authority_recheck_failed");
        return map_scope_error_to_http(recheck_res.error());
    }

    const uint64_t min_snap = policy_->minimum_valid_snapshot_id();
    const bool inject_ser_fail =
        (fault == protected_transport_fault::serializer_failed_after_approval);
    auto written = restricted_release_writer::write_counts(
        std::move(permit), ctx, recheck_res.value(), counts, min_snap,
        config_.max_response_body_bytes, inject_ser_fail);
    if (written.is_err()) {
        record_unsent(inject_ser_fail ? "serializer_failed_after_approval"
                                      : "pre_output_writer_rejected");
        if (written.error().code == internal_error) {
            return make_error_response(
                500, "INTERNAL_ERROR",
                "Protected response serialization failed");
        }
        return map_scope_error_to_http(written.error());
    }

    auto& payload = written.value();
    const std::size_t body_len = payload.json_body.size();
    const std::size_t prev_bytes =
        active_inflight_bytes_.fetch_add(body_len, std::memory_order_acq_rel);
    if (prev_bytes + body_len > config_.max_inflight_response_bytes) {
        active_inflight_bytes_.fetch_sub(body_len, std::memory_order_acq_rel);
        record_unsent("inflight_byte_budget_exceeded");
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Aggregate in-flight response byte budget exceeded");
    }
    slot->reserved_bytes = body_len;

    if (fault == protected_transport_fault::interrupt_after_first_bytes) {
        const std::size_t prefix_len =
            body_len > 1u
                ? (std::min)(body_len / 2u, static_cast<std::size_t>(24u))
                : 1u;
        payload.json_body.resize(prefix_len);
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::partial;
        upd.reconcile_required = true;
        upd.bytes_sent = prefix_len;
        upd.outcome_note = "interrupted_after_first_bytes";
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
        return protected_http_response{200, std::move(payload.json_body),
                                       std::move(payload.release_ref), true,
                                       false};
    }

    if (fault ==
        protected_transport_fault::connection_lost_before_final_record) {
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::unknown;
        upd.reconcile_required = true;
        upd.bytes_sent = 0u;
        upd.outcome_note = "connection_lost_before_final_record";
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
        return protected_http_response{
            503,
            make_error_json("APPROVAL_UNCONFIRMED",
                            "Connection lost before delivery confirmation"),
            std::nullopt,
            true,
            true};
    }

    if (fault !=
        protected_transport_fault::interrupt_before_outcome_persistence) {
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::sent;
        upd.reconcile_required = false;
        upd.bytes_sent = body_len;
        upd.outcome_note = "sent";
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
    }

    return protected_http_response{200, std::move(payload.json_body),
                                   std::move(payload.release_ref), false,
                                   false};
}

auto protected_patient_read_service::handle_list(
    const verified_request_context& ctx,
    std::string_view raw_url,
    std::size_t header_bytes) -> protected_http_response {
    if (auto bad = validate_transport_bounds(raw_url, header_bytes);
        bad.has_value()) {
        return *bad;
    }
    storage::scoped_patient_query query;
    if (auto bad = parse_strict_list_query(raw_url, query); bad.has_value()) {
        return *bad;
    }
    if (is_stopped()) {
        return make_error_response(
            503, "PROTECTED_READS_STOPPED",
            "Protected patient reads are halted by emergency stop");
    }
    if (!config_.allow_external_disclosure) {
        return make_error_response(
            503, "DISCLOSURE_DISABLED",
            "External protected patient disclosure requires pre-transfer approval");
    }
    if (!approval_store_) {
        return make_error_response(503, "APPROVAL_UNAVAILABLE",
                                   "Release approval store unavailable");
    }

    auto slot = acquire_inflight_slot();
    if (!slot.has_value()) {
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Concurrent protected read limit reached");
    }

    auto scope_res = recheck_and_resolve_scope(ctx);
    if (scope_res.is_err()) {
        return map_scope_error_to_http(scope_res.error());
    }
    const auto& scope = scope_res.value();
    notify_observer(ctx, scope);
    if (!scope.allow_list) {
        return make_error_response(403, "FORBIDDEN",
                                   "List operation denied by policy");
    }

    auto page_res = storage_->query_page(scope, query);
    if (page_res.is_err()) {
        return map_scope_error_to_http(page_res.error());
    }

    const bool use_candidate_c =
        config_.implementation_profile ==
        protected_read_implementation_profile::candidate_c;
    std::optional<phi_page_result> candidate_c_page;
    uint64_t page_snapshot_id = 0u;
    size_t page_total_matching = 0u;
    std::vector<int64_t> page_pks;

    if (use_candidate_c) {
        candidate_c_page.emplace(
            phi_read_model_converter::convert_page(std::move(page_res.value())));
        page_snapshot_id = candidate_c_page->snapshot_id;
        page_total_matching = candidate_c_page->total_matching;
        page_pks.reserve(candidate_c_page->rows.size());
        for (const auto& row : candidate_c_page->rows) {
            page_pks.push_back(row.internal_patient_pk);
        }
    } else {
        const auto& page = page_res.value();
        page_snapshot_id = page.snapshot_id;
        page_total_matching = page.total_matching;
        page_pks.reserve(page.rows.size());
        for (const auto& row : page.rows) {
            page_pks.push_back(row.internal_patient_pk);
        }
    }

    const auto fault = consume_transport_fault();
    if (fault == protected_transport_fault::interrupt_before_approval) {
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Transfer interrupted before release approval");
    }

    std::vector<std::string> row_refs;
    row_refs.reserve(page_pks.size());
    for (const int64_t pk : page_pks) {
        row_refs.push_back(ref_registry_.issue(ctx, pk));
    }

    const uint64_t seq = next_attempt_sequence();
    storage::release_approval_request app_req;
    app_req.event_key = "ev-" + std::string(ctx.request_ref()) + "-" +
                        std::to_string(seq);
    app_req.operation_ref = std::string(ctx.request_ref());
    app_req.attempt_id = "att-" + std::to_string(seq);
    app_req.subject = std::string(ctx.subject());
    app_req.session_id = std::string(ctx.session_id());
    app_req.recipient = std::string(ctx.recipient());
    app_req.purpose = std::string(ctx.purpose());
    app_req.policy_revision = std::string(ctx.policy_revision());
    app_req.operation = storage::release_operation_kind::list;
    app_req.snapshot_id = page_snapshot_id;
    app_req.expires_at_epoch_s = ctx.expires_at_epoch_s();

    const std::string field_mask =
        storage::canonical_field_mask_string(scope.list_fields, true);
    if (page_pks.empty()) {
        storage::release_scope_target empty_t;
        empty_t.kind = storage::release_target_kind::empty_page;
        empty_t.patient_count = page_total_matching;
        empty_t.field_mask = field_mask;
        app_req.targets.push_back(std::move(empty_t));
    } else {
        app_req.targets.reserve(page_pks.size());
        for (const int64_t pk : page_pks) {
            storage::release_scope_target t;
            t.kind = storage::release_target_kind::patient_row;
            t.patient_pk = pk;
            t.field_mask = field_mask;
            app_req.targets.push_back(std::move(t));
        }
    }

    approval_barrier_hook barrier;
    post_approval_hook post_hook;
    {
        std::lock_guard<std::mutex> lock(observer_mutex_);
        barrier = approval_barrier_;
        post_hook = post_approval_hook_;
    }
    if (barrier) {
        barrier(app_req);
    }
    if (is_stopped()) {
        return make_error_response(
            503, "PROTECTED_READS_STOPPED",
            "Protected patient reads are halted by emergency stop");
    }

    auto receipt_res = approval_store_->record_approval(app_req);
    if (receipt_res.is_err()) {
        return map_scope_error_to_http(receipt_res.error());
    }

    release_permit permit(
        release_permit::permit_passkey{}, receipt_res.value().release_ref,
        receipt_res.value().event_key, app_req.operation_ref,
        app_req.attempt_id, app_req.subject, app_req.session_id,
        app_req.recipient, app_req.purpose, app_req.policy_revision,
        app_req.operation, app_req.snapshot_id, app_req.targets,
        receipt_res.value().scope_digest, app_req.expires_at_epoch_s);

    const std::string release_ref_copy(permit.release_ref());
    const std::string attempt_id_copy(permit.attempt_id());

    if (post_hook) {
        post_hook(permit);
    }

    auto record_unsent = [&](std::string_view note) {
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::not_sent;
        upd.reconcile_required = false;
        upd.bytes_sent = 0u;
        upd.outcome_note = std::string(note);
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
    };

    if (fault ==
        protected_transport_fault::interrupt_after_approval_before_first_byte) {
        record_unsent("interrupted_before_first_byte");
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Transfer interrupted before first byte");
    }

    auto recheck_res = recheck_and_resolve_scope(ctx);
    if (recheck_res.is_err()) {
        record_unsent("pre_output_authority_recheck_failed");
        return map_scope_error_to_http(recheck_res.error());
    }

    const uint64_t min_snap = policy_->minimum_valid_snapshot_id();
    const bool inject_ser_fail =
        (fault == protected_transport_fault::serializer_failed_after_approval);
    auto written =
        use_candidate_c
            ? candidate_c_release_writer::write_page(
                  std::move(permit), ctx, recheck_res.value(),
                  std::move(*candidate_c_page), row_refs, min_snap,
                  config_.max_response_body_bytes, inject_ser_fail)
            : restricted_release_writer::write_page(
                  std::move(permit), ctx, recheck_res.value(), page_res.value(),
                  row_refs, min_snap, config_.max_response_body_bytes,
                  inject_ser_fail);
    if (written.is_err()) {
        record_unsent(inject_ser_fail ? "serializer_failed_after_approval"
                                      : "pre_output_writer_rejected");
        if (written.error().code == internal_error) {
            return make_error_response(
                500, "INTERNAL_ERROR",
                "Protected response serialization failed");
        }
        return map_scope_error_to_http(written.error());
    }

    auto& payload = written.value();
    const std::size_t body_len = payload.json_body.size();
    const std::size_t prev_bytes =
        active_inflight_bytes_.fetch_add(body_len, std::memory_order_acq_rel);
    if (prev_bytes + body_len > config_.max_inflight_response_bytes) {
        active_inflight_bytes_.fetch_sub(body_len, std::memory_order_acq_rel);
        record_unsent("inflight_byte_budget_exceeded");
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Aggregate in-flight response byte budget exceeded");
    }
    slot->reserved_bytes = body_len;

    if (fault == protected_transport_fault::interrupt_after_first_bytes) {
        const std::size_t prefix_len =
            body_len > 1u
                ? (std::min)(body_len / 2u, static_cast<std::size_t>(24u))
                : 1u;
        payload.json_body.resize(prefix_len);
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::partial;
        upd.reconcile_required = true;
        upd.bytes_sent = prefix_len;
        upd.outcome_note = "interrupted_after_first_bytes";
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
        return protected_http_response{200, std::move(payload.json_body),
                                       std::move(payload.release_ref), true,
                                       false};
    }

    if (fault ==
        protected_transport_fault::connection_lost_before_final_record) {
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::unknown;
        upd.reconcile_required = true;
        upd.bytes_sent = 0u;
        upd.outcome_note = "connection_lost_before_final_record";
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
        return protected_http_response{
            503,
            make_error_json("APPROVAL_UNCONFIRMED",
                            "Connection lost before delivery confirmation"),
            std::nullopt,
            true,
            true};
    }

    if (fault !=
        protected_transport_fault::interrupt_before_outcome_persistence) {
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::sent;
        upd.reconcile_required = false;
        upd.bytes_sent = body_len;
        upd.outcome_note = "sent";
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
    }

    return protected_http_response{200, std::move(payload.json_body),
                                   std::move(payload.release_ref), false,
                                   false};
}

auto protected_patient_read_service::handle_detail(
    const verified_request_context& ctx,
    std::string_view patient_ref,
    std::string_view raw_url,
    std::size_t header_bytes) -> protected_http_response {
    if (auto bad = validate_transport_bounds(raw_url, header_bytes);
        bad.has_value()) {
        return *bad;
    }
    if (!extract_query_string(raw_url).empty() ||
        raw_url.find('?') != std::string_view::npos) {
        return make_error_response(400, "INVALID_PARAMETER",
                                   "Detail endpoint accepts no query");
    }
    if (is_stopped()) {
        return make_error_response(
            503, "PROTECTED_READS_STOPPED",
            "Protected patient reads are halted by emergency stop");
    }
    if (!config_.allow_external_disclosure) {
        return make_error_response(
            503, "DISCLOSURE_DISABLED",
            "External protected patient disclosure requires pre-transfer approval");
    }
    if (!approval_store_) {
        return make_error_response(503, "APPROVAL_UNAVAILABLE",
                                   "Release approval store unavailable");
    }

    auto slot = acquire_inflight_slot();
    if (!slot.has_value()) {
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Concurrent protected read limit reached");
    }

    auto scope_res = recheck_and_resolve_scope(ctx);
    if (scope_res.is_err()) {
        return map_scope_error_to_http(scope_res.error());
    }
    const auto& scope = scope_res.value();
    notify_observer(ctx, scope);
    if (!scope.allow_detail) {
        return make_error_response(403, "FORBIDDEN",
                                   "Detail operation denied by policy");
    }

    const auto patient_pk_opt = ref_registry_.resolve(ctx, patient_ref);
    if (!patient_pk_opt.has_value()) {
        return make_uniform_not_found();
    }

    auto detail_res = storage_->query_detail_by_pk(scope, *patient_pk_opt);
    if (detail_res.is_err()) {
        return map_scope_error_to_http(detail_res.error());
    }
    if (!detail_res.value().row.has_value()) {
        return make_uniform_not_found();
    }

    const bool use_candidate_c =
        config_.implementation_profile ==
        protected_read_implementation_profile::candidate_c;
    std::optional<phi_detail_result> candidate_c_detail;
    uint64_t detail_snapshot_id = 0u;
    int64_t detail_patient_pk = 0;

    if (use_candidate_c) {
        candidate_c_detail.emplace(phi_read_model_converter::convert_detail(
            std::move(detail_res.value())));
        detail_snapshot_id = candidate_c_detail->snapshot_id;
        detail_patient_pk = candidate_c_detail->row->internal_patient_pk;
    } else {
        const auto& detail = detail_res.value();
        detail_snapshot_id = detail.snapshot_id;
        detail_patient_pk = detail.row->internal_patient_pk;
    }

    const auto fault = consume_transport_fault();
    if (fault == protected_transport_fault::interrupt_before_approval) {
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Transfer interrupted before release approval");
    }

    const uint64_t seq = next_attempt_sequence();
    storage::release_approval_request app_req;
    app_req.event_key = "ev-" + std::string(ctx.request_ref()) + "-" +
                        std::to_string(seq);
    app_req.operation_ref = std::string(ctx.request_ref());
    app_req.attempt_id = "att-" + std::to_string(seq);
    app_req.subject = std::string(ctx.subject());
    app_req.session_id = std::string(ctx.session_id());
    app_req.recipient = std::string(ctx.recipient());
    app_req.purpose = std::string(ctx.purpose());
    app_req.policy_revision = std::string(ctx.policy_revision());
    app_req.operation = storage::release_operation_kind::detail;
    app_req.snapshot_id = detail_snapshot_id;
    app_req.expires_at_epoch_s = ctx.expires_at_epoch_s();

    storage::release_scope_target target;
    target.kind = storage::release_target_kind::patient_row;
    target.patient_pk = detail_patient_pk;
    target.field_mask =
        storage::canonical_field_mask_string(scope.detail_fields, true);
    app_req.targets.push_back(std::move(target));

    approval_barrier_hook barrier;
    post_approval_hook post_hook;
    {
        std::lock_guard<std::mutex> lock(observer_mutex_);
        barrier = approval_barrier_;
        post_hook = post_approval_hook_;
    }
    if (barrier) {
        barrier(app_req);
    }
    if (is_stopped()) {
        return make_error_response(
            503, "PROTECTED_READS_STOPPED",
            "Protected patient reads are halted by emergency stop");
    }

    auto receipt_res = approval_store_->record_approval(app_req);
    if (receipt_res.is_err()) {
        return map_scope_error_to_http(receipt_res.error());
    }

    release_permit permit(
        release_permit::permit_passkey{}, receipt_res.value().release_ref,
        receipt_res.value().event_key, app_req.operation_ref,
        app_req.attempt_id, app_req.subject, app_req.session_id,
        app_req.recipient, app_req.purpose, app_req.policy_revision,
        app_req.operation, app_req.snapshot_id, app_req.targets,
        receipt_res.value().scope_digest, app_req.expires_at_epoch_s);

    const std::string release_ref_copy(permit.release_ref());
    const std::string attempt_id_copy(permit.attempt_id());

    if (post_hook) {
        post_hook(permit);
    }

    auto record_unsent = [&](std::string_view note) {
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::not_sent;
        upd.reconcile_required = false;
        upd.bytes_sent = 0u;
        upd.outcome_note = std::string(note);
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
    };

    if (fault ==
        protected_transport_fault::interrupt_after_approval_before_first_byte) {
        record_unsent("interrupted_before_first_byte");
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Transfer interrupted before first byte");
    }

    auto recheck_res = recheck_and_resolve_scope(ctx);
    if (recheck_res.is_err()) {
        record_unsent("pre_output_authority_recheck_failed");
        return map_scope_error_to_http(recheck_res.error());
    }

    const uint64_t min_snap = policy_->minimum_valid_snapshot_id();
    const bool inject_ser_fail =
        (fault == protected_transport_fault::serializer_failed_after_approval);
    auto written =
        use_candidate_c
            ? candidate_c_release_writer::write_detail(
                  std::move(permit), ctx, recheck_res.value(),
                  std::move(*candidate_c_detail), patient_ref, min_snap,
                  config_.max_response_body_bytes, inject_ser_fail)
            : restricted_release_writer::write_detail(
                  std::move(permit), ctx, recheck_res.value(),
                  detail_res.value(), patient_ref, min_snap,
                  config_.max_response_body_bytes, inject_ser_fail);
    if (written.is_err()) {
        record_unsent(inject_ser_fail ? "serializer_failed_after_approval"
                                      : "pre_output_writer_rejected");
        if (written.error().code == internal_error) {
            return make_error_response(
                500, "INTERNAL_ERROR",
                "Protected response serialization failed");
        }
        return map_scope_error_to_http(written.error());
    }

    auto& payload = written.value();
    const std::size_t body_len = payload.json_body.size();
    const std::size_t prev_bytes =
        active_inflight_bytes_.fetch_add(body_len, std::memory_order_acq_rel);
    if (prev_bytes + body_len > config_.max_inflight_response_bytes) {
        active_inflight_bytes_.fetch_sub(body_len, std::memory_order_acq_rel);
        record_unsent("inflight_byte_budget_exceeded");
        return make_error_response(
            503, "SERVICE_UNAVAILABLE",
            "Aggregate in-flight response byte budget exceeded");
    }
    slot->reserved_bytes = body_len;

    if (fault == protected_transport_fault::interrupt_after_first_bytes) {
        const std::size_t prefix_len =
            body_len > 1u
                ? (std::min)(body_len / 2u, static_cast<std::size_t>(24u))
                : 1u;
        payload.json_body.resize(prefix_len);
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::partial;
        upd.reconcile_required = true;
        upd.bytes_sent = prefix_len;
        upd.outcome_note = "interrupted_after_first_bytes";
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
        return protected_http_response{200, std::move(payload.json_body),
                                       std::move(payload.release_ref), true,
                                       false};
    }

    if (fault ==
        protected_transport_fault::connection_lost_before_final_record) {
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::unknown;
        upd.reconcile_required = true;
        upd.bytes_sent = 0u;
        upd.outcome_note = "connection_lost_before_final_record";
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
        return protected_http_response{
            503,
            make_error_json("APPROVAL_UNCONFIRMED",
                            "Connection lost before delivery confirmation"),
            std::nullopt,
            true,
            true};
    }

    if (fault !=
        protected_transport_fault::interrupt_before_outcome_persistence) {
        storage::release_outcome_update upd;
        upd.attempt_id = attempt_id_copy;
        upd.delivery_state = storage::release_delivery_state::sent;
        upd.reconcile_required = false;
        upd.bytes_sent = body_len;
        upd.outcome_note = "sent";
        (void)approval_store_->record_delivery_outcome(release_ref_copy, upd);
    }

    return protected_http_response{200, std::move(payload.json_body),
                                   std::move(payload.release_ref), false,
                                   false};
}

}  // namespace kcenon::pacs::web
