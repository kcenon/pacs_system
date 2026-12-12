// BSD 3-Clause License
// Copyright (c) 2021-2025, 🍀☀🌕🌥 🌊
// See the LICENSE file in the project root for full license information.

/**
 * @file tls_rotation_test.cpp
 * @brief Contract tests for dicom_server_v2::reload_tls() (Wave 1-C)
 */

#include <catch2/catch_test_macros.hpp>

#include "kcenon/pacs/network/server_config.h"
#include "kcenon/pacs/network/v2/dicom_server_v2.h"
#include "kcenon/pacs/services/verification_scp.h"

using namespace kcenon::pacs::network;

TEST_CASE("dicom_server_v2::reload_tls rejects calls when server is not running",
          "[tls][rotation][server_v2]") {
    server_config cfg;
    cfg.ae_title = "TLS_ROT_IDLE";
    cfg.port = 11461;
    cfg.tls.enabled = true;
    cfg.tls.cert_path = "/nonexistent/cert.pem";
    cfg.tls.key_path = "/nonexistent/key.pem";

    v2::dicom_server_v2 server(cfg);
    auto res = server.reload_tls(cfg.tls);
    CHECK(res.is_err());
}

#ifdef PACS_WITH_NETWORK_SYSTEM

TEST_CASE("dicom_server_v2::reload_tls rejects calls on plaintext server",
          "[tls][rotation][server_v2]") {
    server_config cfg;
    cfg.ae_title = "TLS_ROT_PLAIN";
    cfg.port = 11462;
    cfg.tls.enabled = false;

    v2::dicom_server_v2 server(cfg);
    server.register_service(std::make_shared<kcenon::pacs::services::verification_scp>());
    REQUIRE(server.start().is_ok());

    tls_config next_tls;
    next_tls.enabled = true;
    next_tls.cert_path = "/nonexistent/cert.pem";
    next_tls.key_path = "/nonexistent/key.pem";

    auto res = server.reload_tls(next_tls);
    CHECK(res.is_err());

    server.stop();
}

#endif  // PACS_WITH_NETWORK_SYSTEM
