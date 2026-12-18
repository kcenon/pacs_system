// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
// See the LICENSE file in the project root for full license information.
#pragma once

#include "kcenon/pacs/core/result.h"
#include "kcenon/pacs/network/server_config.h"
#include <memory>

namespace kcenon::network::interfaces { class i_protocol_server; }
namespace kcenon::pacs::network::detail {
// PACS adapter delegating TLS server creation to network_system v1.0.0 tcp_facade.
[[nodiscard]] Result<std::shared_ptr<kcenon::network::interfaces::i_protocol_server>>
make_tls_server(const server_config& config);

// Hot-reload TLS credentials on a running network_system TLS server (Wave 1-C).
[[nodiscard]] VoidResult reload_tls_server(
    kcenon::network::interfaces::i_protocol_server& server,
    const tls_config& new_tls);
}
