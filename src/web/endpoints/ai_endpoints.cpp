// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file ai_endpoints.cpp
 * @brief AI inference and result management REST API endpoints implementation
 */

// IMPORTANT: Include Crow FIRST before any PACS headers
#include "crow.h"

#include "../rest_app.h"

#ifdef DELETE
#undef DELETE
#endif

#include "kcenon/pacs/ai/ai_result_handler.h"
#include "kcenon/pacs/ai/ai_service_connector.h"
#include "kcenon/pacs/core/dicom_file.h"
#include "kcenon/pacs/core/dicom_tag_constants.h"
#include "kcenon/pacs/storage/index_database.h"
#include "kcenon/pacs/web/endpoints/ai_endpoints.h"
#include "kcenon/pacs/web/endpoints/system_endpoints.h"
#include "kcenon/pacs/web/rest_config.h"
#include "kcenon/pacs/web/rest_types.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace kcenon::pacs::web::endpoints {

namespace {

constexpr std::string_view kSegmentationSopClass = "1.2.840.10008.5.1.4.1.1.66.4";
constexpr std::string_view kGspsSopClass = "1.2.840.10008.5.1.4.1.1.11.1";
constexpr std::string_view kCspsSopClass = "1.2.840.10008.5.1.4.1.1.11.2";
constexpr std::string_view kPcspsSopClass = "1.2.840.10008.5.1.4.1.1.11.3";
constexpr std::string_view kBspsSopClass = "1.2.840.10008.5.1.4.1.1.11.4";

void add_cors_headers(crow::response& res, const rest_server_context& ctx) {
    if (ctx.config && !ctx.config->cors_allowed_origins.empty()) {
        res.add_header("Access-Control-Allow-Origin",
                       ctx.config->cors_allowed_origins);
    }
}

bool is_object(const crow::json::rvalue& json) {
    return json && json.t() == crow::json::type::Object;
}

std::string str_member(const crow::json::rvalue& obj, const std::string& key) {
    if (!is_object(obj) || !obj.has(key) ||
        obj[key].t() != crow::json::type::String) {
        return {};
    }
    return std::string(obj[key].s());
}

std::optional<int64_t> int_member(const crow::json::rvalue& obj, const std::string& key) {
    if (!is_object(obj) || !obj.has(key) ||
        obj[key].t() != crow::json::type::Number) {
        return std::nullopt;
    }
    return obj[key].i();
}

std::vector<std::string> str_array_member(const crow::json::rvalue& obj,
                                          const std::string& key) {
    std::vector<std::string> values;
    if (!is_object(obj) || !obj.has(key) ||
        obj[key].t() != crow::json::type::List) {
        return values;
    }
    for (const auto& item : obj[key]) {
        if (item.t() == crow::json::type::String) {
            values.emplace_back(item.s());
        }
    }
    return values;
}

std::optional<std::vector<uint8_t>> base64_decode(std::string_view input) {
    static const std::array<int, 256> kTable = []() {
        std::array<int, 256> t{};
        t.fill(-1);
        for (int i = 0; i < 26; ++i) {
            t['A' + i] = i;
            t['a' + i] = i + 26;
        }
        for (int i = 0; i < 10; ++i) {
            t['0' + i] = i + 52;
        }
        t['+'] = 62;
        t['/'] = 63;
        return t;
    }();

    std::vector<uint8_t> out;
    uint32_t val = 0;
    int valb = -8;
    for (unsigned char c : input) {
        if (c == '=' || c == ' ' || c == '\r' || c == '\n') {
            continue;
        }
        int d = kTable[c];
        if (d == -1) {
            return std::nullopt;
        }
        val = (val << 6) + static_cast<uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

std::string result_type_label(ai::ai_result_type type) {
    switch (type) {
        case ai::ai_result_type::structured_report: return "SR";
        case ai::ai_result_type::segmentation: return "SEG";
        case ai::ai_result_type::presentation_state: return "PR";
    }
    return "SR";
}

ai::inference_status_code parse_status_code(std::string_view s) {
    if (s == "pending") return ai::inference_status_code::pending;
    if (s == "running") return ai::inference_status_code::running;
    if (s == "completed") return ai::inference_status_code::completed;
    if (s == "failed") return ai::inference_status_code::failed;
    if (s == "cancelled") return ai::inference_status_code::cancelled;
    if (s == "timeout") return ai::inference_status_code::timeout;
    return ai::inference_status_code::pending;
}

std::string format_timestamp(std::chrono::system_clock::time_point tp) {
    if (tp == std::chrono::system_clock::time_point{}) {
        return "";
    }
    auto t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm_val{};
#ifdef _WIN32
    gmtime_s(&tm_val, &t);
#else
    gmtime_r(&t, &tm_val);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_val);
    return buf;
}

std::string inference_status_to_json(const ai::inference_status& st) {
    std::ostringstream oss;
    oss << R"({"job_id":")" << json_escape(st.job_id)
        << R"(","status":")" << ai::to_string(st.status) << '"'
        << R"(,"progress":)" << st.progress
        << R"(,"message":")" << json_escape(st.message) << '"';
    if (st.error_message) {
        oss << R"(,"error_message":")" << json_escape(*st.error_message) << '"';
    }
    oss << R"(,"result_uids":[)";
    for (size_t i = 0; i < st.result_uids.size(); ++i) {
        if (i > 0) oss << ',';
        oss << '"' << json_escape(st.result_uids[i]) << '"';
    }
    oss << "]}";
    return oss.str();
}

std::string source_ref_to_json(const ai::source_reference& ref) {
    std::ostringstream oss;
    oss << R"({"study_instance_uid":")" << json_escape(ref.study_instance_uid) << '"';
    if (ref.series_instance_uid) {
        oss << R"(,"series_instance_uid":")" << json_escape(*ref.series_instance_uid) << '"';
    }
    oss << R"(,"sop_instance_uids":[)";
    for (size_t i = 0; i < ref.sop_instance_uids.size(); ++i) {
        if (i > 0) oss << ',';
        oss << '"' << json_escape(ref.sop_instance_uids[i]) << '"';
    }
    oss << "]}";
    return oss.str();
}

std::string ai_result_to_json(const ai::ai_result_info& info,
                              const std::optional<ai::source_reference>& ref) {
    std::ostringstream oss;
    oss << R"({"sop_instance_uid":")" << json_escape(info.sop_instance_uid)
        << R"(","type":")" << result_type_label(info.type) << '"'
        << R"(,"sop_class_uid":")" << json_escape(info.sop_class_uid) << '"'
        << R"(,"series_instance_uid":")" << json_escape(info.series_instance_uid) << '"'
        << R"(,"source_study_uid":")" << json_escape(info.source_study_uid) << '"'
        << R"(,"algorithm_name":")" << json_escape(info.algorithm_name) << '"'
        << R"(,"algorithm_version":")" << json_escape(info.algorithm_version) << '"'
        << R"(,"received_at":")" << format_timestamp(info.received_at) << '"';
    if (ref) {
        oss << R"(,"source_reference":)" << source_ref_to_json(*ref);
    }
    oss << '}';
    return oss.str();
}

kcenon::pacs::VoidResult ingest_dataset(ai::ai_result_handler& handler,
                                        const core::dicom_dataset& dataset) {
    const auto sop_class = dataset.get_string(core::tags::sop_class_uid);
    if (sop_class == kSegmentationSopClass) {
        return handler.receive_segmentation(dataset);
    }
    if (sop_class == kGspsSopClass || sop_class == kCspsSopClass ||
        sop_class == kPcspsSopClass || sop_class == kBspsSopClass) {
        return handler.receive_presentation_state(dataset);
    }
    return handler.receive_structured_report(dataset);
}

void enrich_source_metadata(const std::shared_ptr<storage::index_database>& db,
                            ai::inference_request& request) {
    if (!db) {
        return;
    }
    auto study = db->find_study(request.study_instance_uid);
    if (study) {
        if (!request.metadata.contains("patient_id") || !request.metadata.contains("patient_name")) {
            if (auto patient = db->find_patient_by_pk(study->patient_pk)) {
                request.metadata.try_emplace("patient_id", patient->patient_id);
                request.metadata.try_emplace("patient_name", patient->patient_name);
            }
        }
    }

    std::string target_series = request.series_instance_uid.value_or("");
    if (target_series.empty()) {
        if (auto series_list = db->list_series(request.study_instance_uid);
            series_list.is_ok() && !series_list.value().empty()) {
            target_series = series_list.value().front().series_uid;
        }
    }
    if (!target_series.empty()) {
        if (auto insts = db->list_instances(target_series);
            insts.is_ok() && !insts.value().empty()) {
            request.metadata.try_emplace("source_sop_class", insts.value().front().sop_class_uid);
            request.metadata.try_emplace("source_sop_instance", insts.value().front().sop_uid);
        }
    }
}

} // namespace

void register_ai_endpoints_impl(rest_app& app,
                                std::shared_ptr<rest_server_context> ctx) {
    // GET /api/v1/ai/status
    CROW_ROUTE(app, "/api/v1/ai/status")
        .methods(crow::HTTPMethod::GET)([ctx](const crow::request& /*req*/) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            const bool conn_init = ai::ai_service_connector::is_initialized();
            const bool conn_healthy = conn_init && ai::ai_service_connector::check_health();
            const bool handler_ok = ctx->ai_result_handler != nullptr;

            std::ostringstream oss;
            oss << R"({"connector_initialized":)" << (conn_init ? "true" : "false")
                << R"(,"connector_healthy":)" << (conn_healthy ? "true" : "false")
                << R"(,"result_handler_available":)" << (handler_ok ? "true" : "false") << '}';
            res.code = 200;
            res.body = oss.str();
            return res;
        });

    // GET /api/v1/ai/models
    CROW_ROUTE(app, "/api/v1/ai/models")
        .methods(crow::HTTPMethod::GET)([ctx](const crow::request& /*req*/) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ai::ai_service_connector::is_initialized()) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE",
                                           "AI service connector not configured");
                return res;
            }

            auto models = ai::ai_service_connector::list_models();
            if (models.is_err()) {
                res.code = 502;
                res.body = make_error_json("UPSTREAM_ERROR", models.error().message);
                return res;
            }

            std::ostringstream oss;
            oss << R"({"models":[)";
            for (size_t i = 0; i < models.value().size(); ++i) {
                const auto& m = models.value()[i];
                if (i > 0) oss << ',';
                oss << R"({"model_id":")" << json_escape(m.model_id)
                    << R"(","name":")" << json_escape(m.name)
                    << R"(","description":")" << json_escape(m.description)
                    << R"(","version":")" << json_escape(m.version) << R"("})";
            }
            oss << R"(],"total":)" << models.value().size() << '}';
            res.code = 200;
            res.body = oss.str();
            return res;
        });

    // POST /api/v1/ai/inference
    CROW_ROUTE(app, "/api/v1/ai/inference")
        .methods(crow::HTTPMethod::POST)([ctx](const crow::request& req) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ai::ai_service_connector::is_initialized()) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE",
                                           "AI service connector not configured");
                return res;
            }

            const auto json = crow::json::load(req.body);
            if (!is_object(json)) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "Invalid JSON body");
                return res;
            }

            ai::inference_request inf_req;
            inf_req.study_instance_uid = str_member(json, "study_instance_uid");
            inf_req.model_id = str_member(json, "model_id");
            if (inf_req.study_instance_uid.empty() || inf_req.model_id.empty()) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST",
                                           "study_instance_uid and model_id are required");
                return res;
            }

            if (auto series = str_member(json, "series_instance_uid"); !series.empty()) {
                inf_req.series_instance_uid = std::move(series);
            }
            if (auto prio = int_member(json, "priority")) {
                inf_req.priority = static_cast<int>(*prio);
            }
            if (auto cb = str_member(json, "callback_url"); !cb.empty()) {
                inf_req.callback_url = std::move(cb);
            } else if (ctx->config && ctx->config->port != 0) {
                const std::string host =
                    (ctx->config->bind_address == "0.0.0.0" || ctx->config->bind_address.empty())
                        ? "127.0.0.1"
                        : ctx->config->bind_address;
                inf_req.callback_url = "http://" + host + ":" +
                                       std::to_string(ctx->config->port) +
                                       "/api/v1/ai/callbacks";
            }

            if (json.has("parameters") && is_object(json["parameters"])) {
                for (const auto& kv : json["parameters"]) {
                    if (kv.t() == crow::json::type::String) {
                        inf_req.parameters[kv.key()] = std::string(kv.s());
                    }
                }
            }
            if (json.has("metadata") && is_object(json["metadata"])) {
                for (const auto& kv : json["metadata"]) {
                    if (kv.t() == crow::json::type::String) {
                        inf_req.metadata[kv.key()] = std::string(kv.s());
                    }
                }
            }
            enrich_source_metadata(ctx->database, inf_req);

            auto submitted = ai::ai_service_connector::request_inference(inf_req);
            if (submitted.is_err()) {
                res.code = (submitted.error().code >= 400 && submitted.error().code < 600)
                               ? submitted.error().code
                               : 502;
                res.body = make_error_json("INFERENCE_FAILED", submitted.error().message);
                return res;
            }

            std::ostringstream oss;
            oss << R"({"job_id":")" << json_escape(submitted.value())
                << R"(","status":"pending")";
            if (inf_req.callback_url) {
                oss << R"(,"callback_url":")" << json_escape(*inf_req.callback_url) << '"';
            }
            oss << '}';
            res.code = 201;
            res.body = oss.str();
            return res;
        });

    // GET /api/v1/ai/inference/<job_id>
    CROW_ROUTE(app, "/api/v1/ai/inference/<string>")
        .methods(crow::HTTPMethod::GET)(
            [ctx](const crow::request& /*req*/, const std::string& job_id) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ai::ai_service_connector::is_initialized()) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE",
                                               "AI service connector not configured");
                    return res;
                }

                auto st = ai::ai_service_connector::check_status(job_id);
                if (st.is_err()) {
                    res.code = st.error().code == 404 ? 404 : 502;
                    res.body = make_error_json("STATUS_FAILED", st.error().message);
                    return res;
                }

                res.code = 200;
                res.body = inference_status_to_json(st.value());
                return res;
            });

    // DELETE /api/v1/ai/inference/<job_id>
    CROW_ROUTE(app, "/api/v1/ai/inference/<string>")
        .methods(crow::HTTPMethod::DELETE)(
            [ctx](const crow::request& /*req*/, const std::string& job_id) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ai::ai_service_connector::is_initialized()) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE",
                                               "AI service connector not configured");
                    return res;
                }

                auto cancelled = ai::ai_service_connector::cancel(job_id);
                if (cancelled.is_err()) {
                    res.code = 502;
                    res.body = make_error_json("CANCEL_FAILED", cancelled.error().message);
                    return res;
                }

                res.code = 200;
                res.body = make_success_json("Inference job cancelled");
                return res;
            });

    // POST /api/v1/ai/callbacks - Webhook receiving async inference completion
    CROW_ROUTE(app, "/api/v1/ai/callbacks")
        .methods(crow::HTTPMethod::POST)([ctx](const crow::request& req) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            const auto json = crow::json::load(req.body);
            if (!is_object(json)) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "Invalid JSON callback body");
                return res;
            }

            ai::inference_status status;
            status.job_id = str_member(json, "job_id");
            if (status.job_id.empty()) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "job_id is required");
                return res;
            }
            status.status = parse_status_code(str_member(json, "status"));
            if (auto prog = int_member(json, "progress")) {
                status.progress = static_cast<int>(*prog);
            } else if (status.status == ai::inference_status_code::completed ||
                       status.status == ai::inference_status_code::failed) {
                status.progress = 100;
            }
            status.message = str_member(json, "message");
            if (auto err = str_member(json, "error_message"); !err.empty()) {
                status.error_message = std::move(err);
            }
            status.completed_at = std::chrono::system_clock::now();
            status.result_uids = str_array_member(json, "result_uids");

            std::vector<std::string> ingested_uids;
            std::vector<std::string> ingest_errors;

            if (status.status == ai::inference_status_code::completed &&
                !status.result_uids.empty()) {
                if (!ctx->ai_result_handler) {
                    ingest_errors.emplace_back("AI result handler not configured");
                } else {
                    for (const auto& uid : status.result_uids) {
                        std::optional<std::vector<uint8_t>> dicom_bytes;

                        if (json.has("results_base64") && is_object(json["results_base64"]) &&
                            json["results_base64"].has(uid) &&
                            json["results_base64"][uid].t() == crow::json::type::String) {
                            const auto encoded =
                                std::string(json["results_base64"][uid].s());
                            dicom_bytes = base64_decode(encoded);
                            if (!dicom_bytes) {
                                ingest_errors.push_back(uid + ": invalid base64 payload");
                                continue;
                            }
                        } else if (ai::ai_service_connector::is_initialized()) {
                            auto fetched = ai::ai_service_connector::fetch_result_bytes(
                                status.job_id, uid);
                            if (fetched.is_err()) {
                                ingest_errors.push_back(uid + ": " + fetched.error().message);
                                continue;
                            }
                            dicom_bytes = std::move(fetched.value());
                        } else {
                            ingest_errors.push_back(
                                uid + ": no inline payload and connector not initialized");
                            continue;
                        }

                        auto parsed = core::dicom_file::from_bytes(*dicom_bytes);
                        if (parsed.is_err()) {
                            ingest_errors.push_back(uid + ": " + parsed.error().message);
                            continue;
                        }

                        auto stored = ingest_dataset(*ctx->ai_result_handler,
                                                     parsed.value().dataset());
                        if (stored.is_err()) {
                            ingest_errors.push_back(uid + ": " + stored.error().message);
                            continue;
                        }
                        ingested_uids.push_back(uid);
                    }
                }
            }

            // Deliver status notification after archive ingestion so waiters observe results
            if (ai::ai_service_connector::is_initialized()) {
                (void)ai::ai_service_connector::handle_completion_callback(status);
            }

            std::ostringstream oss;
            oss << R"({"job_id":")" << json_escape(status.job_id)
                << R"(","status":")" << ai::to_string(status.status) << '"'
                << R"(,"ingested_uids":[)";
            for (size_t i = 0; i < ingested_uids.size(); ++i) {
                if (i > 0) oss << ',';
                oss << '"' << json_escape(ingested_uids[i]) << '"';
            }
            oss << R"(],"errors":[)";
            for (size_t i = 0; i < ingest_errors.size(); ++i) {
                if (i > 0) oss << ',';
                oss << '"' << json_escape(ingest_errors[i]) << '"';
            }
            oss << "]}";

            res.code = (!ingest_errors.empty() && ingested_uids.empty()) ? 422 : 200;
            res.body = oss.str();
            return res;
        });

    // GET /api/v1/ai/results?study_uid=...&type=sr|seg|pr
    CROW_ROUTE(app, "/api/v1/ai/results")
        .methods(crow::HTTPMethod::GET)([ctx](const crow::request& req) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->ai_result_handler) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE",
                                           "AI result handler not configured");
                return res;
            }

            const char* study_param = req.url_params.get("study_uid");
            if (!study_param || std::string_view(study_param).empty()) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "study_uid query parameter is required");
                return res;
            }

            std::optional<ai::ai_result_type> type_filter;
            if (const char* type_param = req.url_params.get("type")) {
                std::string_view tv(type_param);
                if (tv == "sr" || tv == "SR") type_filter = ai::ai_result_type::structured_report;
                else if (tv == "seg" || tv == "SEG") type_filter = ai::ai_result_type::segmentation;
                else if (tv == "pr" || tv == "PR") type_filter = ai::ai_result_type::presentation_state;
            }

            auto found = type_filter
                ? ctx->ai_result_handler->find_ai_results_by_type(study_param, *type_filter)
                : ctx->ai_result_handler->find_ai_results_for_study(study_param);
            if (found.is_err()) {
                res.code = 500;
                res.body = make_error_json("QUERY_FAILED", found.error().message);
                return res;
            }

            std::ostringstream oss;
            oss << R"({"results":[)";
            for (size_t i = 0; i < found.value().size(); ++i) {
                const auto& info = found.value()[i];
                std::optional<ai::source_reference> ref;
                if (auto r = ctx->ai_result_handler->get_source_reference(info.sop_instance_uid);
                    r.is_ok()) {
                    ref = r.value();
                }
                if (i > 0) oss << ',';
                oss << ai_result_to_json(info, ref);
            }
            oss << R"(],"total":)" << found.value().size() << '}';
            res.code = 200;
            res.body = oss.str();
            return res;
        });

    // POST /api/v1/ai/results - Directly ingest an AI-generated DICOM Part 10 object
    CROW_ROUTE(app, "/api/v1/ai/results")
        .methods(crow::HTTPMethod::POST)([ctx](const crow::request& req) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->ai_result_handler) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE",
                                           "AI result handler not configured");
                return res;
            }

            std::vector<uint8_t> bytes(req.body.begin(), req.body.end());
            auto parsed = core::dicom_file::from_bytes(bytes);
            if (parsed.is_err()) {
                res.code = 400;
                res.body = make_error_json("INVALID_DICOM", parsed.error().message);
                return res;
            }

            const auto& ds = parsed.value().dataset();
            const auto uid = ds.get_string(core::tags::sop_instance_uid);
            auto stored = ingest_dataset(*ctx->ai_result_handler, ds);
            if (stored.is_err()) {
                res.code = 422;
                res.body = make_error_json("VALIDATION_FAILED", stored.error().message);
                return res;
            }

            auto info = ctx->ai_result_handler->get_ai_result_info(uid);
            std::optional<ai::source_reference> ref;
            if (auto r = ctx->ai_result_handler->get_source_reference(uid); r.is_ok()) {
                ref = r.value();
            }
            res.code = 201;
            res.body = info ? ai_result_to_json(*info, ref) : R"({"sop_instance_uid":")" + json_escape(uid) + R"("})";
            return res;
        });

    // GET /api/v1/ai/results/<sop_uid>
    CROW_ROUTE(app, "/api/v1/ai/results/<string>")
        .methods(crow::HTTPMethod::GET)(
            [ctx](const crow::request& /*req*/, const std::string& sop_uid) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ctx->ai_result_handler) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE",
                                               "AI result handler not configured");
                    return res;
                }

                auto info = ctx->ai_result_handler->get_ai_result_info(sop_uid);
                if (!info) {
                    res.code = 404;
                    res.body = make_error_json("NOT_FOUND", "AI result not found");
                    return res;
                }

                std::optional<ai::source_reference> ref;
                if (auto r = ctx->ai_result_handler->get_source_reference(sop_uid); r.is_ok()) {
                    ref = r.value();
                }

                std::ostringstream oss;
                oss << R"({"sop_instance_uid":")" << json_escape(info->sop_instance_uid)
                    << R"(","type":")" << result_type_label(info->type) << '"'
                    << R"(,"sop_class_uid":")" << json_escape(info->sop_class_uid) << '"'
                    << R"(,"series_instance_uid":")" << json_escape(info->series_instance_uid) << '"'
                    << R"(,"source_study_uid":")" << json_escape(info->source_study_uid) << '"'
                    << R"(,"algorithm_name":")" << json_escape(info->algorithm_name) << '"'
                    << R"(,"algorithm_version":")" << json_escape(info->algorithm_version) << '"'
                    << R"(,"received_at":")" << format_timestamp(info->received_at) << '"';
                if (ref) {
                    oss << R"(,"source_reference":)" << source_ref_to_json(*ref);
                }

                if (info->type == ai::ai_result_type::structured_report) {
                    auto findings = ctx->ai_result_handler->get_cad_findings(sop_uid);
                    oss << R"(,"cad_findings":[)";
                    if (findings.is_ok()) {
                        for (size_t i = 0; i < findings.value().size(); ++i) {
                            const auto& f = findings.value()[i];
                            if (i > 0) oss << ',';
                            oss << R"({"finding_type":")" << json_escape(f.finding_type)
                                << R"(","location":")" << json_escape(f.location) << '"';
                            if (f.confidence) {
                                oss << R"(,"confidence":)" << *f.confidence;
                            }
                            if (f.measurement) {
                                oss << R"(,"measurement":")" << json_escape(*f.measurement) << '"';
                            }
                            if (f.referenced_sop_instance_uid) {
                                oss << R"(,"referenced_sop_instance_uid":")"
                                    << json_escape(*f.referenced_sop_instance_uid) << '"';
                            }
                            oss << '}';
                        }
                    }
                    oss << ']';
                } else if (info->type == ai::ai_result_type::segmentation) {
                    auto segs = ctx->ai_result_handler->get_segment_info(sop_uid);
                    oss << R"(,"segments":[)";
                    if (segs.is_ok()) {
                        for (size_t i = 0; i < segs.value().size(); ++i) {
                            const auto& s = segs.value()[i];
                            if (i > 0) oss << ',';
                            oss << R"({"segment_number":)" << s.segment_number
                                << R"(,"segment_label":")" << json_escape(s.segment_label)
                                << R"(","algorithm_type":")" << json_escape(s.algorithm_type) << '"';
                            if (s.description) {
                                oss << R"(,"description":")" << json_escape(*s.description) << '"';
                            }
                            oss << '}';
                        }
                    }
                    oss << ']';
                }

                oss << '}';
                res.code = 200;
                res.body = oss.str();
                return res;
            });

    // DELETE /api/v1/ai/results/<sop_uid>
    CROW_ROUTE(app, "/api/v1/ai/results/<string>")
        .methods(crow::HTTPMethod::DELETE)(
            [ctx](const crow::request& /*req*/, const std::string& sop_uid) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ctx->ai_result_handler) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE",
                                               "AI result handler not configured");
                    return res;
                }

                if (!ctx->ai_result_handler->exists(sop_uid)) {
                    res.code = 404;
                    res.body = make_error_json("NOT_FOUND", "AI result not found");
                    return res;
                }

                auto removed = ctx->ai_result_handler->remove(sop_uid);
                if (removed.is_err()) {
                    res.code = 500;
                    res.body = make_error_json("DELETE_FAILED", removed.error().message);
                    return res;
                }

                res.code = 200;
                res.body = make_success_json("AI result removed");
                return res;
            });
}

} // namespace kcenon::pacs::web::endpoints
