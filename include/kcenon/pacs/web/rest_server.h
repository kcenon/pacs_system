// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file rest_server.h
 * @brief REST API server for PACS administration
 *
 * This file provides the rest_server class that implements a REST API
 * server using the Crow framework for PACS system administration and
 * monitoring.
 *
 * @copyright Copyright (c) 2025
 * @license MIT
 * @author kcenon
 * @since 1.0.0
 */

#pragma once

#include "rest_config.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// Forward declarations for PACS monitoring
namespace kcenon::pacs::monitoring {
class health_checker;
class pacs_metrics;
} // namespace kcenon::pacs::monitoring

namespace kcenon::pacs::security {
class access_control_manager;
} // namespace kcenon::pacs::security

namespace kcenon::pacs::web::auth {
struct oauth2_config;
class oauth2_middleware;
class jwks_provider;
} // namespace kcenon::pacs::web::auth

namespace kcenon::pacs::storage {
class index_database;
class file_storage;
class release_approval_store;
struct release_approval_request;
struct patient_access_scope;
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

class patient_disclosure_policy;
class verified_request_context;
class release_permit;
enum class protected_transport_fault : uint8_t;

/**
 * @class rest_server
 * @brief REST API server for PACS administration and monitoring
 *
 * The rest_server class provides a REST API for:
 * - System health status and metrics
 * - Configuration management
 * - Future: Patient/Study browsing, Worklist management
 *
 * @par Example
 * @code
 * #include <kcenon/pacs/web/rest_server.h>
 *
 * rest_server_config config;
 * config.port = 8080;
 * config.concurrency = 4;
 *
 * rest_server server(config);
 * server.set_health_checker(health_checker_instance);
 * server.set_metrics_provider(metrics_instance);
 *
 * server.start_async();  // Non-blocking
 * // ... do other work ...
 * server.stop();
 * @endcode
 */
class rest_server {
public:
  /**
   * @brief Construct REST server with default configuration
   */
  rest_server();

  /**
   * @brief Construct REST server with custom configuration
   * @param config Server configuration
   */
  explicit rest_server(const rest_server_config &config);

  /**
   * @brief Destructor - stops server if running
   */
  ~rest_server();

  /// Non-copyable
  rest_server(const rest_server &) = delete;
  rest_server &operator=(const rest_server &) = delete;

  /// Movable
  rest_server(rest_server &&other) noexcept;
  rest_server &operator=(rest_server &&other) noexcept;

  // =========================================================================
  // Configuration
  // =========================================================================

  /**
   * @brief Get current configuration
   * @return Current server configuration
   */
  [[nodiscard]] const rest_server_config &config() const noexcept;

  /**
   * @brief Update configuration (requires restart to apply)
   * @param config New configuration
   */
  void set_config(const rest_server_config &config);

  // =========================================================================
  // Integration
  // =========================================================================

  /**
   * @brief Set health checker for /api/v1/system/status endpoint
   * @param checker Health checker instance
   */
  void set_health_checker(std::shared_ptr<monitoring::health_checker> checker);

  /**
   * @brief Set metrics provider for /api/v1/system/metrics endpoint
   * @param metrics Metrics instance
   */
  void set_metrics_provider(std::shared_ptr<monitoring::pacs_metrics> metrics);

  /**
   * @brief Set access control manager for security
   * @param manager Access control manager instance
   */
  void set_access_control_manager(
      std::shared_ptr<security::access_control_manager> manager);

  /**
   * @brief Set index database for patient/study/series endpoints
   * @param database Index database instance
   */
  void set_database(std::shared_ptr<storage::index_database> database);

  /**
   * @brief Set file storage for DICOM instance persistence (STOW-RS)
   * @param storage File storage instance
   */
  void set_file_storage(std::shared_ptr<storage::file_storage> storage);

  /**
   * @brief Set remote node manager for remote PACS node management
   * @param manager Remote node manager instance
   */
  void set_node_manager(std::shared_ptr<client::remote_node_manager> manager);

  /**
   * @brief Set job manager for async DICOM operations
   * @param manager Job manager instance
   */
  void set_job_manager(std::shared_ptr<client::job_manager> manager);

  /**
   * @brief Set routing manager for auto-forwarding rules
   * @param manager Routing manager instance
   */
  void set_routing_manager(std::shared_ptr<client::routing_manager> manager);

  /**
   * @brief Set sync manager for remote synchronization endpoints
   * @param manager Sync manager instance
   */
  void set_sync_manager(std::shared_ptr<client::sync_manager> manager);

  /**
   * @brief Set prefetch manager for proactive prior-study retrieval endpoints
   * @param manager Prefetch manager instance
   */
  void set_prefetch_manager(std::shared_ptr<client::prefetch_manager> manager);

  /**
   * @brief Set AI result handler for inference result ingestion and queries
   * @param handler AI result handler instance
   */
  void set_ai_result_handler(std::shared_ptr<ai::ai_result_handler> handler);

  /**
   * @brief Set DICOM server for live association management
   * @param server DICOM server instance
   */
  void set_dicom_server(std::shared_ptr<network::dicom_server> server);

  /**
   * @brief Set the DICOM server for association statistics, when it is the v2 server
   * @param server Shared pointer to the server
   */
  void set_dicom_server_v2(std::shared_ptr<network::v2::dicom_server_v2> server);

  /**
   * @brief Set OAuth 2.0 middleware for DICOMweb endpoint authorization
   * @param middleware OAuth 2.0 middleware instance
   */
  void set_oauth2_middleware(
      std::shared_ptr<auth::oauth2_middleware> middleware);

  /**
   * @brief Set disclosure policy evaluator for opt-in protected /api/v2 reads
   * @param policy Disclosure policy evaluator (owned privately inside impl)
   */
  void set_patient_disclosure_policy(
      std::shared_ptr<patient_disclosure_policy> policy);

  /**
   * @brief Set dedicated FULL-sync approval store for protected /api/v2 reads
   * @param store Dedicated release_approvals.db store (owned privately inside impl)
   */
  void set_release_approval_store(
      std::shared_ptr<storage::release_approval_store> store);

  /**
   * @brief Register an optional context observer for concurrent isolation tests
   * @param observer Callback invoked with each verified per-request context
   */
  void set_protected_context_observer(
      std::function<void(const verified_request_context &,
                         const storage::patient_access_scope &)>
          observer);

  /**
   * @brief Register an optional pre-approval barrier hook for ordering tests
   * @param barrier Callback invoked right before durable approval commit
   */
  void set_protected_approval_barrier(
      std::function<void(const storage::release_approval_request &)> barrier);

  /**
   * @brief Register an optional post-approval hook for binding/mutation tests
   * @param hook Callback invoked after durable approval commit and before output
   */
  void set_protected_post_approval_hook(
      std::function<void(const release_permit &)> hook);

  /**
   * @brief Arm a deterministic transport/serializer fault for protected reads
   * @param fault Fault kind to inject
   * @param one_shot Whether fault auto-clears after first hit
   */
  void arm_protected_transport_fault(protected_transport_fault fault,
                                     bool one_shot = true);

  /**
   * @brief Clear any armed protected read transport fault
   */
  void clear_protected_transport_fault();

  /**
   * @brief Observe whether the protected read storage currently holds a read lock
   * @return true if an active read snapshot lock is held
   */
  [[nodiscard]] bool has_active_protected_read_lock() const noexcept;

  /**
   * @brief Issue a session-bound patient_ref for deterministic detail tests
   * @param ctx Verified request context for the target session
   * @param patient_pk Internal patient primary key
   * @param override_expires_at_epoch_s Optional expiry override (0 = ctx expiry)
   * @return Session-bound opaque patient_ref token (empty if service inactive)
   */
  [[nodiscard]] std::string issue_protected_patient_ref(
      const verified_request_context &ctx,
      int64_t patient_pk,
      int64_t override_expires_at_epoch_s = 0);

  /**
   * @brief Atomically halt all protected /api/v2 patient disclosures
   */
  void stop_protected_reads() noexcept;

  /**
   * @brief Check whether emergency stop for protected reads is active
   * @return true if stop_protected_reads() has been triggered
   */
  [[nodiscard]] bool protected_reads_stopped() const noexcept;

  // =========================================================================
  // Lifecycle
  // =========================================================================

  /**
   * @brief Start the server (blocking)
   *
   * This method blocks until stop() is called from another thread.
   */
  void start();

  /**
   * @brief Start the server (non-blocking)
   *
   * Starts the server in a background thread and returns once it accepts
   * connections. If the server fails to start (for example, the port is in
   * use), returns with is_running() false.
   */
  void start_async();

  /**
   * @brief Stop the server
   *
   * Gracefully shuts down the server and joins the server thread. Safe to
   * call multiple times, right after start_async(), and after a failed start.
   */
  void stop();

  /**
   * @brief Check if server is currently running
   * @return true if server is running
   */
  [[nodiscard]] bool is_running() const noexcept;

  /**
   * @brief Wait for server to stop
   *
   * Blocks until the server has completely stopped.
   * Only valid after start_async() was called. Another thread may call
   * stop() meanwhile.
   */
  void wait();

  /**
   * @brief Get the actual port the server is listening on
   * @return Port number, or 0 if not running
   */
  [[nodiscard]] std::uint16_t port() const noexcept;

private:
  struct impl;
  std::unique_ptr<impl> impl_;
};

} // namespace kcenon::pacs::web
