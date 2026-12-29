// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <functional>
#include <memory>

#include "device/imu/imu.h"
#include "platform/sync.h"
#include "protocol/route_ids.h"

namespace encos {

struct Imu::Impl {
    bool OnMessage(const MotorPackMsg& message);
    ImuStatus GetStatusSnapshot();

    uint16_t idx = 0;
    Bus* bus = nullptr;
    std::function<void(const MotorPackMsg&)> writer;
    LoggerPtr logger_;
    std::chrono::steady_clock::time_point last_acceleration_update{};
    std::chrono::steady_clock::time_point last_angular_velocity_update{};
    std::chrono::steady_clock::time_point last_euler_angle_update{};
    std::chrono::steady_clock::time_point last_quaternion_update{};
    ImuStatus current_status{};
    std::function<void(const ImuStatus&)> on_status;
    void ExpireStatusLocked(std::chrono::steady_clock::time_point now);
    std::chrono::milliseconds state_timeout{1000};
    platform::Mutex status_mutex;
};

}  // namespace encos
