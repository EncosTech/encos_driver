// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <sys/types.h>

#include "adapter/pin_sample.h"

namespace encos::ethernet {
/** @brief 由单个 Ethernet adapter 持有的对时进程和单调钟至 PHC 的校准点。 */
class PinClockSession {
public:
    /** @brief 复用适配器控制套接字并核对网卡、PHC 和 GM 身份。 */
    PinClockSession(const std::string& helper, const std::string& interface, int phc, int udp);
    ~PinClockSession();
    PinClockSession(const PinClockSession&) = delete;
    PinClockSession& operator=(const PinClockSession&) = delete;
    using Deliver = std::function<void(const PinSample&)>;
    /** @brief 在相邻校准点之间换算 PC 时间戳。 */
    void Submit(const PinSample& sample, const Deliver& deliver);
    /** @brief 读取新校准点并交付可结算的采样。 */
    void Poll(const Deliver& deliver);
    /** @brief 失锁或退出时按已有有效位交付挂起的采样。 */
    void Flush(const Deliver& deliver);

private:
    friend class PinClockSessionTestAccess;
    PinClockSession() = default;
    static std::string InstalledHelper(const std::string& bundled);
    struct Anchor {
        uint64_t mono, phc, span;
    };
    void Close();
    void Settle(const Deliver& deliver, uint64_t now);
    int fd_ = -1;
    pid_t child_ = -1;
    std::array<uint8_t, 8> gm_{};
    std::deque<Anchor> anchors_;
    std::deque<PinSample> pending_;
};
}  // namespace encos::ethernet
