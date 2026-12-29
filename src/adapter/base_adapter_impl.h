// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <string>

#include "adapter/base_adapter.h"
#include "adapter_route_domain.h"
#include "platform/sync.h"
#include "utils/tracy.h"

namespace encos {

struct BaseAdapter::Impl {
    void OnMessage(BaseAdapter& owner, const MotorMessages& messages,
                   const std::function<void(std::size_t)>& after_delivery = {});

    struct PinDispatch;
    std::shared_ptr<PinDispatch> pin_dispatch;
    std::function<std::optional<std::size_t>(int, int)> pdo_bus_validator;
    std::chrono::microseconds pdo_cycle_period{};

    mutable platform::Mutex statistics_mutex;
    std::optional<AdapterStatistics> statistics;
    std::vector<std::optional<std::chrono::steady_clock::time_point>> statistics_times;
    std::uint64_t statistics_stale_ms = 0;

    AdapterRouteDomain route_domain;
    std::atomic<std::size_t> unknown_bus_drop_count{0};
    platform::Mutex receive_mutex;
    std::function<void(const MotorMessages&)> relay_raw_callback;
    platform::Mutex relay_raw_callback_mutex;
    std::string interface_name;
    LoggerPtr logger_;
    ENCOS_TRACY_LOCKABLE(platform::RecursiveMutex, submit_mutex, "Adapter::submit_mutex");
    bool default_sync_mode = false;
};

}  // namespace encos
