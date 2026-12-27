// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_endpoints.cpp
 * @brief Protected /api/v2 endpoint registration injected with narrow read service only
 *
 * Notice that this translation unit intentionally does NOT depend on
 * `rest_server_context`, `index_database`, or `patient_record`. Handlers receive
 * only the per-request `verified_request_context` produced by `rest_gate` and
 * the narrow `protected_patient_read_service` injected by `rest_server::impl`.
 *
 * When `allow_external_disclosure` is false (default), handlers preserve the
 * W05 fail-closed invariant (`503 DISCLOSURE_DISABLED`, 0 protected bytes).
 * When `allow_external_disclosure` is true, handlers execute the W08/W09
 * pre-transfer approval and single-use `release_permit` pipeline.
 *
 * @see kcenon/pacs_system#1391 (PHI W05)
 * @see kcenon/pacs_system#1394 (PHI W08)
 * @see kcenon/pacs_system#1395 (PHI W09)
 */

// IMPORTANT: Include Crow FIRST before any PACS headers to avoid forward
// declaration conflicts
#include "crow.h"

#ifdef DELETE
#undef DELETE
#endif

#include "../rest_app.h"

#include "kcenon/pacs/web/protected_patient_read.h"
#include "kcenon/pacs/web/rest_types.h"

#include <cstddef>
#include <memory>
#include <string>

namespace kcenon::pacs::web::endpoints {

namespace {

[[nodiscard]] auto compute_header_bytes(const crow::request &req) noexcept
    -> std::size_t {
  std::size_t total = 0u;
  for (const auto &[name, value] : req.headers) {
    total += name.size() + value.size() + 4u;  // ": " + "\r\n"
  }
  return total;
}

void apply_common_v2_headers(crow::response &res,
                             const rest_gate::context &gate_ctx) {
  res.add_header("Content-Type", "application/json");
  res.add_header("Cache-Control", "no-store");
  res.add_header("Pragma", "no-cache");
  res.add_header("X-PACS-Contract-Version", "2.0");
  if (!gate_ctx.request_ref.empty()) {
    res.add_header("X-PACS-Request-Ref", gate_ctx.request_ref);
  }
}

auto finalize_v2_response(
    const crow::request &req,
    const rest_gate::context &gate_ctx,
    protected_http_response &&outcome) -> crow::response {
  crow::response res;
  apply_common_v2_headers(res, gate_ctx);
  res.code = outcome.status_code;

  if (outcome.status_code == 200 && outcome.release_ref.has_value() &&
      !outcome.release_ref->empty()) {
    res.add_header("X-PACS-Release-Ref", *outcome.release_ref);
  }
  if (outcome.truncate_connection || outcome.drop_connection_without_response) {
    res.add_header("Connection", "close");
  }

  if (req.method == crow::HTTPMethod::HEAD) {
    res.body.clear();
    res.skip_body = true;
  } else {
    res.body = std::move(outcome.body);
  }
  return res;
}

auto make_head_method_not_allowed(
    const rest_gate::context &gate_ctx) -> crow::response {
  crow::response res;
  apply_common_v2_headers(res, gate_ctx);
  res.code = 405;
  res.add_header("Allow", "GET, OPTIONS");
  res.body.clear();
  res.skip_body = true;
  return res;
}

auto check_gate_and_w05_mode(
    rest_app &app,
    const crow::request &req,
    const std::shared_ptr<protected_patient_read_service> &service,
    crow::response &early_res) -> bool {
  const auto &gate_ctx = app.get_context<rest_gate>(req);
  if (!gate_ctx.verified_context.has_value() ||
      !gate_ctx.verified_scope.has_value()) {
    apply_common_v2_headers(early_res, gate_ctx);
    early_res.code = 401;
    early_res.add_header("WWW-Authenticate", "Bearer");
    if (req.method == crow::HTTPMethod::HEAD) {
      early_res.body.clear();
      early_res.skip_body = true;
    } else {
      early_res.body = make_error_json("UNAUTHORIZED",
                                       "Verified request context is required");
    }
    return false;
  }

  if (!service) {
    apply_common_v2_headers(early_res, gate_ctx);
    early_res.code = 503;
    if (req.method == crow::HTTPMethod::HEAD) {
      early_res.body.clear();
      early_res.skip_body = true;
    } else {
      early_res.body = make_error_json(
          "SERVICE_UNAVAILABLE", "Protected patient read service unavailable");
    }
    return false;
  }

  if (service->is_stopped()) {
    apply_common_v2_headers(early_res, gate_ctx);
    early_res.code = 503;
    if (req.method == crow::HTTPMethod::HEAD) {
      early_res.body.clear();
      early_res.skip_body = true;
    } else {
      early_res.body = make_error_json(
          "PROTECTED_READS_STOPPED",
          "Protected patient reads are halted by emergency stop");
    }
    return false;
  }

  if (!service->config().allow_external_disclosure) {
    service->notify_observer(*gate_ctx.verified_context,
                             *gate_ctx.verified_scope);
    apply_common_v2_headers(early_res, gate_ctx);
    early_res.code = 503;
    if (req.method == crow::HTTPMethod::HEAD) {
      early_res.body.clear();
      early_res.skip_body = true;
    } else {
      early_res.body = make_error_json(
          "DISCLOSURE_DISABLED",
          "External protected patient disclosure requires pre-transfer approval");
    }
    return false;
  }

  return true;
}

}  // namespace

void register_protected_patient_endpoints_impl(
    rest_app &app, std::shared_ptr<protected_patient_read_service> service) {
  CROW_ROUTE(app, "/api/v2/capabilities")
      .methods(crow::HTTPMethod::GET, crow::HTTPMethod::HEAD)(
          [&app, service](const crow::request &req) {
            crow::response early;
            if (!check_gate_and_w05_mode(app, req, service, early)) {
              return early;
            }
            const auto &gate_ctx = app.get_context<rest_gate>(req);
            auto outcome = service->handle_capabilities(
                *gate_ctx.verified_context, req.raw_url,
                compute_header_bytes(req));
            return finalize_v2_response(req, gate_ctx, std::move(outcome));
          });

  CROW_ROUTE(app, "/api/v2/dashboard/counts")
      .methods(crow::HTTPMethod::GET, crow::HTTPMethod::HEAD)(
          [&app, service](const crow::request &req) {
            crow::response early;
            if (!check_gate_and_w05_mode(app, req, service, early)) {
              return early;
            }
            const auto &gate_ctx = app.get_context<rest_gate>(req);
            if (req.method == crow::HTTPMethod::HEAD) {
              return make_head_method_not_allowed(gate_ctx);
            }
            auto outcome = service->handle_counts(
                *gate_ctx.verified_context, req.raw_url,
                compute_header_bytes(req));
            return finalize_v2_response(req, gate_ctx, std::move(outcome));
          });

  CROW_ROUTE(app, "/api/v2/patients")
      .methods(crow::HTTPMethod::GET, crow::HTTPMethod::HEAD)(
          [&app, service](const crow::request &req) {
            crow::response early;
            if (!check_gate_and_w05_mode(app, req, service, early)) {
              return early;
            }
            const auto &gate_ctx = app.get_context<rest_gate>(req);
            if (req.method == crow::HTTPMethod::HEAD) {
              return make_head_method_not_allowed(gate_ctx);
            }
            auto outcome = service->handle_list(
                *gate_ctx.verified_context, req.raw_url,
                compute_header_bytes(req));
            return finalize_v2_response(req, gate_ctx, std::move(outcome));
          });

  CROW_ROUTE(app, "/api/v2/patients/<string>")
      .methods(crow::HTTPMethod::GET, crow::HTTPMethod::HEAD)(
          [&app, service](const crow::request &req,
                          const std::string &patient_ref) {
            crow::response early;
            if (!check_gate_and_w05_mode(app, req, service, early)) {
              return early;
            }
            const auto &gate_ctx = app.get_context<rest_gate>(req);
            if (req.method == crow::HTTPMethod::HEAD) {
              return make_head_method_not_allowed(gate_ctx);
            }
            auto outcome = service->handle_detail(
                *gate_ctx.verified_context, patient_ref, req.raw_url,
                compute_header_bytes(req));
            return finalize_v2_response(req, gate_ctx, std::move(outcome));
          });
}

}  // namespace kcenon::pacs::web::endpoints
