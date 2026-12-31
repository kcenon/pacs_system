/**
 * @file config.h
 * @brief Configuration management for PACS Server sample
 *
 * Provides configuration structures and parsing utilities for the
 * complete PACS server sample application.
 *
 * @see Issue #106 - Full PACS Server Sample
 */

#ifndef PACS_EXAMPLE_PACS_SERVER_CONFIG_HPP
#define PACS_EXAMPLE_PACS_SERVER_CONFIG_HPP

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace kcenon::pacs::example {

/**
 * @brief Server network configuration
 */
struct server_network_config {
    /// Application Entity Title for this server (max 16 chars)
    std::string ae_title{"MY_PACS"};

    /// Port to listen on
    uint16_t port{11112};

    /// Maximum concurrent associations (0 = unlimited)
    size_t max_associations{50};

    /// Idle timeout for associations in seconds (0 = no timeout)
    std::chrono::seconds idle_timeout{60};
};

/**
 * @brief Storage configuration
 */
struct storage_config {
    /// Root directory for DICOM file storage
    std::filesystem::path directory{"./archive"};

    /// File naming scheme: "hierarchical" or "flat"
    std::string naming{"hierarchical"};

    /// Duplicate handling policy: "reject", "replace", "ignore"
    std::string duplicate_policy{"reject"};
};

/**
 * @brief Database configuration
 */
struct database_config {
    /// Path to SQLite database file
    std::filesystem::path path{"./pacs.db"};

    /// Enable WAL (Write-Ahead Logging) mode for better concurrency
    bool wal_mode{true};
};

/**
 * @brief Logging configuration
 */
struct logging_config {
    /// Log level: "trace", "debug", "info", "warning", "error", "critical"
    std::string level{"info"};

    /// Log file path (empty for console only)
    std::filesystem::path file;

    /// Enable console output
    bool console{true};
};

/**
 * @brief Access control configuration
 */
struct access_control_config {
    /// Allowed AE titles (empty = accept all)
    std::vector<std::string> allowed_ae_titles;
};

/**
 * @brief A peer that C-MOVE may send to, since a Move Destination names only an AE title
 */
struct move_destination {
    std::string ae_title;
    std::string host;
    uint16_t port{0};
};

/**
 * @brief Complete PACS server configuration
 */
struct pacs_server_config {
    /// Server network settings
    server_network_config server;

    /// Storage settings
    storage_config storage;

    /// Database settings
    database_config database;

    /// Logging settings
    logging_config logging;

    /// Access control settings
    access_control_config access_control;

    /// Known peers: C-MOVE destinations and receivers of N-EVENT-REPORT. Without an entry,
    /// a C-MOVE to that AE is refused as A801 and that AE cannot subscribe to UPS events.
    std::vector<move_destination> move_destinations;

    /// Attempts per N-EVENT-REPORT on an association of its own, and the wait between them.
    int event_attempts{3};
    std::chrono::seconds event_retry_delay{5};

    /// Where print jobs are written, since no physical printer is attached.
    std::filesystem::path print_spool_directory;

    /// Where the UPS instances are kept.
    std::filesystem::path ups_directory;

    /// HTTP API settings. Port 0 leaves the REST and DICOMweb API off.
    uint16_t http_port{0};
    std::string http_bind{"127.0.0.1"};
    std::size_t http_max_body_bytes{512 * 1024 * 1024};
    std::string http_cors_origin;

    /// Also serve the REST API under /api. It holds patient data and settings, so it needs OAuth 2.0.
    bool http_rest_api{false};

    /// With an issuer set, every DICOMweb request must carry a token signed by a key in this JWKS file.
    std::string oauth2_issuer;
    std::string oauth2_audience;
    std::filesystem::path oauth2_jwks_file;

    /// Unit duration per routing_action::delay minute (default: 60000 ms).
    std::chrono::milliseconds routing_delay_unit{std::chrono::minutes{1}};

    /// External AI inference service base URL and bearer token (empty leaves AI connector disabled).
    std::string ai_service_url;
    std::string ai_service_token;

    /**
     * @brief Parse configuration from command line arguments
     *
     * Supported options:
     * @code{.unparsed}
     *   --port <port>           Port to listen on (default: 11112)
     *   --ae-title <title>      AE title (default: MY_PACS)
     *   --storage-dir <path>    Storage directory (default: ./archive)
     *   --db-path <path>        Database path (default: ./pacs.db)
     *   --log-level <level>     Log level (default: info)
     *   --max-associations <n>  Max concurrent associations (default: 50)
     *   --help                  Show help message
     * @endcode
     *
     * @param argc Argument count
     * @param argv Argument vector
     * @return Configuration or nullopt if --help was requested or error
     */
    static auto parse_args(int argc, char* argv[])
        -> std::optional<pacs_server_config>;

    /**
     * @brief Print help message to stdout
     */
    static void print_help();
};

}  // namespace kcenon::pacs::example

#endif  // PACS_EXAMPLE_PACS_SERVER_CONFIG_HPP
