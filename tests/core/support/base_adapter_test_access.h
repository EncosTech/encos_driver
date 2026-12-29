// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <functional>
#include <utility>

#include "adapter/base_adapter.h"
#include "adapter/base_adapter_impl.h"

namespace encos {

class BaseAdapterTestAccess {
public:
    static auto GetScanOptions(const BaseAdapter& adapter, int slave, int bus) {
        return adapter.GetScanOptions(slave, bus);
    }

    static void EnablePinSamples(BaseAdapter* adapter) {
        adapter->EnablePinSampleCallbacks();
    }
    static void PublishPinSample(BaseAdapter* adapter, const PinSample& sample) {
        adapter->PublishPinSample(sample);
    }
    static void Deliver(BaseAdapter* adapter, const MotorMessages& messages,
                        const std::function<void(std::size_t)>& after_delivery) {
        adapter->OnMessage(messages, after_delivery);
    }

    static std::function<void(const MotorPackMsg&)> MakeDeviceWriter(BaseAdapter* adapter,
                                                                     Bus* bus) {
        return adapter->MakeDeviceWriter(bus);
    }

    static void SetRawMessageCallback(BaseAdapter* adapter,
                                      std::function<void(const MotorMessages&)> callback) {
        adapter->SetRelayRawMessageCallback(std::move(callback));
    }

    static bool SubmitMutexIsLocked(BaseAdapter* adapter) {
        if (adapter->impl_->submit_mutex.try_lock()) {
            adapter->impl_->submit_mutex.unlock();
            return false;
        }
        return true;
    }
};

}  // namespace encos
