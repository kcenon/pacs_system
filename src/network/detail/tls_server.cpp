// BSD 3-Clause License
// See the LICENSE file in the project root for full license information.
#include "kcenon/pacs/network/detail/tls_server.h"

#if defined(PACS_WITH_NETWORK_SYSTEM) && defined(PACS_WITH_TLS)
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

} // namespace kcenon::pacs::network::detail
#else
namespace kcenon::pacs::network::detail {
Result<std::shared_ptr<kcenon::network::interfaces::i_protocol_server>>
make_tls_server(const server_config&) {
    return error_info{"TLS server requires OpenSSL and network_system"};
}
}
#endif
