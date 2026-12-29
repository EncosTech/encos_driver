// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <functional>
#include <memory>

#include "device/battery/battery.h"
#include "platform/sync.h"

namespace encos {

struct Battery::Impl {
    bool OnMessage(const MotorPackMsg& message);
    BatteryStatus GetStatusSnapshot();
    void SendPassiveCommands(const BatteryPassiveCommands& commands);

    uint16_t idx = 0;
    Bus* bus = nullptr;
    std::function<void(const MotorPackMsg&)> writer;
    LoggerPtr logger_;
    std::chrono::steady_clock::time_point last_state_update{};
    std::chrono::steady_clock::time_point last_temp_update{};
    std::chrono::steady_clock::time_point last_error_update{};
    std::chrono::steady_clock::time_point last_active_commands_update{};
    bool received_error = false;
    BatteryStatus current_status{};
    std::function<void(const BatteryStatus&)> on_status;
    void ExpireStatusLocked(std::chrono::steady_clock::time_point now);
    std::chrono::milliseconds state_timeout{1000};
    platform::Mutex status_mutex;
    platform::Mutex command_mutex;
};

}  // namespace encos
