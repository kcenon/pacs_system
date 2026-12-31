// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file system_endpoints.h
 * @brief System API endpoints for REST server
 *
 * This file provides the system endpoints for health status, metrics,
 * and configuration management.
 *
 * @copyright Copyright (c) 2025
 * @license MIT
 * @author kcenon
 * @since 1.0.0
 */

#pragma once

#include <memory>

namespace kcenon::pacs::monitoring {
class health_checker;
class pacs_metrics;
} // namespace kcenon::pacs::monitoring

namespace kcenon::pacs::services::monitoring {
class database_metrics_service;
} // namespace kcenon::pacs::services::monitoring

namespace kcenon::pacs::security {
class access_control_manager;
} // namespace kcenon::pacs::security

namespace kcenon::pacs::web::auth {
class oauth2_middleware;
} // namespace kcenon::pacs::web::auth

namespace kcenon::pacs::storage {
class index_database;
class file_storage;
} // namespace kcenon::pacs::storage

namespace kcenon::pacs::network {
class dicom_server;
} // namespace kcenon::pacs::network

namespace kcenon::pacs::network::v2 {
class dicom_server_v2;
} // namespace kcenon::pacs::network::v2

namespace kcenon::pacs::client {
class remote_node_manager;
class job_manager;
class routing_manager;
class sync_manager;
class prefetch_manager;
} // namespace kcenon::pacs::client

namespace kcenon::pacs::ai {
class ai_result_handler;
} // namespace kcenon::pacs::ai

namespace kcenon::pacs::web {

struct rest_server_config;

/**
 * @struct rest_server_context
 * @brief Shared context for REST endpoints
 */
struct rest_server_context {
  /// Current server configuration (read-only)
  const rest_server_config *config{nullptr};

  /// Health checker for status endpoint
  std::shared_ptr<monitoring::health_checker> health_checker;

  /// Metrics provider for metrics endpoint
  std::shared_ptr<monitoring::pacs_metrics> metrics;

  /// Access control manager for security
  std::shared_ptr<security::access_control_manager> security_manager;

  /// Index database for patient/study/series data access
  std::shared_ptr<storage::index_database> database;

  /// File storage for DICOM instance persistence
  std::shared_ptr<storage::file_storage> file_storage;

  /// Remote node manager for remote PACS node management
  std::shared_ptr<client::remote_node_manager> node_manager;

  /// Job manager for async DICOM operations
  std::shared_ptr<client::job_manager> job_manager;

  /// Routing manager for auto-forwarding rules
  std::shared_ptr<client::routing_manager> routing_manager;

  /// Sync manager for remote PACS synchronization
  std::shared_ptr<client::sync_manager> sync_manager;

  /// Prefetch manager for proactive study retrieval
  std::shared_ptr<client::prefetch_manager> prefetch_manager;

  /// AI result handler for SR/SEG/PR ingestion and provenance queries
  std::shared_ptr<ai::ai_result_handler> ai_result_handler;

  /// DICOM server for live association management
  std::shared_ptr<network::dicom_server> dicom_server;

  /// Database metrics service for monitoring
  std::shared_ptr<services::monitoring::database_metrics_service> database_metrics;

  /// OAuth 2.0 middleware for DICOMweb endpoint authorization
  std::shared_ptr<auth::oauth2_middleware> oauth2;

  /// DICOM server for live association statistics, when it is the v2 server
  std::shared_ptr<network::v2::dicom_server_v2> dicom_server_v2;
};

namespace endpoints {

// Internal function - implementation in cpp file
// Registers system endpoints with the Crow app
// Called from rest_server.cpp

} // namespace endpoints

} // namespace kcenon::pacs::web
