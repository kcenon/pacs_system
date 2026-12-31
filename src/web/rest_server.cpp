// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file rest_server.cpp
 * @brief REST API server implementation
 *
 * @copyright Copyright (c) 2025
 * @license MIT
 */

// IMPORTANT: Include Crow FIRST before any PACS headers to avoid forward
// declaration conflicts
#include "crow.h"

#include "rest_app.h"

#include "kcenon/pacs/web/endpoints/annotation_endpoints.h"
#include "kcenon/pacs/web/endpoints/association_endpoints.h"
#include "kcenon/pacs/web/endpoints/audit_endpoints.h"
#include "kcenon/pacs/web/endpoints/dicomweb_endpoints.h"
#include "kcenon/pacs/web/endpoints/jobs_endpoints.h"
#include "kcenon/pacs/web/endpoints/key_image_endpoints.h"
#include "kcenon/pacs/web/endpoints/measurement_endpoints.h"
#include "kcenon/pacs/web/endpoints/metadata_endpoints.h"
#include "kcenon/pacs/web/endpoints/routing_endpoints.h"
#include "kcenon/pacs/web/endpoints/sync_endpoints.h"
#include "kcenon/pacs/web/endpoints/prefetch_endpoints.h"
#ifdef PACS_WITH_AI
#include "kcenon/pacs/web/endpoints/ai_endpoints.h"
#endif
#include "kcenon/pacs/web/endpoints/patient_endpoints.h"
#include "kcenon/pacs/web/endpoints/remote_nodes_endpoints.h"
#include "kcenon/pacs/web/endpoints/security_endpoints.h"
#include "kcenon/pacs/web/endpoints/series_endpoints.h"
#include "kcenon/pacs/web/endpoints/study_endpoints.h"
#include "kcenon/pacs/web/endpoints/system_endpoints.h"
#include "kcenon/pacs/web/endpoints/thumbnail_endpoints.h"
#include "kcenon/pacs/web/endpoints/viewer_state_endpoints.h"
#include "kcenon/pacs/web/endpoints/wado_uri_endpoints.h"
#include "kcenon/pacs/web/endpoints/worklist_endpoints.h"
#include "kcenon/pacs/storage/index_database.h"
#include "kcenon/pacs/storage/release_approval_store.h"
#include "kcenon/pacs/storage/scoped_patient_storage.h"
#include "kcenon/pacs/web/auth/oauth2_middleware.h"
#include "kcenon/pacs/web/protected_patient_read.h"
#include "kcenon/pacs/web/rest_config.h"
#include "kcenon/pacs/web/rest_server.h"
#include "kcenon/pacs/web/rest_types.h"

#ifdef PACS_WITH_MONITORING
#include "kcenon/pacs/monitoring/health_checker.h"
#include "kcenon/pacs/monitoring/health_json.h"
#include "kcenon/pacs/monitoring/pacs_metrics.h"
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <sstream>
#include <thread>

namespace kcenon::pacs::web {

// Forward declare internal registration functions
namespace endpoints {
void register_system_endpoints_impl(rest_app &app,
                                    std::shared_ptr<rest_server_context> ctx);
void register_patient_endpoints_impl(rest_app &app,
                                     std::shared_ptr<rest_server_context> ctx);
void register_study_endpoints_impl(rest_app &app,
                                   std::shared_ptr<rest_server_context> ctx);
void register_series_endpoints_impl(rest_app &app,
                                    std::shared_ptr<rest_server_context> ctx);
void register_worklist_endpoints_impl(rest_app &app,
                                      std::shared_ptr<rest_server_context> ctx);
void register_audit_endpoints_impl(rest_app &app,
                                   std::shared_ptr<rest_server_context> ctx);
void register_association_endpoints_impl(rest_app &app,
                                         std::shared_ptr<rest_server_context> ctx);
void register_dicomweb_endpoints_impl(rest_app &app,
                                      std::shared_ptr<rest_server_context> ctx);
void register_remote_nodes_endpoints_impl(rest_app &app,
                                          std::shared_ptr<rest_server_context> ctx);
void register_jobs_endpoints_impl(rest_app &app,
                                  std::shared_ptr<rest_server_context> ctx);
void register_routing_endpoints_impl(rest_app &app,
                                     std::shared_ptr<rest_server_context> ctx);
void register_sync_endpoints_impl(rest_app &app,
                                  std::shared_ptr<rest_server_context> ctx);
void register_prefetch_endpoints_impl(rest_app &app,
                                      std::shared_ptr<rest_server_context> ctx);
#ifdef PACS_WITH_AI
void register_ai_endpoints_impl(rest_app &app,
                                std::shared_ptr<rest_server_context> ctx);
#endif
void register_thumbnail_endpoints_impl(rest_app &app,
                                       std::shared_ptr<rest_server_context> ctx);
void register_metadata_endpoints_impl(rest_app &app,
                                      std::shared_ptr<rest_server_context> ctx);
void register_annotation_endpoints_impl(rest_app &app,
                                        std::shared_ptr<rest_server_context> ctx);
void register_measurement_endpoints_impl(rest_app &app,
                                         std::shared_ptr<rest_server_context> ctx);
void register_key_image_endpoints_impl(rest_app &app,
                                       std::shared_ptr<rest_server_context> ctx);
void register_viewer_state_endpoints_impl(rest_app &app,
                                          std::shared_ptr<rest_server_context> ctx);
void register_wado_uri_endpoints_impl(rest_app &app,
                                      std::shared_ptr<rest_server_context> ctx);
void register_storage_commitment_endpoints_impl(
    rest_app &app, std::shared_ptr<rest_server_context> ctx);
// Every build registers the security endpoints; the public header declares only the
// crow::SimpleApp overload.
void register_security_endpoints_impl(rest_app &app,
                                      std::shared_ptr<rest_server_context> ctx);
void register_protected_patient_endpoints_impl(
    rest_app &app, std::shared_ptr<protected_patient_read_service> service);
#ifdef PACS_WITH_DATABASE_SYSTEM
void register_metrics_endpoints_impl(rest_app &app,
                                     std::shared_ptr<rest_server_context> ctx);
#endif
} // namespace endpoints

/**
 * @brief Implementation details for rest_server
 */
struct rest_server::impl {
  rest_server_config config;
  std::shared_ptr<rest_server_context> context;
  std::unique_ptr<rest_app> app;
  std::thread server_thread;
  std::atomic<bool> running{false};
  std::atomic<std::uint16_t> actual_port{0};

  /// Set by stop(); the app's tick acts on it on Crow's I/O thread
  std::atomic<bool> stop_requested{false};
  std::mutex mutex;

  /// Serializes start(), start_async() and stop(); guards app and
  /// server_thread
  std::mutex lifecycle_mutex;

  /// Signals wait() when running turns false
  std::mutex run_mutex;
  std::condition_variable run_cv;

  /// Private protected-read dependencies (never exposed on shared rest_server_context)
  std::shared_ptr<patient_disclosure_policy> disclosure_policy;
  std::shared_ptr<storage::release_approval_store> approval_store;
  std::shared_ptr<std::atomic<bool>> protected_reads_stopped_flag{
      std::make_shared<std::atomic<bool>>(false)};
  protected_patient_read_service::context_observer protected_context_observer;
  protected_patient_read_service::approval_barrier_hook
      protected_approval_barrier;
  protected_patient_read_service::post_approval_hook
      protected_post_approval_hook;
  protected_transport_fault pending_transport_fault{
      protected_transport_fault::none};
  bool pending_transport_fault_one_shot{true};
  std::shared_ptr<protected_patient_read_service> protected_read_service;

  impl() : context(std::make_shared<rest_server_context>()) {}

  explicit impl(const rest_server_config &cfg)
      : config(cfg), context(std::make_shared<rest_server_context>()) {
    context->config = &config;
  }

  /// Mark the server stopped once app->run() has returned
  void set_stopped() {
    {
      std::lock_guard<std::mutex> lock(run_mutex);
      running = false;
    }
    run_cv.notify_all();
  }

  /// Wait until run() has started the server, failed to start it, or
  /// returned. Crow's stop() only stops a server that run() has already
  /// created, so calling it earlier races with run() and leaves the server
  /// running.
  void await_startup(rest_app &server_app) {
    while (server_app.wait_for_server_start(std::chrono::milliseconds(50)) ==
               std::cv_status::timeout &&
           running) {
    }
  }

  /// Crow's stop() writes a plain flag its accept loop reads on the I/O thread. Its tick runs on that
  /// thread, as its signal handler did, so stop() is called from there.
  void stop_from_io_thread(rest_app &server_app) {
    stop_requested = false;
    server_app.tick(std::chrono::milliseconds(50), [this, &server_app] {
      if (stop_requested.exchange(false)) {
        server_app.stop();
      }
    });
  }

  /// Join the server thread and free the app of a run() that has returned
  void release_finished_run() {
    if (server_thread.joinable()) {
      server_thread.join();
    }
    app.reset();
  }
};

rest_server::rest_server() : impl_(std::make_unique<impl>()) {}

rest_server::rest_server(const rest_server_config &config)
    : impl_(std::make_unique<impl>(config)) {}

rest_server::~rest_server() { stop(); }

rest_server::rest_server(rest_server &&other) noexcept = default;
rest_server &rest_server::operator=(rest_server &&other) noexcept = default;

const rest_server_config &rest_server::config() const noexcept {
  return impl_->config;
}

void rest_server::set_config(const rest_server_config &config) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->config = config;
  impl_->context->config = &impl_->config;
}

void rest_server::set_health_checker(
    std::shared_ptr<monitoring::health_checker> checker) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->health_checker = std::move(checker);
}

void rest_server::set_metrics_provider(
    std::shared_ptr<monitoring::pacs_metrics> metrics) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->metrics = std::move(metrics);
}

void rest_server::set_access_control_manager(
    std::shared_ptr<security::access_control_manager> manager) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->security_manager = std::move(manager);
}

void rest_server::set_database(
    std::shared_ptr<storage::index_database> database) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->database = std::move(database);
}

void rest_server::set_file_storage(
    std::shared_ptr<storage::file_storage> storage) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->file_storage = std::move(storage);
}

void rest_server::set_node_manager(
    std::shared_ptr<client::remote_node_manager> manager) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->node_manager = std::move(manager);
}

void rest_server::set_job_manager(
    std::shared_ptr<client::job_manager> manager) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->job_manager = std::move(manager);
}

void rest_server::set_routing_manager(
    std::shared_ptr<client::routing_manager> manager) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->routing_manager = std::move(manager);
}

void rest_server::set_sync_manager(
    std::shared_ptr<client::sync_manager> manager) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->sync_manager = std::move(manager);
}

void rest_server::set_prefetch_manager(
    std::shared_ptr<client::prefetch_manager> manager) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->prefetch_manager = std::move(manager);
}

void rest_server::set_ai_result_handler(
    std::shared_ptr<ai::ai_result_handler> handler) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->ai_result_handler = std::move(handler);
}

void rest_server::set_dicom_server(
    std::shared_ptr<network::dicom_server> server) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->dicom_server = std::move(server);
}

void rest_server::set_dicom_server_v2(
    std::shared_ptr<network::v2::dicom_server_v2> server) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->dicom_server_v2 = std::move(server);
}

void rest_server::set_oauth2_middleware(
    std::shared_ptr<auth::oauth2_middleware> middleware) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->context->oauth2 = std::move(middleware);
}

void rest_server::set_patient_disclosure_policy(
    std::shared_ptr<patient_disclosure_policy> policy) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->disclosure_policy = std::move(policy);
}

void rest_server::set_release_approval_store(
    std::shared_ptr<storage::release_approval_store> store) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->approval_store = std::move(store);
}

void rest_server::set_protected_context_observer(
    std::function<void(const verified_request_context &,
                       const storage::patient_access_scope &)>
        observer) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->protected_context_observer = std::move(observer);
  if (impl_->protected_read_service) {
    impl_->protected_read_service->set_context_observer(
        impl_->protected_context_observer);
  }
}

void rest_server::set_protected_approval_barrier(
    std::function<void(const storage::release_approval_request &)> barrier) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->protected_approval_barrier = std::move(barrier);
  if (impl_->protected_read_service) {
    impl_->protected_read_service->set_approval_barrier_hook(
        impl_->protected_approval_barrier);
  }
}

void rest_server::set_protected_post_approval_hook(
    std::function<void(const release_permit &)> hook) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->protected_post_approval_hook = std::move(hook);
  if (impl_->protected_read_service) {
    impl_->protected_read_service->set_post_approval_hook(
        impl_->protected_post_approval_hook);
  }
}

void rest_server::arm_protected_transport_fault(protected_transport_fault fault,
                                                bool one_shot) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->pending_transport_fault = fault;
  impl_->pending_transport_fault_one_shot = one_shot;
  if (impl_->protected_read_service) {
    impl_->protected_read_service->arm_transport_fault(fault, one_shot);
  }
}

void rest_server::clear_protected_transport_fault() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->pending_transport_fault = protected_transport_fault::none;
  if (impl_->protected_read_service) {
    impl_->protected_read_service->clear_transport_fault();
  }
}

bool rest_server::has_active_protected_read_lock() const noexcept {
  if (!impl_) {
    return false;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->protected_read_service &&
         impl_->protected_read_service->has_active_storage_read_lock();
}

std::string rest_server::issue_protected_patient_ref(
    const verified_request_context &ctx,
    int64_t patient_pk,
    int64_t override_expires_at_epoch_s) {
  std::shared_ptr<protected_patient_read_service> svc;
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    svc = impl_->protected_read_service;
  }
  if (!svc) {
    return {};
  }
  return svc->issue_patient_ref(ctx, patient_pk, override_expires_at_epoch_s);
}

void rest_server::stop_protected_reads() noexcept {
  if (impl_ && impl_->protected_reads_stopped_flag) {
    impl_->protected_reads_stopped_flag->store(true, std::memory_order_release);
  }
}

bool rest_server::protected_reads_stopped() const noexcept {
  return impl_ && impl_->protected_reads_stopped_flag &&
         impl_->protected_reads_stopped_flag->load(std::memory_order_acquire);
}

void rest_server::start() {
  std::unique_lock<std::mutex> lifecycle(impl_->lifecycle_mutex);
  if (impl_->running) {
    return; // Already running
  }
  impl_->release_finished_run();

  impl_->app = std::make_unique<rest_app>();
  auto &app = *impl_->app;
  app.get_middleware<rest_gate>().server = impl_->context;
  impl_->stop_from_io_thread(app);

  // Register system endpoints
  endpoints::register_system_endpoints_impl(app, impl_->context);

  app.bindaddr(impl_->config.bind_address)
      .port(impl_->config.port)
      .concurrency(static_cast<uint16_t>(impl_->config.concurrency));
  impl_->running = true;

  // Start server; stop() takes the lifecycle lock, so release it first
  lifecycle.unlock();
  try {
    app.run();
  } catch (...) {
    impl_->set_stopped();
    throw;
  }

  impl_->set_stopped();
}

void rest_server::start_async() {
  std::lock_guard<std::mutex> lifecycle(impl_->lifecycle_mutex);
  if (impl_->running) {
    return; // Already running
  }
  impl_->release_finished_run();

  // Create the app on this thread, before the server thread exists, so
  // stop() never reads impl_->app while another thread assigns it
  impl_->app = std::make_unique<rest_app>();
  auto &app = *impl_->app;
  app.get_middleware<rest_gate>().server = impl_->context;
  // By default Crow takes SIGINT and SIGTERM for itself and stops only itself, so a process hosting
  // this server would never hear them. Here the host owns its signals and calls stop().
  app.signal_clear();
  impl_->stop_from_io_thread(app);

  // Register endpoints. These three check OAuth 2.0 tokens on every route.
  endpoints::register_dicomweb_endpoints_impl(app, impl_->context);
  endpoints::register_wado_uri_endpoints_impl(app, impl_->context);
  endpoints::register_storage_commitment_endpoints_impl(app, impl_->context);

  if (impl_->config.enable_rest_api) {
    endpoints::register_system_endpoints_impl(app, impl_->context);
    endpoints::register_security_endpoints_impl(app, impl_->context);
    endpoints::register_patient_endpoints_impl(app, impl_->context);
    endpoints::register_study_endpoints_impl(app, impl_->context);
    endpoints::register_series_endpoints_impl(app, impl_->context);
    endpoints::register_worklist_endpoints_impl(app, impl_->context);
    endpoints::register_audit_endpoints_impl(app, impl_->context);
    endpoints::register_association_endpoints_impl(app, impl_->context);
    endpoints::register_remote_nodes_endpoints_impl(app, impl_->context);
    endpoints::register_jobs_endpoints_impl(app, impl_->context);
    endpoints::register_routing_endpoints_impl(app, impl_->context);
    endpoints::register_sync_endpoints_impl(app, impl_->context);
    endpoints::register_prefetch_endpoints_impl(app, impl_->context);
#ifdef PACS_WITH_AI
    endpoints::register_ai_endpoints_impl(app, impl_->context);
#endif
    endpoints::register_thumbnail_endpoints_impl(app, impl_->context);
    endpoints::register_metadata_endpoints_impl(app, impl_->context);
    endpoints::register_annotation_endpoints_impl(app, impl_->context);
    endpoints::register_measurement_endpoints_impl(app, impl_->context);
    endpoints::register_key_image_endpoints_impl(app, impl_->context);
    endpoints::register_viewer_state_endpoints_impl(app, impl_->context);
#ifdef PACS_WITH_DATABASE_SYSTEM
    endpoints::register_metrics_endpoints_impl(app, impl_->context);
#endif
    if (impl_->config.protected_patient_read.enabled) {
      std::shared_ptr<storage::scoped_patient_storage> scoped_storage;
      std::shared_ptr<patient_disclosure_policy> policy;
      std::shared_ptr<storage::release_approval_store> store;
      protected_patient_read_service::context_observer observer;
      protected_patient_read_service::approval_barrier_hook barrier;
      protected_patient_read_service::post_approval_hook post_hook;
      protected_transport_fault initial_fault =
          protected_transport_fault::none;
      bool initial_fault_one_shot = true;
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->context->database) {
          scoped_storage = std::make_shared<storage::scoped_patient_storage>(
              *impl_->context->database);
        }
        policy = impl_->disclosure_policy;
        store = impl_->approval_store;
        observer = impl_->protected_context_observer;
        barrier = impl_->protected_approval_barrier;
        post_hook = impl_->protected_post_approval_hook;
        initial_fault = impl_->pending_transport_fault;
        initial_fault_one_shot = impl_->pending_transport_fault_one_shot;
      }

      auto gate_state = std::make_shared<protected_gate_state>();
      gate_state->config = impl_->config.protected_patient_read;
      gate_state->policy = policy;
      gate_state->emergency_stopped = impl_->protected_reads_stopped_flag;
      app.get_middleware<rest_gate>().protected_gate = std::move(gate_state);

      auto svc = std::make_shared<protected_patient_read_service>(
          impl_->config.protected_patient_read, std::move(scoped_storage),
          std::move(policy), std::move(store),
          impl_->protected_reads_stopped_flag);
      if (observer) {
        svc->set_context_observer(std::move(observer));
      }
      if (barrier) {
        svc->set_approval_barrier_hook(std::move(barrier));
      }
      if (post_hook) {
        svc->set_post_approval_hook(std::move(post_hook));
      }
      if (initial_fault != protected_transport_fault::none) {
        svc->arm_transport_fault(initial_fault, initial_fault_one_shot);
      }
      {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->protected_read_service = svc;
      }
      endpoints::register_protected_patient_endpoints_impl(app, std::move(svc));
    }
  }

  app.bindaddr(impl_->config.bind_address)
      .port(impl_->config.port)
      .concurrency(static_cast<uint16_t>(impl_->config.concurrency));
  impl_->running = true;

  // Start server
  try {
    impl_->server_thread = std::thread([this, &app]() {
      app.run();
      impl_->set_stopped();
    });
  } catch (...) {
    impl_->running = false;
    impl_->app.reset();
    throw;
  }

  // Return once the server accepts connections or has failed to start
  impl_->await_startup(app);
  if (!app.is_bound()) {
    // Startup failed (for example, the port is in use) and run() returns
    // without serving; release it so is_running() reports the failure
    impl_->release_finished_run();
  }
}

void rest_server::stop() {
  std::lock_guard<std::mutex> lifecycle(impl_->lifecycle_mutex);
  if (!impl_->app) {
    return; // Never started, or already stopped
  }

  impl_->await_startup(*impl_->app);
  impl_->stop_requested = true;
  {
    std::unique_lock<std::mutex> lock(impl_->run_mutex);
    if (!impl_->run_cv.wait_for(lock, std::chrono::seconds(10), [this] { return !impl_->running; })) {
      // The tick never ran: stop it from here, as before.
      lock.unlock();
      impl_->app->stop();
    }
  }

  if (impl_->server_thread.joinable()) {
    impl_->server_thread.join();
  }

  // A blocking start() may still be returning from run() on its own thread;
  // keep its app until it has
  if (!impl_->running) {
    impl_->app.reset();
  }
}

bool rest_server::is_running() const noexcept { return impl_->running; }

void rest_server::wait() {
  // Wait for run() to return instead of joining, so a concurrent stop() can
  // join the server thread
  std::unique_lock<std::mutex> lock(impl_->run_mutex);
  impl_->run_cv.wait(lock, [this] { return !impl_->running; });
}

std::uint16_t rest_server::port() const noexcept {
  return impl_->running ? impl_->config.port : 0;
}

} // namespace kcenon::pacs::web
