// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// See the LICENSE file in the project root for full license information.
#include <catch2/catch_test_macros.hpp>

#include "kcenon/pacs/network/server_config.h"
#include "kcenon/pacs/network/v2/dicom_server_v2.h"
#include "kcenon/pacs/services/verification_scp.h"

#if defined(PACS_WITH_NETWORK_SYSTEM) && defined(PACS_WITH_TLS) && __has_include(<kcenon/network/transport_security.h>)
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#endif

using namespace kcenon::pacs::network;

#if defined(PACS_WITH_NETWORK_SYSTEM) && defined(PACS_WITH_TLS) && __has_include(<kcenon/network/transport_security.h>)
namespace {

struct temp_pem_pair {
    std::filesystem::path cert_path;
    std::filesystem::path key_path;

    ~temp_pem_pair() {
        std::error_code ec;
        std::filesystem::remove(cert_path, ec);
        std::filesystem::remove(key_path, ec);
    }
};

temp_pem_pair generate_self_signed_cert(long serial_num, const std::string& tag) {
    const auto base = std::filesystem::temp_directory_path() / ("pacs_tls_rot_" + tag);
    temp_pem_pair out{base.string() + ".crt", base.string() + ".key"};

    EVP_PKEY* pkey = ::EVP_RSA_gen(2048);
    REQUIRE(pkey != nullptr);

    X509* x509 = ::X509_new();
    REQUIRE(x509 != nullptr);
    ::X509_set_version(x509, 2);
    ::ASN1_INTEGER_set(::X509_get_serialNumber(x509), serial_num);
    ::X509_gmtime_adj(::X509_get_notBefore(x509), -60);
    ::X509_gmtime_adj(::X509_get_notAfter(x509), 3600);
    ::X509_set_pubkey(x509, pkey);

    X509_NAME* name = ::X509_get_subject_name(x509);
    ::X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                 reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    ::X509_set_issuer_name(x509, name);
    REQUIRE(::X509_sign(x509, pkey, ::EVP_sha256()) > 0);

    FILE* cf = std::fopen(out.cert_path.string().c_str(), "wb");
    REQUIRE(cf != nullptr);
    REQUIRE(::PEM_write_X509(cf, x509) == 1);
    std::fclose(cf);

    FILE* kf = std::fopen(out.key_path.string().c_str(), "wb");
    REQUIRE(kf != nullptr);
    REQUIRE(::PEM_write_PrivateKey(kf, pkey, nullptr, nullptr, 0, nullptr, nullptr) == 1);
    std::fclose(kf);

    ::X509_free(x509);
    ::EVP_PKEY_free(pkey);
    return out;
}

long probe_tls_peer_serial(std::uint16_t port) {
    SSL_CTX* ctx = ::SSL_CTX_new(::TLS_client_method());
    REQUIRE(ctx != nullptr);
    ::SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);

    long serial = -1;
    for (int attempt = 0; attempt < 20 && serial < 0; ++attempt) {
        int fd = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
        if (fd < 0) {
            break;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            SSL* ssl = ::SSL_new(ctx);
            ::SSL_set_fd(ssl, fd);
            if (::SSL_connect(ssl) == 1) {
                X509* peer = ::SSL_get_peer_certificate(ssl);
                if (peer) {
                    serial = ::ASN1_INTEGER_get(::X509_get_serialNumber(peer));
                    ::X509_free(peer);
                }
                ::SSL_shutdown(ssl);
            }
            ::SSL_free(ssl);
        }
#ifdef _WIN32
        ::closesocket(fd);
#else
        ::close(fd);
#endif
        if (serial < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    ::SSL_CTX_free(ctx);
    return serial;
}

}  // namespace
#endif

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

#if defined(PACS_WITH_TLS) && __has_include(<kcenon/network/transport_security.h>)

TEST_CASE("dicom_server_v2::reload_tls hot-swaps active server certificate and rejects mode changes",
          "[tls][rotation][server_v2]") {
    auto cert_a = generate_self_signed_cert(101, "dicom_a");
    auto cert_b = generate_self_signed_cert(202, "dicom_b");

    server_config cfg;
    cfg.ae_title = "TLS_ROT_LIVE";
    cfg.port = 11463;
    cfg.tls.enabled = true;
    cfg.tls.verify_peer = false;
    cfg.tls.cert_path = cert_a.cert_path;
    cfg.tls.key_path = cert_a.key_path;

    v2::dicom_server_v2 server(cfg);
    server.register_service(std::make_shared<kcenon::pacs::services::verification_scp>());
    REQUIRE(server.start().is_ok());

    CHECK(probe_tls_peer_serial(cfg.port) == 101);

    // Hot-swap to certificate B (serial 202)
    tls_config next_tls = cfg.tls;
    next_tls.cert_path = cert_b.cert_path;
    next_tls.key_path = cert_b.key_path;
    REQUIRE(server.reload_tls(next_tls).is_ok());
    CHECK(probe_tls_peer_serial(cfg.port) == 202);

    // Changing verify_peer mode at runtime must be rejected
    tls_config bad_mode = next_tls;
    bad_mode.verify_peer = true;
    bad_mode.ca_path = cert_b.cert_path;
    CHECK(server.reload_tls(bad_mode).is_err());

    // Invalid cert path must fail and keep serving cert B (202)
    tls_config bad_path = next_tls;
    bad_path.cert_path = "/nonexistent/bad_cert.pem";
    CHECK(server.reload_tls(bad_path).is_err());
    CHECK(probe_tls_peer_serial(cfg.port) == 202);

    server.stop();
}

#endif  // PACS_WITH_TLS
#endif  // PACS_WITH_NETWORK_SYSTEM
