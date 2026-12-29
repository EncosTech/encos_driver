// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include <chrono>
#include <deque>
#include <utility>

#include "device/motor/types.h"
namespace encos::ethernet {
inline uint64_t MonotonicTimeNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
struct QueuedPinSelection {
    std::size_t first = 0;
    uint64_t enqueued_ns = 0;
};
/** @brief 有界发送队列；按提交顺序保留同步批次边界。调用者负责加锁。 */
class TransmitQueue {
public:
    /** @brief 整批入队；容量不足或通道非法时不改变队列。 */
    bool Push(MotorMessages messages, uint32_t sample_every = 0) {
        if (messages.size() > 4096 - size_)
            return false;
        for (const auto& message : messages)
            if (message.bus_idx < 0 || message.bus_idx >= 8)
                return false;
        if (messages.empty())
            return true;
        batches_.push_back({std::move(messages), {}});
        auto& batch = batches_.back();
        size_ += batch.messages.size();
        if (sample_every) {
            batch.sampling.first = sample_every - 1 - phase_;
            if (batch.sampling.first < batch.messages.size())
                batch.sampling.enqueued_ns = MonotonicTimeNs();
            phase_ = (uint64_t(phase_) + batch.messages.size()) % sample_every;
        }
        return true;
    }
    /** @brief 取出最早提交的完整批次。 */
    MotorMessages Pop(QueuedPinSelection* selection = nullptr) {
        if (batches_.empty())
            return {};
        auto batch = std::move(batches_.front());
        batches_.pop_front();
        size_ -= batch.messages.size();
        if (selection)
            *selection = batch.sampling;
        return std::move(batch.messages);
    }
    /** @brief 查询剩余容量；调用者负责加锁。 */
    std::size_t Available() const {
        return 4096 - size_;
    }
    /** @brief 查询是否为空。 */
    bool Empty() const {
        return size_ == 0;
    }

private:
    struct Batch {
        MotorMessages messages;
        QueuedPinSelection sampling;
    };
    std::deque<Batch> batches_;
    std::size_t size_ = 0;
    uint32_t phase_ = 0;
};
}  // namespace encos::ethernet
