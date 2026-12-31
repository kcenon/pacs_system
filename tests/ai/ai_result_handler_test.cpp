/**
 * @file ai_result_handler_test.cpp
 * @brief Unit tests for AI result handler
 */

#include <kcenon/pacs/ai/ai_result_handler.h>
#include <kcenon/pacs/core/dicom_dataset.h>
#include <kcenon/pacs/core/dicom_element.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/encoding/transfer_syntax.h>
#include <kcenon/pacs/encoding/vr_type.h>
#include <kcenon/pacs/storage/file_storage.h>
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/storage/instance_archive.h>
#include <kcenon/pacs/storage/storage_interface.h>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <tuple>
#include <vector>

// Use explicit namespace aliases to avoid ambiguity
namespace ai = kcenon::pacs::ai;
namespace core = kcenon::pacs::core;
namespace encoding = kcenon::pacs::encoding;
namespace storage = kcenon::pacs::storage;

// Use common_system's ok() function
using kcenon::common::ok;

// ============================================================================
// Mock Storage Implementation
// ============================================================================

class mock_storage : public storage::storage_interface {
public:
    mock_storage() = default;

    [[nodiscard]] auto store(const core::dicom_dataset& dataset)
        -> storage::VoidResult override {
        auto uid = dataset.get_string(core::tags::sop_instance_uid);
        if (uid.empty()) {
            return storage::VoidResult::err(
                kcenon::common::error_info("Missing SOP Instance UID"));
        }
        datasets_[uid] = dataset;
        return ok();
    }

    [[nodiscard]] auto retrieve(std::string_view sop_instance_uid)
        -> storage::Result<core::dicom_dataset> override {
        auto it = datasets_.find(std::string(sop_instance_uid));
        if (it == datasets_.end()) {
            return storage::Result<core::dicom_dataset>::err(
                kcenon::common::error_info("Dataset not found"));
        }
        return it->second;
    }

    [[nodiscard]] auto remove(std::string_view sop_instance_uid)
        -> storage::VoidResult override {
        datasets_.erase(std::string(sop_instance_uid));
        return ok();
    }

    [[nodiscard]] auto exists(std::string_view sop_instance_uid) const
        -> bool override {
        return datasets_.find(std::string(sop_instance_uid)) != datasets_.end();
    }

    [[nodiscard]] auto find(const core::dicom_dataset& /* query */)
        -> storage::Result<std::vector<core::dicom_dataset>> override {
        std::vector<core::dicom_dataset> results;
        for (const auto& [uid, ds] : datasets_) {
            results.push_back(ds);
        }
        return results;
    }

    [[nodiscard]] auto get_statistics() const
        -> storage::storage_statistics override {
        storage::storage_statistics stats;
        stats.total_instances = datasets_.size();
        return stats;
    }

    [[nodiscard]] auto verify_integrity() -> storage::VoidResult override {
        return ok();
    }

private:
    std::map<std::string, core::dicom_dataset> datasets_;
};

// ============================================================================
// Helper Functions
// ============================================================================

namespace {

core::dicom_dataset create_sr_dataset(const std::string& sop_instance_uid,
                                      const std::string& study_uid,
                                      const std::string& series_uid) {
    core::dicom_dataset ds;

    // Required tags
    ds.set_string(core::tags::sop_class_uid, encoding::vr_type::UI,
                  "1.2.840.10008.5.1.4.1.1.88.22");  // Enhanced SR
    ds.set_string(core::tags::sop_instance_uid, encoding::vr_type::UI,
                  sop_instance_uid);
    ds.set_string(core::tags::study_instance_uid, encoding::vr_type::UI,
                  study_uid);
    ds.set_string(core::tags::series_instance_uid, encoding::vr_type::UI,
                  series_uid);
    ds.set_string(core::tags::modality, encoding::vr_type::CS, "SR");

    return ds;
}

core::dicom_dataset create_seg_dataset(const std::string& sop_instance_uid,
                                       const std::string& study_uid,
                                       const std::string& series_uid) {
    core::dicom_dataset ds;

    // Required tags
    ds.set_string(core::tags::sop_class_uid, encoding::vr_type::UI,
                  "1.2.840.10008.5.1.4.1.1.66.4");  // Segmentation
    ds.set_string(core::tags::sop_instance_uid, encoding::vr_type::UI,
                  sop_instance_uid);
    ds.set_string(core::tags::study_instance_uid, encoding::vr_type::UI,
                  study_uid);
    ds.set_string(core::tags::series_instance_uid, encoding::vr_type::UI,
                  series_uid);
    ds.set_string(core::tags::modality, encoding::vr_type::CS, "SEG");

    // Segmentation-specific tags
    ds.set_string(core::dicom_tag(0x0062, 0x0001), encoding::vr_type::CS,
                  "BINARY");

    return ds;
}

core::dicom_dataset create_pr_dataset(const std::string& sop_instance_uid,
                                      const std::string& study_uid,
                                      const std::string& series_uid) {
    core::dicom_dataset ds;

    // Required tags
    ds.set_string(core::tags::sop_class_uid, encoding::vr_type::UI,
                  "1.2.840.10008.5.1.4.1.1.11.1");  // Grayscale Softcopy PS
    ds.set_string(core::tags::sop_instance_uid, encoding::vr_type::UI,
                  sop_instance_uid);
    ds.set_string(core::tags::study_instance_uid, encoding::vr_type::UI,
                  study_uid);
    ds.set_string(core::tags::series_instance_uid, encoding::vr_type::UI,
                  series_uid);
    ds.set_string(core::tags::modality, encoding::vr_type::CS, "PR");

    return ds;
}

}  // namespace

// ============================================================================
// Configuration Tests
// ============================================================================

TEST_CASE("ai_result_handler default configuration", "[ai][handler]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    SECTION("default config values") {
        auto config = handler->get_config();
        CHECK(config.validate_source_references == true);
        CHECK(config.validate_sr_templates == true);
        CHECK(config.auto_link_to_source == true);
        CHECK(config.accepted_sr_templates.empty());
        CHECK(config.max_segments == 256);
    }

    SECTION("configure changes settings") {
        ai::ai_handler_config new_config;
        new_config.validate_source_references = false;
        new_config.validate_sr_templates = false;
        new_config.max_segments = 128;

        handler->configure(new_config);

        auto config = handler->get_config();
        CHECK(config.validate_source_references == false);
        CHECK(config.validate_sr_templates == false);
        CHECK(config.max_segments == 128);
    }
}

// ============================================================================
// Structured Report Tests
// ============================================================================

TEST_CASE("ai_result_handler receive_structured_report", "[ai][handler][sr]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    // Disable source reference validation for testing
    ai::ai_handler_config config;
    config.validate_source_references = false;
    handler->configure(config);

    SECTION("valid SR is stored successfully") {
        auto sr = create_sr_dataset("1.2.3.4.5.6.7.8.9", "1.2.3.4.5.6.1",
                                    "1.2.3.4.5.6.2");

        auto result = handler->receive_structured_report(sr);
        CHECK(result.is_ok());
        CHECK(storage_ptr->exists("1.2.3.4.5.6.7.8.9"));
    }

    SECTION("SR missing required tags is rejected") {
        core::dicom_dataset sr;
        sr.set_string(core::tags::sop_class_uid, encoding::vr_type::UI,
                      "1.2.840.10008.5.1.4.1.1.88.22");

        auto result = handler->receive_structured_report(sr);
        CHECK(result.is_err());
    }

    SECTION("non-SR SOP class is rejected") {
        core::dicom_dataset not_sr;
        not_sr.set_string(core::tags::sop_class_uid, encoding::vr_type::UI,
                          "1.2.840.10008.5.1.4.1.1.2");  // CT Image Storage
        not_sr.set_string(core::tags::sop_instance_uid, encoding::vr_type::UI,
                          "1.2.3.4.5");
        not_sr.set_string(core::tags::study_instance_uid, encoding::vr_type::UI,
                          "1.2.3.4.5.6");
        not_sr.set_string(core::tags::series_instance_uid, encoding::vr_type::UI,
                          "1.2.3.4.5.7");
        not_sr.set_string(core::tags::modality, encoding::vr_type::CS, "CT");

        auto result = handler->receive_structured_report(not_sr);
        CHECK(result.is_err());
    }
}

TEST_CASE("ai_result_handler validate_sr_template", "[ai][handler][sr]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    SECTION("SR without configured templates passes") {
        auto sr = create_sr_dataset("1.2.3.4.5", "1.2.3.1", "1.2.3.2");

        auto result = handler->validate_sr_template(sr);
        CHECK(result.status == ai::validation_status::valid);
    }

    SECTION("SR template validation with accepted list") {
        ai::ai_handler_config config;
        config.accepted_sr_templates = {"TID1500"};  // CAD SR template
        handler->configure(config);

        auto sr = create_sr_dataset("1.2.3.4.5", "1.2.3.1", "1.2.3.2");
        // Set a different template ID
        sr.set_string(core::dicom_tag(0x0040, 0xDB00), encoding::vr_type::CS,
                      "TID9999");

        auto result = handler->validate_sr_template(sr);
        CHECK(result.status == ai::validation_status::invalid_template);
    }
}

// ============================================================================
// Segmentation Tests
// ============================================================================

TEST_CASE("ai_result_handler receive_segmentation", "[ai][handler][seg]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    ai::ai_handler_config config;
    config.validate_source_references = false;
    handler->configure(config);

    SECTION("valid SEG is stored successfully") {
        auto seg = create_seg_dataset("1.2.3.4.5.6.7.8.10", "1.2.3.4.5.6.1",
                                      "1.2.3.4.5.6.3");

        auto result = handler->receive_segmentation(seg);
        CHECK(result.is_ok());
        CHECK(storage_ptr->exists("1.2.3.4.5.6.7.8.10"));
    }

    SECTION("SEG missing required tags is rejected") {
        core::dicom_dataset seg;
        seg.set_string(core::tags::sop_class_uid, encoding::vr_type::UI,
                       "1.2.840.10008.5.1.4.1.1.66.4");

        auto result = handler->receive_segmentation(seg);
        CHECK(result.is_err());
    }

    SECTION("non-SEG SOP class is rejected") {
        auto not_seg = create_sr_dataset("1.2.3.4.5", "1.2.3.1", "1.2.3.2");

        auto result = handler->receive_segmentation(not_seg);
        CHECK(result.is_err());
    }
}

TEST_CASE("ai_result_handler validate_segmentation", "[ai][handler][seg]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    SECTION("valid BINARY segmentation passes") {
        auto seg = create_seg_dataset("1.2.3.4.5", "1.2.3.1", "1.2.3.2");

        auto result = handler->validate_segmentation(seg);
        CHECK(result.status == ai::validation_status::valid);
    }

    SECTION("valid FRACTIONAL segmentation passes") {
        auto seg = create_seg_dataset("1.2.3.4.5", "1.2.3.1", "1.2.3.2");
        seg.set_string(core::dicom_tag(0x0062, 0x0001), encoding::vr_type::CS,
                       "FRACTIONAL");

        auto result = handler->validate_segmentation(seg);
        CHECK(result.status == ai::validation_status::valid);
    }

    SECTION("invalid segmentation type is rejected") {
        auto seg = create_seg_dataset("1.2.3.4.5", "1.2.3.1", "1.2.3.2");
        seg.set_string(core::dicom_tag(0x0062, 0x0001), encoding::vr_type::CS,
                       "INVALID");

        auto result = handler->validate_segmentation(seg);
        CHECK(result.status == ai::validation_status::invalid_segment_data);
    }
}

// ============================================================================
// Presentation State Tests
// ============================================================================

TEST_CASE("ai_result_handler receive_presentation_state", "[ai][handler][pr]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    ai::ai_handler_config config;
    config.validate_source_references = false;
    handler->configure(config);

    SECTION("valid PR is stored successfully") {
        auto pr = create_pr_dataset("1.2.3.4.5.6.7.8.11", "1.2.3.4.5.6.1",
                                    "1.2.3.4.5.6.4");

        auto result = handler->receive_presentation_state(pr);
        CHECK(result.is_ok());
        CHECK(storage_ptr->exists("1.2.3.4.5.6.7.8.11"));
    }

    SECTION("PR missing required tags is rejected") {
        core::dicom_dataset pr;
        pr.set_string(core::tags::sop_class_uid, encoding::vr_type::UI,
                      "1.2.840.10008.5.1.4.1.1.11.1");

        auto result = handler->receive_presentation_state(pr);
        CHECK(result.is_err());
    }

    SECTION("non-PR SOP class is rejected") {
        auto not_pr = create_sr_dataset("1.2.3.4.5", "1.2.3.1", "1.2.3.2");

        auto result = handler->receive_presentation_state(not_pr);
        CHECK(result.is_err());
    }
}

// ============================================================================
// Source Linking Tests
// ============================================================================

TEST_CASE("ai_result_handler source linking", "[ai][handler][linking]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    ai::ai_handler_config config;
    config.validate_source_references = false;
    handler->configure(config);

    const std::string sop_uid = "1.2.3.4.5.6.7.8.9";
    const std::string study_uid = "1.2.3.4.5.6.1";
    const std::string series_uid = "1.2.3.4.5.6.2";

    // Store a test SR
    auto sr = create_sr_dataset(sop_uid, study_uid, series_uid);
    auto store_result = handler->receive_structured_report(sr);
    REQUIRE(store_result.is_ok());

    SECTION("auto link to source creates reference") {
        auto ref_result = handler->get_source_reference(sop_uid);
        CHECK(ref_result.is_ok());
        CHECK(ref_result.value().study_instance_uid == study_uid);
    }

    SECTION("manual link_to_source updates reference") {
        const std::string new_study_uid = "1.2.3.4.5.6.99";

        auto result = handler->link_to_source(sop_uid, new_study_uid);
        CHECK(result.is_ok());

        auto ref_result = handler->get_source_reference(sop_uid);
        CHECK(ref_result.is_ok());
        CHECK(ref_result.value().study_instance_uid == new_study_uid);
    }

    SECTION("link_to_source with full reference") {
        ai::source_reference ref;
        ref.study_instance_uid = "1.2.3.4.5.100";
        ref.series_instance_uid = "1.2.3.4.5.101";
        ref.sop_instance_uids = {"1.2.3.4.5.102", "1.2.3.4.5.103"};

        auto result = handler->link_to_source(sop_uid, ref);
        CHECK(result.is_ok());

        auto ref_result = handler->get_source_reference(sop_uid);
        CHECK(ref_result.is_ok());
        CHECK(ref_result.value().study_instance_uid == "1.2.3.4.5.100");
        CHECK(ref_result.value().series_instance_uid.value() == "1.2.3.4.5.101");
        CHECK(ref_result.value().sop_instance_uids.size() == 2);
    }

    SECTION("link_to_source for non-existent result fails") {
        auto result = handler->link_to_source("non.existent.uid", "1.2.3");
        CHECK(result.is_err());
    }
}

// ============================================================================
// Query Operations Tests
// ============================================================================

TEST_CASE("ai_result_handler query operations", "[ai][handler][query]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    ai::ai_handler_config config;
    config.validate_source_references = false;
    handler->configure(config);

    const std::string study_uid = "1.2.3.4.5.6.1";

    // Store multiple AI results for the same study
    REQUIRE(handler->receive_structured_report(
        create_sr_dataset("1.2.3.4.5.6.7.1", study_uid, "1.2.3.4.5.6.2.1")).is_ok());
    REQUIRE(handler->receive_segmentation(
        create_seg_dataset("1.2.3.4.5.6.7.2", study_uid, "1.2.3.4.5.6.2.2")).is_ok());
    REQUIRE(handler->receive_presentation_state(
        create_pr_dataset("1.2.3.4.5.6.7.3", study_uid, "1.2.3.4.5.6.2.3")).is_ok());

    // Store another result for a different study
    REQUIRE(handler->receive_structured_report(
        create_sr_dataset("1.2.3.4.5.6.7.4", "1.2.3.4.5.99", "1.2.3.4.5.6.2.4")).is_ok());

    SECTION("find_ai_results_for_study returns all results for study") {
        auto result = handler->find_ai_results_for_study(study_uid);
        CHECK(result.is_ok());
        CHECK(result.value().size() == 3);
    }

    SECTION("find_ai_results_by_type filters by type") {
        auto sr_results = handler->find_ai_results_by_type(
            study_uid, ai::ai_result_type::structured_report);
        CHECK(sr_results.is_ok());
        CHECK(sr_results.value().size() == 1);

        auto seg_results = handler->find_ai_results_by_type(
            study_uid, ai::ai_result_type::segmentation);
        CHECK(seg_results.is_ok());
        CHECK(seg_results.value().size() == 1);

        auto pr_results = handler->find_ai_results_by_type(
            study_uid, ai::ai_result_type::presentation_state);
        CHECK(pr_results.is_ok());
        CHECK(pr_results.value().size() == 1);
    }

    SECTION("get_ai_result_info returns info for stored result") {
        auto info = handler->get_ai_result_info("1.2.3.4.5.6.7.1");
        REQUIRE(info.has_value());
        CHECK(info->sop_instance_uid == "1.2.3.4.5.6.7.1");
        CHECK(info->type == ai::ai_result_type::structured_report);
        CHECK(info->source_study_uid == study_uid);
    }

    SECTION("get_ai_result_info returns empty for non-existent") {
        auto info = handler->get_ai_result_info("non.existent.uid");
        CHECK_FALSE(info.has_value());
    }

    SECTION("exists returns true for stored results") {
        CHECK(handler->exists("1.2.3.4.5.6.7.1"));
        CHECK(handler->exists("1.2.3.4.5.6.7.2"));
        CHECK(handler->exists("1.2.3.4.5.6.7.3"));
    }

    SECTION("exists returns false for non-existent results") {
        CHECK_FALSE(handler->exists("non.existent.uid"));
    }
}

// ============================================================================
// Removal Operations Tests
// ============================================================================

TEST_CASE("ai_result_handler removal operations", "[ai][handler][removal]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    ai::ai_handler_config config;
    config.validate_source_references = false;
    handler->configure(config);

    const std::string study_uid = "1.2.3.4.5.6.1";
    const std::string sop_uid = "1.2.3.4.5.6.7.8.9";

    // Store a test SR
    auto sr = create_sr_dataset(sop_uid, study_uid, "1.2.3.4.5.6.2");
    REQUIRE(handler->receive_structured_report(sr).is_ok());

    SECTION("remove deletes AI result") {
        CHECK(handler->exists(sop_uid));

        auto result = handler->remove(sop_uid);
        CHECK(result.is_ok());
        CHECK_FALSE(handler->exists(sop_uid));
    }

    SECTION("remove_ai_results_for_study removes all results") {
        // Add more results for the same study
        REQUIRE(handler->receive_segmentation(
            create_seg_dataset("1.2.3.4.5.6.7.10", study_uid, "1.2.3.4.5.6.3")).is_ok());

        auto result = handler->remove_ai_results_for_study(study_uid);
        CHECK(result.is_ok());
        CHECK(result.value() == 2);

        auto remaining = handler->find_ai_results_for_study(study_uid);
        CHECK(remaining.is_ok());
        CHECK(remaining.value().empty());
    }

    SECTION("remove for non-existent result succeeds") {
        auto result = handler->remove("non.existent.uid");
        CHECK(result.is_ok());
    }
}

// ============================================================================
// Callback Tests
// ============================================================================

TEST_CASE("ai_result_handler callbacks", "[ai][handler][callbacks]") {
    auto storage_ptr = std::make_shared<mock_storage>();
    auto handler = ai::ai_result_handler::create(storage_ptr, nullptr);

    ai::ai_handler_config config;
    config.validate_source_references = false;
    handler->configure(config);

    SECTION("received callback is called on store") {
        bool callback_called = false;
        std::string received_uid;

        handler->set_received_callback([&](const ai::ai_result_info& info) {
            callback_called = true;
            received_uid = info.sop_instance_uid;
        });

        auto sr = create_sr_dataset("1.2.3.4.5.6.7.8.9", "1.2.3.4.5.6.1",
                                    "1.2.3.4.5.6.2");
        REQUIRE(handler->receive_structured_report(sr).is_ok());

        CHECK(callback_called);
        CHECK(received_uid == "1.2.3.4.5.6.7.8.9");
    }

    SECTION("pre_store_validator can reject storage") {
        handler->set_pre_store_validator(
            [](const core::dicom_dataset&, ai::ai_result_type) {
                return false;  // Reject all
            });

        auto sr = create_sr_dataset("1.2.3.4.5.6.7.8.9", "1.2.3.4.5.6.1",
                                    "1.2.3.4.5.6.2");
        auto result = handler->receive_structured_report(sr);

        CHECK(result.is_err());
        CHECK_FALSE(storage_ptr->exists("1.2.3.4.5.6.7.8.9"));
    }

    SECTION("pre_store_validator can accept storage") {
        handler->set_pre_store_validator(
            [](const core::dicom_dataset&, ai::ai_result_type) {
                return true;  // Accept all
            });

        auto sr = create_sr_dataset("1.2.3.4.5.6.7.8.9", "1.2.3.4.5.6.1",
                                    "1.2.3.4.5.6.2");
        auto result = handler->receive_structured_report(sr);

        CHECK(result.is_ok());
        CHECK(storage_ptr->exists("1.2.3.4.5.6.7.8.9"));
    }
}

// ============================================================================
// Reference Validation, Extraction, and SQLite Persistence Tests (#1323)
// ============================================================================

namespace {

struct archive_test_fixture {
    std::filesystem::path dir;
    std::shared_ptr<storage::file_storage> files;
    std::shared_ptr<storage::index_database> db;
    std::string study_uid = "1.2.840.999.10";
    std::string series_uid = "1.2.840.999.10.1";
    std::string instance_uid = "1.2.840.999.10.1.1";

    archive_test_fixture() {
        static std::atomic<uint64_t> counter{0};
        dir = std::filesystem::temp_directory_path() /
              ("pacs_ai_handler_" + std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(dir);

        storage::file_storage_config fcfg;
        fcfg.root_path = dir / "archive";
        files = std::make_shared<storage::file_storage>(fcfg);

        auto db_res = storage::index_database::open((dir / "index.db").string());
        REQUIRE(db_res.is_ok());
        db = std::move(db_res.value());

        core::dicom_dataset source;
        source.set_string(core::tags::sop_class_uid, encoding::vr_type::UI,
                          "1.2.840.10008.5.1.4.1.1.2");
        source.set_string(core::tags::sop_instance_uid, encoding::vr_type::UI, instance_uid);
        source.set_string(core::tags::study_instance_uid, encoding::vr_type::UI, study_uid);
        source.set_string(core::tags::series_instance_uid, encoding::vr_type::UI, series_uid);
        source.set_string(core::tags::patient_id, encoding::vr_type::LO, "AI-TEST-PAT");
        source.set_string(core::tags::patient_name, encoding::vr_type::PN, "AI^TEST");
        source.set_string(core::tags::modality, encoding::vr_type::CS, "CT");
        source.set_numeric<uint16_t>(core::dicom_tag{0x0028, 0x0010}, encoding::vr_type::US, 2);
        source.set_numeric<uint16_t>(core::dicom_tag{0x0028, 0x0011}, encoding::vr_type::US, 2);
        source.set_numeric<uint16_t>(core::dicom_tag{0x0028, 0x0100}, encoding::vr_type::US, 8);
        source.set_numeric<uint16_t>(core::dicom_tag{0x0028, 0x0101}, encoding::vr_type::US, 8);
        source.set_numeric<uint16_t>(core::dicom_tag{0x0028, 0x0102}, encoding::vr_type::US, 7);
        source.set_numeric<uint16_t>(core::dicom_tag{0x0028, 0x0103}, encoding::vr_type::US, 0);
        source.set_numeric<uint16_t>(core::dicom_tag{0x0028, 0x0002}, encoding::vr_type::US, 1);
        source.set_string(core::dicom_tag{0x0028, 0x0004}, encoding::vr_type::CS, "MONOCHROME2");
        const auto archived = storage::archive_instance(
            *files, *db, source, encoding::transfer_syntax::explicit_vr_little_endian);
        REQUIRE(archived.status == storage::archive_status::stored);
    }

    ~archive_test_fixture() {
        db.reset();
        files.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    core::dicom_dataset make_code(std::string_view value, std::string_view scheme,
                                  std::string_view meaning) const {
        core::dicom_dataset code;
        code.set_string(core::dicom_tag{0x0008, 0x0100}, encoding::vr_type::SH, value);
        code.set_string(core::dicom_tag{0x0008, 0x0102}, encoding::vr_type::SH, scheme);
        code.set_string(core::dicom_tag{0x0008, 0x0104}, encoding::vr_type::LO, meaning);
        return code;
    }

    std::vector<core::dicom_dataset> make_ref_series_seq(std::string_view ref_series,
                                                         std::string_view ref_instance) const {
        core::dicom_dataset inst;
        inst.set_string(core::tags::referenced_sop_class_uid, encoding::vr_type::UI,
                        "1.2.840.10008.5.1.4.1.1.2");
        inst.set_string(core::tags::referenced_sop_instance_uid, encoding::vr_type::UI,
                        ref_instance);
        core::dicom_dataset ser;
        ser.set_string(core::tags::series_instance_uid, encoding::vr_type::UI, ref_series);
        ser.get_or_create_sequence(core::dicom_tag{0x0008, 0x1199}).push_back(std::move(inst));
        return {std::move(ser)};
    }
};

}  // namespace

TEST_CASE("ai_result_handler validates SR and SEG series and instance references",
          "[ai][handler][validation]") {
    archive_test_fixture fixture;
    auto handler = ai::ai_result_handler::create(fixture.files, fixture.db);

    SECTION("SR referencing valid archived series and instance is accepted") {
        auto sr = create_sr_dataset("1.2.840.999.10.2.1", fixture.study_uid, "1.2.840.999.10.2");
        sr.set_string(core::tags::patient_id, encoding::vr_type::LO, "AI-TEST-PAT");
        core::dicom_dataset ev;
        ev.set_string(core::tags::study_instance_uid, encoding::vr_type::UI, fixture.study_uid);
        ev.get_or_create_sequence(core::dicom_tag{0x0008, 0x1115}) =
            fixture.make_ref_series_seq(fixture.series_uid, fixture.instance_uid);
        sr.get_or_create_sequence(core::dicom_tag{0x0040, 0xA375}).push_back(std::move(ev));

        CHECK(handler->receive_structured_report(sr).is_ok());
    }

    SECTION("SR referencing missing series is rejected") {
        auto sr = create_sr_dataset("1.2.840.999.10.2.2", fixture.study_uid, "1.2.840.999.10.2");
        sr.set_string(core::tags::patient_id, encoding::vr_type::LO, "AI-TEST-PAT");
        core::dicom_dataset ev;
        ev.set_string(core::tags::study_instance_uid, encoding::vr_type::UI, fixture.study_uid);
        ev.get_or_create_sequence(core::dicom_tag{0x0008, 0x1115}) =
            fixture.make_ref_series_seq("1.2.840.999.10.999", fixture.instance_uid);
        sr.get_or_create_sequence(core::dicom_tag{0x0040, 0xA375}).push_back(std::move(ev));

        auto res = handler->receive_structured_report(sr);
        REQUIRE(res.is_err());
        CHECK(res.error().message.find("is not in the archive") != std::string::npos);
        CHECK_FALSE(handler->exists("1.2.840.999.10.2.2"));
    }

    SECTION("SR referencing missing instance is rejected") {
        auto sr = create_sr_dataset("1.2.840.999.10.2.3", fixture.study_uid, "1.2.840.999.10.2");
        sr.set_string(core::tags::patient_id, encoding::vr_type::LO, "AI-TEST-PAT");
        core::dicom_dataset ev;
        ev.set_string(core::tags::study_instance_uid, encoding::vr_type::UI, fixture.study_uid);
        ev.get_or_create_sequence(core::dicom_tag{0x0008, 0x1115}) =
            fixture.make_ref_series_seq(fixture.series_uid, "1.2.840.999.10.1.999");
        sr.get_or_create_sequence(core::dicom_tag{0x0040, 0xA375}).push_back(std::move(ev));

        auto res = handler->receive_structured_report(sr);
        REQUIRE(res.is_err());
        CHECK(res.error().message.find("is not in the archive") != std::string::npos);
    }

    SECTION("SEG referencing missing series is rejected") {
        auto seg = create_seg_dataset("1.2.840.999.10.3.1", fixture.study_uid, "1.2.840.999.10.3");
        seg.set_string(core::tags::patient_id, encoding::vr_type::LO, "AI-TEST-PAT");
        seg.get_or_create_sequence(core::dicom_tag{0x0008, 0x1115}) =
            fixture.make_ref_series_seq("1.2.840.999.10.888", fixture.instance_uid);

        auto res = handler->receive_segmentation(seg);
        REQUIRE(res.is_err());
        CHECK(res.error().message.find("is not in the archive") != std::string::npos);
    }

    SECTION("SEG referencing missing instance is rejected") {
        auto seg = create_seg_dataset("1.2.840.999.10.3.2", fixture.study_uid, "1.2.840.999.10.3");
        seg.set_string(core::tags::patient_id, encoding::vr_type::LO, "AI-TEST-PAT");
        seg.get_or_create_sequence(core::dicom_tag{0x0008, 0x1115}) =
            fixture.make_ref_series_seq(fixture.series_uid, "1.2.840.999.10.1.888");

        auto res = handler->receive_segmentation(seg);
        REQUIRE(res.is_err());
        CHECK(res.error().message.find("is not in the archive") != std::string::npos);
    }
}

TEST_CASE("ai_result_handler extracts CAD findings, segment info, and persists across restarts",
          "[ai][handler][extraction][persistence]") {
    archive_test_fixture fixture;
    auto handler = ai::ai_result_handler::create(fixture.files, fixture.db);

    ai::ai_handler_config cfg;
    cfg.max_segments = 2;
    handler->configure(cfg);

    // Build SR with flat Finding + nested CONTAINER Finding
    const std::string sr_uid = "1.2.840.999.10.4.1";
    auto sr = create_sr_dataset(sr_uid, fixture.study_uid, "1.2.840.999.10.4");
    sr.set_string(core::tags::patient_id, encoding::vr_type::LO, "AI-TEST-PAT");

    core::dicom_dataset flat_item;
    flat_item.set_string(core::dicom_tag{0x0040, 0xA010}, encoding::vr_type::CS, "CONTAINS");
    flat_item.set_string(core::dicom_tag{0x0040, 0xA040}, encoding::vr_type::CS, "TEXT");
    flat_item.get_or_create_sequence(core::dicom_tag{0x0040, 0xA043})
        .push_back(fixture.make_code("121071", "DCM", "Finding"));
    flat_item.set_string(core::dicom_tag{0x0040, 0xA160}, encoding::vr_type::UT, "nodule, 6 mm");

    core::dicom_dataset container_item;
    container_item.set_string(core::dicom_tag{0x0040, 0xA010}, encoding::vr_type::CS, "CONTAINS");
    container_item.set_string(core::dicom_tag{0x0040, 0xA040}, encoding::vr_type::CS, "CONTAINER");
    container_item.get_or_create_sequence(core::dicom_tag{0x0040, 0xA043})
        .push_back(fixture.make_code("111001", "DCM", "Pulmonary Nodule"));

    core::dicom_dataset site_child;
    site_child.set_string(core::dicom_tag{0x0040, 0xA040}, encoding::vr_type::CS, "TEXT");
    site_child.get_or_create_sequence(core::dicom_tag{0x0040, 0xA043})
        .push_back(fixture.make_code("G-C0E3", "SRT", "Finding Site"));
    site_child.set_string(core::dicom_tag{0x0040, 0xA160}, encoding::vr_type::UT, "Right upper lobe");

    core::dicom_dataset conf_child;
    conf_child.set_string(core::dicom_tag{0x0040, 0xA040}, encoding::vr_type::CS, "NUM");
    conf_child.get_or_create_sequence(core::dicom_tag{0x0040, 0xA043})
        .push_back(fixture.make_code("111047", "DCM", "Probability"));
    core::dicom_dataset mv;
    mv.set_string(core::dicom_tag{0x0040, 0xA30A}, encoding::vr_type::DS, "0.92");
    conf_child.get_or_create_sequence(core::dicom_tag{0x0040, 0xA300}).push_back(std::move(mv));

    core::dicom_dataset img_child;
    img_child.set_string(core::dicom_tag{0x0040, 0xA040}, encoding::vr_type::CS, "IMAGE");
    core::dicom_dataset img_ref;
    img_ref.set_string(core::tags::referenced_sop_class_uid, encoding::vr_type::UI,
                       "1.2.840.10008.5.1.4.1.1.2");
    img_ref.set_string(core::tags::referenced_sop_instance_uid, encoding::vr_type::UI,
                       fixture.instance_uid);
    img_child.get_or_create_sequence(core::dicom_tag{0x0008, 0x1199})
        .push_back(std::move(img_ref));

    auto& nested_seq = container_item.get_or_create_sequence(core::dicom_tag{0x0040, 0xA730});
    nested_seq.push_back(std::move(site_child));
    nested_seq.push_back(std::move(conf_child));
    nested_seq.push_back(std::move(img_child));

    auto& root_seq = sr.get_or_create_sequence(core::dicom_tag{0x0040, 0xA730});
    root_seq.push_back(std::move(flat_item));
    root_seq.push_back(std::move(container_item));

    REQUIRE(handler->receive_structured_report(sr).is_ok());

    const auto findings_res = handler->get_cad_findings(sr_uid);
    REQUIRE(findings_res.is_ok());
    const auto& findings = findings_res.value();
    REQUIRE(findings.size() == 2);
    CHECK(findings[0].measurement.value_or("") == "nodule, 6 mm");
    CHECK(findings[1].finding_type == "Pulmonary Nodule");
    CHECK(findings[1].location == "Right upper lobe");
    REQUIRE(findings[1].confidence.has_value());
    CHECK(*findings[1].confidence > 0.9);
    CHECK(findings[1].referenced_sop_instance_uid.value_or("") == fixture.instance_uid);

    // Build SEG with 2 segments (within max_segments=2) and CIELab color
    const std::string seg_uid = "1.2.840.999.10.5.1";
    auto seg = create_seg_dataset(seg_uid, fixture.study_uid, "1.2.840.999.10.5");
    seg.set_string(core::tags::patient_id, encoding::vr_type::LO, "AI-TEST-PAT");

    core::dicom_dataset seg1;
    seg1.set_numeric<uint16_t>(core::dicom_tag{0x0062, 0x0004}, encoding::vr_type::US, 1);
    seg1.set_string(core::dicom_tag{0x0062, 0x0005}, encoding::vr_type::LO, "Nodule");
    seg1.set_string(core::dicom_tag{0x0062, 0x0006}, encoding::vr_type::ST, "Primary lesion");
    seg1.set_string(core::dicom_tag{0x0062, 0x0008}, encoding::vr_type::CS, "AUTOMATIC");
    const std::array<uint16_t, 3> cielab_red{34816, 49152, 40960};
    seg1.insert(core::dicom_element::from_numeric_list<uint16_t>(
        core::dicom_tag{0x0062, 0x000D}, encoding::vr_type::US, cielab_red));
    seg.get_or_create_sequence(core::dicom_tag{0x0062, 0x0002}).push_back(std::move(seg1));
    REQUIRE(handler->receive_segmentation(seg).is_ok());

    const auto segs_res = handler->get_segment_info(seg_uid);
    REQUIRE(segs_res.is_ok());
    REQUIRE(segs_res.value().size() == 1);
    CHECK(segs_res.value()[0].segment_number == 1);
    CHECK(segs_res.value()[0].segment_label == "Nodule");
    CHECK(segs_res.value()[0].description.value_or("") == "Primary lesion");
    CHECK(segs_res.value()[0].algorithm_type == "AUTOMATIC");
    REQUIRE(segs_res.value()[0].recommended_display_color.has_value());
    const auto [r, g, b] = *segs_res.value()[0].recommended_display_color;
    CHECK(r > g);
    CHECK(r > b);

    // max_segments check: 3 segments exceeds max_segments = 2
    auto too_many = create_seg_dataset("1.2.840.999.10.5.2", fixture.study_uid, "1.2.840.999.10.5");
    too_many.set_string(core::tags::patient_id, encoding::vr_type::LO, "AI-TEST-PAT");
    auto& segs_seq = too_many.get_or_create_sequence(core::dicom_tag{0x0062, 0x0002});
    for (uint16_t n = 1; n <= 3; ++n) {
        core::dicom_dataset s;
        s.set_numeric<uint16_t>(core::dicom_tag{0x0062, 0x0004}, encoding::vr_type::US, n);
        s.set_string(core::dicom_tag{0x0062, 0x0005}, encoding::vr_type::LO,
                     "Seg" + std::to_string(n));
        segs_seq.push_back(std::move(s));
    }
    CHECK(handler->receive_segmentation(too_many).is_err());

    // Simulate process restart by dropping and reopening index + storage + handler
    handler.reset();
    fixture.db.reset();
    fixture.files.reset();

    storage::file_storage_config fcfg;
    fcfg.root_path = fixture.dir / "archive";
    fixture.files = std::make_shared<storage::file_storage>(fcfg);
    auto reopened_db = storage::index_database::open((fixture.dir / "index.db").string());
    REQUIRE(reopened_db.is_ok());
    fixture.db = std::move(reopened_db.value());

    auto handler2 = ai::ai_result_handler::create(fixture.files, fixture.db);
    CHECK(handler2->exists(sr_uid));
    CHECK(handler2->exists(seg_uid));
    const auto persisted = handler2->find_ai_results_for_study(fixture.study_uid);
    REQUIRE(persisted.is_ok());
    CHECK(persisted.value().size() == 2);
    const auto sr_info = handler2->get_ai_result_info(sr_uid);
    REQUIRE(sr_info.has_value());
    CHECK(sr_info->source_study_uid == fixture.study_uid);
    const auto persisted_ref = handler2->get_source_reference(sr_uid);
    REQUIRE(persisted_ref.is_ok());
    CHECK(persisted_ref.value().study_instance_uid == fixture.study_uid);
}
