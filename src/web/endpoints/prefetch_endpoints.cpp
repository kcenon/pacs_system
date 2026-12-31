// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file prefetch_endpoints.cpp
 * @brief Prefetch management REST API endpoints implementation
 */

// IMPORTANT: Include Crow FIRST before any PACS headers
#include "crow.h"

#include "../rest_app.h"

#ifdef DELETE
#undef DELETE
#endif

#include "kcenon/pacs/client/prefetch_manager.h"
#include "kcenon/pacs/client/prefetch_types.h"
#include "kcenon/pacs/web/endpoints/prefetch_endpoints.h"
#include "kcenon/pacs/web/endpoints/system_endpoints.h"
#include "kcenon/pacs/web/rest_config.h"
#include "kcenon/pacs/web/rest_types.h"

#include <atomic>
#include <chrono>
#include <sstream>
#include <vector>

namespace kcenon::pacs::web::endpoints {

namespace {

void add_cors_headers(crow::response& res, const rest_server_context& ctx) {
    if (ctx.config && !ctx.config->cors_allowed_origins.empty()) {
        res.add_header("Access-Control-Allow-Origin",
                       ctx.config->cors_allowed_origins);
    }
}

std::string generate_rule_id() {
    static std::atomic<uint64_t> counter{1};
    auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return "prefetch-" + std::to_string(now_ms) + "-" + std::to_string(counter.fetch_add(1));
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

bool bool_member(const crow::json::rvalue& obj, const std::string& key, bool def_val) {
    if (!is_object(obj) || !obj.has(key)) {
        return def_val;
    }
    if (obj[key].t() == crow::json::type::True) return true;
    if (obj[key].t() == crow::json::type::False) return false;
    return def_val;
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

std::string rule_to_json(const client::prefetch_rule& rule) {
    std::ostringstream oss;
    oss << R"({"rule_id":")" << json_escape(rule.rule_id)
        << R"(","name":")" << json_escape(rule.name)
        << R"(","enabled":)" << (rule.enabled ? "true" : "false")
        << R"(,"trigger":")" << client::to_string(rule.trigger) << '"'
        << R"(,"modality_filter":")" << json_escape(rule.modality_filter) << '"'
        << R"(,"body_part_filter":")" << json_escape(rule.body_part_filter) << '"'
        << R"(,"station_ae_filter":")" << json_escape(rule.station_ae_filter) << '"'
        << R"(,"prior_lookback_hours":)" << rule.prior_lookback.count()
        << R"(,"max_prior_studies":)" << rule.max_prior_studies
        << R"(,"source_node_ids":[)";
    for (size_t i = 0; i < rule.source_node_ids.size(); ++i) {
        if (i > 0) oss << ',';
        oss << '"' << json_escape(rule.source_node_ids[i]) << '"';
    }
    oss << R"(],"triggered_count":)" << rule.triggered_count
        << R"(,"studies_prefetched":)" << rule.studies_prefetched << '}';
    return oss.str();
}

} // namespace

void register_prefetch_endpoints_impl(rest_app& app,
                                      std::shared_ptr<rest_server_context> ctx) {
    // GET /api/v1/prefetch/rules
    CROW_ROUTE(app, "/api/v1/prefetch/rules")
        .methods(crow::HTTPMethod::GET)([ctx](const crow::request& /*req*/) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->prefetch_manager) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE", "Prefetch manager not configured");
                return res;
            }

            const auto rules = ctx->prefetch_manager->list_rules();
            std::ostringstream oss;
            oss << R"({"rules":[)";
            for (size_t i = 0; i < rules.size(); ++i) {
                if (i > 0) oss << ',';
                oss << rule_to_json(rules[i]);
            }
            oss << R"(],"total":)" << rules.size() << '}';
            res.code = 200;
            res.body = oss.str();
            return res;
        });

    // POST /api/v1/prefetch/rules
    CROW_ROUTE(app, "/api/v1/prefetch/rules")
        .methods(crow::HTTPMethod::POST)([ctx](const crow::request& req) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->prefetch_manager) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE", "Prefetch manager not configured");
                return res;
            }

            const auto json = crow::json::load(req.body);
            if (!is_object(json)) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "Invalid JSON body");
                return res;
            }

            client::prefetch_rule rule;
            rule.rule_id = str_member(json, "rule_id");
            if (rule.rule_id.empty()) {
                rule.rule_id = generate_rule_id();
            }
            rule.name = str_member(json, "name");
            if (rule.name.empty()) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "name is required");
                return res;
            }
            rule.enabled = bool_member(json, "enabled", true);
            if (auto trig = str_member(json, "trigger"); !trig.empty()) {
                rule.trigger = client::prefetch_trigger_from_string(trig);
            } else {
                rule.trigger = client::prefetch_trigger::prior_studies;
            }
            rule.modality_filter = str_member(json, "modality_filter");
            rule.body_part_filter = str_member(json, "body_part_filter");
            rule.station_ae_filter = str_member(json, "station_ae_filter");
            rule.source_node_ids = str_array_member(json, "source_node_ids");
            if (rule.source_node_ids.empty()) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "source_node_ids is required");
                return res;
            }
            if (auto max_priors = int_member(json, "max_prior_studies");
                max_priors && *max_priors >= 0) {
                rule.max_prior_studies = static_cast<size_t>(*max_priors);
            }
            if (auto lookback = int_member(json, "prior_lookback_hours");
                lookback && *lookback > 0) {
                rule.prior_lookback = std::chrono::hours(*lookback);
            }

            auto added = ctx->prefetch_manager->add_rule(rule);
            if (added.is_err()) {
                res.code = 400;
                res.body = make_error_json("CREATE_FAILED", added.error().message);
                return res;
            }

            res.code = 201;
            res.body = rule_to_json(rule);
            return res;
        });

    // GET /api/v1/prefetch/rules/<id>
    CROW_ROUTE(app, "/api/v1/prefetch/rules/<string>")
        .methods(crow::HTTPMethod::GET)(
            [ctx](const crow::request& /*req*/, const std::string& rule_id) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ctx->prefetch_manager) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE", "Prefetch manager not configured");
                    return res;
                }

                auto rule = ctx->prefetch_manager->get_rule(rule_id);
                if (!rule) {
                    res.code = 404;
                    res.body = make_error_json("NOT_FOUND", "Prefetch rule not found");
                    return res;
                }

                res.code = 200;
                res.body = rule_to_json(*rule);
                return res;
            });

    // DELETE /api/v1/prefetch/rules/<id>
    CROW_ROUTE(app, "/api/v1/prefetch/rules/<string>")
        .methods(crow::HTTPMethod::DELETE)(
            [ctx](const crow::request& /*req*/, const std::string& rule_id) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ctx->prefetch_manager) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE", "Prefetch manager not configured");
                    return res;
                }

                auto removed = ctx->prefetch_manager->remove_rule(rule_id);
                if (removed.is_err()) {
                    res.code = 404;
                    res.body = make_error_json("NOT_FOUND", removed.error().message);
                    return res;
                }

                res.code = 200;
                res.body = make_success_json("Prefetch rule deleted");
                return res;
            });

    // POST /api/v1/prefetch/priors
    CROW_ROUTE(app, "/api/v1/prefetch/priors")
        .methods(crow::HTTPMethod::POST)([ctx](const crow::request& req) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->prefetch_manager) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE", "Prefetch manager not configured");
                return res;
            }

            const auto json = crow::json::load(req.body);
            const auto patient_id = str_member(json, "patient_id");
            auto modality = str_member(json, "modality");
            if (modality.empty()) {
                modality = str_member(json, "current_modality");
            }
            if (patient_id.empty()) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "patient_id is required");
                return res;
            }

            const auto body_part = str_member(json, "body_part");
            std::optional<std::string_view> bp_opt;
            if (!body_part.empty()) {
                bp_opt = body_part;
            }

            const auto result = ctx->prefetch_manager->prefetch_priors(patient_id, modality, bp_opt);

            std::ostringstream oss;
            oss << R"({"patient_id":")" << json_escape(result.patient_id)
                << R"(","studies_found":)" << result.studies_found
                << R"(,"studies_prefetched":)" << result.studies_prefetched
                << R"(,"studies_already_local":)" << result.studies_already_local
                << R"(,"elapsed_ms":)" << result.elapsed.count()
                << R"(,"job_ids":[)";
            for (size_t i = 0; i < result.job_ids.size(); ++i) {
                if (i > 0) oss << ',';
                oss << '"' << json_escape(result.job_ids[i]) << '"';
            }
            oss << "]}";
            res.code = 200;
            res.body = oss.str();
            return res;
        });

    // POST /api/v1/prefetch/patient
    CROW_ROUTE(app, "/api/v1/prefetch/patient")
        .methods(crow::HTTPMethod::POST)([ctx](const crow::request& req) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->prefetch_manager) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE", "Prefetch manager not configured");
                return res;
            }

            const auto json = crow::json::load(req.body);
            const auto source_node_id = str_member(json, "source_node_id");
            const auto patient_id = str_member(json, "patient_id");
            if (source_node_id.empty() || patient_id.empty()) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST",
                                           "source_node_id and patient_id are required");
                return res;
            }

            const auto job_id = ctx->prefetch_manager->prefetch_patient(source_node_id, patient_id);
            res.code = 201;
            res.body = R"({"job_id":")" + json_escape(job_id) + R"("})";
            return res;
        });

    // POST /api/v1/prefetch/study
    CROW_ROUTE(app, "/api/v1/prefetch/study")
        .methods(crow::HTTPMethod::POST)([ctx](const crow::request& req) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->prefetch_manager) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE", "Prefetch manager not configured");
                return res;
            }

            const auto json = crow::json::load(req.body);
            const auto source_node_id = str_member(json, "source_node_id");
            const auto study_uid = str_member(json, "study_uid");
            if (source_node_id.empty() || study_uid.empty()) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST",
                                           "source_node_id and study_uid are required");
                return res;
            }

            const auto job_id = ctx->prefetch_manager->prefetch_study(source_node_id, study_uid);
            res.code = 200;
            res.body = R"({"job_id":")" + json_escape(job_id) +
                       R"(","skipped":)" + (job_id.empty() ? "true" : "false") + '}';
            return res;
        });

    // GET /api/v1/prefetch/stats
    CROW_ROUTE(app, "/api/v1/prefetch/stats")
        .methods(crow::HTTPMethod::GET)([ctx](const crow::request& /*req*/) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->prefetch_manager) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE", "Prefetch manager not configured");
                return res;
            }

            std::ostringstream oss;
            oss << R"({"pending":)" << ctx->prefetch_manager->pending_prefetches()
                << R"(,"completed_today":)" << ctx->prefetch_manager->completed_today()
                << R"(,"failed_today":)" << ctx->prefetch_manager->failed_today()
                << R"(,"rules_count":)" << ctx->prefetch_manager->list_rules().size() << '}';
            res.code = 200;
            res.body = oss.str();
            return res;
        });
}

} // namespace kcenon::pacs::web::endpoints
