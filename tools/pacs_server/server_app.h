/**
 * @file server_app.h
 * @brief PACS Server application class
 *
 * Provides the main server application class that integrates all PACS
 * components including DICOM services, storage, and database.
 *
 * @see Issue #106 - Full PACS Server Sample
 */

#ifndef PACS_EXAMPLE_PACS_SERVER_SERVER_APP_HPP
#define PACS_EXAMPLE_PACS_SERVER_SERVER_APP_HPP

#include "config.h"

#include "kcenon/pacs/core/dicom_dataset.h"
#include "kcenon/pacs/core/dicom_file.h"
#include "kcenon/pacs/network/v2/dicom_server_v2.h"
#include "kcenon/pacs/network/server_config.h"
#include "kcenon/pacs/services/event_sender.h"
#include "kcenon/pacs/services/mpps_scp.h"
#include "kcenon/pacs/services/print_scp.h"
#include "kcenon/pacs/services/query_scp.h"
#include "kcenon/pacs/services/retrieve_scp.h"
#include "kcenon/pacs/services/storage_commitment_scp.h"
#include "kcenon/pacs/services/storage_scp.h"
#include "kcenon/pacs/services/ups/ups_index.h"
#include "kcenon/pacs/services/verification_scp.h"
#include "kcenon/pacs/services/worklist_scp.h"
#include "kcenon/pacs/storage/audit_record.h"
#include "kcenon/pacs/storage/file_storage.h"
#include "kcenon/pacs/storage/index_database.h"
#ifdef PACS_SERVER_WITH_HTTP
#include "kcenon/pacs/web/rest_server.h"
#include "kcenon/pacs/client/job_manager.h"
#include "kcenon/pacs/client/prefetch_manager.h"
#include "kcenon/pacs/client/remote_node_manager.h"
#include "kcenon/pacs/client/routing_manager.h"
#include "kcenon/pacs/client/sync_manager.h"
#endif
#ifdef PACS_SERVER_WITH_AI
#include "kcenon/pacs/ai/ai_result_handler.h"
#include "kcenon/pacs/ai/ai_service_connector.h"
#endif
#ifdef PACS_WITH_MONITORING
#include "kcenon/pacs/monitoring/pacs_metrics.h"

namespace kcenon::pacs::monitoring {
class health_checker;
}
#endif

#include <atomic>
#include <memory>
#include <string>
#include <string_view>

namespace kcenon::pacs::example {

/**
 * @brief Complete PACS server application
 *
 * Integrates all PACS components into a single, easy-to-use application:
 * - DICOM network server with all SCP services
 * - File-based storage with hierarchical organization
 * - SQLite database for metadata indexing
 * - Graceful shutdown handling
 *
 * ## Architecture
 *
 * ```
 * +---------------------------------------------+
 * |              pacs_server_app                |
 * +---------------------------------------------+
 * |                                             |
 * |  +----------------+   +------------------+  |
 * |  | dicom_server_v2|   | index_database   |  |
 * |  +-------+--------+   +--------+---------+  |
 * |          |                     |            |
 * |  +-------v--------+   +--------v---------+  |
 * |  | SCP Services   |   | file_storage     |  |
 * |  | - Verification |   |                  |  |
 * |  | - Storage      |   |                  |  |
 * |  | - Query        |   |                  |  |
 * |  | - Retrieve     |   |                  |  |
 * |  | - Worklist     |   |                  |  |
 * |  | - MPPS         |   |                  |  |
 * |  +----------------+   +------------------+  |
 * +---------------------------------------------+
 * ```
 *
 * @example Usage
 * @code
 * pacs_server_config config;
 * config.server.port = 11112;
 * config.server.ae_title = "MY_PACS";
 * config.storage.directory = "/data/dicom";
 *
 * pacs_server_app app{config};
 *
 * if (!app.initialize()) {
 *     std::cerr << "Failed to initialize\n";
 *     return 1;
 * }
 *
 * if (!app.start()) {
 *     std::cerr << "Failed to start\n";
 *     return 1;
 * }
 *
 * // Wait for shutdown signal
 * app.wait_for_shutdown();
 * @endcode
 */
class pacs_server_app {
public:
    // =========================================================================
    // Construction / Destruction
    // =========================================================================

    /**
     * @brief Construct server application with configuration
     * @param config Server configuration
     */
    explicit pacs_server_app(const pacs_server_config& config);

    /**
     * @brief Destructor - stops server if running
     */
    ~pacs_server_app();

    // Non-copyable, non-movable
    pacs_server_app(const pacs_server_app&) = delete;
    pacs_server_app& operator=(const pacs_server_app&) = delete;
    pacs_server_app(pacs_server_app&&) = delete;
    pacs_server_app& operator=(pacs_server_app&&) = delete;

    // =========================================================================
    // Lifecycle Management
    // =========================================================================

    /**
     * @brief Initialize all components
     *
     * Sets up storage, database, and DICOM services.
     * Must be called before start().
     *
     * @return true if initialization succeeded
     */
    [[nodiscard]] bool initialize();

    /**
     * @brief Start the DICOM server
     *
     * Begins accepting connections on the configured port.
     * initialize() must be called before start().
     *
     * @return true if server started successfully
     */
    [[nodiscard]] bool start();

    /**
     * @brief Stop the server gracefully
     *
     * Stops accepting new connections and waits for active
     * associations to complete.
     */
    void stop();

    /**
     * @brief Wait for server shutdown
     *
     * Blocks until the server is stopped.
     */
    void wait_for_shutdown();

    /**
     * @brief Request shutdown
     *
     * Thread-safe method to request server shutdown.
     * Typically called from signal handler.
     */
    void request_shutdown();

    // =========================================================================
    // Status Queries
    // =========================================================================

    /**
     * @brief Check if server is running
     * @return true if server is accepting connections
     */
    [[nodiscard]] bool is_running() const noexcept;

    /**
     * @brief Get current server statistics
     */
    void print_statistics() const;

private:
    // =========================================================================
    // Private Methods
    // =========================================================================

    /// Set up file storage
    [[nodiscard]] bool setup_storage();

    /// Set up database
    [[nodiscard]] bool setup_database();

    /// Set up DICOM services
    [[nodiscard]] bool setup_services();

    /// Set up DICOM server
    [[nodiscard]] bool setup_server();

    /// Set up the HTTP API, when a port is configured
    [[nodiscard]] bool setup_http();

    // =========================================================================
    // Service Handlers
    // =========================================================================

    /// One worklist item as a C-FIND response, or nothing when the keys do not match it
    [[nodiscard]] std::optional<core::dicom_dataset> worklist_row(
        const storage::worklist_item& item, const core::dicom_dataset& keys) const;

    /// Why an instance cannot be committed, or nothing when it is held
    [[nodiscard]] std::optional<services::commitment_failure_reason> verify_commitment(
        const services::sop_reference& reference) const;

    /// Write a print job to the spool directory
    [[nodiscard]] network::Result<std::monostate> spool_print_job(const services::print_job& job);

    /// Handle incoming C-STORE request
    services::storage_status handle_store(
        const core::dicom_dataset& dataset,
        const std::string& calling_ae,
        const std::string& sop_class_uid,
        const std::string& sop_instance_uid,
        const encoding::transfer_syntax& syntax);

    /// Archive an object, update C-STORE metrics and audit trail cleanly
    services::storage_status archive_and_record(
        const core::dicom_dataset& dataset,
        std::string_view source_ae,
        const encoding::transfer_syntax& syntax,
        bool* stored_now = nullptr);

#ifdef PACS_SERVER_WITH_HTTP
    /// Remote nodes, jobs and routing for the REST API; store jobs read this server's archive.
    void setup_jobs();
#endif

    /// Add a row to the audit trail. A failed write to the trail is reported and does not fail the operation.
    void record_audit(storage::audit_event_type type, bool succeeded, std::string_view source_ae,
                      std::string_view target_ae, std::string patient_id, std::string study_uid,
                      std::string message);

    /// Give the health checker the association counters and the archive totals it reports.
    void report_health();

    /// Handle worklist query
    std::vector<core::dicom_dataset> handle_worklist_query(
        const core::dicom_dataset& query_keys,
        const std::string& calling_ae);

    /// Handle MPPS N-CREATE
    network::Result<std::monostate> handle_mpps_create(
        const services::mpps_instance& instance);

    /// Handle MPPS N-SET
    network::Result<std::monostate> handle_mpps_set(
        const std::string& sop_instance_uid,
        const core::dicom_dataset& modifications,
        services::mpps_status new_status);

    // =========================================================================
    // Member Variables
    // =========================================================================

    /// Server configuration
    pacs_server_config config_;

    /// DICOM server
    std::shared_ptr<network::v2::dicom_server_v2> server_;

    /// File storage
    std::shared_ptr<storage::file_storage> file_storage_;

    /// Index database
    std::shared_ptr<storage::index_database> database_;

    /// Storage SCP, kept so routing can follow what it stores
    std::shared_ptr<services::storage_scp> storage_scp_;

#ifdef PACS_WITH_MONITORING
    /// The DIMSE work this server did, as GET /api/v1/system/metrics reports it
    std::shared_ptr<monitoring::pacs_metrics> metrics_{std::make_shared<monitoring::pacs_metrics>()};

    /// What GET /api/v1/system/status reports; it knows only the counters this server gives it
    std::shared_ptr<monitoring::health_checker> health_;
#endif

    /// Sends N-EVENT-REPORTs on associations this server opens
    std::shared_ptr<services::event_sender> events_;

    /// UPS workitems; declared after the database and the sender it uses
    std::unique_ptr<services::ups_index> ups_index_;

#ifdef PACS_SERVER_WITH_HTTP
    /// REST and DICOMweb, on the same database and storage as the DICOM services
    std::unique_ptr<web::rest_server> http_server_;

    /// Remote nodes, jobs, routing, sync and prefetch rules, managed through the REST API
    std::shared_ptr<client::remote_node_manager> node_manager_;
    std::shared_ptr<client::job_manager> job_manager_;
    std::shared_ptr<client::routing_manager> routing_manager_;
    std::shared_ptr<client::sync_manager> sync_manager_;
    std::shared_ptr<client::prefetch_manager> prefetch_manager_;
#endif
#ifdef PACS_SERVER_WITH_AI
    /// AI result handler and connector state hosted by this server
    std::shared_ptr<ai::ai_result_handler> ai_result_handler_;
    bool ai_connector_initialized_{false};
#endif

    /// Shutdown flag
    std::atomic<bool> shutdown_requested_{false};

    /// Initialization flag
    bool initialized_{false};
};

}  // namespace kcenon::pacs::example

#endif  // PACS_EXAMPLE_PACS_SERVER_SERVER_APP_HPP
