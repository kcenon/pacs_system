// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file security_endpoints.cpp
 * @brief Security API endpoints implementation
 *
 * @copyright Copyright (c) 2025
 * @license MIT
 */

#include "kcenon/pacs/web/endpoints/security_endpoints.h"

#include "../rest_app.h"
#include "kcenon/pacs/security/access_control_manager.h"
#include "kcenon/pacs/security/role.h"
#include "kcenon/pacs/security/user.h"
#include "kcenon/pacs/web/rest_types.h"

namespace kcenon::pacs::web::endpoints {

namespace {

template <typename App>
void add_routes(App &app, std::shared_ptr<rest_server_context> ctx) {

  // POST /api/v1/security/users - Create a new user
  CROW_ROUTE(app, "/api/v1/security/users")
      .methods(crow::HTTPMethod::POST)([ctx](const crow::request &req) {
        crow::response res;
        res.add_header("Content-Type", "application/json");

        if (!ctx->security_manager) {
          res.body = make_error_json("SECURITY_UNAVAILABLE",
                                     "Security manager not configured");
          res.code = 503;
          return res;
        }

        auto x = crow::json::load(req.body);
        if (!x) {
          res.body = make_error_json("INVALID_JSON", "Invalid JSON body");
          res.code = 400;
          return res;
        }

        if (!x.has("username") || !x.has("id")) {
          res.body =
              make_error_json("MISSING_FIELDS", "Username and ID are required");
          res.code = 400;
          return res;
        }

        kcenon::pacs::security::User user;
        user.id = x["id"].s();
        user.username = x["username"].s();
        user.active = true; // Default to active

        auto result = ctx->security_manager->create_user(user);
        if (result.is_err()) {
          res.body = make_error_json(
              "CREATE_FAILED", "Failed to create user"); // In real app, expose
                                                         // inner error safely
          res.code = 500;
        } else {
          res.body = make_success_json("User created");
          res.code = 201;
        }
        return res;
      });

  // POST /api/v1/security/users/<id>/roles - Assign role to user
  CROW_ROUTE(app, "/api/v1/security/users/<string>/roles")
      .methods(crow::HTTPMethod::POST)([ctx](const crow::request &req,
                                             std::string user_id) {
        crow::response res;
        res.add_header("Content-Type", "application/json");

        if (!ctx->security_manager) {
          res.body = make_error_json("SECURITY_UNAVAILABLE",
                                     "Security manager not configured");
          res.code = 503;
          return res;
        }

        auto x = crow::json::load(req.body);
        if (!x || !x.has("role")) {
          res.body = make_error_json("INVALID_REQUEST", "Role is required");
          res.code = 400;
          return res;
        }

        std::string role_str = x["role"].s();
        auto role_opt = kcenon::pacs::security::parse_role(role_str);
        if (!role_opt) {
          res.body = make_error_json("INVALID_ROLE", "Invalid role specified");
          res.code = 400;
          return res;
        }

        auto result = ctx->security_manager->assign_role(user_id, *role_opt);
        if (result.is_err()) {
          // Could distinguish user not found vs other errors
          res.body = make_error_json("ASSIGN_FAILED", "Failed to assign role");
          res.code = 500;
        } else {
          res.body = make_success_json("Role assigned");
          res.code = 200;
        }
        return res;
      });
}

} // namespace

void register_security_endpoints_impl(crow::SimpleApp &app, std::shared_ptr<rest_server_context> ctx) {
  add_routes(app, std::move(ctx));
}

void register_security_endpoints_impl(rest_app &app, std::shared_ptr<rest_server_context> ctx) {
  add_routes(app, std::move(ctx));
}

} // namespace kcenon::pacs::web::endpoints
