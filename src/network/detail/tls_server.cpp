// BSD 3-Clause License
// See the LICENSE file in the project root for full license information.
#include "kcenon/pacs/network/detail/tls_server.h"

#if defined(PACS_WITH_NETWORK_SYSTEM) && defined(PACS_WITH_TLS)
#if !__has_include(<kcenon/network/transport_security.h>)
#error "pacs_system TLS server requires kcenon/network_system v1.0.0+ (<kcenon/network/transport_security.h>)"
#endif
#include <kcenon/network/facade/tcp_facade.h>
#include <kcenon/network/interfaces/i_protocol_server.h>
#include <kcenon/network/transport_security.h>

#include <filesystem>

namespace kcenon::pacs::network::detail {

Result<std::shared_ptr<kcenon::network::interfaces::i_protocol_server>>
make_tls_server(const server_config& config) {
    if (!config.tls.is_valid()) {
        return error_info{"TLS configuration failed: certificate and private key paths are required"};
    }
    if (!std::filesystem::exists(config.tls.cert_path)) {
        return error_info{"TLS configuration failed: certificate file not found: "
                          + config.tls.cert_path.string()};
    }
    if (!std::filesystem::exists(config.tls.key_path)) {
        return error_info{"TLS configuration failed: private key file not found: "
                          + config.tls.key_path.string()};
    }
    if (config.tls.verify_peer && config.tls.ca_path.empty()) {
        return error_info{"TLS configuration failed: verify_peer requires a non-empty ca_path"};
    }
    if (!config.tls.ca_path.empty() && !std::filesystem::exists(config.tls.ca_path)) {
        return error_info{"TLS configuration failed: CA bundle file not found: "
                          + config.tls.ca_path.string()};
    }

    kcenon::network::tls_policy_config pol{};
    pol.cert_chain_path = config.tls.cert_path.string();
    pol.private_key_path = config.tls.key_path.string();
    if (!config.tls.ca_path.empty()) {
        pol.ca_bundle_path = config.tls.ca_path.string();
    }
    pol.profile = (config.tls.min_version == tls_config::tls_version::v1_3)
        ? kcenon::network::tls_profile::messaging_tls13
        : kcenon::network::tls_profile::standard_tls12;

    auto sec = config.tls.verify_peer
        ? kcenon::network::transport_security::tls_strict(std::move(pol))
        : kcenon::network::transport_security::insecure_no_verification(std::move(pol));

    auto server_res = kcenon::network::facade::tcp_facade::create_server_secure(
        config.ae_title, "0.0.0.0", config.port, std::move(sec));
    if (!server_res.is_ok()) {
        return error_info{"TLS configuration failed: " + server_res.error().message};
    }
    return std::move(server_res.value());
}

VoidResult reload_tls_server(
    kcenon::network::interfaces::i_protocol_server& server,
    const tls_config& new_tls) {
    if (!new_tls.enabled || !new_tls.is_valid()) {
        return error_info{"TLS reload failed: enabled tls_config with certificate and private key paths is required"};
    }
    if (!std::filesystem::exists(new_tls.cert_path)) {
        return error_info{"TLS reload failed: certificate file not found: "
                          + new_tls.cert_path.string()};
    }
    if (!std::filesystem::exists(new_tls.key_path)) {
        return error_info{"TLS reload failed: private key file not found: "
                          + new_tls.key_path.string()};
    }
    if (new_tls.verify_peer && new_tls.ca_path.empty()) {
        return error_info{"TLS reload failed: verify_peer requires a non-empty ca_path"};
    }
    if (!new_tls.ca_path.empty() && !std::filesystem::exists(new_tls.ca_path)) {
        return error_info{"TLS reload failed: CA bundle file not found: "
                          + new_tls.ca_path.string()};
    }

    kcenon::network::tls_policy_config pol{};
    pol.cert_chain_path = new_tls.cert_path.string();
    pol.private_key_path = new_tls.key_path.string();
    if (!new_tls.ca_path.empty()) {
        pol.ca_bundle_path = new_tls.ca_path.string();
    }
    pol.profile = (new_tls.min_version == tls_config::tls_version::v1_3)
        ? kcenon::network::tls_profile::messaging_tls13
        : kcenon::network::tls_profile::standard_tls12;

    if constexpr (requires(kcenon::network::interfaces::i_protocol_server& s,
                           const kcenon::network::tls_policy_config& p) {
                      s.reload_tls(p);
                  }) {
        auto res = server.reload_tls(pol);
        if (!res.is_ok()) {
            return error_info{"TLS reload failed: " + res.error().message};
        }
        return ok();
    } else {
        return error_info{"TLS reload is not supported by the linked network_system version"};
    }
}

}  // namespace kcenon::pacs::network::detail
#else
namespace kcenon::pacs::network::detail {
Result<std::shared_ptr<kcenon::network::interfaces::i_protocol_server>>
make_tls_server(const server_config&) {
    return error_info{"TLS server requires OpenSSL and network_system"};
}
VoidResult reload_tls_server(
    kcenon::network::interfaces::i_protocol_server&,
    const tls_config&) {
    return error_info{"TLS reload requires OpenSSL and network_system"};
}
}  // namespace kcenon::pacs::network::detail
#endif
