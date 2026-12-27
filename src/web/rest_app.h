// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file rest_app.h
 * @brief The Crow application type of rest_server, with one gate in front of every route
 *
 * Private to pacs_web. A check each route has to remember is a check some route forgets, so the
 * REST API is gated here instead: a new route starts out protected.
 */

#pragma once

// IMPORTANT: Include Crow FIRST before any PACS headers to avoid forward
// declaration conflicts
#include "crow.h"

#include "kcenon/pacs/storage/scoped_patient_storage.h"
#include "kcenon/pacs/web/protected_patient_read.h"
#include "kcenon/pacs/web/rest_config.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>

namespace kcenon::pacs::web {

struct rest_server_context;

/**
 * @brief Private gate configuration for protected /api/v2 routes
 *
 * Owned by rest_server::impl and attached directly to rest_gate, never stored
 * inside shared rest_server_context.
 */
struct protected_gate_state {
  protected_patient_read_config config;
  std::shared_ptr<patient_disclosure_policy> policy;
  std::shared_ptr<std::atomic<bool>> emergency_stopped;
};

/**
 * @brief Runs around every route of rest_server
 *
 * With OAuth 2.0 enabled, a request to the REST API needs a valid token holding a scope that allows
 * it, whatever the route. Without OAuth 2.0 the gate lets everything through, which is why pacs_server
 * refuses to serve the REST API without it. DICOMweb, WADO-URI and the metrics routes keep their own
 * scopes and check them themselves.
 *
 * When protected_patient_read.enabled is set, /api/v2 routes fail closed unless OAuth 2.0,
 * mandatory exp > 0, session revocation, purpose, recipient, organization, and policy revision
 * all verify, constructing a per-request immutable verified_request_context without the bearer token.
 *
 * It also answers CORS preflight, since Crow replies to OPTIONS itself before any route runs, and
 * writes every change to the REST API, and every refused attempt at one, to the audit trail.
 */
struct rest_gate {
  struct context {
    /// Who the token names, once the gate has checked it
    std::string subject;

    /// Correlation identifier echoed in X-PACS-Request-Ref for /api/v2/*
    std::string request_ref;

    /// Immutable verified per-request authority for /api/v2/* handlers
    std::optional<verified_request_context> verified_context;

    /// Resolved access scope paired with verified_context
    std::optional<storage::patient_access_scope> verified_scope;
  };

  void before_handle(crow::request &req, crow::response &res, context &ctx);
  void after_handle(crow::request &req, crow::response &res, context &ctx);

  /// Set once, before the application runs
  std::shared_ptr<rest_server_context> server;

  /// Attached privately by rest_server::impl only when protected reads are enabled
  std::shared_ptr<protected_gate_state> protected_gate;
};

/// The application every endpoint of rest_server registers with
using rest_app = crow::App<rest_gate>;

} // namespace kcenon::pacs::web
