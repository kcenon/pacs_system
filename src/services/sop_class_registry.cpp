// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file sop_class_registry.cpp
 * @brief Implementation of SOP Class Registry
 */

#include "kcenon/pacs/services/sop_class_registry.h"
#include "kcenon/pacs/services/storage_commitment_types.h"
#include "kcenon/pacs/services/sop_classes/dx_storage.h"
#include "kcenon/pacs/services/sop_classes/nm_storage.h"
#include "kcenon/pacs/services/sop_classes/pet_storage.h"
#include "kcenon/pacs/services/sop_classes/rt_storage.h"
#include "kcenon/pacs/services/sop_classes/seg_storage.h"
#include "kcenon/pacs/services/sop_classes/sr_storage.h"
#include "kcenon/pacs/services/sop_classes/us_storage.h"
#include "kcenon/pacs/services/sop_classes/wsi_storage.h"
#include "kcenon/pacs/services/sop_classes/xa_storage.h"
#include "kcenon/pacs/services/sop_classes/ophthalmic_storage.h"
#include "kcenon/pacs/services/sop_classes/parametric_map_storage.h"
#include "kcenon/pacs/services/sop_classes/waveform_storage.h"

#include <algorithm>
#include <array>

namespace kcenon::pacs::services {

// =============================================================================
// Singleton Implementation
// =============================================================================

sop_class_registry& sop_class_registry::instance() {
    static sop_class_registry instance;
    return instance;
}

sop_class_registry::sop_class_registry() {
    register_standard_sop_classes();
}

// =============================================================================
// Query Methods
// =============================================================================

bool sop_class_registry::is_supported(std::string_view uid) const {
    return registry_.find(std::string(uid)) != registry_.end();
}

const sop_class_info* sop_class_registry::get_info(std::string_view uid) const {
    auto it = registry_.find(std::string(uid));
    if (it != registry_.end()) {
        return &it->second;
    }
    return nullptr;
}

std::vector<std::string>
sop_class_registry::get_by_category(sop_class_category category) const {
    std::vector<std::string> result;
    for (const auto& [uid, info] : registry_) {
        if (info.category == category) {
            result.push_back(uid);
        }
    }
    return result;
}

std::vector<std::string>
sop_class_registry::get_by_modality(modality_type modality, bool include_retired) const {
    std::vector<std::string> result;
    for (const auto& [uid, info] : registry_) {
        if (info.category == sop_class_category::storage &&
            info.modality == modality &&
            (include_retired || !info.is_retired)) {
            result.push_back(uid);
        }
    }
    return result;
}

std::vector<std::string>
sop_class_registry::get_all_storage_classes(bool include_retired) const {
    std::vector<std::string> result;
    for (const auto& [uid, info] : registry_) {
        if (info.category == sop_class_category::storage &&
            (include_retired || !info.is_retired)) {
            result.push_back(uid);
        }
    }
    return result;
}

std::vector<std::string> sop_class_registry::get_all() const {
    std::vector<std::string> result;
    result.reserve(registry_.size());
    for (const auto& [uid, info] : registry_) {
        result.push_back(uid);
    }
    return result;
}

bool sop_class_registry::register_sop_class(const sop_class_info& info) {
    auto [it, inserted] = registry_.emplace(
        std::string(info.uid),
        info
    );
    return inserted;
}

// =============================================================================
// Modality Conversion
// =============================================================================

std::string_view sop_class_registry::modality_to_string(modality_type modality) noexcept {
    switch (modality) {
        case modality_type::ct: return "CT";
        case modality_type::mr: return "MR";
        case modality_type::us: return "US";
        case modality_type::xa: return "XA";
        case modality_type::xrf: return "RF";
        case modality_type::cr: return "CR";
        case modality_type::dx: return "DX";
        case modality_type::mg: return "MG";
        case modality_type::nm: return "NM";
        case modality_type::pet: return "PT";
        case modality_type::rt: return "RT";
        case modality_type::sc: return "SC";
        case modality_type::sr: return "SR";
        case modality_type::seg: return "SEG";
        case modality_type::sm: return "SM";
        case modality_type::op: return "OP";
        case modality_type::pmap: return "RWV";
        case modality_type::other: return "OT";
    }
    return "OT";
}

modality_type sop_class_registry::parse_modality(std::string_view modality) noexcept {
    if (modality == "CT") return modality_type::ct;
    if (modality == "MR") return modality_type::mr;
    if (modality == "US") return modality_type::us;
    if (modality == "XA") return modality_type::xa;
    if (modality == "RF" || modality == "XRF") return modality_type::xrf;
    if (modality == "CR") return modality_type::cr;
    if (modality == "DX") return modality_type::dx;
    if (modality == "MG") return modality_type::mg;
    if (modality == "NM") return modality_type::nm;
    if (modality == "PT" || modality == "PET") return modality_type::pet;
    // RT modalities: RTPLAN, RTDOSE, RTSTRUCT, RTIMAGE, RTRECORD
    if (modality == "RT" || modality == "RTPLAN" || modality == "RTDOSE" ||
        modality == "RTSTRUCT" || modality == "RTIMAGE" || modality == "RTRECORD") {
        return modality_type::rt;
    }
    if (modality == "SC") return modality_type::sc;
    if (modality == "SR") return modality_type::sr;
    if (modality == "SEG") return modality_type::seg;
    if (modality == "SM") return modality_type::sm;
    if (modality == "OP" || modality == "OPT") return modality_type::op;
    if (modality == "RWV" || modality == "PMAP") return modality_type::pmap;
    return modality_type::other;
}

// =============================================================================
// Registration Methods
// =============================================================================

void sop_class_registry::register_standard_sop_classes() {
    register_us_sop_classes();
    register_xa_sop_classes();
    register_dx_sop_classes();
    register_ct_sop_classes();
    register_mr_sop_classes();
    register_pet_sop_classes();
    register_nm_sop_classes();
    register_rt_sop_classes();
    register_seg_sop_classes();
    register_sr_sop_classes();
    register_print_sop_classes();
    register_ups_sop_classes();
    register_wsi_sop_classes();
    register_ophthalmic_sop_classes();
    register_parametric_map_sop_classes();
    register_waveform_sop_classes();
    register_other_sop_classes();
}

void sop_class_registry::register_us_sop_classes() {
    // US Image Storage
    registry_.emplace(
        std::string(sop_classes::us_image_storage_uid),
        sop_class_info{
            sop_classes::us_image_storage_uid,
            "US Image Storage",
            sop_class_category::storage,
            modality_type::us,
            false,
            false
        }
    );

    // US Multi-frame Image Storage
    registry_.emplace(
        std::string(sop_classes::us_multiframe_image_storage_uid),
        sop_class_info{
            sop_classes::us_multiframe_image_storage_uid,
            "US Multi-frame Image Storage",
            sop_class_category::storage,
            modality_type::us,
            false,
            true
        }
    );

    // US Image Storage (Retired)
    registry_.emplace(
        std::string(sop_classes::us_image_storage_retired_uid),
        sop_class_info{
            sop_classes::us_image_storage_retired_uid,
            "US Image Storage (Retired)",
            sop_class_category::storage,
            modality_type::us,
            true,
            false
        }
    );

    // US Multi-frame Image Storage (Retired)
    registry_.emplace(
        std::string(sop_classes::us_multiframe_image_storage_retired_uid),
        sop_class_info{
            sop_classes::us_multiframe_image_storage_retired_uid,
            "US Multi-frame Image Storage (Retired)",
            sop_class_category::storage,
            modality_type::us,
            true,
            true
        }
    );
}

void sop_class_registry::register_xa_sop_classes() {
    // XA Image Storage
    registry_.emplace(
        std::string(sop_classes::xa_image_storage_uid),
        sop_class_info{
            sop_classes::xa_image_storage_uid,
            "X-Ray Angiographic Image Storage",
            sop_class_category::storage,
            modality_type::xa,
            false,
            true  // supports multiframe
        }
    );

    // Enhanced XA Image Storage
    registry_.emplace(
        std::string(sop_classes::enhanced_xa_image_storage_uid),
        sop_class_info{
            sop_classes::enhanced_xa_image_storage_uid,
            "Enhanced XA Image Storage",
            sop_class_category::storage,
            modality_type::xa,
            false,
            true
        }
    );

    // XRF Image Storage
    registry_.emplace(
        std::string(sop_classes::xrf_image_storage_uid),
        sop_class_info{
            sop_classes::xrf_image_storage_uid,
            "X-Ray Radiofluoroscopic Image Storage",
            sop_class_category::storage,
            modality_type::xrf,
            false,
            true
        }
    );

    // X-Ray 3D Angiographic Image Storage
    registry_.emplace(
        std::string(sop_classes::xray_3d_angiographic_image_storage_uid),
        sop_class_info{
            sop_classes::xray_3d_angiographic_image_storage_uid,
            "X-Ray 3D Angiographic Image Storage",
            sop_class_category::storage,
            modality_type::xa,
            false,
            true
        }
    );

    // X-Ray 3D Craniofacial Image Storage
    registry_.emplace(
        std::string(sop_classes::xray_3d_craniofacial_image_storage_uid),
        sop_class_info{
            sop_classes::xray_3d_craniofacial_image_storage_uid,
            "X-Ray 3D Craniofacial Image Storage",
            sop_class_category::storage,
            modality_type::xa,
            false,
            true
        }
    );
}

void sop_class_registry::register_dx_sop_classes() {
    // Digital X-Ray Image Storage - For Presentation
    registry_.emplace(
        std::string(sop_classes::dx_image_storage_for_presentation_uid),
        sop_class_info{
            sop_classes::dx_image_storage_for_presentation_uid,
            "Digital X-Ray Image Storage - For Presentation",
            sop_class_category::storage,
            modality_type::dx,
            false,
            false
        }
    );

    // Digital X-Ray Image Storage - For Processing
    registry_.emplace(
        std::string(sop_classes::dx_image_storage_for_processing_uid),
        sop_class_info{
            sop_classes::dx_image_storage_for_processing_uid,
            "Digital X-Ray Image Storage - For Processing",
            sop_class_category::storage,
            modality_type::dx,
            false,
            false
        }
    );

    // Digital Mammography X-Ray Image Storage - For Presentation
    registry_.emplace(
        std::string(sop_classes::mammography_image_storage_for_presentation_uid),
        sop_class_info{
            sop_classes::mammography_image_storage_for_presentation_uid,
            "Digital Mammography X-Ray Image Storage - For Presentation",
            sop_class_category::storage,
            modality_type::mg,
            false,
            false
        }
    );

    // Digital Mammography X-Ray Image Storage - For Processing
    registry_.emplace(
        std::string(sop_classes::mammography_image_storage_for_processing_uid),
        sop_class_info{
            sop_classes::mammography_image_storage_for_processing_uid,
            "Digital Mammography X-Ray Image Storage - For Processing",
            sop_class_category::storage,
            modality_type::mg,
            false,
            false
        }
    );

    // Digital Intra-Oral X-Ray Image Storage - For Presentation
    registry_.emplace(
        std::string(sop_classes::intraoral_image_storage_for_presentation_uid),
        sop_class_info{
            sop_classes::intraoral_image_storage_for_presentation_uid,
            "Digital Intra-Oral X-Ray Image Storage - For Presentation",
            sop_class_category::storage,
            modality_type::dx,  // Intra-oral uses DX modality
            false,
            false
        }
    );

    // Digital Intra-Oral X-Ray Image Storage - For Processing
    registry_.emplace(
        std::string(sop_classes::intraoral_image_storage_for_processing_uid),
        sop_class_info{
            sop_classes::intraoral_image_storage_for_processing_uid,
            "Digital Intra-Oral X-Ray Image Storage - For Processing",
            sop_class_category::storage,
            modality_type::dx,  // Intra-oral uses DX modality
            false,
            false
        }
    );
}

void sop_class_registry::register_ct_sop_classes() {
    // CT Image Storage
    registry_.emplace(
        "1.2.840.10008.5.1.4.1.1.2",
        sop_class_info{
            "1.2.840.10008.5.1.4.1.1.2",
            "CT Image Storage",
            sop_class_category::storage,
            modality_type::ct,
            false,
            false
        }
    );

    // Enhanced CT Image Storage
    registry_.emplace(
        "1.2.840.10008.5.1.4.1.1.2.1",
        sop_class_info{
            "1.2.840.10008.5.1.4.1.1.2.1",
            "Enhanced CT Image Storage",
            sop_class_category::storage,
            modality_type::ct,
            false,
            true
        }
    );

    // Legacy Converted Enhanced CT Image Storage
    registry_.emplace(
        "1.2.840.10008.5.1.4.1.1.2.2",
        sop_class_info{
            "1.2.840.10008.5.1.4.1.1.2.2",
            "Legacy Converted Enhanced CT Image Storage",
            sop_class_category::storage,
            modality_type::ct,
            false,
            false
        }
    );
}

void sop_class_registry::register_mr_sop_classes() {
    // MR Image Storage
    registry_.emplace(
        "1.2.840.10008.5.1.4.1.1.4",
        sop_class_info{
            "1.2.840.10008.5.1.4.1.1.4",
            "MR Image Storage",
            sop_class_category::storage,
            modality_type::mr,
            false,
            false
        }
    );

    // Enhanced MR Image Storage
    registry_.emplace(
        "1.2.840.10008.5.1.4.1.1.4.1",
        sop_class_info{
            "1.2.840.10008.5.1.4.1.1.4.1",
            "Enhanced MR Image Storage",
            sop_class_category::storage,
            modality_type::mr,
            false,
            true
        }
    );
}

void sop_class_registry::register_pet_sop_classes() {
    // PET Image Storage
    registry_.emplace(
        std::string(sop_classes::pet_image_storage_uid),
        sop_class_info{
            sop_classes::pet_image_storage_uid,
            "PET Image Storage",
            sop_class_category::storage,
            modality_type::pet,
            false,
            false
        }
    );

    // Enhanced PET Image Storage
    registry_.emplace(
        std::string(sop_classes::enhanced_pet_image_storage_uid),
        sop_class_info{
            sop_classes::enhanced_pet_image_storage_uid,
            "Enhanced PET Image Storage",
            sop_class_category::storage,
            modality_type::pet,
            false,
            true  // supports multiframe
        }
    );

    // Legacy Converted Enhanced PET Image Storage
    registry_.emplace(
        std::string(sop_classes::legacy_converted_enhanced_pet_image_storage_uid),
        sop_class_info{
            sop_classes::legacy_converted_enhanced_pet_image_storage_uid,
            "Legacy Converted Enhanced PET Image Storage",
            sop_class_category::storage,
            modality_type::pet,
            false,
            true  // supports multiframe
        }
    );
}

void sop_class_registry::register_nm_sop_classes() {
    // NM Image Storage
    registry_.emplace(
        std::string(sop_classes::nm_image_storage_uid),
        sop_class_info{
            sop_classes::nm_image_storage_uid,
            "NM Image Storage",
            sop_class_category::storage,
            modality_type::nm,
            false,
            true  // supports multiframe (SPECT, dynamic, gated)
        }
    );

    // NM Image Storage (Retired)
    registry_.emplace(
        std::string(sop_classes::nm_image_storage_retired_uid),
        sop_class_info{
            sop_classes::nm_image_storage_retired_uid,
            "NM Image Storage (Retired)",
            sop_class_category::storage,
            modality_type::nm,
            true,  // retired
            true   // supports multiframe
        }
    );
}

void sop_class_registry::register_rt_sop_classes() {
    // RT Plan Storage
    registry_.emplace(
        std::string(sop_classes::rt_plan_storage_uid),
        sop_class_info{
            sop_classes::rt_plan_storage_uid,
            "RT Plan Storage",
            sop_class_category::storage,
            modality_type::rt,
            false,
            false  // no multiframe
        }
    );

    // RT Dose Storage
    registry_.emplace(
        std::string(sop_classes::rt_dose_storage_uid),
        sop_class_info{
            sop_classes::rt_dose_storage_uid,
            "RT Dose Storage",
            sop_class_category::storage,
            modality_type::rt,
            false,
            true  // supports multiframe (dose grids)
        }
    );

    // RT Structure Set Storage
    registry_.emplace(
        std::string(sop_classes::rt_structure_set_storage_uid),
        sop_class_info{
            sop_classes::rt_structure_set_storage_uid,
            "RT Structure Set Storage",
            sop_class_category::storage,
            modality_type::rt,
            false,
            false  // no multiframe
        }
    );

    // RT Image Storage
    registry_.emplace(
        std::string(sop_classes::rt_image_storage_uid),
        sop_class_info{
            sop_classes::rt_image_storage_uid,
            "RT Image Storage",
            sop_class_category::storage,
            modality_type::rt,
            false,
            false  // typically single frame
        }
    );

    // RT Beams Treatment Record Storage
    registry_.emplace(
        std::string(sop_classes::rt_beams_treatment_record_storage_uid),
        sop_class_info{
            sop_classes::rt_beams_treatment_record_storage_uid,
            "RT Beams Treatment Record Storage",
            sop_class_category::storage,
            modality_type::rt,
            false,
            false
        }
    );

    // RT Brachy Treatment Record Storage
    registry_.emplace(
        std::string(sop_classes::rt_brachy_treatment_record_storage_uid),
        sop_class_info{
            sop_classes::rt_brachy_treatment_record_storage_uid,
            "RT Brachy Treatment Record Storage",
            sop_class_category::storage,
            modality_type::rt,
            false,
            false
        }
    );

    // RT Treatment Summary Record Storage
    registry_.emplace(
        std::string(sop_classes::rt_treatment_summary_record_storage_uid),
        sop_class_info{
            sop_classes::rt_treatment_summary_record_storage_uid,
            "RT Treatment Summary Record Storage",
            sop_class_category::storage,
            modality_type::rt,
            false,
            false
        }
    );

    // RT Ion Plan Storage
    registry_.emplace(
        std::string(sop_classes::rt_ion_plan_storage_uid),
        sop_class_info{
            sop_classes::rt_ion_plan_storage_uid,
            "RT Ion Plan Storage",
            sop_class_category::storage,
            modality_type::rt,
            false,
            false
        }
    );

    // RT Ion Beams Treatment Record Storage
    registry_.emplace(
        std::string(sop_classes::rt_ion_beams_treatment_record_storage_uid),
        sop_class_info{
            sop_classes::rt_ion_beams_treatment_record_storage_uid,
            "RT Ion Beams Treatment Record Storage",
            sop_class_category::storage,
            modality_type::rt,
            false,
            false
        }
    );
}

void sop_class_registry::register_seg_sop_classes() {
    // Segmentation Storage
    registry_.emplace(
        std::string(sop_classes::segmentation_storage_uid),
        sop_class_info{
            sop_classes::segmentation_storage_uid,
            "Segmentation Storage",
            sop_class_category::storage,
            modality_type::seg,
            false,
            true  // supports multiframe
        }
    );

    // Surface Segmentation Storage
    registry_.emplace(
        std::string(sop_classes::surface_segmentation_storage_uid),
        sop_class_info{
            sop_classes::surface_segmentation_storage_uid,
            "Surface Segmentation Storage",
            sop_class_category::storage,
            modality_type::seg,
            false,
            false
        }
    );

    // Height Map Segmentation Storage (Supplement 240)
    registry_.emplace(
        std::string(sop_classes::heightmap_segmentation_storage_uid),
        sop_class_info{
            sop_classes::heightmap_segmentation_storage_uid,
            "Height Map Segmentation Storage",
            sop_class_category::storage,
            modality_type::seg,
            false,
            true  // supports multiframe (enhanced multi-frame architecture)
        }
    );

    // Label Map Segmentation Storage (Supplement 243)
    registry_.emplace(
        std::string(sop_classes::label_map_segmentation_storage_uid),
        sop_class_info{
            sop_classes::label_map_segmentation_storage_uid,
            "Label Map Segmentation Storage",
            sop_class_category::storage,
            modality_type::seg,
            false,
            true  // supports multiframe (enhanced multi-frame architecture)
        }
    );
}

void sop_class_registry::register_sr_sop_classes() {
    // Basic Text SR Storage
    registry_.emplace(
        std::string(sop_classes::basic_text_sr_storage_uid),
        sop_class_info{
            sop_classes::basic_text_sr_storage_uid,
            "Basic Text SR Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );

    // Enhanced SR Storage
    registry_.emplace(
        std::string(sop_classes::enhanced_sr_storage_uid),
        sop_class_info{
            sop_classes::enhanced_sr_storage_uid,
            "Enhanced SR Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );

    // Comprehensive SR Storage
    registry_.emplace(
        std::string(sop_classes::comprehensive_sr_storage_uid),
        sop_class_info{
            sop_classes::comprehensive_sr_storage_uid,
            "Comprehensive SR Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );

    // Comprehensive 3D SR Storage
    registry_.emplace(
        std::string(sop_classes::comprehensive_3d_sr_storage_uid),
        sop_class_info{
            sop_classes::comprehensive_3d_sr_storage_uid,
            "Comprehensive 3D SR Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );

    // Extensible SR Storage
    registry_.emplace(
        std::string(sop_classes::extensible_sr_storage_uid),
        sop_class_info{
            sop_classes::extensible_sr_storage_uid,
            "Extensible SR Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );

    // Key Object Selection Document Storage
    registry_.emplace(
        std::string(sop_classes::key_object_selection_document_storage_uid),
        sop_class_info{
            sop_classes::key_object_selection_document_storage_uid,
            "Key Object Selection Document Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );

    // Mammography CAD SR Storage
    registry_.emplace(
        std::string(sop_classes::mammography_cad_sr_storage_uid),
        sop_class_info{
            sop_classes::mammography_cad_sr_storage_uid,
            "Mammography CAD SR Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );

    // Chest CAD SR Storage
    registry_.emplace(
        std::string(sop_classes::chest_cad_sr_storage_uid),
        sop_class_info{
            sop_classes::chest_cad_sr_storage_uid,
            "Chest CAD SR Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );

    // Colon CAD SR Storage
    registry_.emplace(
        std::string(sop_classes::colon_cad_sr_storage_uid),
        sop_class_info{
            sop_classes::colon_cad_sr_storage_uid,
            "Colon CAD SR Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );

    // X-Ray Radiation Dose SR Storage
    registry_.emplace(
        std::string(sop_classes::xray_radiation_dose_sr_storage_uid),
        sop_class_info{
            sop_classes::xray_radiation_dose_sr_storage_uid,
            "X-Ray Radiation Dose SR Storage",
            sop_class_category::storage,
            modality_type::sr,
            false,
            false
        }
    );
}

void sop_class_registry::register_print_sop_classes() {
    // Basic Film Session SOP Class (PS3.4 Annex H)
    registry_.emplace(
        "1.2.840.10008.5.1.1.1",
        sop_class_info{
            "1.2.840.10008.5.1.1.1",
            "Basic Film Session",
            sop_class_category::print,
            modality_type::other,
            false,
            false
        }
    );

    // Basic Film Box SOP Class
    registry_.emplace(
        "1.2.840.10008.5.1.1.2",
        sop_class_info{
            "1.2.840.10008.5.1.1.2",
            "Basic Film Box",
            sop_class_category::print,
            modality_type::other,
            false,
            false
        }
    );

    // Basic Grayscale Image Box SOP Class
    registry_.emplace(
        "1.2.840.10008.5.1.1.4",
        sop_class_info{
            "1.2.840.10008.5.1.1.4",
            "Basic Grayscale Image Box",
            sop_class_category::print,
            modality_type::other,
            false,
            false
        }
    );

    // Basic Color Image Box SOP Class
    registry_.emplace(
        "1.2.840.10008.5.1.1.4.1",
        sop_class_info{
            "1.2.840.10008.5.1.1.4.1",
            "Basic Color Image Box",
            sop_class_category::print,
            modality_type::other,
            false,
            false
        }
    );

    // Printer SOP Class
    registry_.emplace(
        "1.2.840.10008.5.1.1.16",
        sop_class_info{
            "1.2.840.10008.5.1.1.16",
            "Printer",
            sop_class_category::print,
            modality_type::other,
            false,
            false
        }
    );

    // Basic Grayscale Print Management Meta SOP Class
    registry_.emplace(
        "1.2.840.10008.5.1.1.9",
        sop_class_info{
            "1.2.840.10008.5.1.1.9",
            "Basic Grayscale Print Management Meta",
            sop_class_category::print,
            modality_type::other,
            false,
            false
        }
    );

    // Basic Color Print Management Meta SOP Class
    registry_.emplace(
        "1.2.840.10008.5.1.1.18",
        sop_class_info{
            "1.2.840.10008.5.1.1.18",
            "Basic Color Print Management Meta",
            sop_class_category::print,
            modality_type::other,
            false,
            false
        }
    );
}

void sop_class_registry::register_ups_sop_classes() {
    // UPS Push SOP Class (PS3.4 Annex CC)
    registry_.emplace(
        "1.2.840.10008.5.1.4.34.6.1",
        sop_class_info{
            "1.2.840.10008.5.1.4.34.6.1",
            "Unified Procedure Step - Push SOP Class",
            sop_class_category::ups,
            modality_type::other,
            false,
            false
        }
    );

    // UPS Watch SOP Class (PS3.4 Annex CC)
    registry_.emplace(
        "1.2.840.10008.5.1.4.34.6.2",
        sop_class_info{
            "1.2.840.10008.5.1.4.34.6.2",
            "Unified Procedure Step - Watch SOP Class",
            sop_class_category::ups,
            modality_type::other,
            false,
            false
        }
    );

    // UPS Pull SOP Class (PS3.4 Annex CC)
    registry_.emplace(
        "1.2.840.10008.5.1.4.34.6.3",
        sop_class_info{
            "1.2.840.10008.5.1.4.34.6.3",
            "Unified Procedure Step - Pull SOP Class",
            sop_class_category::ups,
            modality_type::other,
            false,
            false
        }
    );

    // UPS Event SOP Class (PS3.4 Annex CC)
    registry_.emplace(
        "1.2.840.10008.5.1.4.34.6.4",
        sop_class_info{
            "1.2.840.10008.5.1.4.34.6.4",
            "Unified Procedure Step - Event SOP Class",
            sop_class_category::ups,
            modality_type::other,
            false,
            false
        }
    );

    // UPS Query SOP Class (PS3.4 Annex CC)
    registry_.emplace(
        "1.2.840.10008.5.1.4.34.6.5",
        sop_class_info{
            "1.2.840.10008.5.1.4.34.6.5",
            "Unified Procedure Step - Query SOP Class",
            sop_class_category::ups,
            modality_type::other,
            false,
            false
        }
    );
}

void sop_class_registry::register_wsi_sop_classes() {
    // VL Whole Slide Microscopy Image Storage
    registry_.emplace(
        std::string(sop_classes::wsi_image_storage_uid),
        sop_class_info{
            sop_classes::wsi_image_storage_uid,
            "VL Whole Slide Microscopy Image Storage",
            sop_class_category::storage,
            modality_type::sm,
            false,
            true  // supports multiframe (tiled images)
        }
    );
}

void sop_class_registry::register_ophthalmic_sop_classes() {
    // Ophthalmic Photography 8 Bit Image Storage
    registry_.emplace(
        std::string(sop_classes::ophthalmic_photo_8bit_storage_uid),
        sop_class_info{
            sop_classes::ophthalmic_photo_8bit_storage_uid,
            "Ophthalmic Photography 8 Bit Image Storage",
            sop_class_category::storage,
            modality_type::op,
            false,
            false
        }
    );

    // Ophthalmic Photography 16 Bit Image Storage
    registry_.emplace(
        std::string(sop_classes::ophthalmic_photo_16bit_storage_uid),
        sop_class_info{
            sop_classes::ophthalmic_photo_16bit_storage_uid,
            "Ophthalmic Photography 16 Bit Image Storage",
            sop_class_category::storage,
            modality_type::op,
            false,
            false
        }
    );

    // Ophthalmic Tomography Image Storage (OCT)
    registry_.emplace(
        std::string(sop_classes::ophthalmic_tomography_storage_uid),
        sop_class_info{
            sop_classes::ophthalmic_tomography_storage_uid,
            "Ophthalmic Tomography Image Storage",
            sop_class_category::storage,
            modality_type::op,
            false,
            true  // OCT produces multi-frame B-scan volumes
        }
    );

    // Wide Field Ophthalmic Photography Stereographic Projection Image Storage
    registry_.emplace(
        std::string(sop_classes::wide_field_ophthalmic_photo_storage_uid),
        sop_class_info{
            sop_classes::wide_field_ophthalmic_photo_storage_uid,
            "Wide Field Ophthalmic Photography Stereographic Projection Image Storage",
            sop_class_category::storage,
            modality_type::op,
            false,
            false
        }
    );

    // Ophthalmic OCT B-scan Volume Analysis Storage
    registry_.emplace(
        std::string(sop_classes::ophthalmic_oct_bscan_analysis_storage_uid),
        sop_class_info{
            sop_classes::ophthalmic_oct_bscan_analysis_storage_uid,
            "Ophthalmic OCT B-scan Volume Analysis Storage",
            sop_class_category::storage,
            modality_type::op,
            false,
            true  // B-scan volume analysis is multi-frame
        }
    );
}

void sop_class_registry::register_parametric_map_sop_classes() {
    // Parametric Map Storage
    registry_.emplace(
        std::string(sop_classes::parametric_map_storage_uid),
        sop_class_info{
            sop_classes::parametric_map_storage_uid,
            "Parametric Map Storage",
            sop_class_category::storage,
            modality_type::pmap,
            false,
            true  // always multi-frame
        }
    );
}

void sop_class_registry::register_waveform_sop_classes() {
    // Register all waveform storage SOP classes
    auto waveform_classes = sop_classes::get_waveform_storage_sop_classes(true, true);
    for (const auto& uid : waveform_classes) {
        const auto* wf_info = sop_classes::get_waveform_sop_class_info(uid);
        if (wf_info) {
            registry_.emplace(
                uid,
                sop_class_info{
                    wf_info->uid,
                    wf_info->name,
                    sop_class_category::storage,
                    modality_type::other,
                    wf_info->is_retired,
                    false  // waveform objects are not multiframe images
                }
            );
        }
    }
}

void sop_class_registry::register_other_sop_classes() {
    // CR Image Storage
    registry_.emplace(
        "1.2.840.10008.5.1.4.1.1.1",
        sop_class_info{
            "1.2.840.10008.5.1.4.1.1.1",
            "CR Image Storage",
            sop_class_category::storage,
            modality_type::cr,
            false,
            false
        }
    );

    // Note: DX SOP classes are now registered in register_dx_sop_classes()

    // Secondary Capture Image Storage
    registry_.emplace(
        "1.2.840.10008.5.1.4.1.1.7",
        sop_class_info{
            "1.2.840.10008.5.1.4.1.1.7",
            "Secondary Capture Image Storage",
            sop_class_category::storage,
            modality_type::sc,
            false,
            false
        }
    );

    // Multi-frame Secondary Capture and encapsulated documents
    struct other_storage {
        std::string_view uid;
        std::string_view name;
        modality_type modality;
        bool multiframe;
    };
    static constexpr std::array<other_storage, 6> other_storage_classes{{
        {"1.2.840.10008.5.1.4.1.1.7.1", "Multi-frame Single Bit Secondary Capture Image Storage",
         modality_type::sc, true},
        {"1.2.840.10008.5.1.4.1.1.7.2", "Multi-frame Grayscale Byte Secondary Capture Image Storage",
         modality_type::sc, true},
        {"1.2.840.10008.5.1.4.1.1.7.3", "Multi-frame Grayscale Word Secondary Capture Image Storage",
         modality_type::sc, true},
        {"1.2.840.10008.5.1.4.1.1.7.4", "Multi-frame True Color Secondary Capture Image Storage",
         modality_type::sc, true},
        {"1.2.840.10008.5.1.4.1.1.104.1", "Encapsulated PDF Storage", modality_type::other, false},
        {"1.2.840.10008.5.1.4.1.1.104.2", "Encapsulated CDA Storage", modality_type::other, false},
    }};
    for (const auto& entry : other_storage_classes) {
        registry_.emplace(
            std::string(entry.uid),
            sop_class_info{entry.uid, entry.name, sop_class_category::storage, entry.modality,
                           false, entry.multiframe});
    }

    // Verification SOP Class
    registry_.emplace(
        "1.2.840.10008.1.1",
        sop_class_info{
            "1.2.840.10008.1.1",
            "Verification SOP Class",
            sop_class_category::verification,
            modality_type::other,
            false,
            false
        }
    );

    // Storage Commitment Push Model SOP Class (PS3.4 Annex J)
    registry_.emplace(
        std::string(storage_commitment_push_model_sop_class_uid),
        sop_class_info{
            storage_commitment_push_model_sop_class_uid,
            "Storage Commitment Push Model",
            sop_class_category::storage_commitment,
            modality_type::other,
            false,
            false
        }
    );
}

// =============================================================================
// Convenience Functions
// =============================================================================

bool is_storage_sop_class(std::string_view uid) {
    const auto* info = sop_class_registry::instance().get_info(uid);
    return info != nullptr && info->category == sop_class_category::storage;
}

modality_type get_storage_modality(std::string_view uid) {
    const auto* info = sop_class_registry::instance().get_info(uid);
    if (info != nullptr && info->category == sop_class_category::storage) {
        return info->modality;
    }
    return modality_type::other;
}

std::string_view get_sop_class_name(std::string_view uid) {
    const auto* info = sop_class_registry::instance().get_info(uid);
    if (info != nullptr) {
        return info->name;
    }
    return "Unknown";
}

}  // namespace kcenon::pacs::services
