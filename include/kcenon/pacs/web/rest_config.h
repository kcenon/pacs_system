// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file rest_config.h
 * @brief Configuration for REST API server
 *
 * This file provides configuration options for the REST API server
 * including bind address, port, concurrency, CORS, and TLS settings.
 *
 * @copyright Copyright (c) 2025
 * @license MIT
 * @author kcenon
 * @since 1.0.0
 */

#pragma once

#include <cstdint>
#include <string>

namespace kcenon::pacs::web {

/**
 * @enum protected_read_implementation_profile
 * @brief Internal read-model implementation profile for /api/v2 patient reads
 */
enum class protected_read_implementation_profile : std::uint8_t {
  /// Protected Baseline B (default): plain scoped_patient_row read model
  baseline_b = 0,

  /// Pilot Candidate C: zero-copy move-only phi<std::string> patient_name read model
  candidate_c = 1
};

/**
 * @struct protected_patient_read_config
 * @brief Opt-in configuration for protected /api/v2 patient read routes
 */
struct protected_patient_read_config {
  /// Register /api/v2/* protected read routes and gate on start_async() (opt-in)
  bool enabled{false};

  /// Allow external HTTP disclosure only after pre-transfer approval integration
  bool allow_external_disclosure{false};

  /// Close legacy /api/v1/patients* and direct QIDO-RS GET routes when enabled
  bool close_legacy_patient_routes{true};

  /// Active policy revision required for verified requests (empty fails closed)
  std::string required_policy_revision;

  /// Required disclosure purpose (empty fails closed when enabled)
  std::string required_purpose;

  /// Required downstream recipient (empty fails closed when enabled)
  std::string required_recipient;

  /// Optional required organization/tenant (when non-empty, must match token/header)
  std::string required_organization;

  /// Maximum total HTTP request header bytes accepted on protected routes
  std::size_t max_header_bytes{8192};

  /// Maximum raw request target/query length accepted on protected routes
  std::size_t max_query_bytes{2048};

  /// Maximum single JSON response body size in bytes (1 MiB)
  std::size_t max_response_body_bytes{1024 * 1024};

  /// Maximum concurrent in-flight protected read requests
  std::size_t max_concurrent_reads{64};

  /// Aggregate in-flight response byte budget across active reads (16 MiB)
  std::size_t max_inflight_response_bytes{16 * 1024 * 1024};

  /// Bounded capacity for session-bound opaque patient_ref mappings
  std::size_t max_session_refs{65536};

  /// Read-model implementation profile (Baseline B remains default unless explicitly opted into Candidate C)
  protected_read_implementation_profile implementation_profile{
      protected_read_implementation_profile::baseline_b};
};

/**
 * @struct rest_server_config
 * @brief Configuration options for the REST server
 */
struct rest_server_config {
  /// Address to bind the server to
  std::string bind_address{"0.0.0.0"};

  /// Port to listen on
  std::uint16_t port{8080};

  /// Number of worker threads for handling requests
  std::size_t concurrency{4};

  /// Enable CORS (Cross-Origin Resource Sharing) headers
  bool enable_cors{true};

  /// CORS allowed origins (empty = no Access-Control-Allow-Origin header, so no other origin may read responses)
  std::string cors_allowed_origins{"*"};

  /// Enable TLS/SSL encryption (future feature)
  bool enable_tls{false};

  /// Path to TLS certificate file
  std::string tls_cert_path;

  /// Path to TLS private key file
  std::string tls_key_path;

  /// Request timeout in seconds
  std::uint32_t request_timeout_seconds{30};

  /// Maximum request body size in bytes (default 10MB)
  std::size_t max_body_size{10 * 1024 * 1024};

  /// Serve the REST API under /api. With false, start_async() serves only DICOMweb and WADO-URI.
  /// Most /api routes check no credentials, so a host that needs authorization turns this off.
  bool enable_rest_api{true};

  /// Opt-in PHI protected patient read configuration (default: disabled)
  protected_patient_read_config protected_patient_read{};
};

} // namespace kcenon::pacs::web
