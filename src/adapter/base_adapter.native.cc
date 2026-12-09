// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "adapter/base_adapter.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include "adapter/base_adapter_impl.h"

namespace encos {

struct BaseAdapter::Impl::PinDispatch {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<PinSample> pending;
    std::function<void(const PinSample&)> callback;
    std::thread worker;
    bool stopping = false;
    bool executing = false;
    std::uint64_t completed = 0;

    void Run() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            changed.wait(lock, [&] {
                return stopping || !pending.empty();
            });
            if (stopping)
                return;
            auto fn = callback;
            auto sample = pending.front();
            pending.pop_front();
            executing = true;
            lock.unlock();
            try {
                fn(sample);
            } catch (...) {}
            lock.lock();
            executing = false;
            ++completed;
            changed.notify_all();
        }
    }
};

BaseAdapter::~BaseAdapter() {
    if (auto state = impl_->pin_dispatch) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->stopping = true;
            state->pending.clear();
            state->callback = {};
        }
        state->changed.notify_all();
        if (state->worker.joinable()) {
            if (state->worker.get_id() == std::this_thread::get_id())
                state->worker.detach();
            else
                state->worker.join();
        }
    }
}

void BaseAdapter::EnablePinSampleCallbacks() {
    impl_->pin_dispatch = std::make_shared<Impl::PinDispatch>();
}

void BaseAdapter::SetPinSampleCallback(std::function<void(const PinSample&)> callback) {
    if (auto state = impl_->pin_dispatch) {
        std::unique_lock<std::mutex> lock(state->mutex);
        if (callback && !state->worker.joinable()) {
            state->worker = std::thread([state] {
                state->Run();
            });
        }
        state->pending.clear();
        state->callback = std::move(callback);
        if (state->executing && state->worker.get_id() != std::this_thread::get_id()) {
            auto previous = state->completed;
            state->changed.wait(lock, [&] {
                return state->completed != previous;
            });
        }
        return;
    }
    if (callback)
        throw std::logic_error("PIN sampling is not enabled on this Ethernet adapter session");
}

void BaseAdapter::PublishPinSample(const PinSample& sample) {
    if (auto state = impl_->pin_dispatch) {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->callback) {
            state->pending.push_back(sample);
            state->changed.notify_one();
        }
    }
}

}  // namespace encos
