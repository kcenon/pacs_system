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
 * External disclosure remains fail-closed (`503 DISCLOSURE_DISABLED`, 0 protected
 * bytes) until W08 pre-transfer approval release gating is active.
 *
 * @see kcenon/pacs_system#1391 (PHI W05)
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

#include <memory>
#include <string>

namespace kcenon::pacs::web::endpoints {

namespace {

auto make_v2_fail_closed_response(
    rest_app &app,
    const crow::request &req,
    const std::shared_ptr<protected_patient_read_service> &service)
    -> crow::response {
  crow::response res;
  res.add_header("Content-Type", "application/json");
  res.add_header("Cache-Control", "no-store");
  res.add_header("Pragma", "no-cache");
  res.add_header("X-PACS-Contract-Version", "2.0");

  const auto &gate_ctx = app.get_context<rest_gate>(req);
  if (!gate_ctx.request_ref.empty()) {
    res.add_header("X-PACS-Request-Ref", gate_ctx.request_ref);
  }

  if (!gate_ctx.verified_context.has_value() ||
      !gate_ctx.verified_scope.has_value()) {
    res.code = 401;
    res.add_header("WWW-Authenticate", "Bearer");
    res.body = make_error_json("UNAUTHORIZED",
                               "Verified request context is required");
    return res;
  }

  if (!service) {
    res.code = 503;
    res.body = make_error_json("SERVICE_UNAVAILABLE",
                               "Protected patient read service unavailable");
    return res;
  }

  if (service->is_stopped()) {
    res.code = 503;
    res.body = make_error_json(
        "PROTECTED_READS_STOPPED",
        "Protected patient reads are halted by emergency stop");
    return res;
  }

  service->notify_observer(*gate_ctx.verified_context, *gate_ctx.verified_scope);

  // W05 invariant: leave external disclosure disabled until W08 pre-transfer
  // approval gating and single-use permits are integrated.
  res.code = 503;
  res.body = make_error_json(
      "DISCLOSURE_DISABLED",
      "External protected patient disclosure requires pre-transfer approval");
  return res;
}

}  // namespace

void register_protected_patient_endpoints_impl(
    rest_app &app, std::shared_ptr<protected_patient_read_service> service) {
  CROW_ROUTE(app, "/api/v2/capabilities")
      .methods(crow::HTTPMethod::GET)([&app, service](const crow::request &req) {
        return make_v2_fail_closed_response(app, req, service);
      });

  CROW_ROUTE(app, "/api/v2/dashboard/counts")
      .methods(crow::HTTPMethod::GET)([&app, service](const crow::request &req) {
        return make_v2_fail_closed_response(app, req, service);
      });

  CROW_ROUTE(app, "/api/v2/patients")
      .methods(crow::HTTPMethod::GET)([&app, service](const crow::request &req) {
        return make_v2_fail_closed_response(app, req, service);
      });

  CROW_ROUTE(app, "/api/v2/patients/<string>")
      .methods(crow::HTTPMethod::GET)(
          [&app, service](const crow::request &req,
                          const std::string & /*patient_ref*/) {
            return make_v2_fail_closed_response(app, req, service);
          });
}

}  // namespace kcenon::pacs::web::endpoints
