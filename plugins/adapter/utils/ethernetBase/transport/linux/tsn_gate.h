// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "external/json.hpp"
#include "utils/ethernetBase/protocol/management_protocol.h"

namespace encos::ethernet {
/** @brief 通过网络辅助进程 的私有套接字请求门表，并核对接口与实际配置。 */
uint32_t RequestTsnGate(int fd, const std::string& interface_name, unsigned ifindex,
                        const TsnSubscription& tsn, const std::vector<std::string>& gateways,
                        uint16_t port, std::string* mode = nullptr);

/** @brief 构建物理接口会话的门控请求，供静态和动态传输共用。 */
nlohmann::json MakeGateRequest(const std::string& interface_name, const TsnSubscription& tsn,
                               const std::vector<std::string>& gateways, uint16_t port);
}  // namespace encos::ethernet
