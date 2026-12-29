// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include "transport.h"
#ifdef __linux__
#include <mutex>

#include "linux/helper_process.h"
#include "linux/network_control.h"
#endif
namespace encos::ethernet {
/** @brief 网卡级控制功能由 UDP 和 AF_XDP 共用。 */
class InterfaceTransport : public Transport {
public:
#ifdef __linux__
    explicit InterfaceTransport(const std::vector<Endpoint>& endpoints);
    std::string ConfigureGate(TsnSubscription& tsn) override;
    std::unique_ptr<PinClockSession> OpenPinClock() override;

private:
    Endpoint endpoint_;
    unsigned index_;
    std::vector<std::string> addresses_;
    std::mutex gate_mutex_;
#ifdef ENCOS_STATIC_MODE
    std::unique_ptr<GateSession> gate_;
#else
    std::unique_ptr<HelperProcess> helper_;
#endif
#else
    explicit InterfaceTransport(const std::vector<Endpoint>&) {}
#endif
};
}  // namespace encos::ethernet
