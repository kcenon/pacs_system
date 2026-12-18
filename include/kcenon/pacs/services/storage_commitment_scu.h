// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file storage_commitment_scu.h
 * @brief DICOM Storage Commitment Push Model SCU service
 *
 * Sends N-ACTION commitment requests to an SCP and processes
 * N-EVENT-REPORT responses with per-instance commitment status.
 *
 * @see DICOM PS3.4 Annex J - Storage Commitment Push Model Service Class
 * @see DICOM PS3.7 Section 10.1.4 - N-ACTION Service
 * @see DICOM PS3.7 Section 10.1.1 - N-EVENT-REPORT Service
 * @author kcenon
 * @since 1.0.0
 */

#ifndef PACS_SERVICES_STORAGE_COMMITMENT_SCU_HPP
#define PACS_SERVICES_STORAGE_COMMITMENT_SCU_HPP

#include "scp_service.h"
#include "storage_commitment_types.h"

#include "kcenon/pacs/core/dicom_dataset.h"
#include "kcenon/pacs/di/ilogger.h"
#include "kcenon/pacs/network/association.h"
#include "kcenon/pacs/network/dimse/dimse_message.h"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace kcenon::pacs::services {

/**
 * @brief Storage Commitment Push Model SCU
 *
 * Sends N-ACTION requests to an SCP to request storage commitment
 * for specified SOP Instances, and handles N-EVENT-REPORT responses
 * with per-instance verification results.
 *
 * ## Usage
 *
 * ```cpp
 * storage_commitment_scu scu;
 *
 * // Set callback for commitment results
 * scu.set_commitment_callback([](const auto& uid, const auto& result) {
 *     // Handle commitment result
 * });
 *
 * // Request commitment
 * auto result = scu.request_commitment(assoc, transaction_uid, references);
 * ```
 */
class storage_commitment_scu {
public:
    explicit storage_commitment_scu(
        std::shared_ptr<di::ILogger> logger = nullptr);

    ~storage_commitment_scu() = default;

    // =========================================================================
    // Callback Configuration
    // =========================================================================

    /**
     * @brief Callback type for commitment results
     *
     * Invoked when an N-EVENT-REPORT is received with the commitment result.
     */
    using commitment_callback = std::function<void(
        const std::string& transaction_uid,
        const commitment_result& result)>;

    /**
     * @brief Set callback for commitment result notifications
     * @param cb The callback function
     */
    void set_commitment_callback(commitment_callback cb);

    // =========================================================================
    // N-ACTION Request
    // =========================================================================

    /**
     * @brief Send N-ACTION request to commit stored instances
     *
     * Builds and sends an N-ACTION-RQ with the specified Transaction UID
     * and Referenced SOP Sequence to the connected SCP.
     *
     * @param assoc The established association with the SCP
     * @param context_id The presentation context ID for Storage Commitment
     * @param transaction_uid Unique identifier for this commitment request
     * @param references SOP Instance references to commit
     * @return Success or error
     */
    [[nodiscard]] network::Result<std::monostate> request_commitment(
        network::association& assoc,
        uint8_t context_id,
        const std::string& transaction_uid,
        const std::vector<sop_reference>& references);

    // =========================================================================
    // N-EVENT-REPORT Handler
    // =========================================================================

    /**
     * @brief Handle an N-EVENT-REPORT-RQ received from the SCP
     *
     * Parses the event dataset to extract per-instance commitment status
     * and invokes the registered callback.
     *
     * @param event_rq The N-EVENT-REPORT-RQ message
     * @return The parsed commitment result
     */
    [[nodiscard]] network::Result<commitment_result> handle_event_report(
        const network::dimse::dimse_message& event_rq);

    // =========================================================================
    // Statistics
    // =========================================================================

    [[nodiscard]] size_t requests_sent() const noexcept;
    [[nodiscard]] size_t event_reports_received() const noexcept;
    void reset_statistics() noexcept;

private:
    // =========================================================================
    // Dataset Builders
    // =========================================================================

    [[nodiscard]] static core::dicom_dataset build_action_dataset(
        const std::string& transaction_uid,
        const std::vector<sop_reference>& references);

    [[nodiscard]] static commitment_result parse_event_report_dataset(
        const core::dicom_dataset& dataset);

    // =========================================================================
    // Member Variables
    // =========================================================================

    std::shared_ptr<di::ILogger> logger_;
    commitment_callback callback_;

    std::atomic<size_t> requests_sent_{0};
    std::atomic<size_t> event_reports_received_{0};
};

/**
 * @brief Receives commitment results on associations the SCP opens
 *
 * PS3.4 J.3.3: an SCU shall be able to receive the N-EVENT-REPORT on a different
 * association, where the SCP is the requestor and negotiates the SCP role. Register
 * this with a server listening under the same AE Title that asked for the commitment.
 */
class storage_commitment_event_scu final : public scp_service {
public:
    explicit storage_commitment_event_scu(
        std::shared_ptr<storage_commitment_scu> scu,
        std::shared_ptr<di::ILogger> logger = nullptr);

    [[nodiscard]] std::vector<std::string> supported_sop_classes() const override;

    /// The requestor sends here in the SCP role, which the server grants for these classes.
    [[nodiscard]] std::vector<std::string> outbound_sop_classes() const override;

    [[nodiscard]] network::Result<std::monostate> handle_message(
        network::association& assoc,
        uint8_t context_id,
        const network::dimse::dimse_message& request) override;

    [[nodiscard]] std::string_view service_name() const noexcept override;

private:
    std::shared_ptr<storage_commitment_scu> scu_;
};

}  // namespace kcenon::pacs::services

#endif  // PACS_SERVICES_STORAGE_COMMITMENT_SCU_HPP
