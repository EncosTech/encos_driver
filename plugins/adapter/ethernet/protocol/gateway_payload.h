// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include <array>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "device/motor/types.h"
#include "utils/emr2/relay_frame.h"
namespace encos::ethernet {
enum class TimestampEvent : uint8_t {
    PinRx = 1,
    CanTxSuccess = 2,
    CanFeedbackRx = 3,
    PoutTxSuccess = 4
};
/** PIN 时间戳报告；session/sequence 均属于原始下行包。 */
struct PinReport {
    uint32_t session = 0, sequence = 0;
    uint64_t timestamp_ns = 0;
    std::array<uint8_t, 8> gm_id{};
    uint8_t port = 0;
    bool valid = false, synchronized = false;
};

/** @brief 指向同次 Receive 返回的单条反馈，记录索引在去除无效总线前计算。 */
struct ReceivedPinSample {
    std::size_t index;
    uint32_t session;
    RelayPinSampleReply reply;
    uint64_t received_ns = 0;
};

/** @brief 单个 EMR1 UDP 载荷可容纳的最大 CAN 记录数。 */
inline constexpr std::size_t kMaxPayloadMessages = 80;
/** @brief 将不超过 80 条 CAN 记录编码为 EMR1 UDP 载荷。 */
std::vector<uint8_t> EncodePayload(const MotorMessages& messages);
/** @brief 完整校验板端单个 EMR1/EMR2 载荷，失败时不返回部分记录。 */
std::optional<MotorMessages> DecodePayload(const uint8_t* data, std::size_t size,
                                           std::optional<PinReport>* report = nullptr,
                                           std::vector<ReceivedPinSample>* samples = nullptr);
}  // namespace encos::ethernet
