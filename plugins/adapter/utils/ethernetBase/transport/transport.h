// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include <memory>
#include <stdexcept>

#ifdef __linux__
#include "utils/ethernetBase/transport/linux/tsn_clock.h"
#endif
#include "utils/emr2/relay_frame.h"
#include "utils/ethernetBase/protocol/ipv4.h"
#include "utils/ethernetBase/protocol/management_protocol.h"
namespace encos::ethernet {
/** @brief 数据通道：支持 AF_XDP 和普通 UDP。 */
class Transport {
public:
    virtual ~Transport() = default;
    virtual bool Send(unsigned slave, const MotorMessages& messages) = 0;
    /** @brief 发送一个已编码的数据报；失败时调用方只重试当前报文。 */
    virtual bool SendPayload(unsigned slave, const std::vector<uint8_t>& payload) {
        const auto frames = DecodeRelayPackets(payload);
        if (!frames || frames->size() != 1 || frames->front().protocol != RelayProtocol::Emr1)
            return false;
        MotorMessages messages;
        for (const auto& record : frames->front().records)
            messages.push_back(record.message);
        return Send(slave, messages);
    }
    /** @brief 在已建立的数据会话中设置或核实主机门控。 */
    virtual std::string ConfigureGate(TsnSubscription&) {
        throw std::runtime_error("Ethernet TSN gating requires Linux TAPRIO");
    }
    /** @brief 向适配器交付单独的 PIN 报告。 */
#ifdef __linux__
    /** @brief 核对本地 PHC 能力，建立适配器私有的采样对时会话。 */
    virtual std::unique_ptr<PinClockSession> OpenPinClock() {
        throw std::runtime_error("Ethernet PIN sampling requires a hardware timestamp clock");
    }
#endif
    virtual MotorMessages Receive(std::vector<ReceivedPinSample>* samples = nullptr) = 0;
    virtual void Wait(int milliseconds) = 0;
    virtual void Notify() = 0;
};
/** @brief 配置主机为192.168.100.254/24并启用指定网卡。 */
class HostInterface {
public:
    virtual ~HostInterface() = default;
    virtual void ValidateRoute(const std::string& destination) const = 0;
};
std::unique_ptr<HostInterface> ConfigureHostInterface(const std::string& interface_name,
                                                      bool exclusive = false);
/** @brief 创建数据通道；multi决定总线索引是否带从站ID。 */
std::unique_ptr<Transport> CreateUdpTransport(const std::vector<Endpoint>& endpoints, bool multi);
using TransportFactory = decltype(&CreateUdpTransport);
}  // namespace encos::ethernet
