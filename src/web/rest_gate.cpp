// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file rest_gate.cpp
 * @brief Authorization and CORS preflight in front of every route of rest_server
 */

#include "rest_app.h"

#include "kcenon/pacs/storage/audit_record.h"
#include "kcenon/pacs/storage/index_database.h"
#include "kcenon/pacs/web/auth/oauth2_middleware.h"
#include "kcenon/pacs/web/endpoints/system_endpoints.h"
#include "kcenon/pacs/web/rest_config.h"
#include "kcenon/pacs/web/rest_types.h"

#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

// Workaround for Windows: DELETE is defined as a macro in <winnt.h>
// which conflicts with crow::HTTPMethod::DELETE
#ifdef DELETE
#undef DELETE
#endif

namespace kcenon::pacs::web {

namespace {

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.substr(0, prefix.size()) == prefix;
}

bool is_protected_v2_route(std::string_view url) {
  return url == "/api/v2" || starts_with(url, "/api/v2/");
}

bool is_closed_legacy_route(crow::HTTPMethod method, std::string_view url) {
  if (method == crow::HTTPMethod::OPTIONS) {
    return false;
  }
  if (url == "/api/v1/patients" || starts_with(url, "/api/v1/patients/") ||
      url == "/api/v1/studies" || starts_with(url, "/api/v1/studies/") ||
      url == "/api/v1/series" || starts_with(url, "/api/v1/series/") ||
      url == "/api/v1/instances" || starts_with(url, "/api/v1/instances/") ||
      url == "/api/v1/worklist" || starts_with(url, "/api/v1/worklist/") ||
      url == "/api/v1/thumbnails" || starts_with(url, "/api/v1/thumbnails/") ||
      url == "/api/v1/metadata" || starts_with(url, "/api/v1/metadata/") ||
      url == "/api/v1/annotations" || starts_with(url, "/api/v1/annotations/") ||
      url == "/api/v1/measurements" ||
      starts_with(url, "/api/v1/measurements/") ||
      url == "/api/v1/key-images" || starts_with(url, "/api/v1/key-images/") ||
      url == "/api/v1/viewer-states" ||
      starts_with(url, "/api/v1/viewer-states/") ||
      url == "/api/v1/users" || starts_with(url, "/api/v1/users/") ||
      url == "/api/v1/jobs" || starts_with(url, "/api/v1/jobs/") ||
      url == "/api/v1/routing" || starts_with(url, "/api/v1/routing/") ||
      url == "/api/v1/sync" || starts_with(url, "/api/v1/sync/") ||
      url == "/api/v1/prefetch" || starts_with(url, "/api/v1/prefetch/") ||
      url == "/api/v1/ai" || starts_with(url, "/api/v1/ai/") ||
      url == "/api/v1/remote-nodes" ||
      starts_with(url, "/api/v1/remote-nodes/")) {
    return true;
  }
  // Close direct QIDO-RS, WADO-RS, WADO-URI, and Storage Commitment GET/HEAD
  // search and retrieval routes in protected pilot mode while keeping
  // POST /dicomweb/studies (STOW-RS archival ingestion) open and isolated.
  if (method == crow::HTTPMethod::GET || method == crow::HTTPMethod::HEAD) {
    if (url == "/dicomweb/studies" || starts_with(url, "/dicomweb/studies/") ||
        url == "/dicomweb/series" || starts_with(url, "/dicomweb/series/") ||
        url == "/dicomweb/instances" ||
        starts_with(url, "/dicomweb/instances/") ||
        url == "/dicomweb/storage-commitments" ||
        starts_with(url, "/dicomweb/storage-commitments/") ||
        url == "/wado" || starts_with(url, "/wado/")) {
      return true;
    }
  }
  return false;
}

bool is_single_reviewed_origin(std::string_view origins) noexcept {
  if (origins.empty() || origins == "*") {
    return false;
  }
  for (char c : origins) {
    if (c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      return false;
    }
  }
  return true;
}

void suppress_head_body(const crow::request &req, crow::response &res) {
  if (req.method == crow::HTTPMethod::HEAD) {
    res.body.clear();
    res.skip_body = true;
  }
}

void ensure_v2_headers(crow::response &res, std::string_view request_ref) {
  if (res.get_header_value("Cache-Control").empty()) {
    res.add_header("Cache-Control", "no-store");
  }
  if (res.get_header_value("Pragma").empty()) {
    res.add_header("Pragma", "no-cache");
  }
  if (res.get_header_value("X-PACS-Contract-Version").empty()) {
    res.add_header("X-PACS-Contract-Version", "2.0");
  }
  if (res.get_header_value("X-PACS-Request-Ref").empty() &&
      !request_ref.empty()) {
    res.add_header("X-PACS-Request-Ref", std::string(request_ref));
  }
}

/// Routes that check their own tokens and scopes. Everything else is gated.
bool guards_itself(std::string_view url) {
  constexpr std::array<std::string_view, 5> prefixes{
      "/dicomweb", "/wado", "/metrics", "/api/metrics/", "/api/health/"};
  for (const auto prefix : prefixes) {
    if (starts_with(url, prefix)) {
      return true;
    }
  }
  return false;
}

/// Settings, accounts and the audit trail are for administrators, in both directions.
bool only_for_administrators(std::string_view url) {
  constexpr std::array<std::string_view, 3> prefixes{
      "/api/v1/security/", "/api/v1/audit/", "/api/v1/system/config"};
  for (const auto prefix : prefixes) {
    if (starts_with(url, prefix)) {
      return true;
    }
  }
  return false;
}

bool only_reads(crow::HTTPMethod method) {
  return method == crow::HTTPMethod::GET || method == crow::HTTPMethod::HEAD;
}

std::vector<std::string> scopes_for(crow::HTTPMethod method, std::string_view url) {
  const std::string admin{auth::rest_scopes::admin};
  const std::string write{auth::rest_scopes::write};
  const std::string read{auth::rest_scopes::read};
  const bool reads = only_reads(method);
  // Deleting a study removes what the archive exists to keep; a worklist item is an ordinary edit.
  const bool removes_a_study = method == crow::HTTPMethod::DELETE && starts_with(url, "/api/v1/studies/");
  if (only_for_administrators(url) || removes_a_study) {
    return {admin};
  }
  if (reads) {
    return {read, write, admin};
  }
  return {write, admin};
}

/// Changes through the REST API and refused attempts at them. A failed write to the trail must not
/// turn a finished request into a failure, so its result is not checked.
void record_change(rest_server_context &server, const crow::request &req, const crow::response &res,
                   const std::string &subject) {
  if (!server.database || req.method == crow::HTTPMethod::OPTIONS || only_reads(req.method) ||
      !starts_with(req.url, "/api/v1/")) {
    return;
  }
  const bool refused = res.code == 401 || res.code == 403;
  storage::audit_record record;
  record.event_type = storage::to_string(refused ? storage::audit_event_type::security_event
                                                 : storage::audit_event_type::data_access);
  record.outcome = storage::to_string(res.code < 400 ? storage::audit_outcome::success : storage::audit_outcome::failure);
  record.timestamp = std::chrono::system_clock::now();
  record.user_id = subject;
  record.source_ip = req.remote_ip_address;
  record.message = crow::method_name(req.method) + " " + req.url + " answered " + std::to_string(res.code);
  (void)server.database->add_audit_log(record);
}

} // namespace

void rest_gate::before_handle(crow::request &req, crow::response &res, context &ctx) {
  if (protected_gate && protected_gate->config.enabled) {
    if (protected_gate->config.close_legacy_patient_routes &&
        is_closed_legacy_route(req.method, req.url)) {
      ctx.request_ref = verified_request_verifier::sanitize_or_generate_request_ref(
          req.get_header_value("X-PACS-Request-Ref"));
      res.code = 403;
      res.add_header("Content-Type", "application/json");
      ensure_v2_headers(res, ctx.request_ref);
      res.body = make_error_json("ROUTE_CLOSED",
                                 "Route is closed in protected patient read mode");
      suppress_head_body(req, res);
      res.end();
      return;
    }

    if (is_protected_v2_route(req.url)) {
      ctx.request_ref = verified_request_verifier::sanitize_or_generate_request_ref(
          req.get_header_value("X-PACS-Request-Ref"));
      if (req.method == crow::HTTPMethod::OPTIONS) {
        return;
      }

      if (protected_gate->emergency_stopped &&
          protected_gate->emergency_stopped->load(std::memory_order_acquire)) {
        res.code = 503;
        res.add_header("Content-Type", "application/json");
        ensure_v2_headers(res, ctx.request_ref);
        res.body = make_error_json(
            "PROTECTED_READS_STOPPED",
            "Protected patient reads are halted by emergency stop");
        suppress_head_body(req, res);
        res.end();
        return;
      }

      if (!server || !server->oauth2 || !server->oauth2->enabled()) {
        res.code = 401;
        res.add_header("Content-Type", "application/json");
        res.add_header("WWW-Authenticate", "Bearer");
        ensure_v2_headers(res, ctx.request_ref);
        res.body = make_error_json(
            "UNAUTHORIZED",
            "OAuth 2.0 authentication is required for protected patient reads");
        suppress_head_body(req, res);
        res.end();
        return;
      }

      const auto authenticated = server->oauth2->authenticate(req, res);
      if (!authenticated) {
        ensure_v2_headers(res, ctx.request_ref);
        suppress_head_body(req, res);
        res.end();
        return;
      }

      request_verification_input input;
      input.authenticated_claims = authenticated->claims;
      input.header_organization = req.get_header_value("X-PACS-Organization");
      input.header_purpose = req.get_header_value("X-PACS-Purpose");
      input.header_recipient = req.get_header_value("X-PACS-Recipient");
      input.header_policy_revision =
          req.get_header_value("X-PACS-Policy-Revision");
      input.header_request_ref = ctx.request_ref;
      input.clock_skew_seconds =
          server->oauth2->validator().config().clock_skew_seconds;

      verified_request_verifier verifier(protected_gate->config,
                                         protected_gate->policy,
                                         protected_gate->emergency_stopped);
      auto verified = verifier.verify(input);
      if (std::holds_alternative<verification_failure>(verified)) {
        const auto &fail = std::get<verification_failure>(verified);
        res.code = fail.http_status;
        res.add_header("Content-Type", "application/json");
        if (fail.http_status == 401) {
          res.add_header("WWW-Authenticate", "Bearer");
        }
        ensure_v2_headers(res, ctx.request_ref);
        res.body = make_error_json(fail.error_code, fail.message);
        suppress_head_body(req, res);
        res.end();
        return;
      }

      auto &bundle = std::get<verified_request_bundle>(verified);
      ctx.subject = std::string(bundle.context.subject());
      ctx.request_ref = std::string(bundle.context.request_ref());
      ctx.verified_context.emplace(std::move(bundle.context));
      ctx.verified_scope.emplace(std::move(bundle.scope));
      return;
    }
  }

  if (!server || !server->oauth2 || !server->oauth2->enabled() || guards_itself(req.url)) {
    return;
  }
  const auto authenticated = server->oauth2->authenticate(req, res);
  if (!authenticated) {
    res.end();
    return;
  }
  ctx.subject = authenticated->claims.sub;
  if (!server->oauth2->require_any_scope(authenticated->claims, res, scopes_for(req.method, req.url))) {
    res.end();
  }
}

void rest_gate::after_handle(crow::request &req, crow::response &res, context &ctx) {
  if (server) {
    record_change(*server, req, res, ctx.subject);
  }
  const bool v2_route = is_protected_v2_route(req.url);
  const bool protected_mode =
      protected_gate && protected_gate->config.enabled;
  if (v2_route) {
    if (ctx.request_ref.empty()) {
      ctx.request_ref =
          verified_request_verifier::sanitize_or_generate_request_ref(
              req.get_header_value("X-PACS-Request-Ref"));
    }
    ensure_v2_headers(res, ctx.request_ref);
    if (res.code != 200) {
      res.headers.erase("X-PACS-Release-Ref");
    }
    suppress_head_body(req, res);
  } else if (protected_mode) {
    suppress_head_body(req, res);
  }

  const rest_server_config *config = server ? server->config : nullptr;
  if (config == nullptr || !config->enable_cors ||
      config->cors_allowed_origins.empty()) {
    return;
  }

  if (v2_route || protected_mode) {
    if (!is_single_reviewed_origin(config->cors_allowed_origins)) {
      // Never emit wildcard or unreviewed multi-origin CORS headers on
      // protected routes.
      res.headers.erase("Access-Control-Allow-Origin");
      res.headers.erase("Access-Control-Allow-Credentials");
      return;
    }
    if (res.get_header_value("Vary").empty()) {
      res.add_header("Vary", "Origin");
    }
    const std::string req_origin = req.get_header_value("Origin");
    const bool origin_allowed =
        req.method == crow::HTTPMethod::OPTIONS || req_origin.empty() ||
        req_origin == config->cors_allowed_origins;
    if (origin_allowed) {
      if (res.get_header_value("Access-Control-Allow-Origin").empty()) {
        res.add_header("Access-Control-Allow-Origin",
                       config->cors_allowed_origins);
      }
      if (v2_route &&
          res.get_header_value("Access-Control-Expose-Headers").empty()) {
        res.add_header(
            "Access-Control-Expose-Headers",
            "X-PACS-Contract-Version, X-PACS-Request-Ref, X-PACS-Release-Ref");
      }
    } else {
      res.headers.erase("Access-Control-Allow-Origin");
    }
    if (req.method == crow::HTTPMethod::OPTIONS && res.code < 300) {
      res.add_header("Access-Control-Allow-Methods",
                     v2_route ? "GET, OPTIONS"
                              : "GET, HEAD, POST, PUT, DELETE, OPTIONS");
      res.add_header(
          "Access-Control-Allow-Headers",
          "Accept, Authorization, Content-Type, X-PACS-Organization, "
          "X-PACS-Purpose, X-PACS-Recipient, X-PACS-Policy-Revision, "
          "X-PACS-Request-Ref");
      res.add_header("Access-Control-Max-Age", "86400");
    }
    return;
  }

  // Legacy (non-protected) CORS behavior preserved unchanged.
  if (res.get_header_value("Access-Control-Allow-Origin").empty()) {
    res.add_header("Access-Control-Allow-Origin", config->cors_allowed_origins);
  }
  if (req.method == crow::HTTPMethod::OPTIONS && res.code < 300) {
    res.add_header("Access-Control-Allow-Methods",
                   "GET, HEAD, POST, PUT, DELETE, OPTIONS");
    res.add_header("Access-Control-Allow-Headers",
                   "Accept, Authorization, Content-Type");
    res.add_header("Access-Control-Max-Age", "86400");
  }
}

} // namespace kcenon::pacs::web
