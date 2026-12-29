// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include <algorithm>
#include <map>
#include <unordered_map>
#include <xdp/xsk.h>

#include "utils/ethernetBase/protocol/ipv4.h"

namespace encos::ethernet {
/** @brief 按描述符数限制单轮开销，预算用完后从下一队列继续。 */
template <class Drain>
void PollRxQueues(std::size_t size, std::size_t& next, Drain drain) {
    unsigned remaining = 64;
    for (std::size_t visited = 0; visited < size && remaining; ++visited) {
        auto current = next;
        next = (next + 1) % size;
        remaining -= drain(current, std::min(remaining, size == 1 ? 64U : 16U));
    }
}
struct XdpRxStats {
    uint64_t packets = 0, records = 0, invalid = 0;
    XdpRxStats& operator+=(const XdpRxStats& other) {
        packets += other.packets;
        records += other.records;
        invalid += other.invalid;
        return *this;
    }
};
/** @brief 单队列的用户态游标和帧归还列表，只有队列 0 使用 TX。 */
struct XdpRings {
    xsk_ring_cons rx{}, completion{};
    xsk_ring_prod tx{}, fill{};
    std::vector<uint64_t> free_tx, pending_fill;
    XdpRxStats stats;
    void Reap();
};
/** @brief 多队列共用的来源校验、总线路由和采样关联。 */
struct XdpReceiver {
    bool multi = false;
    bool collect_stats = false;
    std::map<unsigned, Route> routes;
    std::unordered_map<uint32_t, unsigned> sources;
    std::array<uint64_t, 8> rx_statuses{};
    unsigned Drain(XdpRings& q, const void* memory, unsigned quota, MotorMessages& result,
                   std::vector<ReceivedPinSample>* samples);
};
}  // namespace encos::ethernet
