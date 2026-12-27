// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file phi_boundary_compile_probe.cpp
 * @brief Paired Baseline B (control) vs Candidate C (negative) compiler probe for PHI W11 V34
 *
 * Compiled directly by validation/phi/capture_m4_evidence.py with the active
 * project compiler and include paths from build/compile_commands.json:
 * - Mode B (`-DPHI_PROBE_MODE_B=1`) MUST compile cleanly (rc == 0) for cases 1..8
 *   using plain `std::string` fields from `scoped_patient_row` and legacy
 *   `storage::patient_record`, proving every real header resolves with zero
 *   missing-header failures.
 * - Mode C (`-DPHI_PROBE_MODE_C=1`) MUST fail to compile (rc != 0) for cases 1..8
 *   for the expected type-safety reason on `phi<std::string>`.
 * - Case 9 (`-DPHI_PROBE_MODE_C=1 -DPHI_PROBE_CASE=9`) verifies that the
 *   approved `candidate_c_release_writer` path compiles cleanly.
 *
 * @see kcenon/pacs_system#1397 (PHI W11)
 */

#include <format>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <kcenon/pacs/compat/format.h>
#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/integration/logger_adapter.h>
#include <kcenon/pacs/storage/patient_record.h>
#include <kcenon/pacs/storage/scoped_patient_storage.h>
#include <kcenon/pacs/web/protected_patient_read.h>
#include <kcenon/pacs/web/rest_types.h>

#include "../../src/web/phi_patient_model.h"

#if !defined(PHI_PROBE_MODE_B) && !defined(PHI_PROBE_MODE_C)
#error "Define either PHI_PROBE_MODE_B=1 or PHI_PROBE_MODE_C=1"
#endif

#if !defined(PHI_PROBE_CASE)
#error "Define PHI_PROBE_CASE in 1..9"
#endif

namespace kcenon::pacs::web::probe {

#if defined(PHI_PROBE_MODE_B)
using probe_row_t = storage::scoped_patient_row;
using probe_name_t = std::string;
#else
using probe_row_t = phi_patient_row;
using probe_name_t = phi<std::string>;
#endif

[[nodiscard]] auto make_probe_row() -> probe_row_t {
    storage::scoped_patient_row raw;
    raw.internal_patient_pk = 1;
    raw.patient_id = "PROBE-001";
    raw.patient_name = "PROBE^CONTROL";
#if defined(PHI_PROBE_MODE_B)
    return raw;
#else
    return phi_read_model_converter::convert_row(std::move(raw));
#endif
}

[[nodiscard]] auto run_probe() -> std::size_t {
    // Keep legacy public patient_record compiled as a control in every probe TU
    storage::patient_record legacy_control;
    legacy_control.patient_id = "PROBE-LEGACY";
    legacy_control.patient_name = "PROBE^LEGACY";
    const bool legacy_ok = legacy_control.is_valid();
    (void)legacy_ok;

    auto row = make_probe_row();

#if PHI_PROBE_CASE == 1
    // Case 1: std::string copy or conversion
    std::string leaked = *row.patient_name;
    return leaked.size();
#elif PHI_PROBE_CASE == 2
    // Case 2: std::string_view conversion / borrowing
    std::string_view borrowed(*row.patient_name);
    return borrowed.size();
#elif PHI_PROBE_CASE == 3
    // Case 3: std::ostream insertion
    std::ostringstream oss;
    oss << *row.patient_name;
    return oss.str().size();
#elif PHI_PROBE_CASE == 4
    // Case 4: std::format / compat::format
    auto formatted = compat::format("patient={}", *row.patient_name);
    return formatted.size();
#elif PHI_PROBE_CASE == 5
    // Case 5: logger_adapter formatted logging
    integration::logger_adapter::info("patient={}", *row.patient_name);
    return 0u;
#elif PHI_PROBE_CASE == 6
    // Case 6: web::json_escape
    auto escaped = json_escape(*row.patient_name);
    return escaped.size();
#elif PHI_PROBE_CASE == 7
    // Case 7: web::make_error_json error response construction
    auto err_body = make_error_json("INVALID_PATIENT", *row.patient_name);
    return err_body.size();
#elif PHI_PROBE_CASE == 8
    // Case 8: nested Result / vector / optional extraction followed by unapproved output
    std::vector<std::optional<probe_name_t>> items;
    items.push_back(std::move(row.patient_name));
    auto res = Result<std::vector<std::optional<probe_name_t>>>::ok(
        std::move(items));
    auto extracted = std::move(*res.value()[0]);
    auto leaked = json_escape(extracted);
    return leaked.size();
#elif PHI_PROBE_CASE == 9
    // Case 9: approved Candidate C writer call-site compiles cleanly
    phi_detail_result detail;
    detail.snapshot_id = 1u;
    detail.lock_released_on_return = true;
    detail.row.emplace(std::move(row));
    (void)detail.row->patient_name->is_present();
    return sizeof(&candidate_c_release_writer::write_detail);
#else
#error "Unsupported PHI_PROBE_CASE value (expected 1..9)"
#endif
}

}  // namespace kcenon::pacs::web::probe
