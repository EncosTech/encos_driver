// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
namespace encos::ethernet {
// 订阅意向与板端已应用状态分开。全零请求保留原管理协议。
struct TsnSubscription {
    bool host_gate = false;
    uint16_t window_bp = 0;
    uint32_t period_us = 0, guard_us = 0, phase_us = UINT32_MAX;
    // 仅供主机区分显式关闭和沿用原命令，不写入 EMM1 报文。
    bool explicit_gate_off = false;
    uint32_t sample_every = 0;  ///< PC 侧记录级采样间隔，不写入 EMM1。
};
/** @brief 已校验的管理协议CAN错误快照。 */
struct CanError {
    uint32_t sequence = 0, uptime = 0, channel = 0, flags = 0, psr = 0, ecr = 0, count = 0,
             merged = 0, recovered = 0;
};
/** @brief 校验长度、版本、设备身份及通道；不接受EMR1数据包。 */
std::optional<CanError> DecodeCanError(const uint8_t* data, std::size_t size,
                                       const std::array<uint8_t, 16>& identity);
}  // namespace encos::ethernet
