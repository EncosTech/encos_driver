// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "ethernet/transport/linux/xdp.h"
#include "platform/os.h"
#include "utils/ethernetBase/transport/transport.h"
namespace encos::ethernet {
std::unique_ptr<Transport> CreateXdpTransport(const std::vector<Endpoint>& endpoints, bool multi) {
#ifdef ENCOS_STATIC_MODE
    const std::string broker;
#else
    const auto broker = (platform::PluginDir() / "EthernetXdpBrokerExecutable").string();
#endif
    if (multi)
        return std::make_unique<XdpTransport>(endpoints, broker);
    return std::make_unique<XdpTransport>(endpoints.at(0), broker);
}
}  // namespace encos::ethernet
