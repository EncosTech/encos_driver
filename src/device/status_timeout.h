// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <stdexcept>

#include "platform/sync.h"

namespace encos::detail {

inline bool StatusExpired(std::chrono::steady_clock::time_point now,
                          std::chrono::steady_clock::time_point received,
                          std::chrono::milliseconds timeout) {
    return timeout.count() > 0 &&
           std::chrono::ceil<std::chrono::milliseconds>(now - received) > timeout;
}

// 缩短时立即清理，延长或关闭时也不允许旧窗口已经过期的数据重新生效。
template <typename Impl>
void ConfigureStatusTimeout(Impl& impl, std::chrono::milliseconds timeout) {
    if (timeout.count() < 0) {
        throw std::invalid_argument("Status timeout must be non-negative");
    }
    platform::LockGuard<platform::Mutex> lock(impl.status_mutex);
    const auto now = std::chrono::steady_clock::now();
    impl.ExpireStatusLocked(now);
    impl.state_timeout = timeout;
    impl.ExpireStatusLocked(now);
}

}  // namespace encos::detail
