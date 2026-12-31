// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file ai_result_handler.cpp
 * @brief Implementation of the AI result handler
 */

#include "kcenon/pacs/ai/ai_result_handler.h"
#include "kcenon/pacs/core/dicom_tag_constants.h"
#include "kcenon/pacs/storage/file_storage.h"
#include "kcenon/pacs/storage/instance_archive.h"
#ifdef PACS_WITH_DATABASE_SYSTEM
#include "kcenon/pacs/storage/pacs_database_adapter.h"
#endif

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

namespace kcenon::pacs::ai {

// Use common_system's ok() function
using kcenon::common::ok;
using kcenon::common::make_error;

// =============================================================================
// SOP Class UIDs for AI-related objects
// =============================================================================

namespace sop_class {
// Structured Report SOP Classes
constexpr std::string_view basic_text_sr = "1.2.840.10008.5.1.4.1.1.88.11";
constexpr std::string_view enhanced_sr = "1.2.840.10008.5.1.4.1.1.88.22";
constexpr std::string_view comprehensive_sr = "1.2.840.10008.5.1.4.1.1.88.33";
constexpr std::string_view comprehensive_3d_sr = "1.2.840.10008.5.1.4.1.1.88.34";

// Segmentation SOP Class
constexpr std::string_view segmentation = "1.2.840.10008.5.1.4.1.1.66.4";

// Presentation State SOP Classes
constexpr std::string_view grayscale_softcopy_ps = "1.2.840.10008.5.1.4.1.1.11.1";
constexpr std::string_view color_softcopy_ps = "1.2.840.10008.5.1.4.1.1.11.2";
constexpr std::string_view pseudo_color_softcopy_ps = "1.2.840.10008.5.1.4.1.1.11.3";
constexpr std::string_view blending_softcopy_ps = "1.2.840.10008.5.1.4.1.1.11.4";
}  // namespace sop_class

namespace ai_tags {
// Reference sequences & UIDs
constexpr core::dicom_tag referenced_series_sequence{0x0008, 0x1115};
constexpr core::dicom_tag referenced_instance_sequence{0x0008, 0x114A};
constexpr core::dicom_tag referenced_sop_instance_uid{0x0008, 0x1155};
constexpr core::dicom_tag referenced_sop_sequence{0x0008, 0x1199};
constexpr core::dicom_tag current_requested_procedure_evidence_seq{0x0040, 0xA375};
constexpr core::dicom_tag pertinent_other_evidence_seq{0x0040, 0xA385};

// SR Content & Concept tags
constexpr core::dicom_tag code_value{0x0008, 0x0100};
constexpr core::dicom_tag code_meaning{0x0008, 0x0104};
constexpr core::dicom_tag value_type{0x0040, 0xA040};
constexpr core::dicom_tag concept_name_code_sequence{0x0040, 0xA043};
constexpr core::dicom_tag text_value{0x0040, 0xA160};
constexpr core::dicom_tag concept_code_sequence{0x0040, 0xA168};
constexpr core::dicom_tag measured_value_sequence{0x0040, 0xA300};
constexpr core::dicom_tag numeric_value{0x0040, 0xA30A};
constexpr core::dicom_tag measurement_units_code_sequence{0x0040, 0x08EA};
constexpr core::dicom_tag content_sequence{0x0040, 0xA730};

// SEG tags
constexpr core::dicom_tag segment_sequence{0x0062, 0x0002};
constexpr core::dicom_tag segment_number{0x0062, 0x0004};
constexpr core::dicom_tag segment_label{0x0062, 0x0005};
constexpr core::dicom_tag segment_description{0x0062, 0x0006};
constexpr core::dicom_tag segment_algorithm_type{0x0062, 0x0008};
constexpr core::dicom_tag recommended_display_cielab_value{0x0062, 0x000D};
}  // namespace ai_tags

// =============================================================================
// Helper Functions
// =============================================================================

namespace {

[[nodiscard]] auto result_type_to_string(ai_result_type type) -> std::string_view {
    switch (type) {
        case ai_result_type::structured_report: return "SR";
        case ai_result_type::segmentation: return "SEG";
        case ai_result_type::presentation_state: return "PR";
    }
    return "SR";
}

[[nodiscard]] auto result_type_from_string(std::string_view s) -> ai_result_type {
    if (s == "SEG") return ai_result_type::segmentation;
    if (s == "PR") return ai_result_type::presentation_state;
    return ai_result_type::structured_report;
}

[[nodiscard]] auto join_uids(const std::vector<std::string>& uids) -> std::string {
    std::string out;
    for (size_t i = 0; i < uids.size(); ++i) {
        if (i > 0) out += ';';
        out += uids[i];
    }
    return out;
}

[[nodiscard]] auto split_uids(std::string_view s) -> std::vector<std::string> {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < s.size()) {
        auto next = s.find(';', pos);
        if (next == std::string_view::npos) {
            next = s.size();
        }
        if (next > pos) {
            out.emplace_back(s.substr(pos, next - pos));
        }
        pos = next + 1;
    }
    return out;
}

[[nodiscard]] auto sql_escape(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == '\'') {
            out += "''";
        } else {
            out += c;
        }
    }
    return out;
}

[[nodiscard]] auto to_lower_ascii(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

struct extracted_references {
    std::vector<std::string> study_uids;
    std::vector<std::string> series_uids;
    std::vector<std::string> instance_uids;
};

void append_unique(std::vector<std::string>& target, std::string value) {
    if (value.empty()) {
        return;
    }
    if (std::find(target.begin(), target.end(), value) == target.end()) {
        target.push_back(std::move(value));
    }
}

void collect_series_item(const core::dicom_dataset& series_item,
                         extracted_references& out) {
    append_unique(out.series_uids,
                  series_item.get_string(core::tags::series_instance_uid));
    for (auto seq_tag : {ai_tags::referenced_sop_sequence,
                         ai_tags::referenced_instance_sequence}) {
        if (const auto* insts = series_item.get_sequence(seq_tag)) {
            for (const auto& inst : *insts) {
                append_unique(out.instance_uids,
                              inst.get_string(ai_tags::referenced_sop_instance_uid));
            }
        }
    }
}

[[nodiscard]] auto extract_source_references(const core::dicom_dataset& dataset)
    -> extracted_references {
    extracted_references out;

    for (auto evidence_tag : {ai_tags::current_requested_procedure_evidence_seq,
                              ai_tags::pertinent_other_evidence_seq}) {
        if (const auto* evidence = dataset.get_sequence(evidence_tag)) {
            for (const auto& study_item : *evidence) {
                append_unique(out.study_uids,
                              study_item.get_string(core::tags::study_instance_uid));
                if (const auto* series_seq =
                        study_item.get_sequence(ai_tags::referenced_series_sequence)) {
                    for (const auto& series_item : *series_seq) {
                        collect_series_item(series_item, out);
                    }
                }
            }
        }
    }

    if (const auto* series_seq =
            dataset.get_sequence(ai_tags::referenced_series_sequence)) {
        for (const auto& series_item : *series_seq) {
            collect_series_item(series_item, out);
        }
    }

    return out;
}

[[nodiscard]] auto first_code_field(const core::dicom_dataset& item,
                                    core::dicom_tag seq_tag,
                                    bool prefer_meaning = true) -> std::string {
    const auto* seq = item.get_sequence(seq_tag);
    if (!seq || seq->empty()) {
        return {};
    }
    const auto& code_item = seq->front();
    if (prefer_meaning) {
        if (auto meaning = code_item.get_string(ai_tags::code_meaning);
            !meaning.empty()) {
            return meaning;
        }
        return code_item.get_string(ai_tags::code_value);
    }
    if (auto val = code_item.get_string(ai_tags::code_value); !val.empty()) {
        return val;
    }
    return code_item.get_string(ai_tags::code_meaning);
}

[[nodiscard]] auto extract_measurement_text(const core::dicom_dataset& item)
    -> std::string {
    if (auto text = item.get_string(ai_tags::text_value); !text.empty()) {
        return text;
    }
    if (const auto* measured = item.get_sequence(ai_tags::measured_value_sequence);
        measured != nullptr && !measured->empty()) {
        auto val = measured->front().get_string(ai_tags::numeric_value);
        if (!val.empty()) {
            auto unit = first_code_field(
                measured->front(), ai_tags::measurement_units_code_sequence, false);
            return unit.empty() ? val : (val + " " + unit);
        }
    }
    return first_code_field(item, ai_tags::concept_code_sequence, true);
}

[[nodiscard]] auto extract_referenced_sop_uid(const core::dicom_dataset& item)
    -> std::string {
    if (const auto* refs = item.get_sequence(ai_tags::referenced_sop_sequence);
        refs != nullptr && !refs->empty()) {
        return refs->front().get_string(ai_tags::referenced_sop_instance_uid);
    }
    return {};
}

[[nodiscard]] auto is_cad_leaf_modifier(std::string_view concept_lower) -> bool {
    return concept_lower.find("site") != std::string_view::npos ||
           concept_lower.find("location") != std::string_view::npos ||
           concept_lower.find("probability") != std::string_view::npos ||
           concept_lower.find("confidence") != std::string_view::npos ||
           concept_lower.find("score") != std::string_view::npos;
}

void collect_cad_findings_recursive(const core::dicom_dataset& node,
                                    const std::string& default_ref_uid,
                                    std::vector<cad_finding>& findings) {
    const auto* children = node.get_sequence(ai_tags::content_sequence);
    if (!children || children->empty()) {
        return;
    }

    for (const auto& item : *children) {
        const auto vtype = item.get_string(ai_tags::value_type);
        const auto concept_name = first_code_field(item, ai_tags::concept_name_code_sequence, true);
        const auto concept_code =
            first_code_field(item, ai_tags::concept_name_code_sequence, false);
        const auto concept_lower = to_lower_ascii(concept_name);
        const auto* nested = item.get_sequence(ai_tags::content_sequence);
        const bool has_nested = nested != nullptr && !nested->empty();

        if (vtype == "CONTAINER") {
            bool has_sub_container = false;
            int finding_children = 0;
            bool has_attribute_child = false;
            if (has_nested) {
                for (const auto& sub : *nested) {
                    if (sub.get_string(ai_tags::value_type) == "CONTAINER") {
                        has_sub_container = true;
                        break;
                    }
                    const auto sub_concept = to_lower_ascii(
                        first_code_field(sub, ai_tags::concept_name_code_sequence, true));
                    const auto sub_code = first_code_field(
                        sub, ai_tags::concept_name_code_sequence, false);
                    if (sub_code == "121071" || sub_concept == "finding") {
                        ++finding_children;
                    } else if (is_cad_leaf_modifier(sub_concept) ||
                               sub.get_string(ai_tags::value_type) == "NUM" ||
                               sub.get_string(ai_tags::value_type) == "IMAGE") {
                        has_attribute_child = true;
                    }
                }
            }

            if (has_nested && !has_sub_container && finding_children <= 1 &&
                has_attribute_child) {
                cad_finding f;
                f.finding_type = concept_name.empty() ? "Finding" : concept_name;
                std::string ref = extract_referenced_sop_uid(item);

                for (const auto& sub : *nested) {
                    const auto sub_concept = first_code_field(
                        sub, ai_tags::concept_name_code_sequence, true);
                    const auto sub_lower = to_lower_ascii(sub_concept);
                    const auto sub_code = first_code_field(
                        sub, ai_tags::concept_name_code_sequence, false);
                    const auto sub_val = extract_measurement_text(sub);
                    if (auto sub_ref = extract_referenced_sop_uid(sub); !sub_ref.empty()) {
                        ref = sub_ref;
                    }

                    if (sub_code == "121071" || sub_lower == "finding") {
                        if (!sub_val.empty()) {
                            f.finding_type = sub_val;
                        }
                    } else if (sub_lower.find("site") != std::string_view::npos ||
                               sub_lower.find("location") != std::string_view::npos) {
                        f.location = sub_val;
                    } else if (sub_lower.find("probability") != std::string_view::npos ||
                               sub_lower.find("confidence") != std::string_view::npos ||
                               sub_lower.find("score") != std::string_view::npos) {
                        try {
                            double val = std::stod(sub_val);
                            if (val >= 0.0 && val <= 1.0) {
                                f.confidence = val;
                            } else if (val > 1.0 && val <= 100.0) {
                                f.confidence = val / 100.0;
                            }
                        } catch (...) {
                        }
                    } else if (!sub_val.empty()) {
                        f.measurement = sub_val;
                    }
                }

                if (ref.empty()) {
                    ref = default_ref_uid;
                }
                if (!ref.empty()) {
                    f.referenced_sop_instance_uid = ref;
                }
                findings.push_back(std::move(f));
            } else {
                collect_cad_findings_recursive(item, default_ref_uid, findings);
            }
            continue;
        }

        const bool is_explicit_finding =
            concept_code == "121071" || concept_lower == "finding" ||
            concept_lower.find("finding") != std::string_view::npos;
        const auto val = extract_measurement_text(item);

        if ((vtype == "TEXT" || vtype == "CODE" || vtype == "NUM") &&
            (is_explicit_finding || !val.empty())) {
            cad_finding f;
            f.finding_type = concept_name.empty() ? "Finding" : concept_name;
            if (vtype == "NUM") {
                if (concept_lower.find("probability") != std::string_view::npos ||
                    concept_lower.find("confidence") != std::string_view::npos) {
                    try {
                        double score = std::stod(val);
                        f.confidence = (score > 1.0 && score <= 100.0) ? score / 100.0 : score;
                    } catch (...) {
                        f.measurement = val;
                    }
                } else {
                    f.measurement = val;
                }
            } else if (!val.empty()) {
                f.measurement = val;
            }

            std::string ref = extract_referenced_sop_uid(item);
            if (has_nested) {
                for (const auto& mod : *nested) {
                    const auto mod_lower = to_lower_ascii(
                        first_code_field(mod, ai_tags::concept_name_code_sequence, true));
                    const auto mod_val = extract_measurement_text(mod);
                    if (auto mod_ref = extract_referenced_sop_uid(mod); !mod_ref.empty()) {
                        ref = mod_ref;
                    }
                    if (mod_lower.find("site") != std::string_view::npos ||
                        mod_lower.find("location") != std::string_view::npos) {
                        f.location = mod_val;
                    } else if (mod_lower.find("probability") != std::string_view::npos ||
                               mod_lower.find("confidence") != std::string_view::npos) {
                        try {
                            double score = std::stod(mod_val);
                            f.confidence = (score > 1.0 && score <= 100.0) ? score / 100.0 : score;
                        } catch (...) {
                        }
                    } else if (!f.measurement && !mod_val.empty()) {
                        f.measurement = mod_val;
                    }
                }
            }
            if (ref.empty()) {
                ref = default_ref_uid;
            }
            if (!ref.empty()) {
                f.referenced_sop_instance_uid = ref;
            }
            findings.push_back(std::move(f));
        } else if (has_nested) {
            collect_cad_findings_recursive(item, default_ref_uid, findings);
        }
    }
}

/// Convert DICOM PS3.3 C.10.7.1.1 unsigned 16-bit CIELab triplet to clamped sRGB.
[[nodiscard]] auto cielab_uint16_to_rgb(uint16_t l_enc,
                                        uint16_t a_enc,
                                        uint16_t b_enc)
    -> std::tuple<uint8_t, uint8_t, uint8_t> {
    const double l_star = (static_cast<double>(l_enc) * 100.0) / 65535.0;
    const double a_star = ((static_cast<double>(a_enc) * 255.0) / 65535.0) - 128.0;
    const double b_star = ((static_cast<double>(b_enc) * 255.0) / 65535.0) - 128.0;

    const double fy = (l_star + 16.0) / 116.0;
    const double fx = a_star / 500.0 + fy;
    const double fz = fy - b_star / 200.0;

    auto finv = [](double t) {
        constexpr double delta = 6.0 / 29.0;
        return (t > delta) ? (t * t * t) : (3.0 * delta * delta * (t - 4.0 / 29.0));
    };

    const double x = 0.95047 * finv(fx);
    const double y = 1.00000 * finv(fy);
    const double z = 1.08883 * finv(fz);

    auto gamma = [](double c) -> uint8_t {
        c = std::clamp(c, 0.0, 1.0);
        const double srgb = (c <= 0.0031308)
            ? (12.92 * c)
            : (1.055 * std::pow(c, 1.0 / 2.4) - 0.055);
        return static_cast<uint8_t>(std::clamp(std::lround(srgb * 255.0), 0L, 255L));
    };

    const double r_lin = 3.2406 * x - 1.5372 * y - 0.4986 * z;
    const double g_lin = -0.9689 * x + 1.8758 * y + 0.0415 * z;
    const double b_lin = 0.0557 * x - 0.2040 * y + 1.0570 * z;

    return {gamma(r_lin), gamma(g_lin), gamma(b_lin)};
}

/**
 * @brief Determine AI result type from SOP Class UID
 */
[[nodiscard]] auto determine_result_type(std::string_view sop_class_uid)
    -> std::optional<ai_result_type> {
    // Structured Reports
    if (sop_class_uid == sop_class::basic_text_sr ||
        sop_class_uid == sop_class::enhanced_sr ||
        sop_class_uid == sop_class::comprehensive_sr ||
        sop_class_uid == sop_class::comprehensive_3d_sr) {
        return ai_result_type::structured_report;
    }

    // Segmentation
    if (sop_class_uid == sop_class::segmentation) {
        return ai_result_type::segmentation;
    }

    // Presentation States
    if (sop_class_uid == sop_class::grayscale_softcopy_ps ||
        sop_class_uid == sop_class::color_softcopy_ps ||
        sop_class_uid == sop_class::pseudo_color_softcopy_ps ||
        sop_class_uid == sop_class::blending_softcopy_ps) {
        return ai_result_type::presentation_state;
    }

    return std::nullopt;
}

/**
 * @brief Extract algorithm information from dataset
 */
[[nodiscard]] auto extract_algorithm_info(const core::dicom_dataset& dataset)
    -> std::pair<std::string, std::string> {
    std::string name;
    std::string version;

    // Try Content Creator's Name for SR
    name = dataset.get_string(core::dicom_tag(0x0070, 0x0084));  // Content Creator's Name
    if (name.empty()) {
        // Try Manufacturer for general DICOM objects
        name = dataset.get_string(core::dicom_tag(0x0008, 0x0070));  // Manufacturer
    }

    // Try Software Versions
    version = dataset.get_string(core::dicom_tag(0x0018, 0x1020));  // Software Versions

    return {name, version};
}

}  // anonymous namespace

// =============================================================================
// Implementation Class (pimpl)
// =============================================================================

class ai_result_handler::impl {
public:
    impl(std::shared_ptr<storage::storage_interface> storage,
         std::shared_ptr<storage::index_database> database)
        : storage_(std::move(storage))
        , database_(std::move(database)) {
        init_persistence();
    }

    // Synchronization for REST/callback hosting and cache consistency
    mutable std::mutex mutex_;

    // Configuration
    ai_handler_config config_;

    // Callbacks
    ai_result_received_callback received_callback_;
    pre_store_validator pre_store_validator_;

    // Storage and database
    std::shared_ptr<storage::storage_interface> storage_;
    std::shared_ptr<storage::index_database> database_;

    // In-memory cache for AI result metadata (for quick lookups)
    std::map<std::string, ai_result_info> ai_results_cache_;

    // Source linking map: AI result UID -> source references
    std::map<std::string, source_reference> source_links_;

    // =========================================================================
    // Persistence Helpers
    // =========================================================================

    void init_persistence() {
        if (!database_) {
            return;
        }

        static constexpr const char* kCreateTableSql = R"(
            CREATE TABLE IF NOT EXISTS ai_results (
                sop_instance_uid TEXT PRIMARY KEY,
                result_type TEXT NOT NULL,
                sop_class_uid TEXT NOT NULL,
                series_instance_uid TEXT NOT NULL,
                source_study_uid TEXT NOT NULL,
                source_series_uid TEXT,
                source_sop_uids TEXT,
                algorithm_name TEXT,
                algorithm_version TEXT,
                description TEXT,
                received_at INTEGER NOT NULL
            )
        )";
        static constexpr const char* kCreateIndexSql =
            "CREATE INDEX IF NOT EXISTS idx_ai_results_source_study ON ai_results(source_study_uid)";

        (void)execute_sql(kCreateTableSql);
        (void)execute_sql(kCreateIndexSql);
        load_from_database();
    }

    [[nodiscard]] auto execute_sql(const std::string& sql) -> bool {
        if (!database_) {
            return false;
        }
#ifdef PACS_WITH_DATABASE_SYSTEM
        if (auto adapter = database_->db_adapter(); adapter && adapter->is_connected()) {
            return adapter->open_session().execute(sql).is_ok();
        }
#endif
        sqlite3* db = database_->native_handle();
        if (!db) {
            return false;
        }
        char* err_msg = nullptr;
        const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err_msg);
        if (err_msg) {
            sqlite3_free(err_msg);
        }
        return rc == SQLITE_OK;
    }

    void load_from_database() {
        if (!database_) {
            return;
        }

        static constexpr const char* kSelectAllSql =
            "SELECT sop_instance_uid, result_type, sop_class_uid, series_instance_uid, "
            "source_study_uid, source_series_uid, source_sop_uids, algorithm_name, "
            "algorithm_version, description, received_at FROM ai_results";

        auto ingest_row = [this](const std::string& sop_uid,
                                 const std::string& rtype,
                                 const std::string& sop_class,
                                 const std::string& series_uid,
                                 const std::string& src_study,
                                 const std::string& src_series,
                                 const std::string& src_sops,
                                 const std::string& algo_name,
                                 const std::string& algo_ver,
                                 const std::string& desc,
                                 int64_t epoch_sec) {
            if (sop_uid.empty()) {
                return;
            }
            ai_result_info info;
            info.sop_instance_uid = sop_uid;
            info.type = result_type_from_string(rtype);
            info.sop_class_uid = sop_class;
            info.series_instance_uid = series_uid;
            info.source_study_uid = src_study;
            info.algorithm_name = algo_name;
            info.algorithm_version = algo_ver;
            if (!desc.empty()) {
                info.description = desc;
            }
            info.received_at =
                std::chrono::system_clock::time_point{std::chrono::seconds{epoch_sec}};
            ai_results_cache_[sop_uid] = info;

            if (!src_study.empty()) {
                source_reference ref;
                ref.study_instance_uid = src_study;
                if (!src_series.empty()) {
                    ref.series_instance_uid = src_series;
                }
                if (!src_sops.empty()) {
                    ref.sop_instance_uids = split_uids(src_sops);
                }
                source_links_[sop_uid] = std::move(ref);
            }
        };

#ifdef PACS_WITH_DATABASE_SYSTEM
        if (auto adapter = database_->db_adapter(); adapter && adapter->is_connected()) {
            auto res = adapter->open_session().select(kSelectAllSql);
            if (res.is_ok()) {
                for (const auto& row : res.value()) {
                    auto get_col = [&row](const char* key) -> std::string {
                        auto it = row.find(key);
                        return (it != row.end()) ? it->second : std::string{};
                    };
                    int64_t ts = 0;
                    try {
                        if (auto ts_str = get_col("received_at"); !ts_str.empty()) {
                            ts = std::stoll(ts_str);
                        }
                    } catch (...) {
                    }
                    ingest_row(get_col("sop_instance_uid"), get_col("result_type"),
                               get_col("sop_class_uid"), get_col("series_instance_uid"),
                               get_col("source_study_uid"), get_col("source_series_uid"),
                               get_col("source_sop_uids"), get_col("algorithm_name"),
                               get_col("algorithm_version"), get_col("description"), ts);
                }
            }
            return;
        }
#endif
        sqlite3* db = database_->native_handle();
        if (!db) {
            return;
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, kSelectAllSql, -1, &stmt, nullptr) != SQLITE_OK) {
            return;
        }
        auto text_col = [stmt](int idx) -> std::string {
            const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, idx));
            return txt ? std::string(txt) : std::string{};
        };
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            ingest_row(text_col(0), text_col(1), text_col(2), text_col(3),
                       text_col(4), text_col(5), text_col(6), text_col(7),
                       text_col(8), text_col(9), sqlite3_column_int64(stmt, 10));
        }
        sqlite3_finalize(stmt);
    }

    void persist_result(const ai_result_info& info,
                        const std::optional<source_reference>& ref) {
        if (!database_) {
            return;
        }

        const auto src_study = ref ? ref->study_instance_uid : info.source_study_uid;
        const auto src_series = (ref && ref->series_instance_uid) ? *ref->series_instance_uid : std::string{};
        const auto src_sops = ref ? join_uids(ref->sop_instance_uids) : std::string{};
        const auto desc = info.description.value_or("");
        const int64_t ts = std::chrono::duration_cast<std::chrono::seconds>(
            info.received_at.time_since_epoch()).count();

#ifdef PACS_WITH_DATABASE_SYSTEM
        if (auto adapter = database_->db_adapter(); adapter && adapter->is_connected()) {
            std::ostringstream oss;
            oss << "INSERT INTO ai_results (sop_instance_uid, result_type, sop_class_uid, "
                   "series_instance_uid, source_study_uid, source_series_uid, source_sop_uids, "
                   "algorithm_name, algorithm_version, description, received_at) VALUES ("
                << "'" << sql_escape(info.sop_instance_uid) << "', "
                << "'" << sql_escape(result_type_to_string(info.type)) << "', "
                << "'" << sql_escape(info.sop_class_uid) << "', "
                << "'" << sql_escape(info.series_instance_uid) << "', "
                << "'" << sql_escape(src_study) << "', "
                << "'" << sql_escape(src_series) << "', "
                << "'" << sql_escape(src_sops) << "', "
                << "'" << sql_escape(info.algorithm_name) << "', "
                << "'" << sql_escape(info.algorithm_version) << "', "
                << "'" << sql_escape(desc) << "', "
                << ts << ") "
                << "ON CONFLICT(sop_instance_uid) DO UPDATE SET "
                << "result_type=excluded.result_type, sop_class_uid=excluded.sop_class_uid, "
                << "series_instance_uid=excluded.series_instance_uid, "
                << "source_study_uid=excluded.source_study_uid, "
                << "source_series_uid=excluded.source_series_uid, "
                << "source_sop_uids=excluded.source_sop_uids, "
                << "algorithm_name=excluded.algorithm_name, "
                << "algorithm_version=excluded.algorithm_version, "
                << "description=excluded.description, "
                << "received_at=excluded.received_at";
            (void)adapter->open_session().execute(oss.str());
            return;
        }
#endif
        sqlite3* db = database_->native_handle();
        if (!db) {
            return;
        }
        static constexpr const char* kUpsertSql = R"(
            INSERT INTO ai_results (
                sop_instance_uid, result_type, sop_class_uid, series_instance_uid,
                source_study_uid, source_series_uid, source_sop_uids,
                algorithm_name, algorithm_version, description, received_at
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(sop_instance_uid) DO UPDATE SET
                result_type = excluded.result_type,
                sop_class_uid = excluded.sop_class_uid,
                series_instance_uid = excluded.series_instance_uid,
                source_study_uid = excluded.source_study_uid,
                source_series_uid = excluded.source_series_uid,
                source_sop_uids = excluded.source_sop_uids,
                algorithm_name = excluded.algorithm_name,
                algorithm_version = excluded.algorithm_version,
                description = excluded.description,
                received_at = excluded.received_at
        )";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, kUpsertSql, -1, &stmt, nullptr) != SQLITE_OK) {
            return;
        }
        auto bind_str = [stmt](int idx, const std::string& val) {
            sqlite3_bind_text(stmt, idx, val.c_str(), static_cast<int>(val.size()), SQLITE_TRANSIENT);
        };
        bind_str(1, info.sop_instance_uid);
        bind_str(2, std::string(result_type_to_string(info.type)));
        bind_str(3, info.sop_class_uid);
        bind_str(4, info.series_instance_uid);
        bind_str(5, src_study);
        bind_str(6, src_series);
        bind_str(7, src_sops);
        bind_str(8, info.algorithm_name);
        bind_str(9, info.algorithm_version);
        bind_str(10, desc);
        sqlite3_bind_int64(stmt, 11, ts);
        (void)sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    void persist_link(std::string_view result_uid, const source_reference& ref) {
        if (!database_) {
            return;
        }
        const auto uid = std::string(result_uid);
        const auto src_series = ref.series_instance_uid.value_or("");
        const auto src_sops = join_uids(ref.sop_instance_uids);

        auto it = ai_results_cache_.find(uid);
        if (it != ai_results_cache_.end()) {
            persist_result(it->second, ref);
            return;
        }

#ifdef PACS_WITH_DATABASE_SYSTEM
        if (auto adapter = database_->db_adapter(); adapter && adapter->is_connected()) {
            std::ostringstream oss;
            oss << "UPDATE ai_results SET source_study_uid='" << sql_escape(ref.study_instance_uid)
                << "', source_series_uid='" << sql_escape(src_series)
                << "', source_sop_uids='" << sql_escape(src_sops)
                << "' WHERE sop_instance_uid='" << sql_escape(uid) << "'";
            (void)adapter->open_session().execute(oss.str());
            return;
        }
#endif
        sqlite3* db = database_->native_handle();
        if (!db) {
            return;
        }
        static constexpr const char* kUpdateSql =
            "UPDATE ai_results SET source_study_uid = ?, source_series_uid = ?, "
            "source_sop_uids = ? WHERE sop_instance_uid = ?";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, kUpdateSql, -1, &stmt, nullptr) != SQLITE_OK) {
            return;
        }
        sqlite3_bind_text(stmt, 1, ref.study_instance_uid.c_str(),
                          static_cast<int>(ref.study_instance_uid.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, src_series.c_str(),
                          static_cast<int>(src_series.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, src_sops.c_str(),
                          static_cast<int>(src_sops.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, uid.c_str(),
                          static_cast<int>(uid.size()), SQLITE_TRANSIENT);
        (void)sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    void delete_persisted(std::string_view sop_instance_uid) {
        if (!database_) {
            return;
        }
        const auto uid = std::string(sop_instance_uid);
#ifdef PACS_WITH_DATABASE_SYSTEM
        if (auto adapter = database_->db_adapter(); adapter && adapter->is_connected()) {
            (void)adapter->open_session().execute(
                "DELETE FROM ai_results WHERE sop_instance_uid='" + sql_escape(uid) + "'");
            return;
        }
#endif
        sqlite3* db = database_->native_handle();
        if (!db) {
            return;
        }
        static constexpr const char* kDeleteSql =
            "DELETE FROM ai_results WHERE sop_instance_uid = ?";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db, kDeleteSql, -1, &stmt, nullptr) != SQLITE_OK) {
            return;
        }
        sqlite3_bind_text(stmt, 1, uid.c_str(), static_cast<int>(uid.size()), SQLITE_TRANSIENT);
        (void)sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    // =========================================================================
    // Internal Helper Methods
    // =========================================================================

    [[nodiscard]] auto validate_common_tags(const core::dicom_dataset& dataset)
        -> validation_result {
        validation_result result;
        result.status = validation_status::valid;

        // Check required DICOM tags
        std::vector<std::pair<core::dicom_tag, std::string>> required_tags = {
            {core::tags::sop_class_uid, "SOP Class UID"},
            {core::tags::sop_instance_uid, "SOP Instance UID"},
            {core::tags::study_instance_uid, "Study Instance UID"},
            {core::tags::series_instance_uid, "Series Instance UID"},
            {core::tags::modality, "Modality"}
        };

        for (const auto& [tag, name] : required_tags) {
            if (dataset.get_string(tag).empty()) {
                result.missing_tags.push_back(name);
            }
        }

        if (!result.missing_tags.empty()) {
            result.status = validation_status::missing_required_tags;
            result.error_message = "Missing required DICOM tags";
        }

        return result;
    }

    [[nodiscard]] auto validate_source_references_exist(
        const core::dicom_dataset& dataset) -> validation_result {
        validation_result result;
        result.status = validation_status::valid;

        if (!config_.validate_source_references) {
            return result;
        }

        // Get Study Instance UID
        auto study_uid = dataset.get_string(core::tags::study_instance_uid);
        if (study_uid.empty()) {
            result.status = validation_status::invalid_reference;
            result.error_message = "Missing Study Instance UID for reference validation";
            return result;
        }

        // With an index, the source study plus any referenced series and instances in SR evidence
        // or SEG/PR Referenced Series Sequence must be held in this archive.
        if (database_) {
            if (!database_->find_study(study_uid)) {
                result.status = validation_status::invalid_reference;
                result.invalid_references.push_back(study_uid);
                result.error_message = "Source study " + study_uid + " is not in the archive";
                return result;
            }

            const auto refs = extract_source_references(dataset);
            for (const auto& ref_study : refs.study_uids) {
                if (!database_->find_study(ref_study)) {
                    result.invalid_references.push_back(ref_study);
                    if (!result.error_message) {
                        result.error_message =
                            "Referenced source study " + ref_study + " is not in the archive";
                    }
                }
            }
            for (const auto& ref_series : refs.series_uids) {
                if (!database_->find_series(ref_series)) {
                    result.invalid_references.push_back(ref_series);
                    if (!result.error_message) {
                        result.error_message =
                            "Referenced source series " + ref_series + " is not in the archive";
                    }
                }
            }
            for (const auto& ref_sop : refs.instance_uids) {
                if (!database_->find_instance(ref_sop)) {
                    result.invalid_references.push_back(ref_sop);
                    if (!result.error_message) {
                        result.error_message =
                            "Referenced source instance " + ref_sop + " is not in the archive";
                    }
                }
            }
            if (!result.invalid_references.empty()) {
                result.status = validation_status::invalid_reference;
            }
            return result;
        }

        // Without one, only the form of the UID can be checked.
        if (study_uid.length() < 10) {  // Basic UID validation
            result.status = validation_status::invalid_reference;
            result.invalid_references.push_back(study_uid);
            result.error_message = "Invalid Study Instance UID format";
        }

        return result;
    }

    [[nodiscard]] auto store_ai_result(
        const core::dicom_dataset& dataset,
        ai_result_type type) -> VoidResult {
        ai_result_info info;
        ai_result_received_callback cb;

        {
            std::lock_guard<std::mutex> lock(mutex_);

            auto* fs = dynamic_cast<storage::file_storage*>(storage_.get());
            if (fs != nullptr && database_ != nullptr &&
                !dataset.get_string(core::tags::patient_id).empty()) {
                auto archived = storage::archive_instance(
                    *fs, *database_, dataset,
                    encoding::transfer_syntax::explicit_vr_little_endian);
                if (archived.status != storage::archive_status::stored &&
                    archived.status != storage::archive_status::duplicate_ignored) {
#if KCENON_HAS_COMMON_SYSTEM
                    return kcenon::common::error_info(
                        archived.message.empty() ? "Failed to archive AI result" : archived.message);
#else
                    return archived.message.empty()
                        ? std::string("Failed to archive AI result")
                        : archived.message;
#endif
                }
            } else {
                auto store_result = storage_->store(dataset);
                if (store_result.is_err()) {
                    return store_result;
                }
            }

            // Extract metadata for caching & persistence
            auto sop_instance_uid = dataset.get_string(core::tags::sop_instance_uid);
            auto [algo_name, algo_version] = extract_algorithm_info(dataset);

            info.sop_instance_uid = sop_instance_uid;
            info.type = type;
            info.sop_class_uid = dataset.get_string(core::tags::sop_class_uid);
            info.series_instance_uid = dataset.get_string(core::tags::series_instance_uid);
            info.source_study_uid = dataset.get_string(core::tags::study_instance_uid);
            info.algorithm_name = algo_name;
            info.algorithm_version = algo_version;
            info.received_at = std::chrono::system_clock::now();

            ai_results_cache_[sop_instance_uid] = info;

            std::optional<source_reference> persisted_ref;
            if (config_.auto_link_to_source && !info.source_study_uid.empty()) {
                const auto extracted = extract_source_references(dataset);
                source_reference ref;
                ref.study_instance_uid = !extracted.study_uids.empty()
                    ? extracted.study_uids.front()
                    : info.source_study_uid;
                if (!extracted.series_uids.empty()) {
                    ref.series_instance_uid = extracted.series_uids.front();
                }
                ref.sop_instance_uids = extracted.instance_uids;
                source_links_[sop_instance_uid] = ref;
                persisted_ref = std::move(ref);
            }

            persist_result(info, persisted_ref);
            cb = received_callback_;
        }

        if (cb) {
            cb(info);
        }

        return ok();
    }

    [[nodiscard]] auto remove_locked(std::string_view sop_instance_uid) -> VoidResult {
        std::string uid_str(sop_instance_uid);

        auto remove_result = storage_->remove(sop_instance_uid);
        if (remove_result.is_err()) {
            return remove_result;
        }

        if (database_) {
            (void)database_->delete_instance(sop_instance_uid);
            delete_persisted(sop_instance_uid);
        }

        ai_results_cache_.erase(uid_str);
        source_links_.erase(uid_str);
        return ok();
    }
};

// =============================================================================
// Construction / Destruction
// =============================================================================

auto ai_result_handler::create(
    std::shared_ptr<storage::storage_interface> storage,
    std::shared_ptr<storage::index_database> database)
    -> std::unique_ptr<ai_result_handler> {
    return std::unique_ptr<ai_result_handler>(
        new ai_result_handler(std::move(storage), std::move(database)));
}

ai_result_handler::ai_result_handler(
    std::shared_ptr<storage::storage_interface> storage,
    std::shared_ptr<storage::index_database> database)
    : pimpl_(std::make_unique<impl>(std::move(storage), std::move(database))) {}

ai_result_handler::~ai_result_handler() = default;

ai_result_handler::ai_result_handler(ai_result_handler&&) noexcept = default;

auto ai_result_handler::operator=(ai_result_handler&&) noexcept
    -> ai_result_handler& = default;

// =============================================================================
// Configuration
// =============================================================================

void ai_result_handler::configure(const ai_handler_config& config) {
    pimpl_->config_ = config;
}

auto ai_result_handler::get_config() const -> ai_handler_config {
    return pimpl_->config_;
}

void ai_result_handler::set_received_callback(ai_result_received_callback callback) {
    pimpl_->received_callback_ = std::move(callback);
}

void ai_result_handler::set_pre_store_validator(pre_store_validator validator) {
    pimpl_->pre_store_validator_ = std::move(validator);
}

// =============================================================================
// Structured Report Operations
// =============================================================================

auto ai_result_handler::receive_structured_report(const core::dicom_dataset& sr)
    -> VoidResult {
    // Validate SOP Class
    auto sop_class = sr.get_string(core::tags::sop_class_uid);
    auto type = determine_result_type(sop_class);
    if (!type || *type != ai_result_type::structured_report) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info("Invalid SOP Class for Structured Report");
#else
        return std::string("Invalid SOP Class for Structured Report");
#endif
    }

    // Run common validation
    auto common_validation = pimpl_->validate_common_tags(sr);
    if (common_validation.status != validation_status::valid) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info(
            common_validation.error_message.value_or("Validation failed"));
#else
        return common_validation.error_message.value_or("Validation failed");
#endif
    }

    // Validate SR template if configured
    if (pimpl_->config_.validate_sr_templates) {
        auto template_validation = validate_sr_template(sr);
        if (template_validation.status != validation_status::valid) {
#if KCENON_HAS_COMMON_SYSTEM
            return kcenon::common::error_info(
                template_validation.error_message.value_or("SR template validation failed"));
#else
            return template_validation.error_message.value_or("SR template validation failed");
#endif
        }
    }

    // Validate source references if configured
    auto ref_validation = pimpl_->validate_source_references_exist(sr);
    if (ref_validation.status != validation_status::valid) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info(
            ref_validation.error_message.value_or("Source reference validation failed"));
#else
        return ref_validation.error_message.value_or("Source reference validation failed");
#endif
    }

    // Call pre-store validator if set
    if (pimpl_->pre_store_validator_ &&
        !pimpl_->pre_store_validator_(sr, ai_result_type::structured_report)) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info("Pre-store validation rejected the SR");
#else
        return std::string("Pre-store validation rejected the SR");
#endif
    }

    // Store the SR
    return pimpl_->store_ai_result(sr, ai_result_type::structured_report);
}

auto ai_result_handler::validate_sr_template(const core::dicom_dataset& sr)
    -> validation_result {
    validation_result result;
    result.status = validation_status::valid;

    // Note: Content Sequence (0040,A730) validation would be done here
    // for full SR template conformance checking

    // Check for Template Identifier if configured
    if (!pimpl_->config_.accepted_sr_templates.empty()) {
        // Tag (0040,DB00) Template Identifier
        const core::dicom_tag template_id_tag(0x0040, 0xDB00);
        auto template_id = sr.get_string(template_id_tag);

        bool template_found = false;
        for (const auto& accepted : pimpl_->config_.accepted_sr_templates) {
            if (template_id == accepted) {
                template_found = true;
                break;
            }
        }

        if (!template_found && !template_id.empty()) {
            result.status = validation_status::invalid_template;
            result.error_message = "SR template not in accepted list: " + template_id;
        }
    }

    return result;
}

auto ai_result_handler::get_cad_findings(std::string_view sr_sop_instance_uid)
    -> Result<std::vector<cad_finding>> {
    // Retrieve the SR dataset
    auto retrieve_result = pimpl_->storage_->retrieve(sr_sop_instance_uid);
    if (retrieve_result.is_err()) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info("Failed to retrieve SR: " +
            std::string(sr_sop_instance_uid));
#else
        return std::string("Failed to retrieve SR: ") + std::string(sr_sop_instance_uid);
#endif
    }

    const auto& sr = retrieve_result.value();
    const auto refs = extract_source_references(sr);
    const std::string default_ref_uid =
        refs.instance_uids.empty() ? std::string{} : refs.instance_uids.front();

    std::vector<cad_finding> findings;
    collect_cad_findings_recursive(sr, default_ref_uid, findings);

    return findings;
}

// =============================================================================
// Segmentation Operations
// =============================================================================

auto ai_result_handler::receive_segmentation(const core::dicom_dataset& seg)
    -> VoidResult {
    // Validate SOP Class
    auto sop_class = seg.get_string(core::tags::sop_class_uid);
    auto type = determine_result_type(sop_class);
    if (!type || *type != ai_result_type::segmentation) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info("Invalid SOP Class for Segmentation");
#else
        return std::string("Invalid SOP Class for Segmentation");
#endif
    }

    // Run common validation
    auto common_validation = pimpl_->validate_common_tags(seg);
    if (common_validation.status != validation_status::valid) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info(
            common_validation.error_message.value_or("Validation failed"));
#else
        return common_validation.error_message.value_or("Validation failed");
#endif
    }

    // Validate segmentation data
    auto seg_validation = validate_segmentation(seg);
    if (seg_validation.status != validation_status::valid) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info(
            seg_validation.error_message.value_or("Segmentation validation failed"));
#else
        return seg_validation.error_message.value_or("Segmentation validation failed");
#endif
    }

    // Validate source references if configured
    auto ref_validation = pimpl_->validate_source_references_exist(seg);
    if (ref_validation.status != validation_status::valid) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info(
            ref_validation.error_message.value_or("Source reference validation failed"));
#else
        return ref_validation.error_message.value_or("Source reference validation failed");
#endif
    }

    // Call pre-store validator if set
    if (pimpl_->pre_store_validator_ &&
        !pimpl_->pre_store_validator_(seg, ai_result_type::segmentation)) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info("Pre-store validation rejected the segmentation");
#else
        return std::string("Pre-store validation rejected the segmentation");
#endif
    }

    // Store the SEG
    return pimpl_->store_ai_result(seg, ai_result_type::segmentation);
}

auto ai_result_handler::validate_segmentation(const core::dicom_dataset& seg)
    -> validation_result {
    validation_result result;
    result.status = validation_status::valid;

    // Note: Segment Sequence (0062,0002) validation would be done here
    // for full segmentation conformance checking

    // Check Segmentation Type
    // Tag (0062,0001) Segmentation Type
    const core::dicom_tag seg_type_tag(0x0062, 0x0001);
    auto seg_type = seg.get_string(seg_type_tag);

    if (seg_type != "BINARY" && seg_type != "FRACTIONAL" && !seg_type.empty()) {
        result.status = validation_status::invalid_segment_data;
        result.error_message = "Invalid segmentation type: " + seg_type;
        return result;
    }

    // Check segment count if max_segments is configured
    if (pimpl_->config_.max_segments > 0) {
        if (const auto* segments = seg.get_sequence(ai_tags::segment_sequence)) {
            if (segments->size() > pimpl_->config_.max_segments) {
                result.status = validation_status::invalid_segment_data;
                result.error_message = "Segment count (" + std::to_string(segments->size()) +
                                       ") exceeds max_segments (" +
                                       std::to_string(pimpl_->config_.max_segments) + ")";
                return result;
            }
        }
    }

    return result;
}

auto ai_result_handler::get_segment_info(std::string_view seg_sop_instance_uid)
    -> Result<std::vector<segment_info>> {
    // Retrieve the SEG dataset
    auto retrieve_result = pimpl_->storage_->retrieve(seg_sop_instance_uid);
    if (retrieve_result.is_err()) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info("Failed to retrieve SEG: " +
            std::string(seg_sop_instance_uid));
#else
        return std::string("Failed to retrieve SEG: ") + std::string(seg_sop_instance_uid);
#endif
    }

    std::vector<segment_info> segments;
    const auto* seq = retrieve_result.value().get_sequence(ai_tags::segment_sequence);
    if (!seq) {
        return segments;
    }

    segments.reserve(seq->size());
    uint16_t fallback_num = 1;
    for (const auto& item : *seq) {
        segment_info seg;
        seg.segment_number =
            item.get_numeric<uint16_t>(ai_tags::segment_number).value_or(fallback_num);
        seg.segment_label = item.get_string(ai_tags::segment_label);
        if (auto desc = item.get_string(ai_tags::segment_description); !desc.empty()) {
            seg.description = std::move(desc);
        }
        seg.algorithm_type = item.get_string(ai_tags::segment_algorithm_type);

        if (const auto* color_elem = item.get(ai_tags::recommended_display_cielab_value)) {
            if (auto vals = color_elem->as_numeric_list<uint16_t>();
                vals.is_ok() && vals.value().size() >= 3) {
                const auto& lab = vals.value();
                seg.recommended_display_color = cielab_uint16_to_rgb(lab[0], lab[1], lab[2]);
            }
        }

        segments.push_back(std::move(seg));
        ++fallback_num;
    }

    return segments;
}

// =============================================================================
// Presentation State Operations
// =============================================================================

auto ai_result_handler::receive_presentation_state(const core::dicom_dataset& pr)
    -> VoidResult {
    // Validate SOP Class
    auto sop_class = pr.get_string(core::tags::sop_class_uid);
    auto type = determine_result_type(sop_class);
    if (!type || *type != ai_result_type::presentation_state) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info("Invalid SOP Class for Presentation State");
#else
        return std::string("Invalid SOP Class for Presentation State");
#endif
    }

    // Run common validation
    auto common_validation = pimpl_->validate_common_tags(pr);
    if (common_validation.status != validation_status::valid) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info(
            common_validation.error_message.value_or("Validation failed"));
#else
        return common_validation.error_message.value_or("Validation failed");
#endif
    }

    // Validate presentation state
    auto pr_validation = validate_presentation_state(pr);
    if (pr_validation.status != validation_status::valid) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info(
            pr_validation.error_message.value_or("Presentation state validation failed"));
#else
        return pr_validation.error_message.value_or("Presentation state validation failed");
#endif
    }

    // Validate source references if configured
    auto ref_validation = pimpl_->validate_source_references_exist(pr);
    if (ref_validation.status != validation_status::valid) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info(
            ref_validation.error_message.value_or("Source reference validation failed"));
#else
        return ref_validation.error_message.value_or("Source reference validation failed");
#endif
    }

    // Call pre-store validator if set
    if (pimpl_->pre_store_validator_ &&
        !pimpl_->pre_store_validator_(pr, ai_result_type::presentation_state)) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info("Pre-store validation rejected the presentation state");
#else
        return std::string("Pre-store validation rejected the presentation state");
#endif
    }

    // Store the PR
    return pimpl_->store_ai_result(pr, ai_result_type::presentation_state);
}

auto ai_result_handler::validate_presentation_state(const core::dicom_dataset& pr)
    -> validation_result {
    validation_result result;
    result.status = validation_status::valid;

    // Note: Referenced Series Sequence (0008,1115) validation would be done here
    // for full presentation state conformance checking

    // Basic validation - ensure presentation state has valid SOP Class UID
    auto sop_class = pr.get_string(core::tags::sop_class_uid);
    if (sop_class.empty()) {
        result.status = validation_status::missing_required_tags;
        result.missing_tags.push_back("SOP Class UID");
    }

    return result;
}

// =============================================================================
// Source Linking Operations
// =============================================================================

auto ai_result_handler::link_to_source(
    std::string_view result_uid,
    std::string_view source_study_uid) -> VoidResult {
    source_reference ref;
    ref.study_instance_uid = std::string(source_study_uid);
    return link_to_source(result_uid, ref);
}

auto ai_result_handler::link_to_source(
    std::string_view result_uid,
    const source_reference& references) -> VoidResult {
    std::lock_guard<std::mutex> lock(pimpl_->mutex_);

    // Verify the AI result exists
    auto it = pimpl_->ai_results_cache_.find(std::string(result_uid));
    if (it == pimpl_->ai_results_cache_.end()) {
        if (!pimpl_->storage_->exists(result_uid)) {
#if KCENON_HAS_COMMON_SYSTEM
            return kcenon::common::error_info("AI result not found: " +
                std::string(result_uid));
#else
            return std::string("AI result not found: ") + std::string(result_uid);
#endif
        }
    }

    // Store the source link
    pimpl_->source_links_[std::string(result_uid)] = references;

    // Update cached info if present
    if (it != pimpl_->ai_results_cache_.end()) {
        it->second.source_study_uid = references.study_instance_uid;
    }

    pimpl_->persist_link(result_uid, references);

    return ok();
}

auto ai_result_handler::get_source_reference(std::string_view result_uid)
    -> Result<source_reference> {
    std::lock_guard<std::mutex> lock(pimpl_->mutex_);
    auto it = pimpl_->source_links_.find(std::string(result_uid));
    if (it == pimpl_->source_links_.end()) {
#if KCENON_HAS_COMMON_SYSTEM
        return kcenon::common::error_info("No source reference found for: " +
            std::string(result_uid));
#else
        return std::string("No source reference found for: ") + std::string(result_uid);
#endif
    }
    return it->second;
}

// =============================================================================
// Query Operations
// =============================================================================

auto ai_result_handler::find_ai_results_for_study(std::string_view study_instance_uid)
    -> Result<std::vector<ai_result_info>> {
    std::lock_guard<std::mutex> lock(pimpl_->mutex_);
    std::vector<ai_result_info> results;
    std::set<std::string> seen;

    for (const auto& [uid, info] : pimpl_->ai_results_cache_) {
        if (info.source_study_uid == study_instance_uid) {
            results.push_back(info);
            seen.insert(uid);
        }
    }

    // Also check source links updated manually via link_to_source()
    for (const auto& [uid, ref] : pimpl_->source_links_) {
        if (ref.study_instance_uid == study_instance_uid && !seen.count(uid)) {
            if (auto ds_res = pimpl_->storage_->retrieve(uid); ds_res.is_ok()) {
                const auto& ds = ds_res.value();
                auto rtype = determine_result_type(ds.get_string(core::tags::sop_class_uid));
                if (rtype) {
                    auto [algo_name, algo_version] = extract_algorithm_info(ds);
                    ai_result_info info;
                    info.sop_instance_uid = uid;
                    info.type = *rtype;
                    info.sop_class_uid = ds.get_string(core::tags::sop_class_uid);
                    info.series_instance_uid = ds.get_string(core::tags::series_instance_uid);
                    info.source_study_uid = ref.study_instance_uid;
                    info.algorithm_name = algo_name;
                    info.algorithm_version = algo_version;
                    results.push_back(std::move(info));
                }
            }
        }
    }

    return results;
}

auto ai_result_handler::find_ai_results_by_type(
    std::string_view study_instance_uid,
    ai_result_type type) -> Result<std::vector<ai_result_info>> {
    std::lock_guard<std::mutex> lock(pimpl_->mutex_);
    std::vector<ai_result_info> results;

    for (const auto& [uid, info] : pimpl_->ai_results_cache_) {
        if (info.source_study_uid == study_instance_uid && info.type == type) {
            results.push_back(info);
        }
    }

    return results;
}

auto ai_result_handler::get_ai_result_info(std::string_view sop_instance_uid)
    -> std::optional<ai_result_info> {
    std::lock_guard<std::mutex> lock(pimpl_->mutex_);
    auto it = pimpl_->ai_results_cache_.find(std::string(sop_instance_uid));
    if (it != pimpl_->ai_results_cache_.end()) {
        return it->second;
    }
    return std::nullopt;
}

auto ai_result_handler::exists(std::string_view sop_instance_uid) const -> bool {
    std::lock_guard<std::mutex> lock(pimpl_->mutex_);
    if (pimpl_->ai_results_cache_.find(std::string(sop_instance_uid)) !=
        pimpl_->ai_results_cache_.end()) {
        return true;
    }

    return pimpl_->storage_->exists(sop_instance_uid);
}

// =============================================================================
// Removal Operations
// =============================================================================

auto ai_result_handler::remove(std::string_view sop_instance_uid) -> VoidResult {
    std::lock_guard<std::mutex> lock(pimpl_->mutex_);
    return pimpl_->remove_locked(sop_instance_uid);
}

auto ai_result_handler::remove_ai_results_for_study(std::string_view study_instance_uid)
    -> Result<std::size_t> {
    std::lock_guard<std::mutex> lock(pimpl_->mutex_);
    std::size_t removed_count = 0;

    std::vector<std::string> to_remove;
    for (const auto& [uid, info] : pimpl_->ai_results_cache_) {
        if (info.source_study_uid == study_instance_uid) {
            to_remove.push_back(uid);
        }
    }

    for (const auto& uid : to_remove) {
        if (pimpl_->remove_locked(uid).is_ok()) {
            ++removed_count;
        }
    }

    return removed_count;
}

}  // namespace kcenon::pacs::ai
