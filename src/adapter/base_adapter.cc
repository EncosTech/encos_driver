// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "adapter/base_adapter.h"

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <utility>

#include "adapter/base_adapter_impl.h"
#include "adapter/fake_adapter_control.h"
#include "bus/bus_impl.h"
#include "bus/submotor_packet.h"
#include "encos/driver_manager.h"
#include "utils/tracy.h"

namespace encos {

BaseAdapter::BaseAdapter(const std::string& interface_name, const std::string& logger_name,
                         LogLevel log_level) {
    impl_ = std::make_unique<Impl>();
    impl_->logger_ = CreateLogger(logger_name, log_level);
    impl_->interface_name = interface_name;
}

void BaseAdapter::InitializeStatistics(const AdapterStatistics& statistics,
                                       std::uint64_t stale_after_ms) {
    platform::LockGuard<platform::Mutex> lock(impl_->statistics_mutex);

    impl_->statistics = statistics;
    impl_->statistics_times.assign(statistics.buses.size(), std::nullopt);
    impl_->statistics_stale_ms = stale_after_ms;
}

void BaseAdapter::UpdateStatistics(const BusStatistics& statistics) {
    platform::LockGuard<platform::Mutex> lock(impl_->statistics_mutex);

    if (!impl_->statistics)
        return;

    for (std::size_t i = 0; i < impl_->statistics->buses.size(); ++i) {
        auto& slot = impl_->statistics->buses[i];

        if (slot.slave_id == statistics.slave_id && slot.bus_id == statistics.bus_id) {
            slot = statistics;
            slot.status = StatisticsStatus::Valid;
            slot.age_ms.reset();

            impl_->statistics_times[i] = std::chrono::steady_clock::now();
            return;
        }
    }
}

std::optional<AdapterStatistics> BaseAdapter::GetStatistics() const {
    platform::LockGuard<platform::Mutex> lock(impl_->statistics_mutex);
    auto result = impl_->statistics;
    if (!result)
        return result;

    const auto now = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < result->buses.size(); ++i) {
        if (!impl_->statistics_times[i])
            continue;

        auto& bus = result->buses[i];
        bus.age_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - *impl_->statistics_times[i])
                .count());
        if (impl_->statistics_stale_ms != 0 && *bus.age_ms >= impl_->statistics_stale_ms)
            bus.status = StatisticsStatus::Stale;
    }

    return result;
}

FakeAdapterControl::~FakeAdapterControl() = default;

FakeAdapterControl* BaseAdapter::GetFakeAdapterControl() {
    return nullptr;
}

bool BaseAdapter::UpdateBusExtend(const std::string& extend_json) {
    if (extend_json.empty()) {
        // 没有更新请求，不算是“不支持该能力”。
        return true;
    }
    Logger()->warn(
        "Adapter '{}' does not support live bus reconfiguration; the extend configuration "
        "was ignored",
        GetInterfaceName());
    return false;
}

LoggerPtr BaseAdapter::Logger() const {
    return impl_->logger_;
}

std::string BaseAdapter::GetInterfaceName() const {
    return impl_->interface_name;
}

void BaseAdapter::SetPdoBusValidator(std::function<std::optional<std::size_t>(int, int)> validator,
                                     std::chrono::microseconds period) {
    impl_->pdo_bus_validator = std::move(validator);
    impl_->pdo_cycle_period = period;
}

BaseAdapter::ScanOptions BaseAdapter::GetScanOptions(int slave, int bus) const {
    ScanOptions options;
    // 同一主站可以混接其他从站，仅对提供 8CAN 布局的从站按 PDO 周期和槽数限流。
    if (const auto slots = ValidatePdoBus(slave, bus)) {
        options.batch_size = std::min(options.batch_size, *slots);
        options.has_pdo_slots = true;
        options.interval = std::max(options.interval, impl_->pdo_cycle_period);
    }
    return options;
}

std::optional<std::size_t> BaseAdapter::ValidatePdoBus(int slave, int bus) const {
    if (!impl_->pdo_bus_validator) {
        return std::nullopt;
    }
    if (slave < 0 || slave > 0x7fff || bus < 0 || bus > 0xff) {
        throw std::out_of_range("Invalid EtherCAT slave or CAN channel number");
    }
    const auto limit = impl_->pdo_bus_validator(slave, bus);
    if (limit == 0) {
        throw std::out_of_range("EtherCAT slave " + std::to_string(slave) +
                                " has no enabled CAN channel " + std::to_string(bus));
    }
    return limit;
}

Bus* BaseAdapter::GetBus(int idx) {
    ValidatePdoBus(idx >> 16, idx & 0xffff);
    return EncosDriverManager::Instance().CreateBus(this, idx);
}

Bus* BaseAdapter::GetBus(int slave_idx, int bus_idx) {
    ValidatePdoBus(slave_idx, bus_idx);
    const int idx = static_cast<int>((static_cast<unsigned>(slave_idx) << 16) | (bus_idx & 0xff));
    return EncosDriverManager::Instance().CreateBus(this, idx);
}

Glove* BaseAdapter::GetGlove(int slave_idx) {
    return EncosDriverManager::Instance().CreateGlove(this, slave_idx);
}

void BaseAdapter::OnMessage(const MotorMessages& messages) {
    OnMessage(messages, {});
}

void BaseAdapter::OnMessage(const MotorMessages& messages,
                            const std::function<void(std::size_t)>& after_delivery) {
    auto& manager = EncosDriverManager::Instance();
    auto operation = manager.TryAcquireAdapterReceive(this);
    if (!operation) {
        return;
    }
    platform::LockGuard<platform::Mutex> lock(impl_->receive_mutex);
    impl_->OnMessage(*this, messages, after_delivery);
}

void BaseAdapter::RelaySendRaw(const MotorMessage& message) {
    RelaySendRaw(MotorMessages{message});
}

void BaseAdapter::RelaySendRaw(const MotorMessages& messages) {
    if (messages.empty()) {
        return;
    }
    ENCOS_TRACY_ZONE("Adapter::RelaySendRaw");
    platform::LockGuard<decltype(impl_->submit_mutex)> submit_lock(impl_->submit_mutex);
    Send(messages);
}

void BaseAdapter::SetRelayRawMessageCallback(std::function<void(const MotorMessages&)> callback) {
    platform::LockGuard<platform::Mutex> lock(impl_->relay_raw_callback_mutex);
    impl_->relay_raw_callback = std::move(callback);
}

std::map<std::int64_t, MotorStatus> BaseAdapter::GetMotorStatus() {
    return EncosDriverManager::Instance().GetAdapterMotorStatus(this);
}

std::optional<MotorStatus> BaseAdapter::GetMotorStatus(int bus_idx, int motor_idx,
                                                       int life_cycle_deduction) {
    return EncosDriverManager::Instance().GetAdapterMotorStatus(this, bus_idx, motor_idx,
                                                                life_cycle_deduction);
}

void BaseAdapter::SetMaxStatusLifeCycle(int max_life_cycle) {
    EncosDriverManager::Instance().ConfigureAdapterStatusLifeCycle(this, max_life_cycle);
}

int BaseAdapter::GetMaxStatusLifeCycle() const {
    return EncosDriverManager::Instance().GetAdapterStatusLifeCycle(const_cast<BaseAdapter*>(this));
}

void BaseAdapter::SetStatusMedianFilterWindowSize(std::size_t window_size) {
    EncosDriverManager::Instance().ConfigureAdapterStatusMedianFilter(this, window_size);
}

void BaseAdapter::SetStatusLimitFilterMaxDeltas(float position, float speed, float current,
                                                float motor_temperature, float mos_temperature) {
    MotorStatus max_deltas{};
    max_deltas.position = position;
    max_deltas.speed = speed;
    max_deltas.current = current;
    max_deltas.motor_temperature = motor_temperature;
    max_deltas.mos_temperature = mos_temperature;
    EncosDriverManager::Instance().ConfigureAdapterStatusLimitFilter(this, max_deltas);
}

void BaseAdapter::SetOnStatus(int bus_idx, int motor_idx,
                              std::function<void(const MotorStatus&)> callback) {
    EncosDriverManager::Instance().ConfigureAdapterStatusCallback(this, bus_idx, motor_idx,
                                                                  std::move(callback));
}

void BaseAdapter::Send(const MotorMessages& messages) {
    for (const auto& message : messages) {
        Send(message);
    }
}

void BaseAdapter::SendSynchronized(const MotorMessages& messages) {
    Send(messages);
}

void BaseAdapter::Commit() {
    ENCOS_TRACY_ZONE("Adapter::Commit");
    platform::UniqueLock<decltype(impl_->submit_mutex)> submit_lock(impl_->submit_mutex);
    MotorMessages messages;
    impl_->default_sync_mode = true;
    for (const auto& [idx, bus] : GetKnownBusesSnapshot()) {
        (void) idx;
        auto operation = EncosDriverManager::Instance().TryAcquireBusOperation(bus);
        if (!operation) {
            continue;
        }
        platform::LockGuard<decltype(bus->impl_->outgoing_mutex)> lock(bus->impl_->outgoing_mutex);
        const bool was_synchronized = bus->impl_->sync_mode;
        bus->impl_->sync_mode = true;
        if (was_synchronized) {
            auto batch = bus->impl_->DrainOutgoingLocked();
            messages.insert(messages.end(), std::make_move_iterator(batch.begin()),
                            std::make_move_iterator(batch.end()));
        }
    }
    if (!messages.empty()) {
        SendSynchronized(PackSubMotorMessages(messages, true));
    }
}

void BaseAdapter::SetSyncMode(bool enabled) {
    ENCOS_TRACY_ZONE("Adapter::SetSyncMode");
    platform::UniqueLock<decltype(impl_->submit_mutex)> submit_lock(impl_->submit_mutex);
    impl_->default_sync_mode = enabled;
    MotorMessages messages;
    for (const auto& [idx, bus] : GetKnownBusesSnapshot()) {
        (void) idx;
        auto operation = EncosDriverManager::Instance().TryAcquireBusOperation(bus);
        if (!operation) {
            continue;
        }
        platform::LockGuard<decltype(bus->impl_->outgoing_mutex)> lock(bus->impl_->outgoing_mutex);
        const bool was_synchronized = bus->impl_->sync_mode;
        bus->impl_->sync_mode = enabled;
        if (!enabled && was_synchronized) {
            auto batch = bus->impl_->DrainOutgoingLocked();
            messages.insert(messages.end(), std::make_move_iterator(batch.begin()),
                            std::make_move_iterator(batch.end()));
        }
    }
    if (!messages.empty()) {
        Send(PackSubMotorMessages(messages, true));
    }
}

std::function<void(const MotorPackMsg&)> BaseAdapter::MakeDeviceWriter(Bus* bus, bool immediate) {
    if (bus == nullptr) {
        throw std::invalid_argument("Bus is null");
    }
    auto channel = std::make_shared<Bus::Impl::SendChannel>(bus);
    {
        platform::LockGuard<decltype(bus->impl_->outgoing_mutex)> lock(bus->impl_->outgoing_mutex);
        bus->impl_->send_channels.push_back(channel.get());
    }
    return [channel = std::move(channel), immediate](const MotorPackMsg& message) {
        channel->Push(message, immediate);
    };
}

void BaseAdapter::InitializeBusSyncMode(Bus* bus, std::function<void()> publish) {
    platform::LockGuard<decltype(impl_->submit_mutex)> submit_lock(impl_->submit_mutex);
    {
        platform::LockGuard<decltype(bus->impl_->outgoing_mutex)> lock(bus->impl_->outgoing_mutex);
        bus->impl_->sync_mode = impl_->default_sync_mode;
    }
    publish();
}

void BaseAdapter::SubmitDeviceMessage(Bus* bus, void* channel, const MotorMessage& message,
                                      bool immediate) {
    ENCOS_TRACY_ZONE("Adapter::SubmitDeviceMessage");
    ValidateSubMotorMessage(message);
    platform::LockGuard<decltype(impl_->submit_mutex)> submit_lock(impl_->submit_mutex);
    {
        platform::LockGuard<decltype(bus->impl_->outgoing_mutex)> lock(bus->impl_->outgoing_mutex);
        if (bus->impl_->sync_mode && !immediate) {
            static_cast<Bus::Impl::SendChannel*>(channel)->port.Push(message);
            return;
        }
    }
    try {
        if (CanSubId(message.data.id) == 0) {
            Send(message);
        } else {
            Send(PackSubMotorMessages({message}, false).front());
        }
    } catch (const std::exception& exception) {
        if (impl_->logger_) {
            impl_->logger_->error("Direct Bus device submission failed: {}", exception.what());
        }
    } catch (...) {
        if (impl_->logger_) {
            impl_->logger_->error("Direct Bus device submission failed");
        }
    }
}

void BaseAdapter::SubmitBusMessages(Bus* bus, const MotorMessages& messages, bool immediate) {
    if (messages.empty()) {
        return;
    }
    ENCOS_TRACY_ZONE("Adapter::SubmitBusMessages");
    for (const auto& message : messages) {
        ValidateSubMotorMessage(message);
    }
    platform::LockGuard<decltype(impl_->submit_mutex)> submit_lock(impl_->submit_mutex);
    {
        platform::LockGuard<decltype(bus->impl_->outgoing_mutex)> lock(bus->impl_->outgoing_mutex);
        if (bus->impl_->sync_mode && !immediate) {
            bus->impl_->bulk_queue.insert(bus->impl_->bulk_queue.end(), messages.begin(),
                                          messages.end());
            return;
        }
    }
    Send(PackSubMotorMessages(messages, false));
}

void BaseAdapter::CommitBus(Bus* bus) {
    ENCOS_TRACY_ZONE("Bus::Commit");
    platform::LockGuard<decltype(impl_->submit_mutex)> submit_lock(impl_->submit_mutex);
    MotorMessages messages;
    {
        platform::LockGuard<decltype(bus->impl_->outgoing_mutex)> lock(bus->impl_->outgoing_mutex);
        bus->impl_->sync_mode = true;
        messages = bus->impl_->DrainOutgoingLocked();
    }
    if (!messages.empty()) {
        SendSynchronized(PackSubMotorMessages(messages, true));
    }
}

void BaseAdapter::SetBusSyncMode(Bus* bus, bool enabled) {
    ENCOS_TRACY_ZONE("Bus::SetSyncMode");
    platform::LockGuard<decltype(impl_->submit_mutex)> submit_lock(impl_->submit_mutex);
    MotorMessages messages;
    {
        platform::LockGuard<decltype(bus->impl_->outgoing_mutex)> lock(bus->impl_->outgoing_mutex);
        const bool was_synchronized = bus->impl_->sync_mode;
        bus->impl_->sync_mode = enabled;
        if (!enabled && was_synchronized) {
            messages = bus->impl_->DrainOutgoingLocked();
        }
    }
    if (!messages.empty()) {
        Send(PackSubMotorMessages(messages, true));
    }
}

std::unordered_map<int, Bus*> BaseAdapter::GetKnownBusesSnapshot() {
    return EncosDriverManager::Instance().GetBuses(this);
}

void BaseAdapter::Impl::OnMessage(BaseAdapter& owner, const MotorMessages& messages,
                                  const std::function<void(std::size_t)>& after_delivery) {
    std::function<void(const MotorMessages&)> relay_callback;
    {
        platform::LockGuard<platform::Mutex> lock(relay_raw_callback_mutex);
        relay_callback = relay_raw_callback;
    }
    if (relay_callback) {
        const int raw_bus_idx = messages.empty() ? -1 : messages.front().bus_idx;
        EncosDriverManager::Instance().DispatchRawReceiveCallback(&owner, raw_bus_idx,
                                                                  relay_callback, messages);
    }

    for (std::size_t i = 0; i < messages.size(); ++i) {
        const auto& message = messages[i];
        if (EncosDriverManager::Instance().IsBusRegistered(&owner, message.bus_idx)) {
            if (EncosDriverManager::Instance().DispatchReceive(&owner, message.bus_idx,
                                                               message.data) ||
                EncosDriverManager::Instance().DispatchUnknownReceive(&owner, message.bus_idx,
                                                                      message.data)) {
                if (after_delivery)
                    after_delivery(i);
            }
        } else {
            const auto dropped = unknown_bus_drop_count.fetch_add(1) + 1;
            if (dropped % 1024 == 1 && logger_) {
                logger_->warn("Dropped message for unknown bus index {} ({} total)",
                              message.bus_idx, dropped);
            }
        }
    }
}

}  // namespace encos
