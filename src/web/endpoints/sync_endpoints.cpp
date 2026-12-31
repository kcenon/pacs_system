// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file sync_endpoints.cpp
 * @brief Synchronization management REST API endpoints implementation
 */

// IMPORTANT: Include Crow FIRST before any PACS headers
#include "crow.h"

#include "../rest_app.h"

#ifdef DELETE
#undef DELETE
#endif

#include "kcenon/pacs/client/sync_manager.h"
#include "kcenon/pacs/client/sync_types.h"
#include "kcenon/pacs/web/endpoints/sync_endpoints.h"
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

std::string generate_sync_id() {
    static std::atomic<uint64_t> counter{1};
    auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return "sync-" + std::to_string(now_ms) + "-" + std::to_string(counter.fetch_add(1));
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

std::string sync_config_to_json(const client::sync_config& cfg) {
    std::ostringstream oss;
    oss << R"({"config_id":")" << json_escape(cfg.config_id)
        << R"(","source_node_id":")" << json_escape(cfg.source_node_id)
        << R"(","name":")" << json_escape(cfg.name)
        << R"(","enabled":)" << (cfg.enabled ? "true" : "false")
        << R"(,"lookback_hours":)" << cfg.lookback.count()
        << R"(,"direction":")" << client::to_string(cfg.direction) << '"'
        << R"(,"modalities":[)";
    for (size_t i = 0; i < cfg.modalities.size(); ++i) {
        if (i > 0) oss << ',';
        oss << '"' << json_escape(cfg.modalities[i]) << '"';
    }
    oss << R"(],"patient_id_patterns":[)";
    for (size_t i = 0; i < cfg.patient_id_patterns.size(); ++i) {
        if (i > 0) oss << ',';
        oss << '"' << json_escape(cfg.patient_id_patterns[i]) << '"';
    }
    oss << R"(],"total_syncs":)" << cfg.total_syncs
        << R"(,"studies_synced":)" << cfg.studies_synced << '}';
    return oss.str();
}

std::string sync_result_to_json(const client::sync_result& result,
                                const std::vector<std::string>& retrieve_job_ids) {
    std::ostringstream oss;
    oss << R"({"job_id":")" << json_escape(result.job_id)
        << R"(","config_id":")" << json_escape(result.config_id)
        << R"(","success":)" << (result.success ? "true" : "false")
        << R"(,"studies_checked":)" << result.studies_checked
        << R"(,"studies_synced":)" << result.studies_synced
        << R"(,"studies_skipped":)" << result.studies_skipped
        << R"(,"conflicts_count":)" << result.conflicts.size()
        << R"(,"elapsed_ms":)" << result.elapsed.count()
        << R"(,"retrieve_job_ids":[)";
    for (size_t i = 0; i < retrieve_job_ids.size(); ++i) {
        if (i > 0) oss << ',';
        oss << '"' << json_escape(retrieve_job_ids[i]) << '"';
    }
    oss << R"(],"errors":[)";
    for (size_t i = 0; i < result.errors.size(); ++i) {
        if (i > 0) oss << ',';
        oss << '"' << json_escape(result.errors[i]) << '"';
    }
    oss << "]}";
    return oss.str();
}

} // namespace

void register_sync_endpoints_impl(rest_app& app,
                                  std::shared_ptr<rest_server_context> ctx) {
    // GET /api/v1/sync/configs
    CROW_ROUTE(app, "/api/v1/sync/configs")
        .methods(crow::HTTPMethod::GET)([ctx](const crow::request& /*req*/) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->sync_manager) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE", "Sync manager not configured");
                return res;
            }

            const auto configs = ctx->sync_manager->list_configs();
            std::ostringstream oss;
            oss << R"({"configs":[)";
            for (size_t i = 0; i < configs.size(); ++i) {
                if (i > 0) oss << ',';
                oss << sync_config_to_json(configs[i]);
            }
            oss << R"(],"total":)" << configs.size() << '}';
            res.code = 200;
            res.body = oss.str();
            return res;
        });

    // POST /api/v1/sync/configs
    CROW_ROUTE(app, "/api/v1/sync/configs")
        .methods(crow::HTTPMethod::POST)([ctx](const crow::request& req) {
            crow::response res;
            res.add_header("Content-Type", "application/json");
            add_cors_headers(res, *ctx);

            if (!ctx->sync_manager) {
                res.code = 503;
                res.body = make_error_json("SERVICE_UNAVAILABLE", "Sync manager not configured");
                return res;
            }

            const auto json = crow::json::load(req.body);
            if (!is_object(json)) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "Invalid JSON body");
                return res;
            }

            client::sync_config cfg;
            cfg.config_id = str_member(json, "config_id");
            if (cfg.config_id.empty()) {
                cfg.config_id = generate_sync_id();
            }
            cfg.source_node_id = str_member(json, "source_node_id");
            if (cfg.source_node_id.empty()) {
                res.code = 400;
                res.body = make_error_json("INVALID_REQUEST", "source_node_id is required");
                return res;
            }
            cfg.name = str_member(json, "name");
            if (cfg.name.empty()) {
                cfg.name = cfg.config_id;
            }
            cfg.enabled = bool_member(json, "enabled", true);
            if (auto lookback = int_member(json, "lookback_hours"); lookback && *lookback > 0) {
                cfg.lookback = std::chrono::hours(*lookback);
            }
            if (auto dir = str_member(json, "direction"); !dir.empty()) {
                cfg.direction = client::sync_direction_from_string(dir);
            }
            cfg.modalities = str_array_member(json, "modalities");
            cfg.patient_id_patterns = str_array_member(json, "patient_id_patterns");
            cfg.schedule_cron = str_member(json, "schedule_cron");

            auto added = ctx->sync_manager->add_config(cfg);
            if (added.is_err()) {
                res.code = 409;
                res.body = make_error_json("CONFLICT", added.error().message);
                return res;
            }

            res.code = 201;
            res.body = sync_config_to_json(cfg);
            return res;
        });

    // GET /api/v1/sync/configs/<id>
    CROW_ROUTE(app, "/api/v1/sync/configs/<string>")
        .methods(crow::HTTPMethod::GET)(
            [ctx](const crow::request& /*req*/, const std::string& config_id) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ctx->sync_manager) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE", "Sync manager not configured");
                    return res;
                }

                auto cfg = ctx->sync_manager->get_config(config_id);
                if (!cfg) {
                    res.code = 404;
                    res.body = make_error_json("NOT_FOUND", "Sync config not found");
                    return res;
                }

                res.code = 200;
                res.body = sync_config_to_json(*cfg);
                return res;
            });

    // DELETE /api/v1/sync/configs/<id>
    CROW_ROUTE(app, "/api/v1/sync/configs/<string>")
        .methods(crow::HTTPMethod::DELETE)(
            [ctx](const crow::request& /*req*/, const std::string& config_id) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ctx->sync_manager) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE", "Sync manager not configured");
                    return res;
                }

                auto removed = ctx->sync_manager->remove_config(config_id);
                if (removed.is_err()) {
                    res.code = 404;
                    res.body = make_error_json("NOT_FOUND", removed.error().message);
                    return res;
                }

                res.code = 200;
                res.body = make_success_json("Sync config deleted");
                return res;
            });

    // POST /api/v1/sync/configs/<id>/run
    CROW_ROUTE(app, "/api/v1/sync/configs/<string>/run")
        .methods(crow::HTTPMethod::POST)(
            [ctx](const crow::request& req, const std::string& config_id) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ctx->sync_manager) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE", "Sync manager not configured");
                    return res;
                }

                if (!ctx->sync_manager->get_config(config_id)) {
                    res.code = 404;
                    res.body = make_error_json("NOT_FOUND", "Sync config not found");
                    return res;
                }

                std::string mode = "auto";
                if (!req.body.empty()) {
                    const auto json = crow::json::load(req.body);
                    if (auto m = str_member(json, "mode"); !m.empty()) {
                        mode = m;
                    }
                }

                std::string sync_job_id;
                if (mode == "full") {
                    sync_job_id = ctx->sync_manager->full_sync(config_id);
                } else if (mode == "incremental") {
                    sync_job_id = ctx->sync_manager->incremental_sync(config_id);
                } else {
                    sync_job_id = ctx->sync_manager->sync_now(config_id);
                }

                auto result = ctx->sync_manager->get_last_result(config_id);
                if (result.job_id.empty()) {
                    result.job_id = sync_job_id;
                }
                const auto retrieve_jobs =
                    ctx->sync_manager->get_retrieve_job_ids(sync_job_id);

                res.code = 200;
                res.body = sync_result_to_json(result, retrieve_jobs);
                return res;
            });

    // POST /api/v1/sync/configs/<id>/compare
    CROW_ROUTE(app, "/api/v1/sync/configs/<string>/compare")
        .methods(crow::HTTPMethod::POST)(
            [ctx](const crow::request& /*req*/, const std::string& config_id) {
                crow::response res;
                res.add_header("Content-Type", "application/json");
                add_cors_headers(res, *ctx);

                if (!ctx->sync_manager) {
                    res.code = 503;
                    res.body = make_error_json("SERVICE_UNAVAILABLE", "Sync manager not configured");
                    return res;
                }

                if (!ctx->sync_manager->get_config(config_id)) {
                    res.code = 404;
                    res.body = make_error_json("NOT_FOUND", "Sync config not found");
                    return res;
                }

                auto result = ctx->sync_manager->compare(config_id);
                res.code = 200;
                res.body = sync_result_to_json(result, {});
                return res;
            });
}

} // namespace kcenon::pacs::web::endpoints
