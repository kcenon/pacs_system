// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file mpps_scu.cpp
 * @brief Implementation of the MPPS (Modality Performed Procedure Step) SCU service
 */

#include "kcenon/pacs/services/mpps_scu.h"

#include "kcenon/pacs/core/dicom_tag_constants.h"
#include "kcenon/pacs/core/result.h"
#include "kcenon/pacs/encoding/vr_type.h"
#include "kcenon/pacs/network/dimse/command_field.h"
#include "kcenon/pacs/network/dimse/status_codes.h"

#include <chrono>
#include <ctime>
#include <iomanip>
#include <random>
#include <sstream>

namespace kcenon::pacs::services {

// =============================================================================
// Local Helper Functions
// =============================================================================

namespace {

/// UID root for auto-generated MPPS UIDs
constexpr const char* uid_root = "1.2.826.0.1.3680043.2.1545";

/**
 * @brief Create N-CREATE request message for MPPS
 */
network::dimse::dimse_message make_n_create_rq(
    uint16_t message_id,
    std::string_view sop_instance_uid,
    core::dicom_dataset dataset) {

    using namespace network::dimse;

    dimse_message msg{command_field::n_create_rq, message_id};
    msg.set_affected_sop_class_uid(mpps_sop_class_uid);
    msg.set_affected_sop_instance_uid(sop_instance_uid);
    msg.set_dataset(std::move(dataset));

    return msg;
}

/**
 * @brief Create N-SET request message for MPPS
 */
network::dimse::dimse_message make_n_set_rq(
    uint16_t message_id,
    std::string_view sop_instance_uid,
    core::dicom_dataset modifications) {

    auto msg = network::dimse::make_n_set_rq(
        message_id, mpps_sop_class_uid, sop_instance_uid);
    msg.set_dataset(std::move(modifications));

    return msg;
}

}  // namespace

// =============================================================================
// Construction
// =============================================================================

mpps_scu::mpps_scu(std::shared_ptr<di::ILogger> logger)
    : logger_(logger ? std::move(logger) : di::null_logger()) {}

mpps_scu::mpps_scu(const mpps_scu_config& config,
                   std::shared_ptr<di::ILogger> logger)
    : logger_(logger ? std::move(logger) : di::null_logger()),
      config_(config) {}

// =============================================================================
// N-CREATE Operation
// =============================================================================

network::Result<mpps_result> mpps_scu::create(
    network::association& assoc,
    const mpps_create_data& data) {

    using namespace network::dimse;

    auto start_time = std::chrono::steady_clock::now();

    // Verify association is established
    if (!assoc.is_established()) {
        return kcenon::pacs::pacs_error<mpps_result>(
            kcenon::pacs::error_codes::association_not_established,
            "Association not established");
    }

    // Get accepted presentation context for MPPS
    auto context_id = assoc.accepted_context_id(mpps_sop_class_uid);
    if (!context_id) {
        return kcenon::pacs::pacs_error<mpps_result>(
            kcenon::pacs::error_codes::mpps_context_not_accepted,
            "No accepted presentation context for MPPS SOP Class");
    }

    // Generate or use provided MPPS UID
    std::string mpps_uid = data.mpps_sop_instance_uid;
    if (mpps_uid.empty() && config_.auto_generate_uid) {
        mpps_uid = generate_mpps_uid();
    }

    if (mpps_uid.empty()) {
        return kcenon::pacs::pacs_error<mpps_result>(
            kcenon::pacs::error_codes::mpps_missing_uid,
            "MPPS SOP Instance UID is required");
    }

    // Build the MPPS creation dataset
    auto dataset = build_create_dataset(data);

    // Create the N-CREATE request
    auto request = make_n_create_rq(next_message_id(), mpps_uid, std::move(dataset));

    logger_->debug("Sending N-CREATE request for MPPS: " + mpps_uid);

    // Send the request
    auto send_result = assoc.send_dimse(*context_id, request);
    if (send_result.is_err()) {
        logger_->error("Failed to send N-CREATE: " + send_result.error().message);
        return send_result.error();
    }

    // Receive the response
    auto recv_result = assoc.receive_dimse(config_.timeout);
    if (recv_result.is_err()) {
        logger_->error("Failed to receive N-CREATE response: " + recv_result.error().message);
        return recv_result.error();
    }

    const auto& [recv_context_id, response] = recv_result.value();

    // Verify it's an N-CREATE response
    if (response.command() != command_field::n_create_rsp) {
        return kcenon::pacs::pacs_error<mpps_result>(
            kcenon::pacs::error_codes::mpps_unexpected_command,
            "Expected N-CREATE-RSP but received " +
            std::string(to_string(response.command())));
    }

    auto end_time = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        end_time - start_time);

    // Build result
    mpps_result result;
    result.mpps_sop_instance_uid = mpps_uid;
    result.status = static_cast<uint16_t>(response.status());
    result.elapsed = elapsed;

    // Extract error comment if present
    if (response.command_set().contains(tag_error_comment)) {
        result.error_comment = response.command_set().get_string(tag_error_comment);
    }

    // Update statistics
    creates_performed_.fetch_add(1, std::memory_order_relaxed);

    if (result.is_success()) {
        logger_->info("N-CREATE successful for MPPS: " + mpps_uid);
    } else {
        logger_->warn("N-CREATE returned status 0x" +
                      std::to_string(result.status) + " for MPPS: " + mpps_uid);
    }

    return result;
}

// =============================================================================
// N-SET Operations
// =============================================================================

network::Result<mpps_result> mpps_scu::set(
    network::association& assoc,
    const mpps_set_data& data) {

    using namespace network::dimse;

    auto start_time = std::chrono::steady_clock::now();

    // Verify association is established
    if (!assoc.is_established()) {
        return kcenon::pacs::pacs_error<mpps_result>(
            kcenon::pacs::error_codes::association_not_established,
            "Association not established");
    }

    // Validate MPPS UID is provided
    if (data.mpps_sop_instance_uid.empty()) {
        return kcenon::pacs::pacs_error<mpps_result>(
            kcenon::pacs::error_codes::mpps_missing_uid,
            "MPPS SOP Instance UID is required for N-SET");
    }

    // Validate status is not IN PROGRESS (can only set to COMPLETED or DISCONTINUED)
    if (data.status == mpps_status::in_progress) {
        return kcenon::pacs::pacs_error<mpps_result>(
            kcenon::pacs::error_codes::mpps_invalid_status_transition,
            "Cannot set MPPS status back to IN PROGRESS");
    }

    // Get accepted presentation context for MPPS
    auto context_id = assoc.accepted_context_id(mpps_sop_class_uid);
    if (!context_id) {
        return kcenon::pacs::pacs_error<mpps_result>(
            kcenon::pacs::error_codes::mpps_context_not_accepted,
            "No accepted presentation context for MPPS SOP Class");
    }

    // Build the modification dataset
    auto dataset = build_set_dataset(data);

    // Create the N-SET request
    auto request = make_n_set_rq(
        next_message_id(),
        data.mpps_sop_instance_uid,
        std::move(dataset));

    logger_->debug("Sending N-SET request for MPPS: " + data.mpps_sop_instance_uid);

    // Send the request
    auto send_result = assoc.send_dimse(*context_id, request);
    if (send_result.is_err()) {
        logger_->error("Failed to send N-SET: " + send_result.error().message);
        return send_result.error();
    }

    // Receive the response
    auto recv_result = assoc.receive_dimse(config_.timeout);
    if (recv_result.is_err()) {
        logger_->error("Failed to receive N-SET response: " + recv_result.error().message);
        return recv_result.error();
    }

    const auto& [recv_context_id, response] = recv_result.value();

    // Verify it's an N-SET response
    if (response.command() != command_field::n_set_rsp) {
        return kcenon::pacs::pacs_error<mpps_result>(
            kcenon::pacs::error_codes::mpps_unexpected_command,
            "Expected N-SET-RSP but received " +
            std::string(to_string(response.command())));
    }

    auto end_time = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        end_time - start_time);

    // Build result
    mpps_result result;
    result.mpps_sop_instance_uid = data.mpps_sop_instance_uid;
    result.status = static_cast<uint16_t>(response.status());
    result.elapsed = elapsed;

    // Extract error comment if present
    if (response.command_set().contains(tag_error_comment)) {
        result.error_comment = response.command_set().get_string(tag_error_comment);
    }

    // Update statistics
    sets_performed_.fetch_add(1, std::memory_order_relaxed);

    if (result.is_success()) {
        logger_->info("N-SET successful for MPPS: " + data.mpps_sop_instance_uid +
                      " (status: " + std::string(to_string(data.status)) + ")");
    } else {
        logger_->warn("N-SET returned status 0x" +
                      std::to_string(result.status) + " for MPPS: " +
                      data.mpps_sop_instance_uid);
    }

    return result;
}

network::Result<mpps_result> mpps_scu::complete(
    network::association& assoc,
    std::string_view mpps_uid,
    const std::vector<performed_series_info>& performed_series) {

    mpps_set_data data;
    data.mpps_sop_instance_uid = std::string(mpps_uid);
    data.status = mpps_status::completed;
    data.procedure_step_end_date = get_current_date();
    data.procedure_step_end_time = get_current_time();
    data.performed_series = performed_series;

    return set(assoc, data);
}

network::Result<mpps_result> mpps_scu::discontinue(
    network::association& assoc,
    std::string_view mpps_uid,
    std::string_view reason) {

    mpps_set_data data;
    data.mpps_sop_instance_uid = std::string(mpps_uid);
    data.status = mpps_status::discontinued;
    data.procedure_step_end_date = get_current_date();
    data.procedure_step_end_time = get_current_time();
    data.discontinuation_reason = std::string(reason);

    return set(assoc, data);
}

// =============================================================================
// Statistics
// =============================================================================

size_t mpps_scu::creates_performed() const noexcept {
    return creates_performed_.load(std::memory_order_relaxed);
}

size_t mpps_scu::sets_performed() const noexcept {
    return sets_performed_.load(std::memory_order_relaxed);
}

void mpps_scu::reset_statistics() noexcept {
    creates_performed_.store(0, std::memory_order_relaxed);
    sets_performed_.store(0, std::memory_order_relaxed);
}

// =============================================================================
// Private Implementation - Dataset Building
// =============================================================================

core::dicom_dataset mpps_scu::build_create_dataset(const mpps_create_data& data) const {
    using namespace core;
    using namespace encoding;

    dicom_dataset ds;

    // Performed Procedure Step Status - always IN PROGRESS for N-CREATE
    ds.set_string(mpps_tags::performed_procedure_step_status, vr_type::CS, "IN PROGRESS");

    // Performed Procedure Step Timing
    std::string start_date = data.procedure_step_start_date.empty()
        ? get_current_date() : data.procedure_step_start_date;
    std::string start_time = data.procedure_step_start_time.empty()
        ? get_current_time() : data.procedure_step_start_time;

    ds.set_string(mpps_tags::performed_procedure_step_start_date, vr_type::DA, start_date);
    ds.set_string(mpps_tags::performed_procedure_step_start_time, vr_type::TM, start_time);

    // PS3.4 Table F.7.2-1: Type 1 attributes have values and Type 2 attributes are
    // present even when empty; a peer that validates the N-CREATE refuses it otherwise.
    ds.set_string(tags::modality, vr_type::CS, data.modality);
    ds.set_string(mpps_tags::performed_station_ae_title, vr_type::AE,
                  data.station_ae_title.empty() ? std::string("UNKNOWN") : data.station_ae_title);
    ds.set_string(mpps_tags::performed_station_name, vr_type::SH, data.station_name);
    ds.set_string(dicom_tag{0x0040, 0x0243}, vr_type::SH, "");  // Performed Location

    // Procedure Step ID
    ds.set_string(mpps_tags::performed_procedure_step_id, vr_type::SH,
                  data.scheduled_procedure_step_id.empty() ? std::string("UNSPECIFIED") : data.scheduled_procedure_step_id);

    // Procedure Description
    ds.set_string(mpps_tags::performed_procedure_step_description, vr_type::LO, data.procedure_description);
    ds.set_string(dicom_tag{0x0040, 0x0255}, vr_type::LO, "");  // Performed Procedure Type Description
    ds.set_string(mpps_tags::performed_procedure_step_end_date, vr_type::DA, "");
    ds.set_string(mpps_tags::performed_procedure_step_end_time, vr_type::TM, "");
    ds.set_string(tags::study_id, vr_type::SH, "");
    (void)ds.get_or_create_sequence(dicom_tag{0x0008, 0x1032});  // Procedure Code Sequence
    (void)ds.get_or_create_sequence(dicom_tag{0x0040, 0x0260});  // Performed Protocol Code Sequence
    (void)ds.get_or_create_sequence(mpps_tags::performed_series_sequence);

    // Patient Information
    std::string patient_name = data.patient_name.empty() ? "ANONYMOUS" : data.patient_name;
    ds.set_string(tags::patient_name, vr_type::PN, patient_name);
    ds.set_string(tags::patient_id, vr_type::LO, data.patient_id);
    ds.set_string(tags::patient_birth_date, vr_type::DA, data.patient_birth_date);
    ds.set_string(tags::patient_sex, vr_type::CS, data.patient_sex);
    (void)ds.get_or_create_sequence(dicom_tag{0x0008, 0x1120});  // Referenced Patient Sequence

    // Study reference: these live in the Scheduled Step Attributes Sequence, which is Type 1.
    dicom_dataset scheduled;
    scheduled.set_string(tags::study_instance_uid, vr_type::UI, data.study_instance_uid);
    (void)scheduled.get_or_create_sequence(dicom_tag{0x0008, 0x1110});  // Referenced Study Sequence
    scheduled.set_string(tags::accession_number, vr_type::SH, data.accession_number);
    scheduled.set_string(dicom_tag{0x0040, 0x1001}, vr_type::SH, "");  // Requested Procedure ID
    scheduled.set_string(dicom_tag{0x0032, 0x1060}, vr_type::LO, "");  // Requested Procedure Description
    scheduled.set_string(dicom_tag{0x0040, 0x0009}, vr_type::SH, data.scheduled_procedure_step_id);
    scheduled.set_string(dicom_tag{0x0040, 0x0007}, vr_type::LO, "");  // Scheduled Procedure Step Description
    (void)scheduled.get_or_create_sequence(dicom_tag{0x0040, 0x0008});  // Scheduled Protocol Code Sequence
    ds.get_or_create_sequence(dicom_tag{0x0040, 0x0270}).push_back(std::move(scheduled));

    // Performing Information
    if (!data.performing_physician.empty()) {
        ds.set_string(mpps_tags::performing_physicians_name, vr_type::PN,
                      data.performing_physician);
    }
    if (!data.operator_name.empty()) {
        ds.set_string(mpps_tags::operators_name, vr_type::PN, data.operator_name);
    }

    return ds;
}

core::dicom_dataset mpps_scu::build_set_dataset(const mpps_set_data& data) const {
    using namespace core;
    using namespace encoding;

    dicom_dataset ds;

    // Update status
    ds.set_string(mpps_tags::performed_procedure_step_status, vr_type::CS,
                  std::string(to_string(data.status)));

    // End date/time
    std::string end_date = data.procedure_step_end_date.empty()
        ? get_current_date() : data.procedure_step_end_date;
    std::string end_time = data.procedure_step_end_time.empty()
        ? get_current_time() : data.procedure_step_end_time;

    ds.set_string(mpps_tags::performed_procedure_step_end_date, vr_type::DA, end_date);
    ds.set_string(mpps_tags::performed_procedure_step_end_time, vr_type::TM, end_time);

    // Add performed series sequence for COMPLETED status
    if (data.status == mpps_status::completed && !data.performed_series.empty()) {
        auto& seq = ds.get_or_create_sequence(mpps_tags::performed_series_sequence);
        for (const auto& s : data.performed_series) {
            dicom_dataset series_item;

            // PS3.4 Table F.7.2-1, items of the Performed Series Sequence.
            series_item.set_string(tags::series_instance_uid, vr_type::UI, s.series_uid);
            series_item.set_string(dicom_tag{0x0008, 0x0054}, vr_type::AE, "");  // Retrieve AE Title
            series_item.set_string(mpps_tags::series_description, vr_type::LO, s.series_description);
            series_item.set_string(mpps_tags::performing_physicians_name, vr_type::PN, s.performing_physician);
            series_item.set_string(mpps_tags::operators_name, vr_type::PN, s.operator_name);
            series_item.set_string(dicom_tag{0x0018, 0x1030}, vr_type::LO, s.protocol_name);
            auto& images = series_item.get_or_create_sequence(dicom_tag{0x0008, 0x1140});
            if (!s.sop_class_uid.empty()) {
                for (const auto& instance : s.sop_instance_uids) {
                    dicom_dataset reference;
                    reference.set_string(tags::referenced_sop_class_uid, vr_type::UI, s.sop_class_uid);
                    reference.set_string(tags::referenced_sop_instance_uid, vr_type::UI, instance);
                    images.push_back(std::move(reference));
                }
            }
            (void)series_item.get_or_create_sequence(dicom_tag{0x0040, 0x0220});  // Non-Image Composite

            seq.push_back(std::move(series_item));
        }
    }

    return ds;
}

// =============================================================================
// Private Implementation - Utility Functions
// =============================================================================

std::string mpps_scu::generate_mpps_uid() const {
    // Every instance shares these statics, so each thread owns its engine
    // (seeded once from std::random_device) instead of sharing one.
    static thread_local std::mt19937_64 gen{std::random_device{}()};
    static thread_local std::uniform_int_distribution<uint64_t> dist;

    auto now = std::chrono::system_clock::now();
    auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count();

    return std::string(uid_root) + "." + std::to_string(timestamp) +
           "." + std::to_string(dist(gen) % 100000);
}

std::string mpps_scu::get_current_date() const {
    auto now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y%m%d");
    return oss.str();
}

std::string mpps_scu::get_current_time() const {
    auto now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm, "%H%M%S");
    return oss.str();
}

uint16_t mpps_scu::next_message_id() noexcept {
    uint16_t id = message_id_counter_.fetch_add(1, std::memory_order_relaxed);
    // Wrap around at 0xFFFF, skip 0 (reserved)
    if (id == 0) {
        id = message_id_counter_.fetch_add(1, std::memory_order_relaxed);
    }
    return id;
}

}  // namespace kcenon::pacs::services
