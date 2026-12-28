// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// Copyright (c) 2021-2026, kcenon
// See the LICENSE file in the project root for full license information.

/**
 * @file protected_patient_context_test.cpp
 * @brief PHI W05 verification tests (V13-V15): immutable verified_request_context,
 *        mandatory exp > 0, revocation/policy/purpose/recipient checks, route registration
 *        matrix (sync/async, REST on/off, missing auth/policy), and concurrent subject isolation.
 *
 * @see kcenon/pacs_system#1391 (PHI W05)
 */

#include <catch2/catch_test_macros.hpp>

#include <kcenon/pacs/core/result.h>
#include <kcenon/pacs/storage/index_database.h>
#include <kcenon/pacs/storage/scoped_patient_storage.h>
#include <kcenon/pacs/web/auth/jwks_provider.h>
#include <kcenon/pacs/web/auth/jwt_validator.h>
#include <kcenon/pacs/web/auth/oauth2_middleware.h>
#include <kcenon/pacs/web/endpoints/system_endpoints.h>
#include <kcenon/pacs/web/protected_patient_read.h>
#include <kcenon/pacs/web/rest_server.h>

#ifdef PACS_WITH_DIGITAL_SIGNATURES
#if __has_include(<kcenon/network/transport_security.h>)
#include <kcenon/network/facade/tcp_facade.h>
#define PACS_W05_USE_NETWORK_FACADE 1
#else
#include <asio.hpp>
#define PACS_W05_USE_NETWORK_FACADE 0
#endif

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#include <openssl/core_names.h>
#endif
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace kcenon::pacs::web;
using namespace kcenon::pacs::web::auth;
using namespace kcenon::pacs::storage;
using namespace kcenon::pacs::error_codes;

namespace {

auto current_epoch_s() -> int64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

class test_disclosure_policy final : public patient_disclosure_policy {
public:
    explicit test_disclosure_policy(std::string revision = "synthetic_1")
        : revision_(std::move(revision)) {}

    void set_revision(std::string rev) {
        std::lock_guard<std::mutex> lock(mu_);
        revision_ = std::move(rev);
    }

    void revoke_session(const std::string& session_id) {
        std::lock_guard<std::mutex> lock(mu_);
        revoked_sessions_.insert(session_id);
    }

    void set_unavailable(bool u) {
        std::lock_guard<std::mutex> lock(mu_);
        unavailable_ = u;
    }

    [[nodiscard]] auto active_policy_revision() const -> std::string override {
        std::lock_guard<std::mutex> lock(mu_);
        return unavailable_ ? std::string{} : revision_;
    }

    [[nodiscard]] auto is_session_revoked(std::string_view session_id,
                                          std::string_view /*subject*/) const
        -> bool override {
        std::lock_guard<std::mutex> lock(mu_);
        return revoked_sessions_.count(std::string(session_id)) > 0;
    }

    [[nodiscard]] auto resolve_scope(const verified_request_context& ctx) const
        -> Result<patient_access_scope> override {
        std::lock_guard<std::mutex> lock(mu_);
        if (unavailable_) {
            return kcenon::common::make_error<patient_access_scope>(
                phi_policy_unavailable, "Policy unavailable", "web");
        }
        if (ctx.subject() == "UD") {
            return kcenon::common::make_error<patient_access_scope>(
                phi_access_denied, "Principal denied", "web");
        }

        patient_access_scope scope;
        scope.policy_revision = revision_;
        scope.allow_counts = true;
        scope.allow_list = true;
        scope.allow_detail = true;
        if (ctx.subject() == "U1") {
            scope.allowed_patient_ids = {"TEST-001", "TEST-003"};
            scope.list_fields =
                patient_field::patient_id | patient_field::patient_name;
            scope.detail_fields = patient_field::patient_id |
                                  patient_field::patient_name |
                                  patient_field::birth_date;
            scope.allowed_filters = patient_filter_field::patient_id |
                                    patient_filter_field::patient_name;
            scope.allow_sort_by_patient_name = true;
        } else if (ctx.subject() == "U2") {
            scope.allowed_patient_ids = {"TEST-002", "TEST-003"};
            scope.list_fields =
                static_cast<patient_field_mask>(patient_field::patient_id);
            scope.detail_fields =
                static_cast<patient_field_mask>(patient_field::patient_id);
            scope.allowed_filters = static_cast<patient_filter_mask>(
                patient_filter_field::patient_id);
        }
        return kcenon::common::ok(std::move(scope));
    }

private:
    mutable std::mutex mu_;
    std::string revision_;
    std::set<std::string> revoked_sessions_;
    bool unavailable_{false};
};

auto make_valid_protected_config() -> protected_patient_read_config {
    protected_patient_read_config cfg;
    cfg.enabled = true;
    cfg.allow_external_disclosure = false;
    cfg.close_legacy_patient_routes = true;
    cfg.required_policy_revision = "synthetic_1";
    cfg.required_purpose = "test_read";
    cfg.required_recipient = "test_client";
    cfg.required_organization = "org-pilot";
    return cfg;
}

auto make_valid_claims(std::string sub = "U1",
                       std::string jti = "sess-u1-1",
                       int64_t exp_offset = 3600) -> jwt_claims {
    jwt_claims c;
    c.iss = "https://issuer.example.test";
    c.aud = "pacs";
    c.sub = std::move(sub);
    c.jti = std::move(jti);
    c.exp = exp_offset == 0 ? 0 : (current_epoch_s() + exp_offset);
    c.scopes = {"pacs.read"};
    c.org = "org-pilot";
    c.purpose = "test_read";
    c.recipient = "test_client";
    c.policy_revision = "synthetic_1";
    return c;
}

#ifdef PACS_WITH_DIGITAL_SIGNATURES

auto base64url_encode(std::string_view input) -> std::string {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 2 < input.size()) {
        const auto b0 = static_cast<unsigned char>(input[i]);
        const auto b1 = static_cast<unsigned char>(input[i + 1]);
        const auto b2 = static_cast<unsigned char>(input[i + 2]);
        out += kTable[b0 >> 2];
        out += kTable[((b0 & 0x03) << 4) | (b1 >> 4)];
        out += kTable[((b1 & 0x0F) << 2) | (b2 >> 6)];
        out += kTable[b2 & 0x3F];
        i += 3;
    }
    if (i + 1 == input.size()) {
        const auto b0 = static_cast<unsigned char>(input[i]);
        out += kTable[b0 >> 2];
        out += kTable[(b0 & 0x03) << 4];
    } else if (i + 2 == input.size()) {
        const auto b0 = static_cast<unsigned char>(input[i]);
        const auto b1 = static_cast<unsigned char>(input[i + 1]);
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
        REQUIRE(ctx != nullptr);
        REQUIRE(EVP_PKEY_keygen_init(ctx) == 1);
        REQUIRE(EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) == 1);
        EVP_PKEY* key = nullptr;
        REQUIRE(EVP_PKEY_keygen(ctx, &key) == 1);
        EVP_PKEY_CTX_free(ctx);
        pkey_ = key;

        std::string n_bytes;
        std::string e_bytes;
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        BIGNUM* n = nullptr;
        BIGNUM* e = nullptr;
        REQUIRE(EVP_PKEY_get_bn_param(pkey_, OSSL_PKEY_PARAM_RSA_N, &n) == 1);
        REQUIRE(EVP_PKEY_get_bn_param(pkey_, OSSL_PKEY_PARAM_RSA_E, &e) == 1);
        n_bytes.resize(static_cast<size_t>(BN_num_bytes(n)));
        BN_bn2bin(n, reinterpret_cast<unsigned char*>(n_bytes.data()));
        e_bytes.resize(static_cast<size_t>(BN_num_bytes(e)));
        BN_bn2bin(e, reinterpret_cast<unsigned char*>(e_bytes.data()));
        BN_free(n);
        BN_free(e);
#else
        RSA* rsa = EVP_PKEY_get1_RSA(pkey_);
        REQUIRE(rsa != nullptr);
        const BIGNUM* n = nullptr;
        const BIGNUM* e = nullptr;
        RSA_get0_key(rsa, &n, &e, nullptr);
        n_bytes.resize(static_cast<size_t>(BN_num_bytes(n)));
        BN_bn2bin(n, reinterpret_cast<unsigned char*>(n_bytes.data()));
        e_bytes.resize(static_cast<size_t>(BN_num_bytes(e)));
        BN_bn2bin(e, reinterpret_cast<unsigned char*>(e_bytes.data()));
        RSA_free(rsa);
#endif
        jwks_json_ = R"({"keys":[{"kty":"RSA","kid":"w05-key","use":"sig","alg":"RS256","n":")" +
                     base64url_encode(n_bytes) + R"(","e":")" +
                     base64url_encode(e_bytes) + R"("}]})";
    }

    ~ephemeral_rsa_signer() {
        if (pkey_ != nullptr) {
            EVP_PKEY_free(pkey_);
        }
    }

    [[nodiscard]] auto jwks_json() const -> const std::string& {
        return jwks_json_;
    }

    [[nodiscard]] auto sign_rs256(const std::string& payload_json) const
        -> std::string {
        const std::string header =
            R"({"alg":"RS256","typ":"JWT","kid":"w05-key"})";
        const std::string signing_input =
            base64url_encode(header) + "." + base64url_encode(payload_json);

        EVP_MD_CTX* md = EVP_MD_CTX_new();
        REQUIRE(md != nullptr);
        REQUIRE(EVP_DigestSignInit(md, nullptr, EVP_sha256(), nullptr, pkey_) ==
                1);
        REQUIRE(EVP_DigestSignUpdate(md, signing_input.data(),
                                     signing_input.size()) == 1);
        size_t sig_len = 0;
        REQUIRE(EVP_DigestSignFinal(md, nullptr, &sig_len) == 1);
        std::string sig(sig_len, '\0');
        REQUIRE(EVP_DigestSignFinal(
                    md, reinterpret_cast<unsigned char*>(sig.data()),
                    &sig_len) == 1);
        sig.resize(sig_len);
        EVP_MD_CTX_free(md);

        return signing_input + "." + base64url_encode(sig);
    }

private:
    EVP_PKEY* pkey_{nullptr};
    std::string jwks_json_;
};

auto reserve_port() -> uint16_t {
#if PACS_W05_USE_NETWORK_FACADE
    kcenon::network::facade::tcp_server_config cfg{};
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    auto srv = kcenon::network::facade::tcp_facade::create_server(cfg);
    REQUIRE(srv.is_ok());
    REQUIRE(srv.value()->start(0).is_ok());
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

auto http_request(uint16_t port,
                  const std::string& method,
                  const std::string& path,
                  const std::string& bearer = {},
                  const std::string& extra_headers = {}) -> std::string {
    std::string message = method + " " + path +
                          " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n";
    if (!bearer.empty()) {
        message += "Authorization: Bearer " + bearer + "\r\n";
    }
    message += extra_headers;
    if (method == "POST") {
        message += "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}";
    } else {
        message += "\r\n";
    }

#if PACS_W05_USE_NETWORK_FACADE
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
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    {
        std::unique_lock<std::mutex> lk(mu);
        if (!cv.wait_until(lk, deadline, [&] { return connected || done; })) {
            (void)client->stop();
            throw std::runtime_error("connect timed out");
        }
    }
    auto sent =
        client->send(std::vector<uint8_t>(message.begin(), message.end()));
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
    if (!err.empty()) {
        throw std::runtime_error(err);
    }
    return response;
#else
    asio::io_context io;
    asio::ip::tcp::socket sock(io);
    sock.connect({asio::ip::make_address("127.0.0.1"), port});
    asio::write(sock, asio::buffer(message));
    sock.non_blocking(true);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::string response;
    std::array<char, 4096> buf{};
    while (std::chrono::steady_clock::now() < deadline) {
        asio::error_code ec;
        const auto n = sock.read_some(asio::buffer(buf), ec);
        response.append(buf.data(), n);
        if (ec == asio::error::eof) {
            return response;
        }
        if (ec && ec != asio::error::would_block &&
            ec != asio::error::try_again) {
            throw std::runtime_error(ec.message());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    throw std::runtime_error("response timed out");
#endif
}

auto status_line(const std::string& resp) -> std::string {
    const auto pos = resp.find("\r\n");
    return pos == std::string::npos ? resp : resp.substr(0, pos);
}

#endif  // PACS_WITH_DIGITAL_SIGNATURES

}  // namespace

TEST_CASE("W05 V13: verifier enforces mandatory exp, session, revocation, purpose, recipient, org, and policy",
          "[web][phi][w05][v13]") {
    const auto cfg = make_valid_protected_config();
    auto policy = std::make_shared<test_disclosure_policy>("synthetic_1");
    auto stopped = std::make_shared<std::atomic<bool>>(false);
    verified_request_verifier verifier(cfg, policy, stopped);

    SECTION("valid request produces immutable verified_request_context and scope") {
        request_verification_input in;
        in.authenticated_claims = make_valid_claims("U1", "sess-u1-ok", 3600);
        in.header_request_ref = "req-v13-valid";
        auto out = verifier.verify(in);
        REQUIRE(std::holds_alternative<verified_request_bundle>(out));
        const auto& b = std::get<verified_request_bundle>(out);
        CHECK(b.context.subject() == "U1");
        CHECK(b.context.session_id() == "sess-u1-ok");
        CHECK(b.context.expires_at_epoch_s() > 0);
        CHECK(b.context.organization() == "org-pilot");
        CHECK(b.context.purpose() == "test_read");
        CHECK(b.context.recipient() == "test_client");
        CHECK(b.context.policy_revision() == "synthetic_1");
        CHECK(b.context.request_ref() == "req-v13-valid");
        CHECK(b.scope.allow_counts);
    }

    SECTION("absent claims, missing exp, expired session, missing jti, and revoked session fail with 401") {
        request_verification_input absent;
        auto r_abs = verifier.verify(absent);
        REQUIRE(std::holds_alternative<verification_failure>(r_abs));
        CHECK(std::get<verification_failure>(r_abs).http_status == 401);

        request_verification_input missing_exp;
        missing_exp.authenticated_claims = make_valid_claims("U1", "sess-noexp", 0);
        auto r_noexp = verifier.verify(missing_exp);
        REQUIRE(std::holds_alternative<verification_failure>(r_noexp));
        CHECK(std::get<verification_failure>(r_noexp).http_status == 401);

        request_verification_input expired;
        expired.authenticated_claims = make_valid_claims("U1", "sess-exp", -600);
        auto r_exp = verifier.verify(expired);
        REQUIRE(std::holds_alternative<verification_failure>(r_exp));
        CHECK(std::get<verification_failure>(r_exp).http_status == 401);

        request_verification_input missing_jti;
        missing_jti.authenticated_claims = make_valid_claims("U1", "", 3600);
        auto r_jti = verifier.verify(missing_jti);
        REQUIRE(std::holds_alternative<verification_failure>(r_jti));
        CHECK(std::get<verification_failure>(r_jti).http_status == 401);

        policy->revoke_session("sess-revoked");
        request_verification_input revoked;
        revoked.authenticated_claims = make_valid_claims("U1", "sess-revoked", 3600);
        auto r_rev = verifier.verify(revoked);
        REQUIRE(std::holds_alternative<verification_failure>(r_rev));
        CHECK(std::get<verification_failure>(r_rev).http_status == 401);
    }

    SECTION("wrong purpose, recipient, organization, scope, or denied principal fail with 403") {
        request_verification_input bad_purpose;
        bad_purpose.authenticated_claims = make_valid_claims();
        bad_purpose.authenticated_claims->purpose = "marketing";
        auto r_p = verifier.verify(bad_purpose);
        REQUIRE(std::holds_alternative<verification_failure>(r_p));
        CHECK(std::get<verification_failure>(r_p).http_status == 403);

        request_verification_input bad_recipient;
        bad_recipient.authenticated_claims = make_valid_claims();
        bad_recipient.authenticated_claims->recipient = "unknown_peer";
        auto r_r = verifier.verify(bad_recipient);
        REQUIRE(std::holds_alternative<verification_failure>(r_r));
        CHECK(std::get<verification_failure>(r_r).http_status == 403);

        request_verification_input bad_org;
        bad_org.authenticated_claims = make_valid_claims();
        bad_org.authenticated_claims->org = "other-org";
        auto r_o = verifier.verify(bad_org);
        REQUIRE(std::holds_alternative<verification_failure>(r_o));
        CHECK(std::get<verification_failure>(r_o).http_status == 403);

        request_verification_input denied_principal;
        denied_principal.authenticated_claims = make_valid_claims("UD", "sess-ud", 3600);
        auto r_ud = verifier.verify(denied_principal);
        REQUIRE(std::holds_alternative<verification_failure>(r_ud));
        CHECK(std::get<verification_failure>(r_ud).http_status == 403);
    }

    SECTION("wrong policy version, unavailable policy, null policy, or emergency stop fail with 503") {
        request_verification_input wrong_rev;
        wrong_rev.authenticated_claims = make_valid_claims();
        wrong_rev.authenticated_claims->policy_revision = "synthetic_old";
        auto r_rev = verifier.verify(wrong_rev);
        REQUIRE(std::holds_alternative<verification_failure>(r_rev));
        CHECK(std::get<verification_failure>(r_rev).http_status == 503);

        policy->set_unavailable(true);
        request_verification_input unavail;
        unavail.authenticated_claims = make_valid_claims();
        auto r_unavail = verifier.verify(unavail);
        REQUIRE(std::holds_alternative<verification_failure>(r_unavail));
        CHECK(std::get<verification_failure>(r_unavail).http_status == 503);
        policy->set_unavailable(false);

        verified_request_verifier null_policy_verifier(cfg, nullptr, stopped);
        auto r_null = null_policy_verifier.verify(unavail);
        REQUIRE(std::holds_alternative<verification_failure>(r_null));
        CHECK(std::get<verification_failure>(r_null).http_status == 503);

        stopped->store(true, std::memory_order_release);
        auto r_stop = verifier.verify(unavail);
        REQUIRE(std::holds_alternative<verification_failure>(r_stop));
        CHECK(std::get<verification_failure>(r_stop).http_status == 503);
    }
}

#ifdef PACS_WITH_DIGITAL_SIGNATURES

TEST_CASE("W05 V14: route registration matrix across sync/async starts, REST on/off, and fail-closed hosts",
          "[web][phi][w05][v14]") {
    ephemeral_rsa_signer signer;
    const auto now = current_epoch_s();

    auto make_token = [&](const std::string& sub,
                          const std::string& jti,
                          bool include_exp,
                          int64_t exp_val,
                          const std::string& purpose = "test_read",
                          const std::string& recipient = "test_client",
                          const std::string& org = "org-pilot",
                          const std::string& rev = "synthetic_1") {
        std::string payload = R"({"iss":"https://issuer.example.test","aud":"pacs","sub":")" +
                              sub + R"(","jti":")" + jti + R"(","scope":"pacs.read","org":")" +
                              org + R"(","purpose":")" + purpose + R"(","recipient":")" +
                              recipient + R"(","policy_rev":")" + rev + R"(")";
        if (include_exp) {
            payload += R"(,"exp":)" + std::to_string(exp_val);
        }
        payload += "}";
        return signer.sign_rs256(payload);
    };

    auto make_oauth = [&]() {
        oauth2_config oc;
        oc.enabled = true;
        oc.issuer = "https://issuer.example.test";
        oc.audience = "pacs";
        oc.allow_unknown_users = true;
        auto jwks = std::make_shared<jwks_provider>();
        REQUIRE(jwks->load_from_json(signer.jwks_json()));
        auto mw = std::make_shared<oauth2_middleware>(oc);
        mw->set_jwks_provider(jwks);
        return mw;
    };

    SECTION("default config leaves /api/v2/* unregistered (404)") {
        rest_server_config cfg;
        cfg.bind_address = "127.0.0.1";
        cfg.port = reserve_port();
        cfg.concurrency = 2;
        rest_server srv(cfg);
        srv.start_async();
        REQUIRE(srv.is_running());

        const auto resp = http_request(cfg.port, "GET", "/api/v2/dashboard/counts");
        CHECK(status_line(resp) == "HTTP/1.1 404 Not Found");
        srv.stop();
    }

    SECTION("synchronous start() never registers /api/v2/* even when protected_patient_read.enabled is true") {
        rest_server_config cfg;
        cfg.bind_address = "127.0.0.1";
        cfg.port = reserve_port();
        cfg.concurrency = 2;
        cfg.enable_rest_api = true;
        cfg.protected_patient_read = make_valid_protected_config();

        rest_server srv(cfg);
        std::thread sync_thread([&]() { srv.start(); });
        for (int i = 0; i < 100 && !srv.is_running(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(srv.is_running());
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        const auto resp = http_request(cfg.port, "GET", "/api/v2/dashboard/counts");
        CHECK(status_line(resp) == "HTTP/1.1 404 Not Found");
        srv.stop();
        sync_thread.join();
    }

    SECTION("start_async() with enable_rest_api=false never registers /api/v2/*") {
        rest_server_config cfg;
        cfg.bind_address = "127.0.0.1";
        cfg.port = reserve_port();
        cfg.concurrency = 2;
        cfg.enable_rest_api = false;
        cfg.protected_patient_read = make_valid_protected_config();

        rest_server srv(cfg);
        srv.set_oauth2_middleware(make_oauth());
        srv.start_async();
        REQUIRE(srv.is_running());

        const auto tok = make_token("U1", "sess-rest-off", true, now + 3600);
        const auto resp = http_request(cfg.port, "GET", "/api/v2/patients", tok);
        CHECK(status_line(resp) == "HTTP/1.1 404 Not Found");
        srv.stop();
    }

    SECTION("start_async() protected mode fails closed on missing OAuth2, missing exp, missing policy, and closes legacy patient/QIDO routes while preserving STOW-RS POST") {
        // Missing OAuth2 -> 401 fail-closed
        {
            rest_server_config cfg;
            cfg.bind_address = "127.0.0.1";
            cfg.port = reserve_port();
            cfg.concurrency = 2;
            cfg.protected_patient_read = make_valid_protected_config();
            rest_server srv(cfg);
            srv.start_async();
            REQUIRE(srv.is_running());

            const auto r_v2 = http_request(cfg.port, "GET", "/api/v2/dashboard/counts");
            CHECK(status_line(r_v2) == "HTTP/1.1 401 Unauthorized");
            CHECK(r_v2.find("Cache-Control: no-store") != std::string::npos);
            srv.stop();
        }

        // Full OAuth2 + policy enabled, external disclosure still disabled (W05)
        {
            rest_server_config cfg;
            cfg.bind_address = "127.0.0.1";
            cfg.port = reserve_port();
            cfg.concurrency = 2;
            cfg.cors_allowed_origins = "https://viewer.example.test";
            cfg.protected_patient_read = make_valid_protected_config();

            rest_server srv(cfg);
            srv.set_oauth2_middleware(make_oauth());
            auto policy = std::make_shared<test_disclosure_policy>("synthetic_1");
            srv.set_patient_disclosure_policy(policy);
            srv.start_async();
            REQUIRE(srv.is_running());

            const auto tok_no_exp = make_token("U1", "sess-noexp", false, 0);
            const auto r_noexp = http_request(cfg.port, "GET", "/api/v2/dashboard/counts", tok_no_exp);
            CHECK(status_line(r_noexp) == "HTTP/1.1 401 Unauthorized");
            CHECK(r_noexp.find("Cache-Control: no-store") != std::string::npos);

            const auto tok_bad_purpose = make_token("U1", "sess-badp", true, now + 3600, "export");
            const auto r_badp = http_request(cfg.port, "GET", "/api/v2/dashboard/counts", tok_bad_purpose);
            CHECK(status_line(r_badp) == "HTTP/1.1 403 Forbidden");

            const auto tok_valid = make_token("U1", "sess-valid", true, now + 3600);
            const auto r_ok_gate = http_request(cfg.port, "GET", "/api/v2/dashboard/counts", tok_valid);
            // Passes rest_gate and fails closed at W05 DISCLOSURE_DISABLED with 0 PHI bytes
            CHECK(status_line(r_ok_gate) == "HTTP/1.1 503 Service Unavailable");
            CHECK(r_ok_gate.find("DISCLOSURE_DISABLED") != std::string::npos);
            CHECK(r_ok_gate.find("Cache-Control: no-store") != std::string::npos);
            CHECK(r_ok_gate.find("X-PACS-Contract-Version: 2.0") != std::string::npos);
            CHECK(r_ok_gate.find("X-PACS-Request-Ref:") != std::string::npos);
            CHECK(r_ok_gate.find("X-PACS-Release-Ref:") == std::string::npos);
            CHECK(r_ok_gate.find("SAMPLE^A") == std::string::npos);

            // Legacy /api/v1/patients and direct QIDO GET are closed (403 ROUTE_CLOSED)
            const auto r_legacy = http_request(cfg.port, "GET", "/api/v1/patients", tok_valid);
            CHECK(status_line(r_legacy) == "HTTP/1.1 403 Forbidden");
            CHECK(r_legacy.find("ROUTE_CLOSED") != std::string::npos);

            const auto r_qido = http_request(cfg.port, "GET", "/dicomweb/studies", tok_valid);
            CHECK(status_line(r_qido) == "HTTP/1.1 403 Forbidden");
            CHECK(r_qido.find("ROUTE_CLOSED") != std::string::npos);

            // STOW-RS POST /dicomweb/studies is NOT blocked by ROUTE_CLOSED
            const auto r_stow = http_request(cfg.port, "POST", "/dicomweb/studies", tok_valid);
            CHECK(r_stow.find("ROUTE_CLOSED") == std::string::npos);

            // Emergency stop cuts off requests immediately
            srv.stop_protected_reads();
            CHECK(srv.protected_reads_stopped());
            const auto r_stopped = http_request(cfg.port, "GET", "/api/v2/dashboard/counts", tok_valid);
            CHECK(status_line(r_stopped) == "HTTP/1.1 503 Service Unavailable");
            CHECK(r_stopped.find("PROTECTED_READS_STOPPED") != std::string::npos);

            srv.stop();
        }
    }
}

TEST_CASE("W05 V15: concurrent interleaved subjects retain isolated contexts and zero bearer token",
          "[web][phi][w05][v15]") {
    ephemeral_rsa_signer signer;
    const auto now = current_epoch_s();

    auto make_token = [&](const std::string& sub, const std::string& jti) {
        const std::string payload =
            R"({"iss":"https://issuer.example.test","aud":"pacs","sub":")" +
            sub + R"(","jti":")" + jti + R"(","exp":)" +
            std::to_string(now + 3600) +
            R"(,"scope":"pacs.read","org":"org-pilot","purpose":"test_read","recipient":"test_client","policy_rev":"synthetic_1"})";
        return signer.sign_rs256(payload);
    };

    const std::string tok_u1 = make_token("U1", "sess-u1-iso");
    const std::string tok_u2 = make_token("U2", "sess-u2-iso");

    rest_server_config cfg;
    cfg.bind_address = "127.0.0.1";
    cfg.port = reserve_port();
    cfg.concurrency = 4;
    cfg.protected_patient_read = make_valid_protected_config();

    rest_server srv(cfg);
    oauth2_config oc;
    oc.enabled = true;
    oc.issuer = "https://issuer.example.test";
    oc.audience = "pacs";
    oc.allow_unknown_users = true;
    auto jwks = std::make_shared<jwks_provider>();
    REQUIRE(jwks->load_from_json(signer.jwks_json()));
    auto mw = std::make_shared<oauth2_middleware>(oc);
    mw->set_jwks_provider(jwks);
    srv.set_oauth2_middleware(mw);

    auto policy = std::make_shared<test_disclosure_policy>("synthetic_1");
    srv.set_patient_disclosure_policy(policy);

    std::atomic<size_t> u1_seen{0};
    std::atomic<size_t> u2_seen{0};
    std::atomic<size_t> contamination_errors{0};

    srv.set_protected_context_observer(
        [&](const verified_request_context& ctx,
            const patient_access_scope& scope) {
            // Confirm raw bearer tokens never appear inside any verified_request_context field
            const std::string combined =
                std::string(ctx.subject()) + "|" +
                std::string(ctx.session_id()) + "|" +
                std::string(ctx.organization()) + "|" +
                std::string(ctx.purpose()) + "|" +
                std::string(ctx.recipient()) + "|" +
                std::string(ctx.policy_revision()) + "|" +
                std::string(ctx.request_ref());
            if (combined.find(tok_u1) != std::string::npos ||
                combined.find(tok_u2) != std::string::npos ||
                combined.find("Bearer") != std::string::npos) {
                contamination_errors.fetch_add(1, std::memory_order_relaxed);
            }

            if (ctx.subject() == "U1") {
                u1_seen.fetch_add(1, std::memory_order_relaxed);
                if (ctx.session_id() != "sess-u1-iso" ||
                    !has_field(scope.list_fields, patient_field::patient_name)) {
                    contamination_errors.fetch_add(1, std::memory_order_relaxed);
                }
            } else if (ctx.subject() == "U2") {
                u2_seen.fetch_add(1, std::memory_order_relaxed);
                if (ctx.session_id() != "sess-u2-iso" ||
                    has_field(scope.list_fields, patient_field::patient_name)) {
                    contamination_errors.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                contamination_errors.fetch_add(1, std::memory_order_relaxed);
            }
        });

    srv.start_async();
    REQUIRE(srv.is_running());

    constexpr int kIterations = 12;
    std::vector<std::string> u1_statuses(kIterations);
    std::vector<std::string> u2_statuses(kIterations);

    std::thread t1([&]() {
        for (int i = 0; i < kIterations; ++i) {
            const auto r = http_request(
                cfg.port, "GET", "/api/v2/patients", tok_u1,
                "X-PACS-Request-Ref: req-u1-" + std::to_string(i) + "\r\n");
            u1_statuses[static_cast<size_t>(i)] = status_line(r);
        }
    });
    std::thread t2([&]() {
        for (int i = 0; i < kIterations; ++i) {
            const auto r = http_request(
                cfg.port, "GET", "/api/v2/patients", tok_u2,
                "X-PACS-Request-Ref: req-u2-" + std::to_string(i) + "\r\n");
            u2_statuses[static_cast<size_t>(i)] = status_line(r);
        }
    });

    t1.join();
    t2.join();
    srv.stop();

    for (const auto& st : u1_statuses) {
        CHECK(st == "HTTP/1.1 503 Service Unavailable");
    }
    for (const auto& st : u2_statuses) {
        CHECK(st == "HTTP/1.1 503 Service Unavailable");
    }
    CHECK(u1_seen.load() == kIterations);
    CHECK(u2_seen.load() == kIterations);
    CHECK(contamination_errors.load() == 0);
}

#endif  // PACS_WITH_DIGITAL_SIGNATURES
