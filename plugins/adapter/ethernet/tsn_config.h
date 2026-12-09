// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <cmath>
#include <stdexcept>
#include <string>

#include "adapter/adapter_extend.h"
#include "protocol/management_protocol.h"

namespace encos::ethernet {
/** @brief 读取门控和采样配置，校验范围并应用省略字段的默认值。 */
inline void from_json(const nlohmann::json& cfg, TsnSubscription& out) {
    if (!cfg.is_object())
        throw std::invalid_argument("Ethernet tsn must be an object");
    for (const auto& item : cfg.items()) {
        const auto& key = item.key();
        if (key != "enabled" && key != "period_us" && key != "motor_window_bp" &&
            key != "guard_us" && key != "phase_us" && key != "sample_every")
            throw std::invalid_argument("Unknown Ethernet tsn field: " + key);
    }
    const auto number = [&](const char* key, uint32_t fallback, uint32_t maximum) {
        if (!cfg.contains(key))
            return fallback;
        const auto& value = cfg.at(key);
        // Node SDK 会把 JS Number 编码成 double；所有允许的 u32 均能精确表示。
        const double n = value.is_number() ? value.get<double>() : -1;
        if (!(n >= 0 && n <= maximum) || std::trunc(n) != n)
            throw std::invalid_argument(std::string("Invalid Ethernet tsn integer: ") + key);
        return static_cast<uint32_t>(n);
    };
    TsnSubscription tsn;
    tsn.host_gate = cfg.value("enabled", false);
    tsn.explicit_gate_off = cfg.contains("enabled") && !tsn.host_gate;
    if (tsn.host_gate) {
        tsn.period_us = number("period_us", 1000, 1000000);
        tsn.window_bp = static_cast<uint16_t>(number("motor_window_bp", 5500, 9999));
        tsn.guard_us = number("guard_us", 50, tsn.period_us);
        tsn.phase_us = number("phase_us", UINT32_MAX, tsn.period_us ? tsn.period_us - 1 : 0);
        const uint64_t cycle_ns = uint64_t(tsn.period_us) * 1000;
        const uint64_t motor_ns = cycle_ns * tsn.window_bp / 10000;
        if (!motor_ns || motor_ns + uint64_t(tsn.guard_us) * 1000 >= cycle_ns)
            throw std::invalid_argument(
                "Ethernet tsn requires a nonempty motor and background window");
    }
    tsn.sample_every = number("sample_every", 0, UINT32_MAX);
    out = tsn;
}

/** @brief 从适配器级 extend.tsn 读取整个物理接口共享的配置。 */
inline TsnSubscription ReadTsnConfig(const AdapterExtend& extend) {
    for (const auto& bus : extend.DeclaredBuses()) {
        if (extend.BusOverride(bus.first, bus.second)->contains("tsn"))
            throw std::invalid_argument("Ethernet tsn belongs at adapter level, outside buses");
    }
    return extend.Common().value("tsn", TsnSubscription{});
}
}  // namespace encos::ethernet
