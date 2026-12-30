// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file phi_protected_web_server.cpp
 * @brief Standalone synthetic test server for PHI W06/W12 real-browser verification
 *
 * Hosts a real C++ `rest_server` backed by `index_database` (synthetic W03
 * fixture `TEST-001`..`TEST-003`) and `release_approval_store` (FULL sync),
 * supporting `--profile baseline_b|candidate_c|legacy_v1` and a line-oriented
 * stdin/stdout control channel for deterministic browser session-isolation tests
 * (revocation, permission removal, approval fault injection, request barriers,
 * and emergency stop) without modifying production `pacs_server` defaults.
 *
 * @see kcenon/pacs_system#1392 (PHI W06)
 * @see kcenon/pacs_system#1398 (PHI W12)
 */

#include <iostream>
#include <string>

#ifndef PACS_WITH_DIGITAL_SIGNATURES
int main() {
    std::cerr << "phi_protected_web_server requires OpenSSL digital signatures\n";
    return 0;
}
#else

#include "protected_patient_test_harness.h"

#include <kcenon/pacs/network/server_config.h>
#include <kcenon/pacs/network/v2/dicom_server_v2.h>
#include <kcenon/pacs/services/storage_scp.h>
#include <kcenon/pacs/services/verification_scp.h>
#include <kcenon/pacs/storage/file_storage.h>
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/storage/instance_archive.h>
#include <kcenon/pacs/storage/release_approval_store.h>
#include <kcenon/pacs/web/auth/jwks_provider.h>
#include <kcenon/pacs/web/auth/oauth2_middleware.h>
#include <kcenon/pacs/web/protected_patient_read.h>
#include <kcenon/pacs/web/rest_config.h>
#include <kcenon/pacs/web/rest_server.h>

#ifdef PACS_WITH_MONITORING
#include <kcenon/pacs/monitoring/health_checker.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <variant>

namespace {

using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::web;
using namespace kcenon::pacs::web::auth;
using namespace kcenon::pacs::web::test_support;

auto find_json_value_start(std::string_view line, std::string_view key)
    -> std::size_t {
    const std::string needle = "\"" + std::string(key) + "\"";
    auto pos = line.find(needle);
    if (pos == std::string_view::npos) {
        return std::string_view::npos;
    }
    pos += needle.size();
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
        ++pos;
    }
    if (pos >= line.size() || line[pos] != ':') {
        return std::string_view::npos;
    }
    ++pos;
    while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
        ++pos;
    }
    return pos;
}

auto extract_json_str(std::string_view line, std::string_view key)
    -> std::string {
    const auto pos = find_json_value_start(line, key);
    if (pos == std::string_view::npos || pos >= line.size() ||
        line[pos] != '"') {
        return {};
    }
    const auto start = pos + 1u;
    const auto end = line.find('"', start);
    if (end == std::string_view::npos) {
        return {};
    }
    return std::string(line.substr(start, end - start));
}

auto extract_json_bool(std::string_view line, std::string_view key) -> bool {
    const auto pos = find_json_value_start(line, key);
    if (pos == std::string_view::npos) {
        return false;
    }
    return line.substr(pos).rfind("true", 0) == 0;
}

auto extract_json_int(std::string_view line, std::string_view key, int fallback)
    -> int {
    const auto pos = find_json_value_start(line, key);
    if (pos == std::string_view::npos) {
        return fallback;
    }
    const auto start = pos;
    std::size_t end = start;
    while (end < line.size() &&
           (line[end] == '-' || (line[end] >= '0' && line[end] <= '9'))) {
        ++end;
    }
    if (end == start) {
        return fallback;
    }
    try {
        return std::stoi(std::string(line.substr(start, end - start)));
    } catch (...) {
        return fallback;
    }
}

struct hold_barrier_state {
    std::mutex mu;
    std::condition_variable held_cv;
    std::condition_variable release_cv;
    std::string target_subject;
    bool hold_active{false};
    int held_count{0};
    bool release_flag{false};

    void arm(std::string subject) {
        std::lock_guard<std::mutex> lk(mu);
        target_subject = std::move(subject);
        hold_active = true;
        held_count = 0;
        release_flag = false;
    }

    auto wait_for_held(int min_count, int timeout_ms) -> int {
        std::unique_lock<std::mutex> lk(mu);
        held_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                         [&] { return held_count >= min_count; });
        return held_count;
    }

    void release_all() {
        {
            std::lock_guard<std::mutex> lk(mu);
            hold_active = false;
            target_subject.clear();
            release_flag = true;
        }
        release_cv.notify_all();
    }

    void on_request(const release_approval_request& req) {
        std::unique_lock<std::mutex> lk(mu);
        if (!hold_active || req.subject != target_subject ||
            req.operation != release_operation_kind::list) {
            return;
        }
        ++held_count;
        held_cv.notify_all();
        release_cv.wait_for(lk, std::chrono::seconds(15),
                            [&] { return release_flag; });
    }
};

}  // namespace

int main(int argc, char* argv[]) {
    std::filesystem::path work_dir;
    std::string profile_name = "baseline_b";
    uint16_t http_port = 0;
    uint16_t dicom_port = 0;
    bool enable_dicom_scp = false;
    bool empty_archive = false;
    std::string cors_origin;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--work-dir" && i + 1 < argc) {
            work_dir = argv[++i];
        } else if (arg == "--profile" && i + 1 < argc) {
            profile_name = argv[++i];
        } else if (arg == "--http-port" && i + 1 < argc) {
            http_port = static_cast<uint16_t>(std::stoi(argv[++i]));
        } else if (arg == "--dicom-port" && i + 1 < argc) {
            dicom_port = static_cast<uint16_t>(std::stoi(argv[++i]));
            enable_dicom_scp = true;
        } else if (arg == "--empty-archive") {
            empty_archive = true;
        } else if (arg == "--cors-origin" && i + 1 < argc) {
            cors_origin = argv[++i];
        } else if (arg == "--help") {
            std::cout << "Usage: phi_protected_web_server --work-dir <dir> "
                         "[--profile baseline_b|candidate_c|legacy_v1] "
                         "[--http-port <port>] [--dicom-port <port>] "
                         "[--empty-archive] [--cors-origin <url>]\n";
            return 0;
        }
    }

    if (work_dir.empty()) {
        std::cerr << "Error: --work-dir is required\n";
        return 2;
    }

    const bool is_legacy_v1 = (profile_name == "legacy_v1");
    const bool is_candidate_c = (profile_name == "candidate_c");
    if (!is_legacy_v1 && !is_candidate_c && profile_name != "baseline_b") {
        std::cerr << "Error: unknown profile: " << profile_name << "\n";
        return 2;
    }

    std::filesystem::create_directories(work_dir);
    const auto private_dir = work_dir / "private";
    std::filesystem::create_directories(private_dir);

    const auto index_db_path = work_dir / "index.db";
    const auto approval_db_path = work_dir / "release_approvals.db";

    auto db_res = index_database::open(index_db_path.string());
    if (db_res.is_err()) {
        std::cerr << "Failed to open index.db: " << db_res.error().message
                  << "\n";
        return 1;
    }
    auto db = std::shared_ptr<index_database>(std::move(db_res.value()));
    w03_fixture_ids ids = empty_archive ? w03_fixture_ids{} : seed_w03_fixture(*db);

    std::shared_ptr<file_storage> files;
    const auto archive_dir = work_dir / "dicom_archive";
    if (empty_archive || enable_dicom_scp) {
        file_storage_config fcfg;
        fcfg.root_path = archive_dir;
        fcfg.create_directories = true;
        files = std::make_shared<file_storage>(fcfg);
    }

    auto faults = std::make_shared<release_store_fault_injector>();
    release_approval_store_config scfg;
    scfg.db_path = approval_db_path;
    scfg.forbidden_shared_db_path = index_db_path;
    scfg.fault_injector = faults;
    auto st_res = release_approval_store::open(scfg);
    if (st_res.is_err()) {
        std::cerr << "Failed to open release_approvals.db: "
                  << st_res.error().message << "\n";
        return 1;
    }
    auto store =
        std::shared_ptr<release_approval_store>(std::move(st_res.value()));
    auto policy = std::make_shared<w03_test_policy>(ids, "synthetic_1");

    ephemeral_rsa_signer signer;
    oauth2_config ocfg;
    ocfg.enabled = true;
    ocfg.issuer = "https://issuer.example.test";
    ocfg.audience = "pacs";
    ocfg.allow_unknown_users = true;
    ocfg.clock_skew_seconds = 60;
    auto jwks = std::make_shared<jwks_provider>();
    if (!jwks->load_from_json(signer.jwks_json())) {
        std::cerr << "Failed to load ephemeral JWKS\n";
        return 1;
    }
    auto oauth = std::make_shared<oauth2_middleware>(ocfg);
    oauth->set_jwks_provider(jwks);

    if (http_port == 0) {
        http_port = reserve_port();
    }

    rest_server_config rcfg;
    rcfg.bind_address = "127.0.0.1";
    rcfg.port = http_port;
    rcfg.concurrency = 4;
    rcfg.enable_rest_api = true;
    rcfg.enable_cors = true;
    rcfg.cors_allowed_origins = cors_origin;
    if (!is_legacy_v1) {
        rcfg.protected_patient_read = make_pilot_protected_config();
        rcfg.protected_patient_read.implementation_profile =
            is_candidate_c
                ? protected_read_implementation_profile::candidate_c
                : protected_read_implementation_profile::baseline_b;
    }

    auto barrier = std::make_shared<hold_barrier_state>();

    auto server = std::make_unique<rest_server>(rcfg);
    server->set_database(db);
    if (files) {
        server->set_file_storage(files);
    }
    server->set_oauth2_middleware(oauth);
    if (!is_legacy_v1) {
        server->set_patient_disclosure_policy(policy);
        server->set_release_approval_store(store);
        server->set_protected_approval_barrier(
            [barrier](const release_approval_request& req) {
                barrier->on_request(req);
            });
    }
#ifdef PACS_WITH_MONITORING
    auto health = std::make_shared<kcenon::pacs::monitoring::health_checker>();
    health->set_database(db.get());
    server->set_health_checker(health);
#endif

    std::unique_ptr<kcenon::pacs::network::v2::dicom_server_v2> dicom_server;
    if (enable_dicom_scp) {
        if (dicom_port == 0) {
            dicom_port = reserve_port();
        }
        kcenon::pacs::network::server_config dcfg;
        dcfg.ae_title = "PACS_W15";
        dcfg.port = dicom_port;
        dcfg.max_associations = 16;
        dcfg.idle_timeout = std::chrono::seconds{60};
        dicom_server = std::make_unique<kcenon::pacs::network::v2::dicom_server_v2>(dcfg);
        dicom_server->register_service(std::make_shared<kcenon::pacs::services::verification_scp>());
        auto scp = std::make_shared<kcenon::pacs::services::storage_scp>();
        scp->set_context_handler(
            [files, db](const kcenon::pacs::services::storage_context& context) {
                const auto archived = archive_instance(
                    *files, *db, context.dataset, context.transfer_syntax);
                switch (archived.status) {
                    case archive_status::stored:
                    case archive_status::duplicate_ignored:
                        return kcenon::pacs::services::storage_status::success;
                    case archive_status::duplicate_refused:
                        return kcenon::pacs::services::storage_status::duplicate_sop_instance;
                    case archive_status::rejected:
                        return kcenon::pacs::services::storage_status::data_set_does_not_match_sop_class;
                    case archive_status::failed:
                        break;
                }
                return kcenon::pacs::services::storage_status::storage_error;
            });
        dicom_server->register_service(scp);
        auto dstart = dicom_server->start();
        if (dstart.is_err()) {
            std::cerr << "Failed to start dicom_server_v2 on port "
                      << dicom_port << ": " << dstart.error().message << "\n";
            return 1;
        }
    }

    server->start_async();
    if (!server->is_running()) {
        std::cerr << "Failed to start rest_server on port " << http_port
                  << "\n";
        return 1;
    }

    const int64_t now = current_epoch_s();
    const auto tokens_path = private_dir / "tokens.json";
    {
        std::ofstream tf(tokens_path);
        tf << "{\n"
           << "  \"u1\": \""
           << signer.make_token("U1", "sess-u1", now + 3600) << "\",\n"
           << "  \"u1_revoke\": \""
           << signer.make_token("U1", "sess-u1-revoke", now + 3600) << "\",\n"
           << "  \"u1_delayed_401\": \""
           << signer.make_token("U1", "sess-u1-delayed-401", now + 3600)
           << "\",\n"
           << "  \"u2\": \""
           << signer.make_token("U2", "sess-u2", now + 3600) << "\",\n"
           << "  \"u0\": \""
           << signer.make_token("U0", "sess-u0", now + 3600) << "\",\n"
           << "  \"ud\": \""
           << signer.make_token("UD", "sess-ud", now + 3600) << "\",\n"
           << "  \"ua\": \""
           << signer.make_token("UA", "sess-ua", now + 3600, "pacs.admin")
           << "\",\n"
           << "  \"expired\": \""
           << signer.make_token("U1", "sess-expired", now - 3600) << "\",\n"
           << "  \"no_exp\": \""
           << signer.make_token("U1", "sess-noexp", now + 3600, "pacs.read",
                                "test_read", "test_client", "org-pilot",
                                "synthetic_1", false)
           << "\",\n"
           << "  \"no_scope\": \""
           << signer.make_token("U1", "sess-noscope", now + 3600, "profile")
           << "\",\n"
           << "  \"wrong_purpose\": \""
           << signer.make_token("U1", "sess-badpurpose", now + 3600,
                                "pacs.read", "export")
           << "\",\n"
           << "  \"wrong_recipient\": \""
           << signer.make_token("U1", "sess-badrecipient", now + 3600,
                                "pacs.read", "test_read", "unapproved_client")
           << "\",\n"
           << "  \"ingest\": \""
           << signer.make_token("INGEST", "sess-ingest", now + 3600,
                                "dicomweb.write pacs.write")
           << "\"\n"
           << "}\n";
    }

    const auto info_path = work_dir / "server-info.json";
    {
        std::ofstream inf(info_path);
        inf << "{\n"
            << "  \"http_port\": " << http_port << ",\n"
            << "  \"dicom_port\": " << dicom_port << ",\n"
            << "  \"profile\": \"" << profile_name << "\",\n"
            << "  \"archive_dir\": \"" << archive_dir.generic_string() << "\",\n"
            << "  \"index_db_path\": \"" << index_db_path.generic_string()
            << "\",\n"
            << "  \"approval_db_path\": \""
            << approval_db_path.generic_string() << "\",\n"
            << "  \"tokens_path\": \"" << tokens_path.generic_string()
            << "\",\n"
            << "  \"pks\": {\"p1\": " << ids.p1 << ", \"p2\": " << ids.p2
            << ", \"p3\": " << ids.p3 << "}\n"
            << "}\n";
    }

    // Emit readiness handshake on stdout for the parent test harness
    std::cout << "{\"ready\":true,\"http_port\":" << http_port
              << ",\"dicom_port\":" << dicom_port
              << ",\"profile\":\"" << profile_name << "\"}" << std::endl;

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) {
            continue;
        }
        const std::string cmd = extract_json_str(line, "cmd");
        if (cmd == "quit") {
            barrier->release_all();
            std::cout << "{\"ok\":true,\"cmd\":\"quit\"}" << std::endl;
            break;
        }
        if (cmd == "revoke_session") {
            const std::string sid = extract_json_str(line, "session_id");
            policy->revoke_session(sid);
            std::cout << "{\"ok\":true,\"cmd\":\"revoke_session\"}"
                      << std::endl;
        } else if (cmd == "remove_patient_permission") {
            const std::string sub = extract_json_str(line, "subject");
            const std::string pkey = extract_json_str(line, "patient_key");
            int64_t pk = ids.p1;
            if (pkey == "p2") {
                pk = ids.p2;
            } else if (pkey == "p3") {
                pk = ids.p3;
            }
            policy->remove_patient_permission(sub, pk);
            std::cout << "{\"ok\":true,\"cmd\":\"remove_patient_permission\"}"
                      << std::endl;
        } else if (cmd == "restore_patient_permissions") {
            const std::string sub = extract_json_str(line, "subject");
            policy->restore_patient_permissions(sub);
            std::cout << "{\"ok\":true,\"cmd\":\"restore_patient_permissions\"}"
                      << std::endl;
        } else if (cmd == "set_policy_unavailable") {
            const bool unavailable = extract_json_bool(line, "unavailable");
            policy->set_unavailable(unavailable);
            std::cout << "{\"ok\":true,\"cmd\":\"set_policy_unavailable\"}"
                      << std::endl;
        } else if (cmd == "arm_approval_fault") {
            const std::string fault = extract_json_str(line, "fault");
            if (fault == "commit_failure") {
                faults->arm(release_store_fault::commit_failure, false);
            } else if (fault == "ack_lost_after_commit" ||
                       fault == "post_commit_ack_loss") {
                faults->arm(release_store_fault::ack_lost_after_commit, true);
            } else if (fault == "storage_full") {
                faults->arm(release_store_fault::storage_full, false);
            } else if (fault == "sync_failure") {
                faults->arm(release_store_fault::sync_failure, false);
            } else {
                faults->clear();
            }
            std::cout << "{\"ok\":true,\"cmd\":\"arm_approval_fault\"}"
                      << std::endl;
        } else if (cmd == "arm_transport_fault") {
            const std::string fault = extract_json_str(line, "fault");
            if (fault.empty() || fault == "none" || fault == "clear") {
                server->clear_protected_transport_fault();
            } else {
                protected_transport_fault tf =
                    protected_transport_fault::none;
                if (fault == "interrupt_before_approval") {
                    tf = protected_transport_fault::interrupt_before_approval;
                } else if (fault ==
                           "interrupt_after_approval_before_first_byte") {
                    tf = protected_transport_fault::
                        interrupt_after_approval_before_first_byte;
                } else if (fault == "serializer_failed_after_approval") {
                    tf = protected_transport_fault::
                        serializer_failed_after_approval;
                } else if (fault == "interrupt_after_first_bytes") {
                    tf = protected_transport_fault::interrupt_after_first_bytes;
                } else if (fault == "connection_lost_before_final_record") {
                    tf = protected_transport_fault::
                        connection_lost_before_final_record;
                } else if (fault == "interrupt_before_outcome_persistence") {
                    tf = protected_transport_fault::
                        interrupt_before_outcome_persistence;
                }
                if (tf == protected_transport_fault::none) {
                    std::cout << "{\"ok\":false,\"error\":\"unknown_transport_fault\"}"
                              << std::endl;
                    continue;
                }
                server->arm_protected_transport_fault(tf, true);
            }
            std::cout << "{\"ok\":true,\"cmd\":\"arm_transport_fault\"}"
                      << std::endl;
        } else if (cmd == "refresh_fixture_ids") {
            const auto p1 = db->find_patient("TEST-001");
            const auto p2 = db->find_patient("TEST-002");
            const auto p3 = db->find_patient("TEST-003");
            const auto s1 = db->find_study("1.2.826.0.1.3680043.8.498.1");
            const auto s2 = db->find_study("1.2.826.0.1.3680043.8.498.2");
            const auto s3 = db->find_study("1.2.826.0.1.3680043.8.498.3");
            const auto s4 = db->find_study("1.2.826.0.1.3680043.8.498.4");
            if (!p1 || !p2 || !p3 || !s1 || !s2 || !s3 || !s4) {
                std::cout << "{\"ok\":false,\"cmd\":\"refresh_fixture_ids\","
                             "\"error\":\"incomplete_fixture\"}"
                          << std::endl;
                continue;
            }
            ids.p1 = p1->pk;
            ids.p2 = p2->pk;
            ids.p3 = p3->pk;
            ids.s1 = s1->pk;
            ids.s2 = s2->pk;
            ids.s3 = s3->pk;
            ids.s4 = s4->pk;
            policy->set_fixture_ids(ids);
            std::cout << "{\"ok\":true,\"cmd\":\"refresh_fixture_ids\","
                         "\"pks\":{\"p1\":" << ids.p1
                      << ",\"p2\":" << ids.p2 << ",\"p3\":" << ids.p3 << "}}"
                      << std::endl;
        } else if (cmd == "issue_ref") {
            const std::string sub = extract_json_str(line, "subject");
            const std::string sid = extract_json_str(line, "session_id");
            const std::string pkey = extract_json_str(line, "patient_key");
            const bool expired = extract_json_bool(line, "expired");
            const int64_t ref_now = current_epoch_s();

            verified_request_verifier verifier(rcfg.protected_patient_read,
                                               policy);
            request_verification_input vin;
            jwt_claims claims;
            claims.sub = sub;
            claims.jti = sid;
            claims.exp = ref_now + 3600;
            claims.org = "org-pilot";
            claims.purpose = "test_read";
            claims.recipient = "test_client";
            claims.policy_revision = "synthetic_1";
            claims.scopes = {"pacs.read"};
            vin.authenticated_claims = claims;
            auto ver = verifier.verify(vin);
            if (!std::holds_alternative<verified_request_bundle>(ver)) {
                std::cout << "{\"ok\":false,\"cmd\":\"issue_ref\","
                             "\"error\":\"verify_failed\"}"
                          << std::endl;
                continue;
            }
            const auto& vctx = std::get<verified_request_bundle>(ver).context;

            int64_t target_pk = ids.p1;
            bool delete_after = false;
            if (pkey == "p2") {
                target_pk = ids.p2;
            } else if (pkey == "p3") {
                target_pk = ids.p3;
            } else if (pkey == "deleted") {
                auto tmp_p = db->upsert_patient("TEST-DEL", "SAMPLE^DEL",
                                                "19990101", "O");
                if (tmp_p.is_err()) {
                    std::cout << "{\"ok\":false,\"cmd\":\"issue_ref\","
                                 "\"error\":\"upsert_deleted_failed\"}"
                              << std::endl;
                    continue;
                }
                target_pk = tmp_p.value();
                delete_after = true;
            }

            const std::string ref_tok = server->issue_protected_patient_ref(
                vctx, target_pk, expired ? (ref_now - 60) : 0);
            if (delete_after) {
                (void)db->delete_patient("TEST-DEL");
            }
            std::cout << "{\"ok\":" << (!ref_tok.empty() ? "true" : "false")
                      << ",\"cmd\":\"issue_ref\",\"patient_ref\":\""
                      << ref_tok << "\"}" << std::endl;
        } else if (cmd == "hold_next_subject_request") {
            const std::string sub = extract_json_str(line, "subject");
            barrier->arm(sub);
            std::cout << "{\"ok\":true,\"cmd\":\"hold_next_subject_request\"}"
                      << std::endl;
        } else if (cmd == "wait_held") {
            const int min_count = extract_json_int(line, "min_count", 1);
            const int timeout_ms = extract_json_int(line, "timeout_ms", 10000);
            const int count = barrier->wait_for_held(min_count, timeout_ms);
            std::cout << "{\"ok\":" << (count >= min_count ? "true" : "false")
                      << ",\"held_count\":" << count << "}" << std::endl;
        } else if (cmd == "release_held") {
            const std::string revoke_sid =
                extract_json_str(line, "revoke_session_id");
            if (!revoke_sid.empty()) {
                policy->revoke_session(revoke_sid);
            }
            barrier->release_all();
            std::cout << "{\"ok\":true,\"cmd\":\"release_held\"}" << std::endl;
        } else if (cmd == "emergency_stop") {
            server->stop_protected_reads();
            std::cout << "{\"ok\":true,\"cmd\":\"emergency_stop\"}"
                      << std::endl;
        } else if (cmd == "approval_count") {
            auto all = store->export_sanitized_summaries();
            const std::size_t n = all.is_ok() ? all.value().size() : 0u;
            std::cout << "{\"ok\":true,\"count\":" << n << "}" << std::endl;
        } else if (cmd == "reset_state") {
            barrier->release_all();
            faults->clear();
            server->clear_protected_transport_fault();
            policy->set_unavailable(false);
            policy->restore_patient_permissions("U1");
            policy->restore_patient_permissions("U2");
            policy->restore_patient_permissions("UA");
            std::cout << "{\"ok\":true,\"cmd\":\"reset_state\"}" << std::endl;
        } else {
            std::cout << "{\"ok\":false,\"error\":\"unknown_cmd\"}"
                      << std::endl;
        }
    }

    barrier->release_all();
    if (dicom_server) {
        dicom_server->stop();
        dicom_server.reset();
    }
    server->stop();
    server.reset();
    store.reset();
    files.reset();
    db.reset();
    return 0;
}
#endif
