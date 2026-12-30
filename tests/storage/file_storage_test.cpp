/**
 * @file file_storage_test.cpp
 * @brief Unit tests for file_storage class
 *
 * Tests the file_storage implementation for filesystem-based DICOM storage.
 */

#include <kcenon/pacs/storage/file_storage.h>

#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/encoding/vr_type.h>

#include <catch2/catch_test_macros.hpp>
#include "transfer_syntax_fixture.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::core;
using namespace kcenon::pacs::encoding;

namespace {

/**
 * @brief RAII helper for creating temporary test directories
 */
class temp_directory {
public:
    temp_directory() {
        auto temp = std::filesystem::temp_directory_path();
        path_ = temp / ("pacs_test_" + std::to_string(
                            std::chrono::steady_clock::now()
                                .time_since_epoch()
                                .count()));
        std::filesystem::create_directories(path_);
    }

    ~temp_directory() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    [[nodiscard]] auto path() const -> const std::filesystem::path& {
        return path_;
    }

private:
    std::filesystem::path path_;
};

/**
 * @brief Helper to create a test dataset with required UIDs
 */
auto create_test_dataset(const std::string& study_uid,
                         const std::string& series_uid,
                         const std::string& sop_uid,
                         const std::string& patient_id = "P001",
                         const std::string& patient_name = "TEST^PATIENT")
    -> dicom_dataset {
    dicom_dataset ds;
    ds.set_string(tags::study_instance_uid, vr_type::UI, study_uid);
    ds.set_string(tags::series_instance_uid, vr_type::UI, series_uid);
    ds.set_string(tags::sop_instance_uid, vr_type::UI, sop_uid);
    ds.set_string(tags::sop_class_uid, vr_type::UI, "1.2.840.10008.5.1.4.1.1.2");
    ds.set_string(tags::patient_id, vr_type::LO, patient_id);
    ds.set_string(tags::patient_name, vr_type::PN, patient_name);
    ds.set_string(tags::modality, vr_type::CS, "CT");
    return ds;
}

}  // namespace

// ============================================================================
// Construction Tests
// ============================================================================

TEST_CASE("file_storage: construction with config", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();
    config.naming = naming_scheme::uid_hierarchical;
    config.duplicate = duplicate_policy::reject;
    config.create_directories = true;

    REQUIRE_NOTHROW(file_storage{config});
}

TEST_CASE("file_storage: auto-creates root directory",
          "[storage][file_storage]") {
    temp_directory temp_dir;
    auto storage_path = temp_dir.path() / "new_storage";

    file_storage_config config;
    config.root_path = storage_path;
    config.create_directories = true;

    file_storage storage{config};

    CHECK(std::filesystem::exists(storage_path));
}

// ============================================================================
// Store and Retrieve Tests
// ============================================================================

TEST_CASE("file_storage: store and retrieve", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    auto dataset = create_test_dataset("1.2.3.100", "1.2.3.100.1",
                                        "1.2.3.100.1.1", "PAT001", "DOE^JOHN");

    SECTION("store returns success") {
        auto result = storage.store(dataset);
        REQUIRE(result.is_ok());
    }

    SECTION("retrieve after store returns dataset") {
        REQUIRE(storage.store(dataset).is_ok());

        auto result = storage.retrieve("1.2.3.100.1.1");
        REQUIRE(result.is_ok());
        CHECK(result.value().get_string(tags::patient_id) == "PAT001");
        CHECK(result.value().get_string(tags::patient_name) == "DOE^JOHN");
    }

    SECTION("retrieve non-existent returns error") {
        auto result = storage.retrieve("nonexistent.uid");
        REQUIRE(result.is_err());
    }
}

TEST_CASE("file_storage: store and retrieve keep sequence items",
          "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    constexpr dicom_tag referenced_series_sequence{0x0008, 0x1115};
    constexpr dicom_tag referenced_image_sequence{0x0008, 0x1140};

    // Referenced Series Sequence > Referenced Image Sequence
    dicom_dataset image_item;
    image_item.set_string(tags::referenced_sop_class_uid, vr_type::UI,
                          "1.2.840.10008.5.1.4.1.1.2");
    image_item.set_string(tags::referenced_sop_instance_uid, vr_type::UI,
                          "1.2.3.1291.1.1.9");
    dicom_dataset series_item;
    series_item.set_string(tags::series_instance_uid, vr_type::UI, "1.2.3.1291.1.9");
    series_item.get_or_create_sequence(referenced_image_sequence)
        .push_back(std::move(image_item));

    auto dataset = create_test_dataset("1.2.3.1291", "1.2.3.1291.1", "1.2.3.1291.1.1");
    dataset.get_or_create_sequence(referenced_series_sequence)
        .push_back(std::move(series_item));

    REQUIRE(storage.store(dataset).is_ok());

    auto result = storage.retrieve("1.2.3.1291.1.1");
    REQUIRE(result.is_ok());

    const auto* series = result.value().get_sequence(referenced_series_sequence);
    REQUIRE(series != nullptr);
    REQUIRE(series->size() == 1);
    CHECK((*series)[0].get_string(tags::series_instance_uid) == "1.2.3.1291.1.9");

    const auto* images = (*series)[0].get_sequence(referenced_image_sequence);
    REQUIRE(images != nullptr);
    REQUIRE(images->size() == 1);
    CHECK((*images)[0].get_string(tags::referenced_sop_instance_uid) ==
          "1.2.3.1291.1.1.9");
}

TEST_CASE("file_storage: store requires UIDs", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    SECTION("missing study UID") {
        dicom_dataset ds;
        ds.set_string(tags::series_instance_uid, vr_type::UI, "1.2.3.4");
        ds.set_string(tags::sop_instance_uid, vr_type::UI, "1.2.3.4.5");
        ds.set_string(tags::sop_class_uid, vr_type::UI,
                      "1.2.840.10008.5.1.4.1.1.2");

        auto result = storage.store(ds);
        CHECK(result.is_err());
    }

    SECTION("missing series UID") {
        dicom_dataset ds;
        ds.set_string(tags::study_instance_uid, vr_type::UI, "1.2.3");
        ds.set_string(tags::sop_instance_uid, vr_type::UI, "1.2.3.4.5");
        ds.set_string(tags::sop_class_uid, vr_type::UI,
                      "1.2.840.10008.5.1.4.1.1.2");

        auto result = storage.store(ds);
        CHECK(result.is_err());
    }

    SECTION("missing SOP Instance UID") {
        dicom_dataset ds;
        ds.set_string(tags::study_instance_uid, vr_type::UI, "1.2.3");
        ds.set_string(tags::series_instance_uid, vr_type::UI, "1.2.3.4");
        ds.set_string(tags::sop_class_uid, vr_type::UI,
                      "1.2.840.10008.5.1.4.1.1.2");

        auto result = storage.store(ds);
        CHECK(result.is_err());
    }
}

// ============================================================================
// Exists Tests
// ============================================================================

TEST_CASE("file_storage: exists check", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    auto dataset = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5");

    CHECK_FALSE(storage.exists("1.2.3.4.5"));

    REQUIRE(storage.store(dataset).is_ok());

    CHECK(storage.exists("1.2.3.4.5"));
    CHECK_FALSE(storage.exists("nonexistent"));
}

// ============================================================================
// Remove Tests
// ============================================================================

TEST_CASE("file_storage: remove", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    auto dataset = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5");
    REQUIRE(storage.store(dataset).is_ok());
    CHECK(storage.exists("1.2.3.4.5"));

    auto result = storage.remove("1.2.3.4.5");
    REQUIRE(result.is_ok());
    CHECK_FALSE(storage.exists("1.2.3.4.5"));

    // Remove non-existent should not error
    result = storage.remove("nonexistent");
    CHECK(result.is_ok());
}

// ============================================================================
// Duplicate Policy Tests
// ============================================================================

TEST_CASE("file_storage: duplicate policy - reject",
          "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();
    config.duplicate = duplicate_policy::reject;

    file_storage storage{config};

    auto dataset1 = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5",
                                         "PAT001", "ORIGINAL");
    auto dataset2 = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5",
                                         "PAT002", "DUPLICATE");

    REQUIRE(storage.store(dataset1).is_ok());

    auto result = storage.store(dataset2);
    CHECK(result.is_err());

    // Verify original is still there
    auto retrieved = storage.retrieve("1.2.3.4.5");
    REQUIRE(retrieved.is_ok());
    CHECK(retrieved.value().get_string(tags::patient_name) == "ORIGINAL");
}

TEST_CASE("file_storage: duplicate policy - replace",
          "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();
    config.duplicate = duplicate_policy::replace;

    file_storage storage{config};

    auto dataset1 = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5",
                                         "PAT001", "ORIGINAL");
    auto dataset2 = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5",
                                         "PAT002", "REPLACED");

    REQUIRE(storage.store(dataset1).is_ok());
    REQUIRE(storage.store(dataset2).is_ok());

    auto retrieved = storage.retrieve("1.2.3.4.5");
    REQUIRE(retrieved.is_ok());
    CHECK(retrieved.value().get_string(tags::patient_name) == "REPLACED");
}

TEST_CASE("file_storage: duplicate policy - ignore",
          "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();
    config.duplicate = duplicate_policy::ignore;

    file_storage storage{config};

    auto dataset1 = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5",
                                         "PAT001", "ORIGINAL");
    auto dataset2 = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5",
                                         "PAT002", "IGNORED");

    REQUIRE(storage.store(dataset1).is_ok());
    REQUIRE(storage.store(dataset2).is_ok());  // Should succeed silently

    auto retrieved = storage.retrieve("1.2.3.4.5");
    REQUIRE(retrieved.is_ok());
    CHECK(retrieved.value().get_string(tags::patient_name) == "ORIGINAL");
}

// ============================================================================
// Naming Scheme Tests
// ============================================================================

TEST_CASE("file_storage: naming scheme - uid_hierarchical",
          "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();
    config.naming = naming_scheme::uid_hierarchical;

    file_storage storage{config};

    auto dataset = create_test_dataset("1.2.3.study", "1.2.3.series",
                                        "1.2.3.instance");
    REQUIRE(storage.store(dataset).is_ok());

    auto file_path = storage.get_file_path("1.2.3.instance");
    CHECK(file_path.string().find("1.2.3.study") != std::string::npos);
    CHECK(file_path.string().find("1.2.3.series") != std::string::npos);
}

TEST_CASE("file_storage: naming scheme - flat", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();
    config.naming = naming_scheme::flat;

    file_storage storage{config};

    auto dataset = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5");
    REQUIRE(storage.store(dataset).is_ok());

    auto file_path = storage.get_file_path("1.2.3.4.5");
    CHECK(file_path.parent_path() == temp_dir.path());
}

// ============================================================================
// Find Tests
// ============================================================================

TEST_CASE("file_storage: find", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    auto ds1 = create_test_dataset("1.2.3.1", "1.2.3.1.1", "1.2.3.1.1.1",
                                    "PAT001", "SMITH^JOHN");
    auto ds2 = create_test_dataset("1.2.3.2", "1.2.3.2.1", "1.2.3.2.1.1",
                                    "PAT001", "SMITH^JANE");
    auto ds3 = create_test_dataset("1.2.3.3", "1.2.3.3.1", "1.2.3.3.1.1",
                                    "PAT002", "DOE^JOHN");

    REQUIRE(storage.store(ds1).is_ok());
    REQUIRE(storage.store(ds2).is_ok());
    REQUIRE(storage.store(ds3).is_ok());

    SECTION("find all") {
        dicom_dataset empty_query;
        auto result = storage.find(empty_query);

        REQUIRE(result.is_ok());
        CHECK(result.value().size() == 3);
    }

    SECTION("find by patient ID") {
        dicom_dataset query;
        query.set_string(tags::patient_id, vr_type::LO, "PAT001");

        auto result = storage.find(query);

        REQUIRE(result.is_ok());
        CHECK(result.value().size() == 2);
    }

    SECTION("find with wildcard") {
        dicom_dataset query;
        query.set_string(tags::patient_name, vr_type::PN, "SMITH*");

        auto result = storage.find(query);

        REQUIRE(result.is_ok());
        CHECK(result.value().size() == 2);
    }
}

// ============================================================================
// Statistics Tests
// ============================================================================

TEST_CASE("file_storage: get_statistics", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    auto stats = storage.get_statistics();
    CHECK(stats.total_instances == 0);

    auto ds1 = create_test_dataset("1.2.3.1", "1.2.3.1.1", "1.2.3.1.1.1",
                                    "PAT001");
    auto ds2 = create_test_dataset("1.2.3.1", "1.2.3.1.2", "1.2.3.1.2.1",
                                    "PAT001");
    auto ds3 = create_test_dataset("1.2.3.2", "1.2.3.2.1", "1.2.3.2.1.1",
                                    "PAT002");

    REQUIRE(storage.store(ds1).is_ok());
    REQUIRE(storage.store(ds2).is_ok());
    REQUIRE(storage.store(ds3).is_ok());

    stats = storage.get_statistics();
    CHECK(stats.total_instances == 3);
    CHECK(stats.studies_count == 2);
    CHECK(stats.series_count == 3);
    CHECK(stats.patients_count == 2);
    CHECK(stats.total_bytes > 0);
}

// ============================================================================
// Integrity Verification Tests
// ============================================================================

TEST_CASE("file_storage: verify_integrity", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    auto dataset = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5");
    REQUIRE(storage.store(dataset).is_ok());

    auto result = storage.verify_integrity();
    CHECK(result.is_ok());
}

// ============================================================================
// File Path Tests
// ============================================================================

TEST_CASE("file_storage: get_file_path", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    // Non-existent returns empty path
    auto path = storage.get_file_path("nonexistent");
    CHECK(path.empty());

    // After store, returns actual path
    auto dataset = create_test_dataset("1.2.3", "1.2.3.4", "1.2.3.4.5");
    REQUIRE(storage.store(dataset).is_ok());

    path = storage.get_file_path("1.2.3.4.5");
    CHECK(!path.empty());
    CHECK(std::filesystem::exists(path));
}

// ============================================================================
// Root Path Tests
// ============================================================================

TEST_CASE("file_storage: root_path accessor", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    CHECK(storage.root_path() == temp_dir.path());
}

// ============================================================================
// Rebuild Index Tests
// ============================================================================

TEST_CASE("file_storage: rebuild_index", "[storage][file_storage]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    // First, store some data
    {
        file_storage storage1{config};

        auto ds1 = create_test_dataset("1.2.3.1", "1.2.3.1.1", "1.2.3.1.1.1");
        auto ds2 = create_test_dataset("1.2.3.2", "1.2.3.2.1", "1.2.3.2.1.1");

        REQUIRE(storage1.store(ds1).is_ok());
        REQUIRE(storage1.store(ds2).is_ok());
    }

    // Create new storage instance (should rebuild index from files)
    file_storage storage2{config};

    CHECK(storage2.exists("1.2.3.1.1.1"));
    CHECK(storage2.exists("1.2.3.2.1.1"));

    auto stats = storage2.get_statistics();
    CHECK(stats.total_instances == 2);
}

// ============================================================================
// Thread Safety Tests
// ============================================================================

TEST_CASE("file_storage: concurrent store from multiple threads",
          "[storage][file_storage][threading]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    constexpr int num_threads = 8;
    constexpr int stores_per_thread = 10;

    auto sop_uid_for = [](int thread_index, int i) {
        return "1.2.5." + std::to_string(thread_index) + ".1." +
               std::to_string(i);
    };

    std::atomic<int> failed_stores{0};
    std::vector<std::thread> threads;
    threads.reserve(num_threads);

    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t]() {
            auto study_uid = "1.2.5." + std::to_string(t);
            for (int i = 0; i < stores_per_thread; ++i) {
                auto ds = create_test_dataset(study_uid, study_uid + ".1",
                                              sop_uid_for(t, i));
                if (storage.store(ds).is_err()) {
                    ++failed_stores;
                }
            }
        });
    }

    for (auto& thread : threads) {
        thread.join();
    }

    CHECK(failed_stores == 0);

    for (int t = 0; t < num_threads; ++t) {
        for (int i = 0; i < stores_per_thread; ++i) {
            auto path = storage.get_file_path(sop_uid_for(t, i));
            CHECK(std::filesystem::exists(path));
        }
    }

    CHECK(storage.get_statistics().total_instances ==
          num_threads * stores_per_thread);

    // Every temporary file was renamed into place
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(temp_dir.path())) {
        CHECK(entry.path().filename().string().find(".tmp.") ==
              std::string::npos);
    }
}

// ============================================================================
// Batch Operation Tests (inherited from storage_interface)
// ============================================================================

TEST_CASE("file_storage: store_batch", "[storage][file_storage][batch]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    std::vector<dicom_dataset> datasets;
    datasets.push_back(
        create_test_dataset("1.2.3.1", "1.2.3.1.1", "1.2.3.1.1.1"));
    datasets.push_back(
        create_test_dataset("1.2.3.2", "1.2.3.2.1", "1.2.3.2.1.1"));
    datasets.push_back(
        create_test_dataset("1.2.3.3", "1.2.3.3.1", "1.2.3.3.1.1"));

    auto result = storage.store_batch(datasets);

    REQUIRE(result.is_ok());
    CHECK(storage.exists("1.2.3.1.1.1"));
    CHECK(storage.exists("1.2.3.2.1.1"));
    CHECK(storage.exists("1.2.3.3.1.1"));
}

TEST_CASE("file_storage: retrieve_batch", "[storage][file_storage][batch]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();

    file_storage storage{config};

    REQUIRE(storage
                .store(create_test_dataset("1.2.3.1", "1.2.3.1.1",
                                            "1.2.3.1.1.1"))
                .is_ok());
    REQUIRE(storage
                .store(create_test_dataset("1.2.3.2", "1.2.3.2.1",
                                            "1.2.3.2.1.1"))
                .is_ok());

    SECTION("retrieve existing instances") {
        std::vector<std::string> uids{"1.2.3.1.1.1", "1.2.3.2.1.1"};
        auto result = storage.retrieve_batch(uids);

        REQUIRE(result.is_ok());
        CHECK(result.value().size() == 2);
    }

    SECTION("retrieve with some missing") {
        std::vector<std::string> uids{"1.2.3.1.1.1", "nonexistent",
                                       "1.2.3.2.1.1"};
        auto result = storage.retrieve_batch(uids);

        REQUIRE(result.is_ok());
        CHECK(result.value().size() == 2);
    }
}

TEST_CASE("file_storage: transfer syntax and encapsulation survive persistence",
          "[storage][file_storage][encapsulated]") {
    temp_directory temp_dir;
    file_storage_config config;
    config.root_path = temp_dir.path();
    file_storage storage{config};
    storage_syntax_test::check_representation(storage,
        create_test_dataset("1.2.3.1292", "1.2.3.1292.1", "1.2.3.1292.1.1"));
}

TEST_CASE("file_storage: bounded LRU cache caps memory while preserving access",
          "[storage][file_storage][lru]") {
    temp_directory temp_dir;

    file_storage_config config;
    config.root_path = temp_dir.path();
    config.max_index_entries = 3;

    {
        file_storage storage{config};
        CHECK(storage.max_index_entries() == 3);

        for (int i = 0; i < 12; ++i) {
            const auto study_uid = "1.2.840.1326." + std::to_string(i);
            const auto series_uid = study_uid + ".1";
            const auto sop_uid = series_uid + ".1";
            auto ds = create_test_dataset(study_uid, series_uid, sop_uid,
                                          "PAT" + std::to_string(i),
                                          "PATIENT^" + std::to_string(i));
            REQUIRE(storage.store(ds).is_ok());
            CHECK(storage.index_cache_size() <= 3);
        }

        CHECK(storage.index_cache_size() == 3);

        // Evicted entries remain accessible on demand and re-enter the bounded cache.
        for (int i = 0; i < 12; ++i) {
            const auto sop_uid =
                "1.2.840.1326." + std::to_string(i) + ".1.1";
            CHECK(storage.exists(sop_uid));
            auto path = storage.get_file_path(sop_uid);
            CHECK(std::filesystem::exists(path));
            auto retrieved = storage.retrieve(sop_uid);
            REQUIRE(retrieved.is_ok());
            CHECK(retrieved.value().get_string(tags::patient_id) ==
                  "PAT" + std::to_string(i));
            CHECK(storage.index_cache_size() <= 3);
        }

        auto stats = storage.get_statistics();
        CHECK(stats.total_instances == 12);
        CHECK(stats.studies_count == 12);

        auto found = storage.find(dicom_dataset{});
        REQUIRE(found.is_ok());
        CHECK(found.value().size() == 12);

        CHECK(storage.verify_integrity().is_ok());

        // Remove an evicted entry (0 was displaced by 9, 10, 11 above).
        REQUIRE(storage.remove("1.2.840.1326.0.1.1").is_ok());
        CHECK_FALSE(storage.exists("1.2.840.1326.0.1.1"));
        CHECK(storage.get_statistics().total_instances == 11);
    }

    // Reopening an existing archive does not eagerly populate index_ into memory.
    file_storage reopened{config};
    CHECK(reopened.index_cache_size() == 0);
    CHECK(reopened.exists("1.2.840.1326.1.1.1"));
    CHECK(reopened.get_statistics().total_instances == 11);
    REQUIRE(reopened.rebuild_index().is_ok());
    CHECK(reopened.index_cache_size() == 3);
}

TEST_CASE("file_storage: pure on-demand mode keeps index cache empty",
          "[storage][file_storage][ondemand]") {
    for (auto scheme : {naming_scheme::uid_hierarchical,
                        naming_scheme::date_hierarchical,
                        naming_scheme::flat}) {
        temp_directory temp_dir;
        file_storage_config config;
        config.root_path = temp_dir.path();
        config.naming = scheme;
        config.max_index_entries = 0;

        file_storage storage{config};
        CHECK(storage.max_index_entries() == 0);

        for (int i = 0; i < 4; ++i) {
            const auto study_uid = "1.2.840.13260." + std::to_string(i);
            const auto series_uid = study_uid + ".1";
            const auto sop_uid = series_uid + ".1";
            auto ds = create_test_dataset(study_uid, series_uid, sop_uid);
            ds.set_string(tags::study_date, vr_type::DA, "20260501");
            REQUIRE(storage.store(ds).is_ok());
            CHECK(storage.index_cache_size() == 0);
        }

        CHECK(storage.exists("1.2.840.13260.0.1.1"));
        CHECK(storage.retrieve("1.2.840.13260.0.1.1").is_ok());
        CHECK(storage.index_cache_size() == 0);
        CHECK(storage.get_statistics().total_instances == 4);
        CHECK(storage.verify_integrity().is_ok());
        REQUIRE(storage.rebuild_index().is_ok());
        CHECK(storage.index_cache_size() == 0);
        REQUIRE(storage.remove("1.2.840.13260.0.1.1").is_ok());
        CHECK_FALSE(storage.exists("1.2.840.13260.0.1.1"));
    }
}

TEST_CASE("file_storage: external path_resolver resolves cache misses and duplicates",
          "[storage][file_storage][resolver]") {
    temp_directory temp_dir;

    std::unordered_map<std::string, std::filesystem::path> external_index;
    std::atomic<int> resolver_hits{0};

    file_storage_config config;
    config.root_path = temp_dir.path();
    config.max_index_entries = 2;
    config.duplicate = duplicate_policy::reject;
    file_storage storage{config};

    for (int i = 0; i < 5; ++i) {
        const auto study_uid = "1.2.840.13261." + std::to_string(i);
        const auto series_uid = study_uid + ".1";
        const auto sop_uid = series_uid + ".1";
        auto ds = create_test_dataset(study_uid, series_uid, sop_uid);
        REQUIRE(storage.store(ds).is_ok());
        external_index[sop_uid] = storage.expected_file_path(ds);
    }

    storage.set_path_resolver(
        [&](std::string_view sop_uid) -> std::optional<std::filesystem::path> {
            resolver_hits.fetch_add(1);
            auto it = external_index.find(std::string{sop_uid});
            if (it == external_index.end()) {
                return std::nullopt;
            }
            return it->second;
        });

    // Entry 0 was evicted; resolver should satisfy exists/get_file_path/duplicate check.
    CHECK(storage.exists("1.2.840.13261.0.1.1"));
    CHECK(resolver_hits.load() >= 1);

    // Duplicate offered under a different study UID is caught via path_resolver.
    auto dup_other_study = create_test_dataset(
        "1.2.840.99999", "1.2.840.99999.1", "1.2.840.13261.0.1.1");
    auto dup_result = storage.store(dup_other_study);
    CHECK(dup_result.is_err());
}

TEST_CASE("file_storage: distinguishes write failures from encoding errors",
          "[storage][file_storage][errors]") {
    temp_directory temp_dir;
    file_storage_config config;
    config.root_path = temp_dir.path();
    file_storage storage{config};

    auto valid = create_test_dataset("1.2.3.404", "1.2.3.404.1", "1.2.3.404.1.1");
    CHECK_FALSE(storage.expected_file_path(valid).empty());
    CHECK(storage.expected_file_path(create_test_dataset("..", "1.2.3", "1.2.3.4")).empty());

    // Place a regular file where the study directory must be created so create_directories fails.
    {
        std::ofstream blocker(temp_dir.path() / "1.2.3.404");
        blocker << "not a directory";
    }
    auto write_fail = storage.store(valid);
    REQUIRE(write_fail.is_err());
    CHECK(write_fail.error().code == kcenon::pacs::error_codes::file_write_error);

    // Invalid encapsulated pixel data returns an encoding/sequence error, not file_write_error.
    auto bad_pixel = create_test_dataset("1.2.3.405", "1.2.3.405.1", "1.2.3.405.1.1");
    bad_pixel.insert(dicom_element(tags::pixel_data, vr_type::OW, std::vector<uint8_t>{0x01, 0x02}));
    auto encode_fail = storage.store(bad_pixel, transfer_syntax::jpeg_lossless);
    REQUIRE(encode_fail.is_err());
    CHECK(encode_fail.error().code != kcenon::pacs::error_codes::file_write_error);
}
