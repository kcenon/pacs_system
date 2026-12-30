// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_test_harness.h
 * @brief Shared synthetic fixture, policy, RS256 signer, and HTTP client for PHI W08/W09 tests
 */

#pragma once

#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/storage/release_approval_store.h>
#include <kcenon/pacs/storage/scoped_patient_storage.h>
#include <kcenon/pacs/web/auth/jwks_provider.h>
#include <kcenon/pacs/web/auth/oauth2_middleware.h>
#include <kcenon/pacs/web/protected_patient_read.h>
#include <kcenon/pacs/web/rest_config.h>
#include <kcenon/pacs/web/rest_server.h>

#ifdef PACS_WITH_DIGITAL_SIGNATURES
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#endif

#if __has_include(<kcenon/network/transport_security.h>)
#define PACS_PHI_USE_NETWORK_FACADE 1
#include <kcenon/network/facade/tcp_facade.h>
#else
#define PACS_PHI_USE_NETWORK_FACADE 0
#include <asio.hpp>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace kcenon::pacs::web::test_support {

inline auto current_epoch_s() -> int64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline auto make_temp_dir(const std::string& prefix) -> std::filesystem::path {
    static std::atomic<uint64_t> seq{1};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() /
               (prefix + "_" + std::to_string(now) + "_" +
                std::to_string(seq.fetch_add(1)));
    std::filesystem::create_directories(dir);
    return dir;
}

struct temp_dir_cleanup {
    std::filesystem::path dir;
    ~temp_dir_cleanup() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct w03_fixture_ids {
    int64_t p1{0};
    int64_t p2{0};
    int64_t p3{0};
    int64_t s1{0};
    int64_t s2{0};
    int64_t s3{0};
    int64_t s4{0};
};

inline auto seed_w03_fixture(storage::index_database& db) -> w03_fixture_ids {
    w03_fixture_ids ids;
    auto r1 = db.upsert_patient("TEST-001", "SAMPLE^A", "20000101", "O");
    auto r2 = db.upsert_patient("TEST-002", "SAMPLE^A", "20010202", "O");
    auto r3 = db.upsert_patient(
        "TEST-003", "\xED\x95\xA9\xEC\x84\xB1^\xEC\x8B\x9C\xED\x97\x98",
        "20020303", "O");
    if (r1.is_err() || r2.is_err() || r3.is_err()) {
        throw std::runtime_error("Failed to seed synthetic W03 patients");
    }
    ids.p1 = r1.value();
    ids.p2 = r2.value();
    ids.p3 = r3.value();

    auto rs1 = db.upsert_study(ids.p1, "1.2.826.0.1.3680043.8.498.1");
    auto rs2 = db.upsert_study(ids.p1, "1.2.826.0.1.3680043.8.498.2");
    auto rs3 = db.upsert_study(ids.p2, "1.2.826.0.1.3680043.8.498.3");
    auto rs4 = db.upsert_study(ids.p3, "1.2.826.0.1.3680043.8.498.4");
    if (rs1.is_err() || rs2.is_err() || rs3.is_err() || rs4.is_err()) {
        throw std::runtime_error("Failed to seed synthetic W03 studies");
    }
    ids.s1 = rs1.value();
    ids.s2 = rs2.value();
    ids.s3 = rs3.value();
    ids.s4 = rs4.value();
    return ids;
}

class w03_test_policy : public patient_disclosure_policy {
public:
    explicit w03_test_policy(w03_fixture_ids ids,
                             std::string rev = "synthetic_1")
        : ids_(ids), revision_(std::move(rev)) {}

    void set_revision(std::string rev) {
        std::lock_guard<std::mutex> lk(mu_);
        revision_ = std::move(rev);
    }

    void set_fixture_ids(w03_fixture_ids ids) {
        std::lock_guard<std::mutex> lk(mu_);
        ids_ = ids;
    }

    void revoke_session(const std::string& session_id) {
        std::lock_guard<std::mutex> lk(mu_);
        revoked_sessions_.insert(session_id);
    }

    void set_unavailable(bool unavailable) {
        std::lock_guard<std::mutex> lk(mu_);
        unavailable_ = unavailable;
    }

    void set_minimum_valid_snapshot_id(uint64_t min_snap) {
        min_snapshot_id_.store(min_snap, std::memory_order_release);
    }

    void remove_patient_permission(const std::string& subject,
                                   int64_t patient_pk) {
        std::lock_guard<std::mutex> lk(mu_);
        removed_pks_[subject].insert(patient_pk);
    }

    void restore_patient_permissions(const std::string& subject) {
        std::lock_guard<std::mutex> lk(mu_);
        removed_pks_.erase(subject);
    }

    void strip_patient_name_field(const std::string& subject, bool strip) {
        std::lock_guard<std::mutex> lk(mu_);
        if (strip) {
            stripped_name_subjects_.insert(subject);
        } else {
            stripped_name_subjects_.erase(subject);
        }
    }

    [[nodiscard]] auto active_policy_revision() const -> std::string override {
        std::lock_guard<std::mutex> lk(mu_);
        return revision_;
    }

    [[nodiscard]] auto is_session_revoked(
        std::string_view session_id,
        std::string_view /*subject*/) const -> bool override {
        std::lock_guard<std::mutex> lk(mu_);
        return revoked_sessions_.count(std::string(session_id)) > 0;
    }

    [[nodiscard]] auto minimum_valid_snapshot_id() const noexcept
        -> uint64_t override {
        return min_snapshot_id_.load(std::memory_order_acquire);
    }

    [[nodiscard]] auto resolve_scope(const verified_request_context& ctx) const
        -> Result<storage::patient_access_scope> override {
        std::lock_guard<std::mutex> lk(mu_);
        if (unavailable_) {
            return kcenon::common::make_error<storage::patient_access_scope>(
                error_codes::phi_policy_unavailable,
                "Policy backend unavailable", "web");
        }

        storage::patient_access_scope scope;
        scope.policy_revision = revision_;

        const std::string sub(ctx.subject());
        if (sub == "UD") {
            scope.allow_counts = false;
            scope.allow_list = false;
            scope.allow_detail = false;
            return kcenon::common::ok(std::move(scope));
        }

        auto filter_removed = [&](std::vector<int64_t> pks) {
            auto it = removed_pks_.find(sub);
            if (it == removed_pks_.end()) {
                return pks;
            }
            pks.erase(std::remove_if(pks.begin(), pks.end(),
                                     [&](int64_t pk) {
                                         return it->second.count(pk) > 0;
                                     }),
                      pks.end());
            return pks;
        };

        const bool strip_name = stripped_name_subjects_.count(sub) > 0;

        if (sub == "U1") {
            scope.allow_counts = true;
            scope.allow_list = true;
            scope.allow_detail = true;
            scope.allowed_patient_pks = filter_removed({ids_.p1, ids_.p3});
            scope.allowed_study_pks = {ids_.s1, ids_.s2, ids_.s4};
            scope.list_fields =
                strip_name
                    ? static_cast<storage::patient_field_mask>(
                          storage::patient_field::patient_id)
                    : (storage::patient_field::patient_id |
                       storage::patient_field::patient_name);
            scope.detail_fields =
                strip_name
                    ? (storage::patient_field::patient_id |
                       storage::patient_field::birth_date)
                    : (storage::patient_field::patient_id |
                       storage::patient_field::patient_name |
                       storage::patient_field::birth_date);
            scope.allowed_filters =
                storage::patient_filter_field::patient_id |
                storage::patient_filter_field::patient_name |
                storage::patient_filter_field::birth_date |
                storage::patient_filter_field::birth_date_range;
            scope.allow_sort_by_patient_name = true;
        } else if (sub == "U2") {
            scope.allow_counts = true;
            scope.allow_list = true;
            scope.allow_detail = true;
            scope.allowed_patient_pks = filter_removed({ids_.p2, ids_.p3});
            scope.allowed_study_pks = {ids_.s3};
            scope.list_fields = static_cast<storage::patient_field_mask>(
                storage::patient_field::patient_id);
            scope.detail_fields = static_cast<storage::patient_field_mask>(
                storage::patient_field::patient_id);
            scope.allowed_filters = static_cast<storage::patient_filter_mask>(
                storage::patient_filter_field::patient_id);
            scope.allow_sort_by_patient_name = false;
        } else if (sub == "U0") {
            scope.allow_counts = true;
            scope.allow_list = true;
            scope.allow_detail = true;
            scope.list_fields = static_cast<storage::patient_field_mask>(
                storage::patient_field::patient_id);
            scope.detail_fields = static_cast<storage::patient_field_mask>(
                storage::patient_field::patient_id);
            scope.allowed_filters = static_cast<storage::patient_filter_mask>(
                storage::patient_filter_field::patient_id);
            scope.allow_sort_by_patient_name = false;
        } else if (sub == "UA") {
            scope.allow_counts = true;
            scope.allow_list = true;
            scope.allow_detail = true;
            if (removed_pks_.count(sub) == 0) {
                scope.allow_all_patients = true;
            } else {
                scope.allowed_patient_pks =
                    filter_removed({ids_.p1, ids_.p2, ids_.p3});
            }
            scope.allow_all_studies = true;
            scope.list_fields = storage::patient_field::patient_id |
                                storage::patient_field::patient_name;
            scope.detail_fields = storage::patient_field::patient_id |
                                  storage::patient_field::patient_name |
                                  storage::patient_field::birth_date |
                                  storage::patient_field::sex;
            scope.allowed_filters =
                storage::patient_filter_field::patient_id |
                storage::patient_filter_field::patient_name |
                storage::patient_filter_field::birth_date |
                storage::patient_filter_field::birth_date_range |
                storage::patient_filter_field::sex;
            scope.allow_sort_by_patient_name = true;
        } else {
            return kcenon::common::make_error<storage::patient_access_scope>(
                error_codes::phi_access_denied, "Unknown subject", "web");
        }
        return kcenon::common::ok(std::move(scope));
    }

private:
    w03_fixture_ids ids_;
    mutable std::mutex mu_;
    std::string revision_;
    std::set<std::string> revoked_sessions_;
    std::map<std::string, std::set<int64_t>> removed_pks_;
    std::set<std::string> stripped_name_subjects_;
    bool unavailable_{false};
    std::atomic<uint64_t> min_snapshot_id_{0};
};

inline auto make_pilot_protected_config() -> protected_patient_read_config {
    protected_patient_read_config cfg;
    cfg.enabled = true;
    cfg.allow_external_disclosure = true;
    cfg.close_legacy_patient_routes = true;
    cfg.required_policy_revision = "synthetic_1";
    cfg.required_purpose = "test_read";
    cfg.required_recipient = "test_client";
    cfg.required_organization = "org-pilot";
    return cfg;
}

#ifdef PACS_WITH_DIGITAL_SIGNATURES

inline auto base64url_encode(std::string_view input) -> std::string {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((input.size() + 2u) / 3u) * 4u);
    std::size_t i = 0;
    while (i + 2u < input.size()) {
        const auto b0 = static_cast<unsigned char>(input[i]);
        const auto b1 = static_cast<unsigned char>(input[i + 1u]);
        const auto b2 = static_cast<unsigned char>(input[i + 2u]);
        out += kTable[b0 >> 2];
        out += kTable[((b0 & 0x03) << 4) | (b1 >> 4)];
        out += kTable[((b1 & 0x0F) << 2) | (b2 >> 6)];
        out += kTable[b2 & 0x3F];
        i += 3u;
    }
    if (i + 1u == input.size()) {
        const auto b0 = static_cast<unsigned char>(input[i]);
        out += kTable[b0 >> 2];
        out += kTable[(b0 & 0x03) << 4];
    } else if (i + 2u == input.size()) {
        const auto b0 = static_cast<unsigned char>(input[i]);
        const auto b1 = static_cast<unsigned char>(input[i + 1u]);
        out += kTable[b0 >> 2];
        out += kTable[((b0 & 0x03) << 4) | (b1 >> 4)];
        out += kTable[(b1 & 0x0F) << 2];
    }
    return out;
}

class ephemeral_rsa_signer {
public:
    ephemeral_rsa_signer() {
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
        if (ctx == nullptr || EVP_PKEY_keygen_init(ctx) != 1 ||
            EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) != 1 ||
            EVP_PKEY_keygen(ctx, &pkey_) != 1) {
            if (ctx != nullptr) {
                EVP_PKEY_CTX_free(ctx);
            }
            throw std::runtime_error("Failed to generate ephemeral RSA key");
        }
        EVP_PKEY_CTX_free(ctx);

        BIGNUM* n_bn = nullptr;
        BIGNUM* e_bn = nullptr;
        if (EVP_PKEY_get_bn_param(pkey_, OSSL_PKEY_PARAM_RSA_N, &n_bn) != 1 ||
            EVP_PKEY_get_bn_param(pkey_, OSSL_PKEY_PARAM_RSA_E, &e_bn) != 1) {
            BN_free(n_bn);
            BN_free(e_bn);
            throw std::runtime_error("Failed to extract RSA modulus/exponent");
        }

        std::string n_bytes(static_cast<std::size_t>(BN_num_bytes(n_bn)), '\0');
        std::string e_bytes(static_cast<std::size_t>(BN_num_bytes(e_bn)), '\0');
        BN_bn2bin(n_bn, reinterpret_cast<unsigned char*>(n_bytes.data()));
        BN_bn2bin(e_bn, reinterpret_cast<unsigned char*>(e_bytes.data()));
        BN_free(n_bn);
        BN_free(e_bn);

        jwks_json_ = std::string(R"({"keys":[{"kty":"RSA","kid":"phi-m3-rsa",)") +
                     R"("use":"sig","alg":"RS256","n":")" +
                     base64url_encode(n_bytes) + R"(","e":")" +
                     base64url_encode(e_bytes) + R"("}]})";
    }

    ~ephemeral_rsa_signer() {
        if (pkey_ != nullptr) {
            EVP_PKEY_free(pkey_);
        }
    }

    ephemeral_rsa_signer(const ephemeral_rsa_signer&) = delete;
    auto operator=(const ephemeral_rsa_signer&) -> ephemeral_rsa_signer& = delete;

    [[nodiscard]] auto jwks_json() const -> const std::string& {
        return jwks_json_;
    }

    [[nodiscard]] auto sign_rs256(const std::string& payload_json) const
        -> std::string {
        const std::string header =
            R"({"alg":"RS256","typ":"JWT","kid":"phi-m3-rsa"})";
        const std::string signing_input =
            base64url_encode(header) + "." + base64url_encode(payload_json);

        EVP_MD_CTX* md = EVP_MD_CTX_new();
        if (md == nullptr) {
            throw std::runtime_error("EVP_MD_CTX_new failed");
        }
        std::size_t sig_len = 0;
        std::string sig;
        const bool ok_sign =
            EVP_DigestSignInit(md, nullptr, EVP_sha256(), nullptr, pkey_) == 1 &&
            EVP_DigestSignUpdate(md, signing_input.data(), signing_input.size()) ==
                1 &&
            EVP_DigestSignFinal(md, nullptr, &sig_len) == 1;
        if (ok_sign) {
            sig.resize(sig_len);
            if (EVP_DigestSignFinal(
                    md, reinterpret_cast<unsigned char*>(sig.data()), &sig_len) !=
                1) {
                EVP_MD_CTX_free(md);
                throw std::runtime_error("EVP_DigestSignFinal failed");
            }
            sig.resize(sig_len);
        } else {
            EVP_MD_CTX_free(md);
            throw std::runtime_error("EVP_DigestSign failed");
        }
        EVP_MD_CTX_free(md);
        return signing_input + "." + base64url_encode(sig);
    }

    [[nodiscard]] auto make_token(
        const std::string& sub,
        const std::string& jti,
        int64_t exp_epoch_s,
        const std::string& scope = "pacs.read",
        const std::string& purpose = "test_read",
        const std::string& recipient = "test_client",
        const std::string& org = "org-pilot",
        const std::string& policy_rev = "synthetic_1",
        bool include_exp = true) const -> std::string {
        std::ostringstream oss;
        oss << R"({"iss":"https://issuer.example.test","aud":"pacs","sub":")"
            << sub << R"(","jti":")" << jti << R"(","scope":")" << scope
            << R"(","org":")" << org << R"(","purpose":")" << purpose
            << R"(","recipient":")" << recipient << R"(","policy_revision":")"
            << policy_rev << R"(")";
        if (include_exp) {
            oss << R"(,"exp":)" << exp_epoch_s;
        }
        oss << "}";
        return sign_rs256(oss.str());
    }

private:
    EVP_PKEY* pkey_{nullptr};
    std::string jwks_json_;
};

#endif  // PACS_WITH_DIGITAL_SIGNATURES

inline auto reserve_port() -> uint16_t {
#if PACS_PHI_USE_NETWORK_FACADE
    kcenon::network::facade::tcp_server_config cfg{};
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    auto srv = kcenon::network::facade::tcp_facade::create_server(cfg);
    if (!srv.is_ok()) {
        throw std::runtime_error(srv.error().message);
    }
    auto st = srv.value()->start(0);
    if (!st.is_ok()) {
        throw std::runtime_error(st.error().message);
    }
    const auto p = srv.value()->bound_port();
    (void)srv.value()->stop();
    return p;
#else
    asio::io_context io;
    asio::ip::tcp::acceptor acc(io, {asio::ip::make_address("127.0.0.1"), 0});
    const auto p = acc.local_endpoint().port();
    acc.close();
    return p;
#endif
}

struct parsed_http_response {
    int status{0};
    std::string status_line;
    std::multimap<std::string, std::string> headers;  // lowercase header names
    std::string raw_headers;
    std::string body;
    std::string raw;

    [[nodiscard]] auto header(std::string_view lower_name) const
        -> std::string {
        auto it = headers.find(std::string(lower_name));
        return it == headers.end() ? std::string{} : it->second;
    }

    [[nodiscard]] auto header_count(std::string_view lower_name) const
        -> std::size_t {
        return headers.count(std::string(lower_name));
    }
};

inline auto parse_raw_http_response(const std::string& raw)
    -> parsed_http_response {
    parsed_http_response out;
    out.raw = raw;
    const auto sep = raw.find("\r\n\r\n");
    const std::string head =
        sep == std::string::npos ? raw : raw.substr(0, sep);
    out.raw_headers = head;
    if (sep != std::string::npos) {
        out.body = raw.substr(sep + 4u);
    }

    std::istringstream iss(head);
    std::string line;
    if (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        out.status_line = line;
        const auto sp1 = line.find(' ');
        if (sp1 != std::string::npos) {
            const auto sp2 = line.find(' ', sp1 + 1u);
            const std::string code_str =
                sp2 == std::string::npos ? line.substr(sp1 + 1u)
                                         : line.substr(sp1 + 1u, sp2 - sp1 - 1u);
            try {
                out.status = std::stoi(code_str);
            } catch (...) {
                out.status = 0;
            }
        }
    }

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        std::string name = line.substr(0, colon);
        std::string val = line.substr(colon + 1u);
        while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) {
            val.erase(val.begin());
        }
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                       });
        out.headers.emplace(std::move(name), std::move(val));
    }
    return out;
}

inline auto send_raw_http(
    uint16_t port,
    const std::string& raw_request,
    std::atomic<std::size_t>* bytes_received_out = nullptr,
    int timeout_seconds = 10) -> parsed_http_response {
#if PACS_PHI_USE_NETWORK_FACADE
    kcenon::network::facade::tcp_client_config cfg{};
    cfg.host = "127.0.0.1";
    cfg.port = port;
    cfg.auto_start = false;
    auto client_res = kcenon::network::facade::tcp_facade::create_client(cfg);
    if (!client_res.is_ok()) {
        throw std::runtime_error(client_res.error().message);
    }
    auto client = std::move(client_res.value());

    std::mutex mu;
    std::condition_variable cv;
    bool connected = false;
    bool done = false;
    std::string response;
    std::string err;

    client->set_connected_callback([&] {
        std::lock_guard<std::mutex> lk(mu);
        connected = true;
        cv.notify_all();
    });
    client->set_receive_callback([&](const std::vector<uint8_t>& chunk) {
        if (bytes_received_out != nullptr) {
            bytes_received_out->fetch_add(chunk.size(),
                                          std::memory_order_acq_rel);
        }
        std::lock_guard<std::mutex> lk(mu);
        response.append(reinterpret_cast<const char*>(chunk.data()),
                        chunk.size());
    });
    client->set_disconnected_callback([&] {
        std::lock_guard<std::mutex> lk(mu);
        done = true;
        cv.notify_all();
    });
    client->set_error_callback([&](const kcenon::network::error_info& info) {
        std::lock_guard<std::mutex> lk(mu);
        if (response.empty()) {
            err = info.message;
        }
        done = true;
        cv.notify_all();
    });

    auto st = client->start("127.0.0.1", port);
    if (!st.is_ok()) {
        throw std::runtime_error(st.error().message);
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    {
        std::unique_lock<std::mutex> lk(mu);
        if (!cv.wait_until(lk, deadline, [&] { return connected || done; })) {
            (void)client->stop();
            throw std::runtime_error("connect timed out");
        }
    }
    auto sent = client->send(
        std::vector<uint8_t>(raw_request.begin(), raw_request.end()));
    if (!sent.is_ok()) {
        (void)client->stop();
        throw std::runtime_error(sent.error().message);
    }
    {
        std::unique_lock<std::mutex> lk(mu);
        if (!cv.wait_until(lk, deadline, [&] { return done; })) {
            (void)client->stop();
            throw std::runtime_error("response timed out");
        }
    }
    (void)client->stop();
    if (!err.empty() && response.empty()) {
        throw std::runtime_error(err);
    }
    return parse_raw_http_response(response);
#else
    asio::io_context io;
    asio::ip::tcp::socket sock(io);
    sock.connect({asio::ip::make_address("127.0.0.1"), port});
    asio::write(sock, asio::buffer(raw_request));
    std::string response;
    std::array<char, 4096> buf{};
    asio::error_code ec;
    for (;;) {
        const auto n = sock.read_some(asio::buffer(buf), ec);
        if (n > 0) {
            if (bytes_received_out != nullptr) {
                bytes_received_out->fetch_add(n, std::memory_order_acq_rel);
            }
            response.append(buf.data(), n);
        }
        if (ec == asio::error::eof) {
            break;
        }
        if (ec) {
            throw asio::system_error(ec);
        }
    }
    return parse_raw_http_response(response);
#endif
}

inline auto http_request(
    uint16_t port,
    const std::string& method,
    const std::string& path,
    const std::string& bearer = {},
    const std::string& extra_headers = {},
    const std::string& body = {},
    std::atomic<std::size_t>* bytes_received_out = nullptr)
    -> parsed_http_response {
    std::string msg = method + " " + path +
                      " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
    if (!bearer.empty()) {
        msg += "Authorization: Bearer " + bearer + "\r\n";
    }
    msg += extra_headers;
    if (!body.empty() || method == "POST") {
        if (extra_headers.find("Content-Type:") == std::string::npos) {
            msg += "Content-Type: application/json\r\n";
        }
        const std::string payload = body.empty() ? std::string("{}") : body;
        msg += "Content-Length: " + std::to_string(payload.size()) + "\r\n\r\n";
        msg += payload;
    } else {
        msg += "\r\n";
    }
    return send_raw_http(port, msg, bytes_received_out);
}

inline auto count_marker_hits(std::string_view haystack,
                              const std::vector<std::string>& markers)
    -> std::size_t {
    std::size_t total = 0u;
    for (const auto& m : markers) {
        if (m.empty()) {
            continue;
        }
        std::size_t pos = 0u;
        while ((pos = haystack.find(m, pos)) != std::string_view::npos) {
            ++total;
            pos += m.size();
        }
    }
    return total;
}

inline auto extract_json_string_field(std::string_view json,
                                      std::string_view key)
    -> std::optional<std::string> {
    const std::string needle = "\"" + std::string(key) + "\":\"";
    const auto pos = json.find(needle);
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    const auto start = pos + needle.size();
    const auto end = json.find('"', start);
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    return std::string(json.substr(start, end - start));
}

inline auto extract_all_patient_refs(std::string_view json)
    -> std::vector<std::string> {
    std::vector<std::string> out;
    const std::string needle = "\"patient_ref\":\"";
    std::size_t pos = 0u;
    while ((pos = json.find(needle, pos)) != std::string_view::npos) {
        const auto start = pos + needle.size();
        const auto end = json.find('"', start);
        if (end == std::string_view::npos) {
            break;
        }
        out.emplace_back(json.substr(start, end - start));
        pos = end + 1u;
    }
    return out;
}

}  // namespace kcenon::pacs::web::test_support
