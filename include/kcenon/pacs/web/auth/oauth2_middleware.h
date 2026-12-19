// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file oauth2_middleware.h
 * @brief OAuth 2.0 middleware for DICOMweb endpoint authorization
 *
 * Provides Bearer token extraction, JWT validation, scope-based access
 * control, and integration with the existing RBAC system. When OAuth 2.0
 * is disabled, falls back to X-User-ID header authentication.
 *
 * @see RFC 6749 - OAuth 2.0 Authorization Framework
 * @see Issue #852 - Implement OAuth 2.0 authorization for DICOMweb endpoints
 * @author kcenon
 * @since 1.0.0
 */

#pragma once

#include "kcenon/pacs/web/auth/jwks_provider.h"
#include "kcenon/pacs/web/auth/jwt_validator.h"
#include "kcenon/pacs/web/auth/oauth2_config.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Forward declarations
namespace crow {
struct request;
struct response;
}  // namespace crow

namespace kcenon::pacs::security {
class access_control_manager;
}  // namespace kcenon::pacs::security

// user_context must be fully defined for std::optional<user_context>
#include "kcenon/pacs/security/user_context.h"

namespace kcenon::pacs::web::auth {

// =============================================================================
// DICOMweb OAuth Scopes
// =============================================================================

/**
 * @brief Standard OAuth 2.0 scopes for DICOMweb operations
 */
namespace dicomweb_scopes {
constexpr std::string_view read = "dicomweb.read";
constexpr std::string_view search = "dicomweb.search";
constexpr std::string_view write = "dicomweb.write";
constexpr std::string_view delete_resource = "dicomweb.delete";
}  // namespace dicomweb_scopes

/**
 * @brief OAuth 2.0 scopes for the REST API under /api/v1
 *
 * write includes reading. admin covers settings, accounts, the audit trail and deleting a study.
 */
namespace rest_scopes {
constexpr std::string_view read = "pacs.read";
constexpr std::string_view write = "pacs.write";
constexpr std::string_view admin = "pacs.admin";
}  // namespace rest_scopes

// =============================================================================
// Authentication Result
// =============================================================================

/**
 * @brief Result of a successful OAuth 2.0 authentication
 *
 * Contains both the user context (for RBAC) and the validated JWT claims
 * (for scope checking). This ensures thread-safe authentication by
 * returning all state from authenticate() instead of caching it.
 */
struct auth_result {
    security::user_context context;
    jwt_claims claims;
};

// =============================================================================
// OAuth 2.0 Middleware
// =============================================================================

/**
 * @brief OAuth 2.0 middleware for DICOMweb endpoint authorization
 *
 * When OAuth 2.0 is enabled, the middleware:
 * 1. Extracts the Bearer token from the Authorization header
 * 2. Decodes and validates the JWT (issuer, audience, expiration)
 * 3. Verifies the token signature using JWKS keys
 * 4. Checks required scopes for the DICOMweb operation
 * 5. Creates a user_context for the downstream endpoint
 *
 * When OAuth 2.0 is disabled, the middleware is a no-op and the system
 * falls back to the existing X-User-ID header-based authentication.
 *
 * @par Example:
 * @code
 * oauth2_config config;
 * config.enabled = true;
 * config.issuer = "https://auth.example.com";
 *
 * oauth2_middleware middleware(config);
 * middleware.set_jwks_provider(jwks);
 *
 * // In endpoint handler:
 * auto result = middleware.authenticate(req, res);
 * if (!result) return res;  // Error response already set
 *
 * if (!middleware.require_scope(result->claims, res, dicomweb_scopes::read)) {
 *     return res;  // 403 Forbidden
 * }
 * @endcode
 */
class oauth2_middleware {
public:
    /**
     * @brief Construct middleware with OAuth 2.0 configuration
     * @param config The OAuth 2.0 configuration
     */
    explicit oauth2_middleware(const oauth2_config& config);

    /**
     * @brief Set the JWKS provider for signature verification
     * @param provider Shared pointer to JWKS provider
     */
    void set_jwks_provider(std::shared_ptr<jwks_provider> provider);

    /**
     * @brief Set the access control manager for RBAC integration
     * @param manager Shared pointer to access control manager
     */
    void set_access_control_manager(
        std::shared_ptr<security::access_control_manager> manager);

    /**
     * @brief Authenticate a request using OAuth 2.0 Bearer token
     *
     * Extracts the Bearer token, validates JWT claims, verifies the
     * signature, and creates an auth_result containing both the
     * user_context and validated claims. On failure, sets an
     * appropriate error response (401 or 403).
     *
     * @param req The HTTP request
     * @param res The HTTP response (set on error)
     * @return auth_result on success, std::nullopt on failure
     */
    [[nodiscard]] std::optional<auth_result> authenticate(
        const crow::request& req, crow::response& res) const;

    /**
     * @brief Check if the authenticated request has a required scope
     *
     * Must be called after authenticate(). Returns false and sets 403
     * response if the required scope is missing.
     *
     * @param claims JWT claims from a previously validated token
     * @param res The HTTP response (set on failure)
     * @param required_scope The required OAuth scope
     * @return true if the scope is present
     */
    [[nodiscard]] bool require_scope(
        const jwt_claims& claims,
        crow::response& res,
        std::string_view required_scope) const;

    /**
     * @brief Check if the request has any of the required scopes
     *
     * @param claims JWT claims from a previously validated token
     * @param res The HTTP response (set on failure)
     * @param required_scopes List of acceptable scopes
     * @return true if at least one scope is present
     */
    [[nodiscard]] bool require_any_scope(
        const jwt_claims& claims,
        crow::response& res,
        const std::vector<std::string>& required_scopes) const;

    /**
     * @brief Check if OAuth 2.0 is enabled
     */
    [[nodiscard]] bool enabled() const noexcept;

    /**
     * @brief Get the underlying JWT validator
     */
    [[nodiscard]] const jwt_validator& validator() const noexcept;

private:
    oauth2_config config_;
    jwt_validator validator_;
    std::shared_ptr<jwks_provider> jwks_provider_;
    std::shared_ptr<security::access_control_manager> security_manager_;

    /// Extract a copy of the Bearer token from the Authorization header
    [[nodiscard]] std::optional<std::string> extract_bearer_token(
        const crow::request& req) const;

    /// Verify token signature using JWKS keys
    [[nodiscard]] bool verify_signature(const jwt_token& token) const;

    /// Set 401 Unauthorized response
    static void set_unauthorized(crow::response& res,
                                 std::string_view message);

    /// Set 403 Forbidden response
    static void set_forbidden(crow::response& res,
                              std::string_view message);
};

}  // namespace kcenon::pacs::web::auth
