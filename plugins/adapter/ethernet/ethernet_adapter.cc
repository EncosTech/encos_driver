// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "ethernet_adapter.h"
#ifdef __linux__
#include "transport/linux/xdp.h"
#endif
namespace encos {
BaseAdapter* CreateEthernetAdapterStatic(const std::string& name, const std::string& logger,
                                         LogLevel level) {
    // 委托给 extend 入口，使默认时序只在 GatewayCanTiming 中声明一次
    return CreateEthernetAdapterStaticWithExtend(name, logger, level, "");
}

BaseAdapter* CreateEthernetAdapterStaticWithExtend(const std::string& name,
                                                   const std::string& logger, LogLevel level,
                                                   const std::string& extend_json) {
    return new EthernetBaseAdapter(name, logger, level, AdapterExtend::Parse(extend_json),
#ifdef __linux__
                                   ethernet::CreateXdpTransport
#else
                                   ethernet::CreateUdpTransport
#endif
    );
}

}  // namespace encos
