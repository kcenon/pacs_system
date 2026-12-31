/**
 * @file routing_manager_test.cpp
 * @brief Unit tests for Routing Manager
 *
 * @see Issue #539 - Implement Routing Manager for Auto-Forwarding
 * @see Issue #530 - PACS Client System Support (Parent Epic)
 */

#include <kcenon/pacs/client/job_manager.h>
#include <kcenon/pacs/client/remote_node_manager.h>
#include <kcenon/pacs/client/routing_manager.h>
#include <kcenon/pacs/client/routing_types.h>
#include <kcenon/pacs/core/dicom_dataset.h>
#include <kcenon/pacs/core/dicom_tag_constants.h>
#include <kcenon/pacs/encoding/vr_type.h>
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/storage/job_repository.h>
#include <kcenon/pacs/storage/node_repository.h>
#include <kcenon/pacs/storage/routing_repository.h>
#ifdef PACS_WITH_DATABASE_SYSTEM
#include <kcenon/pacs/storage/pacs_database_adapter.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace kcenon::pacs::client;

// =============================================================================
// Routing Types Tests
// =============================================================================

TEST_CASE("routing_field conversion", "[routing_types]") {
    SECTION("to_string conversion") {
        CHECK(std::string_view(to_string(routing_field::modality)) == "modality");
        CHECK(std::string_view(to_string(routing_field::station_ae)) == "station_ae");
        CHECK(std::string_view(to_string(routing_field::institution)) == "institution");
        CHECK(std::string_view(to_string(routing_field::department)) == "department");
        CHECK(std::string_view(to_string(routing_field::referring_physician)) == "referring_physician");
        CHECK(std::string_view(to_string(routing_field::study_description)) == "study_description");
        CHECK(std::string_view(to_string(routing_field::series_description)) == "series_description");
        CHECK(std::string_view(to_string(routing_field::body_part)) == "body_part");
        CHECK(std::string_view(to_string(routing_field::patient_id_pattern)) == "patient_id_pattern");
        CHECK(std::string_view(to_string(routing_field::sop_class_uid)) == "sop_class_uid");
    }

    SECTION("from_string conversion") {
        CHECK(routing_field_from_string("modality") == routing_field::modality);
        CHECK(routing_field_from_string("station_ae") == routing_field::station_ae);
        CHECK(routing_field_from_string("institution") == routing_field::institution);
        CHECK(routing_field_from_string("department") == routing_field::department);
        CHECK(routing_field_from_string("referring_physician") == routing_field::referring_physician);
        CHECK(routing_field_from_string("study_description") == routing_field::study_description);
        CHECK(routing_field_from_string("series_description") == routing_field::series_description);
        CHECK(routing_field_from_string("body_part") == routing_field::body_part);
        CHECK(routing_field_from_string("patient_id_pattern") == routing_field::patient_id_pattern);
        CHECK(routing_field_from_string("sop_class_uid") == routing_field::sop_class_uid);
        CHECK(routing_field_from_string("unknown") == routing_field::modality);  // Default
    }
}

// =============================================================================
// Routing Condition Tests
// =============================================================================

TEST_CASE("routing_condition construction", "[routing_types]") {
    SECTION("default construction") {
        routing_condition cond;
        CHECK(cond.pattern.empty());
        CHECK_FALSE(cond.case_sensitive);
        CHECK_FALSE(cond.negate);
    }

    SECTION("parameterized construction") {
        routing_condition cond{routing_field::modality, "CT", true, false};
        CHECK(cond.match_field == routing_field::modality);
        CHECK(cond.pattern == "CT");
        CHECK(cond.case_sensitive);
        CHECK_FALSE(cond.negate);
    }

    SECTION("negation construction") {
        routing_condition cond{routing_field::modality, "PT", false, true};
        CHECK(cond.negate);
    }
}

// =============================================================================
// Routing Action Tests
// =============================================================================

TEST_CASE("routing_action construction", "[routing_types]") {
    SECTION("default construction") {
        routing_action action;
        CHECK(action.destination_node_id.empty());
        CHECK(action.priority == job_priority::normal);
        CHECK(action.delay.count() == 0);
        CHECK_FALSE(action.delete_after_send);
        CHECK(action.notify_on_failure);
    }

    SECTION("parameterized construction") {
        routing_action action{"archive-1", job_priority::high, std::chrono::minutes{5}};
        CHECK(action.destination_node_id == "archive-1");
        CHECK(action.priority == job_priority::high);
        CHECK(action.delay.count() == 5);
    }
}

// =============================================================================
// Routing Rule Tests
// =============================================================================

TEST_CASE("routing_rule construction", "[routing_types]") {
    SECTION("default values") {
        routing_rule rule;
        CHECK(rule.rule_id.empty());
        CHECK(rule.name.empty());
        CHECK(rule.enabled);
        CHECK(rule.priority == 0);
        CHECK(rule.conditions.empty());
        CHECK(rule.actions.empty());
        CHECK(rule.pk == 0);
    }

    SECTION("is_effective_now") {
        routing_rule rule;
        rule.enabled = true;

        SECTION("enabled without time constraints") {
            CHECK(rule.is_effective_now());
        }

        SECTION("disabled rule") {
            rule.enabled = false;
            CHECK_FALSE(rule.is_effective_now());
        }

        SECTION("with past effective_until") {
            rule.effective_until = std::chrono::system_clock::now() - std::chrono::hours{1};
            CHECK_FALSE(rule.is_effective_now());
        }

        SECTION("with future effective_from") {
            rule.effective_from = std::chrono::system_clock::now() + std::chrono::hours{1};
            CHECK_FALSE(rule.is_effective_now());
        }
    }
}

// =============================================================================
// Routing Manager Config Tests
// =============================================================================

TEST_CASE("routing_manager_config defaults", "[routing_types]") {
    routing_manager_config config;
    CHECK(config.enabled);
    CHECK(config.max_rules == 100);
    CHECK(config.evaluation_timeout == std::chrono::seconds{5});
}

// =============================================================================
// Routing Statistics Tests
// =============================================================================

TEST_CASE("routing_statistics defaults", "[routing_types]") {
    routing_statistics stats;
    CHECK(stats.total_evaluated == 0);
    CHECK(stats.total_matched == 0);
    CHECK(stats.total_forwarded == 0);
    CHECK(stats.total_failed == 0);
}

// =============================================================================
// Routing Test Result Tests
// =============================================================================

TEST_CASE("routing_test_result defaults", "[routing_types]") {
    routing_test_result result;
    CHECK_FALSE(result.matched);
    CHECK(result.matched_rule_id.empty());
    CHECK(result.actions.empty());
}

// =============================================================================
// Complete Rule Configuration Tests
// =============================================================================

TEST_CASE("complete rule configuration", "[routing_types]") {
    routing_rule rule;
    rule.rule_id = "ct-to-archive";
    rule.name = "Forward CT to Archive";
    rule.description = "Route all CT images to archive server";
    rule.enabled = true;
    rule.priority = 10;

    // Add condition: modality must be CT
    rule.conditions.push_back({routing_field::modality, "CT"});

    // Add action: forward to archive server
    routing_action action;
    action.destination_node_id = "archive-server-1";
    action.priority = job_priority::normal;
    rule.actions.push_back(action);

    CHECK(rule.rule_id == "ct-to-archive");
    CHECK(rule.conditions.size() == 1);
    CHECK(rule.conditions[0].match_field == routing_field::modality);
    CHECK(rule.conditions[0].pattern == "CT");
    CHECK(rule.actions.size() == 1);
    CHECK(rule.actions[0].destination_node_id == "archive-server-1");
}

TEST_CASE("multiple conditions rule", "[routing_types]") {
    routing_rule rule;
    rule.rule_id = "mr-brain-to-neuro";
    rule.name = "Forward MR Brain to Neuro PACS";
    rule.priority = 20;

    // Multiple conditions: modality=MR AND body_part=BRAIN
    rule.conditions.push_back({routing_field::modality, "MR"});
    rule.conditions.push_back({routing_field::body_part, "BRAIN", false, false});

    // Action with delay
    rule.actions.push_back({"neuro-pacs", job_priority::high, std::chrono::minutes{2}});

    CHECK(rule.conditions.size() == 2);
    CHECK(rule.conditions[0].match_field == routing_field::modality);
    CHECK(rule.conditions[1].match_field == routing_field::body_part);
    CHECK(rule.actions[0].delay.count() == 2);
}

TEST_CASE("wildcard pattern conditions", "[routing_types]") {
    routing_rule rule;
    rule.rule_id = "test-wildcard";

    // Wildcard patterns
    SECTION("star wildcard") {
        rule.conditions.push_back({routing_field::institution, "Hospital*"});
        CHECK(rule.conditions[0].pattern == "Hospital*");
    }

    SECTION("question mark wildcard") {
        rule.conditions.push_back({routing_field::patient_id_pattern, "P?????"});
        CHECK(rule.conditions[0].pattern == "P?????");
    }

    SECTION("complex wildcard") {
        rule.conditions.push_back({routing_field::study_description, "*CT*CHEST*"});
        CHECK(rule.conditions[0].pattern == "*CT*CHEST*");
    }
}

TEST_CASE("negation conditions", "[routing_types]") {
    routing_rule rule;
    rule.rule_id = "exclude-pr";
    rule.name = "Forward everything except PR";

    // Exclude Presentation State modality
    routing_condition exclude_pr{routing_field::modality, "PR", false, true};
    rule.conditions.push_back(exclude_pr);

    CHECK(rule.conditions.size() == 1);
    CHECK(rule.conditions[0].negate);
}

TEST_CASE("multiple destinations", "[routing_types]") {
    routing_rule rule;
    rule.rule_id = "multi-dest";
    rule.name = "Forward to multiple destinations";

    // Forward to multiple archives
    rule.actions.push_back({"primary-archive"});
    rule.actions.push_back({"backup-archive", job_priority::low, std::chrono::minutes{30}});
    rule.actions.push_back({"cloud-archive", job_priority::low, std::chrono::minutes{60}});

    CHECK(rule.actions.size() == 3);
    CHECK(rule.actions[0].destination_node_id == "primary-archive");
    CHECK(rule.actions[1].destination_node_id == "backup-archive");
    CHECK(rule.actions[2].destination_node_id == "cloud-archive");
    CHECK(rule.actions[2].delay.count() == 60);
}

TEST_CASE("routing_manager delayed routing scheduler", "[routing_manager][delay]") {
    struct temp_dir_guard {
        std::filesystem::path path;
        explicit temp_dir_guard(const char* prefix) {
            static std::atomic<uint64_t> counter{0};
            path = std::filesystem::temp_directory_path() /
                   (std::string(prefix) + std::to_string(counter.fetch_add(1)));
            std::filesystem::create_directories(path);
        }
        ~temp_dir_guard() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    };

    auto make_ct = [](std::string_view sop_uid) {
        kcenon::pacs::core::dicom_dataset ds;
        ds.set_string(kcenon::pacs::core::tags::sop_class_uid,
                      kcenon::pacs::encoding::vr_type::UI, "1.2.840.10008.5.1.4.1.1.2");
        ds.set_string(kcenon::pacs::core::tags::sop_instance_uid,
                      kcenon::pacs::encoding::vr_type::UI, sop_uid);
        ds.set_string(kcenon::pacs::core::tags::study_instance_uid,
                      kcenon::pacs::encoding::vr_type::UI, "1.2.3.400.1");
        ds.set_string(kcenon::pacs::core::tags::series_instance_uid,
                      kcenon::pacs::encoding::vr_type::UI, "1.2.3.400.1.1");
        ds.set_string(kcenon::pacs::core::tags::modality,
                      kcenon::pacs::encoding::vr_type::CS, "CT");
        return ds;
    };

    SECTION("delayed rule defers job start until due time elapses") {
        temp_dir_guard dir("pacs_delay_due_");
        auto db_res = kcenon::pacs::storage::index_database::open((dir.path / "index.db").string());
        REQUIRE(db_res.is_ok());
        auto& db = db_res.value();

#ifdef PACS_WITH_DATABASE_SYSTEM
        auto handle = db->db_adapter();
#else
        auto handle = db->native_handle();
#endif
        auto node_repo = std::make_shared<kcenon::pacs::storage::node_repository>(handle);
        auto job_repo = std::make_shared<kcenon::pacs::storage::job_repository>(handle);
        auto routing_repo = std::make_shared<kcenon::pacs::storage::routing_repository>(handle);

        node_manager_config node_cfg;
        node_cfg.auto_start_health_check = false;
        auto node_mgr = std::make_shared<remote_node_manager>(node_repo, node_cfg);
        job_manager_config job_cfg;
        job_cfg.worker_count = 1;
        job_cfg.auto_retry_failed = false;
        auto job_mgr = std::make_shared<job_manager>(job_cfg, job_repo, node_mgr);
        job_mgr->start_workers();

        auto routing_mgr = std::make_shared<routing_manager>(routing_repo, job_mgr);
        routing_mgr->set_delay_unit(std::chrono::milliseconds{300});
        routing_mgr->enable();

        routing_rule rule;
        rule.rule_id = "delayed-ct";
        rule.name = "Delayed CT";
        rule.enabled = true;
        rule.conditions.push_back({routing_field::modality, "CT"});
        rule.actions.push_back({"unregistered-dest", job_priority::normal, std::chrono::minutes{2}});
        REQUIRE(routing_mgr->add_rule(rule).is_ok());

        routing_mgr->route(make_ct("1.2.3.400.1.1.1"));

        CHECK(routing_mgr->pending_delayed_count() == 1);
        const auto initial_jobs = job_mgr->list_jobs();
        REQUIRE(initial_jobs.size() == 1);
        const auto job_id = initial_jobs.front().job_id;
        CHECK(initial_jobs.front().status == job_status::pending);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        std::optional<job_record> updated;
        while (std::chrono::steady_clock::now() < deadline) {
            updated = job_mgr->get_job(job_id);
            if (routing_mgr->pending_delayed_count() == 0 && updated &&
                updated->is_finished()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{15});
        }

        CHECK(routing_mgr->pending_delayed_count() == 0);
        REQUIRE(updated.has_value());
        CHECK(updated->status == job_status::failed);

        routing_mgr.reset();
        job_mgr->stop_workers();
    }

    SECTION("cancelling a pending delayed job prevents start when due") {
        temp_dir_guard dir("pacs_delay_cancel_");
        auto db_res = kcenon::pacs::storage::index_database::open((dir.path / "index.db").string());
        REQUIRE(db_res.is_ok());
        auto& db = db_res.value();

#ifdef PACS_WITH_DATABASE_SYSTEM
        auto handle = db->db_adapter();
#else
        auto handle = db->native_handle();
#endif
        auto node_repo = std::make_shared<kcenon::pacs::storage::node_repository>(handle);
        auto job_repo = std::make_shared<kcenon::pacs::storage::job_repository>(handle);
        auto routing_repo = std::make_shared<kcenon::pacs::storage::routing_repository>(handle);

        node_manager_config node_cfg;
        node_cfg.auto_start_health_check = false;
        auto node_mgr = std::make_shared<remote_node_manager>(node_repo, node_cfg);
        job_manager_config job_cfg;
        job_cfg.worker_count = 1;
        job_cfg.auto_retry_failed = false;
        auto job_mgr = std::make_shared<job_manager>(job_cfg, job_repo, node_mgr);
        job_mgr->start_workers();

        auto routing_mgr = std::make_shared<routing_manager>(routing_repo, job_mgr);
        routing_mgr->set_delay_unit(std::chrono::milliseconds{300});
        routing_mgr->enable();

        routing_rule rule;
        rule.rule_id = "cancel-delayed-ct";
        rule.name = "Cancel Delayed CT";
        rule.enabled = true;
        rule.conditions.push_back({routing_field::modality, "CT"});
        rule.actions.push_back({"unregistered-dest", job_priority::normal, std::chrono::minutes{3}});
        REQUIRE(routing_mgr->add_rule(rule).is_ok());

        routing_mgr->route(make_ct("1.2.3.400.1.1.2"));

        const auto initial_jobs = job_mgr->list_jobs();
        REQUIRE(initial_jobs.size() == 1);
        const auto job_id = initial_jobs.front().job_id;
        REQUIRE(job_mgr->cancel_job(job_id).is_ok());

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        while (std::chrono::steady_clock::now() < deadline &&
               routing_mgr->pending_delayed_count() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{15});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});

        CHECK(routing_mgr->pending_delayed_count() == 0);
        const auto after = job_mgr->get_job(job_id);
        REQUIRE(after.has_value());
        CHECK(after->status == job_status::cancelled);

        routing_mgr.reset();
        job_mgr->stop_workers();
    }

    SECTION("destroying routing_manager while delayed work is queued exits cleanly") {
        temp_dir_guard dir("pacs_delay_dtor_");
        auto db_res = kcenon::pacs::storage::index_database::open((dir.path / "index.db").string());
        REQUIRE(db_res.is_ok());
        auto& db = db_res.value();

#ifdef PACS_WITH_DATABASE_SYSTEM
        auto handle = db->db_adapter();
#else
        auto handle = db->native_handle();
#endif
        auto node_repo = std::make_shared<kcenon::pacs::storage::node_repository>(handle);
        auto job_repo = std::make_shared<kcenon::pacs::storage::job_repository>(handle);
        auto routing_repo = std::make_shared<kcenon::pacs::storage::routing_repository>(handle);

        node_manager_config node_cfg;
        node_cfg.auto_start_health_check = false;
        auto node_mgr = std::make_shared<remote_node_manager>(node_repo, node_cfg);
        auto job_mgr = std::make_shared<job_manager>(job_repo, node_mgr);
        auto routing_mgr = std::make_shared<routing_manager>(routing_repo, job_mgr);
        routing_mgr->set_delay_unit(std::chrono::milliseconds{100});
        routing_mgr->enable();

        routing_rule rule;
        rule.rule_id = "dtor-delayed-ct";
        rule.name = "Dtor Delayed CT";
        rule.enabled = true;
        rule.conditions.push_back({routing_field::modality, "CT"});
        rule.actions.push_back({"unregistered-dest", job_priority::normal, std::chrono::minutes{50}});
        REQUIRE(routing_mgr->add_rule(rule).is_ok());

        routing_mgr->route(make_ct("1.2.3.400.1.1.3"));
        REQUIRE(routing_mgr->pending_delayed_count() == 1);

        const auto started = std::chrono::steady_clock::now();
        routing_mgr.reset();
        const auto elapsed = std::chrono::steady_clock::now() - started;
        CHECK(elapsed < std::chrono::seconds{2});
    }
}
