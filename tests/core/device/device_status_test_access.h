// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>

#include "device/battery/battery_impl.h"
#include "device/imu/imu_impl.h"
#include "device/pms/pms_impl.h"
#include "platform/sync.h"

namespace encos {

class DeviceStatusTestAccess {
public:
    static void ExpireBatteryStateAndError(Battery* battery) {
        AgeBatteryStateAndError(battery,
                                battery->GetStatusTimeout() + std::chrono::milliseconds(1));
    }

    static void AgeBatteryStateAndError(Battery* battery, std::chrono::milliseconds age) {
        platform::LockGuard<platform::Mutex> lock(battery->impl_->status_mutex);
        const auto expired = std::chrono::steady_clock::now() - age;
        battery->impl_->last_state_update = expired;
        battery->impl_->last_error_update = expired;
    }

    static void ExpireImuAcceleration(Imu* imu) {
        AgeImuAcceleration(imu, imu->GetStatusTimeout() + std::chrono::milliseconds(1));
    }

    static void AgeImuAcceleration(Imu* imu, std::chrono::milliseconds age) {
        platform::LockGuard<platform::Mutex> lock(imu->impl_->status_mutex);
        imu->impl_->last_acceleration_update = std::chrono::steady_clock::now() - age;
    }

    static void AgePmsBase(Pms* pms, std::chrono::milliseconds age) {
        platform::LockGuard<platform::Mutex> lock(pms->impl_->status_mutex);
        pms->impl_->last_base_state_update = std::chrono::steady_clock::now() - age;
    }

    static void ExpireAllPmsFrames(Pms* pms) {
        platform::LockGuard<platform::Mutex> lock(pms->impl_->status_mutex);
        const auto expired = std::chrono::steady_clock::now() - pms->impl_->state_timeout -
                             std::chrono::milliseconds(1);
        pms->impl_->last_base_state_update = expired;
        pms->impl_->last_v48_current_1_to_4_update = expired;
        pms->impl_->last_v48_and_v19_currents_update = expired;
    }
};

}  // namespace encos
