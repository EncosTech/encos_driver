// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <cstdint>

namespace encos {

/** @brief Ethernet 已投递的单帧采样，数组下标 0 至 7 对应 T1 至 T8。 */
struct PinSample {
    int slave_id = 0;
    std::array<std::uint8_t, 16> gateway_id{};
    std::uint8_t origin_bus = 0, origin_flags = 0, feedback_bus = 0, feedback_flags = 0;
    std::uint32_t origin_id = 0, feedback_id = 0;
    std::array<std::uint8_t, 8> gm_id{};
    /** T1、T2、T7、T8 使用 PC 单调时钟，T3、T5、T6 使用网关交换机 RTC，T4 使用原 CAN 通道的 TSU。
     */
    std::array<std::uint64_t, 8> raw_ns{};
    /** 位 i 为 1 表示 gm_ns[i] 已换算到 gm_id 标识的主时钟。 */
    std::uint8_t gm_valid = 0;
    std::array<std::uint64_t, 8> gm_ns{};
};

}  // namespace encos
