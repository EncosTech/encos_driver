// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include <array>
#include <string>
#include <vector>

#include "xdp_shared.h"
namespace encos::ethernet {
using RxQueues = std::vector<unsigned>;
RxQueues ValidateRxQueues(RxQueues ids);
RxQueues ReadRxQueues(const std::string& name, unsigned index);
void CheckRxQueues(const std::string& name, unsigned index, const RxQueues& expected);

/** @brief 静态复制或动态接收的队列描述符，依次为 XSK 和 UMEM。 */
struct XdpFds {
    std::array<int, 2> values{-1, -1};
    XdpFds() = default;
    ~XdpFds();
    XdpFds(XdpFds&& other) noexcept;
    XdpFds(const XdpFds&) = delete;
    XdpFds& operator=(const XdpFds&) = delete;
};

enum class XdpOp : unsigned { Prepare, Manifest, Queue, Ready, Active, Error };
/** @brief 私有 SOCK_SEQPACKET 协议，版本和长度必须完全一致。 */
struct XdpMessage {
    static constexpr unsigned kVersion = 2;
    unsigned version = kVersion;
    XdpOp op;
    unsigned ifindex;
    unsigned id;
    encos_xdp_request request{};
    unsigned count{};
    std::array<unsigned, ENCOS_XDP_MAX_QUEUES> ids{};
    char error[320]{};
    XdpMessage(XdpOp op, unsigned index, unsigned id = 0) : op(op), ifindex(index), id(id) {}
};
XdpMessage QueueList(unsigned index, const RxQueues& ids);
void SendXdpMessage(int control, const XdpMessage& packet, const int* fds = nullptr,
                    unsigned count = 0);
XdpMessage ReceiveXdpMessage(int control, XdpOp op, unsigned index, int timeout_ms = 5000);
void ReceiveQueueList(int control, unsigned index, const RxQueues& expected);
XdpFds ReceiveQueue(int control, unsigned index, unsigned id);
}  // namespace encos::ethernet
