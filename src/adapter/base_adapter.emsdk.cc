// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "adapter/base_adapter.h"

#include <stdexcept>

#include "adapter/base_adapter_impl.h"

namespace encos {

BaseAdapter::~BaseAdapter() = default;

void BaseAdapter::EnablePinSampleCallbacks() {}

void BaseAdapter::SetPinSampleCallback(std::function<void(const PinSample&)> callback) {
    if (callback)
        throw std::logic_error("PIN sampling is not enabled on this Ethernet adapter session");
}

void BaseAdapter::PublishPinSample(const PinSample&) {}

}  // namespace encos
