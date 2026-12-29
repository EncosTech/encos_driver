// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "ethernet_udp_adapter.h"
namespace encos {
BaseAdapter* CreateEthernetUdpAdapterStatic(const std::string& name, const std::string& logger,
                                            LogLevel level) {
    // 委托给 extend 入口，使默认时序只在 GatewayCanTiming 中声明一次
    return CreateEthernetUdpAdapterStaticWithExtend(name, logger, level, "");
}

BaseAdapter* CreateEthernetUdpAdapterStaticWithExtend(const std::string& name,
                                                      const std::string& logger, LogLevel level,
                                                      const std::string& extend_json) {
    return new EthernetBaseAdapter(name, logger, level, AdapterExtend::Parse(extend_json),
                                   ethernet::CreateUdpTransport);
}

}  // namespace encos
