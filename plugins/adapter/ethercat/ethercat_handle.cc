// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ethercat_handle.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "platform/delay.h"
#include "utils/scope_exit.h"
#include "utils/tracy.h"

namespace encos::ethercat {
namespace {
constexpr std::uint8_t kFragment = 0x10;

int Index(const EthercatCanSlot& slot) {
    return slot.frame_flags >> 5;
}

int FragmentCount(const EthercatCanSlot& slot) {
    return (slot.len + 7) / 8;
}

bool IsContinuation(const EthercatCanSlot& slot) {
    return slot.len && (slot.frame_flags & kFragment) && Index(slot) != 0;
}

bool SameGroup(const EthercatCanSlot& lhs, const EthercatCanSlot& rhs) {
    return lhs.id == rhs.id && lhs.len == rhs.len &&
           SanitizeCanFrameFlags(lhs.frame_flags) == SanitizeCanFrameFlags(rhs.frame_flags);
}

bool Completes(const EthercatCanSlot& previous, const EthercatCanSlot* first,
               const EthercatCanSlot* end) {
    auto next = Index(previous) + 1;
    for (auto* slot = first; slot != end; ++slot, ++next) {
        if (!SameGroup(previous, *slot) || Index(*slot) != next) {
            return false;
        }
    }
    return next == FragmentCount(previous);
}

}  // namespace

std::size_t TxFragmentWindow::Filter(EthercatOutputFrame& frame, TimePoint node, TimePoint now,
                                     Clock::duration period) const {
    const bool adjacent =
        previous_node_ && node - *previous_node_ == period && now - previous_send_ < 2 * period;
    std::size_t removed = 0;
    for (const auto& channel : channels_) {
        if (!channel.HasBuffer(frame)) {
            continue;
        }
        auto* first =
            reinterpret_cast<EthercatCanSlot*>(frame[channel.slave].data()) + channel.first_slot;
        if (!IsContinuation(*first)) {
            continue;
        }
        auto* end = first + channel.count;
        auto* next_group = std::find_if_not(first, end, IsContinuation);
        if (adjacent && Completes(channel.previous, first, next_group)) {
            continue;
        }
        const auto count = next_group - first;
        std::copy(next_group, end, first);
        std::fill(end - count, end, EthercatCanSlot{});
        removed += static_cast<std::size_t>(count);
    }
    return removed;
}

void TxFragmentWindow::Sent(const EthercatOutputFrame& frame, TimePoint node, TimePoint actual) {
    previous_node_ = node;
    previous_send_ = actual;
    for (auto& channel : channels_) {
        channel.previous = {};
        if (!channel.HasBuffer(frame)) {
            continue;
        }
        const auto* first = reinterpret_cast<const EthercatCanSlot*>(frame[channel.slave].data()) +
                            channel.first_slot;
        const auto* end = first + channel.count;
        while (end != first && end[-1].len == 0) {
            --end;
        }
        if (end == first) {
            continue;
        }
        const auto& last = end[-1];
        const auto index = Index(last);
        if ((last.frame_flags & kFragment) == 0 || index + 1 >= FragmentCount(last) ||
            end - first <= index) {
            continue;
        }
        // 上一帧开始的组不能再延续到第三拍。当前组的首片必须也在本帧。
        const auto& head = end[-1 - index];
        if (Index(head) == 0 && (head.frame_flags & kFragment) && SameGroup(head, last)) {
            channel.previous = last;
        }
    }
}

}  // namespace encos::ethercat

namespace {
constexpr int kWkcErrorPeriod = 100;
constexpr int kWkcErrorMax = 20;
constexpr int kTimeoutMon = 500;
constexpr uint16 kWatchdogDividerRegister = 0x0400;
constexpr uint16 kWatchdogTimeRegister = 0x0420;
constexpr uint8 kSmWatchdogTrigger = 0x40;
constexpr auto kShutdownTimeout = std::chrono::milliseconds(500);
constexpr auto kOperationalTimeout = std::chrono::milliseconds(2050);
constexpr auto kStateInterval = std::chrono::milliseconds(50);
constexpr auto kRetryDiscovery = std::chrono::milliseconds(500);
thread_local const EthercatHandle* current_loop = nullptr;
std::string HexWord(uint16 value) {
    char text[8];
    std::snprintf(text, sizeof(text), "0x%04x", static_cast<unsigned>(value));
    return text;
}
}  // namespace

EthercatHandle::EthercatHandle(std::string ifname, LoggerPtr logger, AdapterExtend extend)
    : EthercatBaseHandle(std::move(logger)),
      ifname_(std::move(ifname)),
      extend_(std::move(extend)) {
    cycle_period_ = encos::ethercat::ExtractCyclePeriod(extend_);
    pdo_requests_ = encos::ethercat::ExtractPdoRequests(extend_);
    try {
        ParseWatchdogOptions();
        if (!Initialize()) {
            throw std::runtime_error("Failed to Initialize EtherCAT");
        }

        running_.store(true);
    } catch (...) {
        running_.store(false);
        CloseContext();
        throw;
    }
}

EthercatHandle::~EthercatHandle() {
    Stop();
}

bool EthercatHandle::Initialize() {
    if (!OpenPort()) {
        return false;
    }
    context_closed_.store(false);

    return ConfigureNetwork();
}

void EthercatHandle::ReleaseMailboxQueues() {
    // SOEM 在每次 config_init 中重新分配组邮箱锁，close 只释放共享池的锁。
    for (auto& group : ctx_.grouplist) {
        auto& mutex = group.mbxtxqueue.mbxmutex;
        if (mutex) {
            osal_mutex_destroy(mutex);
            mutex = nullptr;
        }
    }
}

bool EthercatHandle::ConfigureNetwork() {
    ctx_.manualstatechange = 0;
    ReleaseMailboxQueues();
    if (io_.config_init(&ctx_) <= 0 || ctx_.slavecount < 1 || ctx_.slavecount >= EC_MAXSLAVE) {
        logger_->error("No valid slave topology on {}.", ifname_);
        return false;
    }
    ctx_.manualstatechange = 1;
    MapProcessData();
    io_.config_dc(&ctx_);
    ethercat::ValidateProcessDataGroup(ctx_.grouplist[0]);

    if (!ConfigureWatchdogs()) {
        return false;
    }
    ctx_.slavelist[0].state = EC_STATE_SAFE_OP;
    if (io_.write_state(&ctx_, 0) != ctx_.slavecount) {
        logger_->error("Failed to request SAFE_OP for all slaves.");
        return false;
    }
    for (int slave = 1; slave <= ctx_.slavecount; ++slave) {
        if (io_.state_check(&ctx_, slave, EC_STATE_SAFE_OP, EC_TIMEOUTSTATE * 4) !=
                EC_STATE_SAFE_OP ||
            ctx_.slavelist[slave].state != EC_STATE_SAFE_OP) {
            logger_->error("Slave {} failed to reach SAFE_OP: state={}, AL={}", slave,
                           HexWord(ctx_.slavelist[slave].state),
                           HexWord(ctx_.slavelist[slave].ALstatuscode));
            return false;
        }
    }
    ENCOS_LOG_DEBUG(logger_, "Mapped slaves and waiting for SAFE_OP.");

    ENCOS_LOG_DEBUG(logger_, "Expected WKC {}.", expected_wkc_.load());

    /* CAN 位时序在 SAFE_OP 下发：邮箱已可用，输出过程数据尚未开始，因此改时序不会
       打断任何一侧的通信。 */
    return ApplyChannelTimings();
}

bool EthercatHandle::WriteSdo(int slave, std::uint16_t index, std::uint8_t subindex,
                              std::uint32_t value, std::uint8_t size) {
    const int result = io_.sdo_write(&ctx_, static_cast<uint16_t>(slave), index, subindex, FALSE,
                                     static_cast<int>(size), &value, EC_TIMEOUTRXM);
    if (result <= 0) {
        /* Logger::Format 只替换裸 {}，不支持格式说明符，且 uint8_t 会按字符输出；
           因此把对象索引预格式化成十六进制文本，并把子索引提升为无符号整数。 */
        char index_text[8];
        std::snprintf(index_text, sizeof(index_text), "0x%04x", static_cast<unsigned>(index));
        logger_->error("CAN timing SDO write rejected: slave {} index {} subindex {}", slave,
                       index_text, static_cast<unsigned>(subindex));
        return false;
    }
    return true;
}

bool EthercatHandle::ReadSdoU32(int slave, std::uint16_t index, std::uint8_t subindex,
                                std::uint32_t* out) {
    int size = static_cast<int>(sizeof(*out));
    *out = 0;
    if (io_.sdo_read(&ctx_, static_cast<uint16_t>(slave), index, subindex, FALSE, &size, out,
                     EC_TIMEOUTRXM) <= 0) {
        return false;
    }
    return size == static_cast<int>(sizeof(*out));
}

bool EthercatHandle::ApplyBusTiming(int slave, unsigned channel,
                                    const nlohmann::json& override_json) {
    const std::uint16_t index =
        static_cast<std::uint16_t>(encos::ethercat::kCanTimingSdoBase + channel);

    // 先做一次纯字段校验：未知字段、类型或取值范围非法在这里就抛，不产生任何邮箱流量。
    {
        encos::ethercat::CanTiming probe;
        encos::ethercat::ApplyGatewayCanTiming(override_json, &probe);
    }

    // 固件先把子索引 1..4 暂存在寄存器里、由 apply
    // 提交，所以条目里的部分字段必须合并到
    // 「当前暂存值」之上，而不是另起一份默认值。
    encos::ethercat::CanTiming timing;
    std::uint32_t per_mille = 0;
    if (!ReadSdoU32(slave, index, encos::ethercat::kCanTimingSubNominalBps, &timing.nominal_bps) ||
        !ReadSdoU32(slave, index, encos::ethercat::kCanTimingSubDataBps, &timing.data_bps) ||
        !ReadSdoU32(slave, index, encos::ethercat::kCanTimingSubNominalSamplePoint, &per_mille)) {
        logger_->error("Slave {} CAN{}: reading the staged timing back failed", slave, channel);
        return false;
    }
    timing.nominal_sample_point = static_cast<double>(per_mille) / 1000.0;
    if (!ReadSdoU32(slave, index, encos::ethercat::kCanTimingSubDataSamplePoint, &per_mille)) {
        logger_->error("Slave {} CAN{}: reading the staged timing back failed", slave, channel);
        return false;
    }
    timing.data_sample_point = static_cast<double>(per_mille) / 1000.0;

    encos::ethercat::ApplyGatewayCanTiming(override_json, &timing);

    const std::uint32_t nominal_sp = encos::ethercat::ToPerMille(timing.nominal_sample_point);
    const std::uint32_t data_sp = encos::ethercat::ToPerMille(timing.data_sample_point);
    if (!WriteSdo(slave, index, encos::ethercat::kCanTimingSubNominalBps, timing.nominal_bps, 4) ||
        !WriteSdo(slave, index, encos::ethercat::kCanTimingSubDataBps, timing.data_bps, 4) ||
        !WriteSdo(slave, index, encos::ethercat::kCanTimingSubNominalSamplePoint, nominal_sp, 4) ||
        !WriteSdo(slave, index, encos::ethercat::kCanTimingSubDataSamplePoint, data_sp, 4) ||
        !WriteSdo(slave, index, encos::ethercat::kCanTimingSubApply, 1, 1)) {
        std::uint32_t status = 0;
        if (ReadSdoU32(slave, index, encos::ethercat::kCanTimingSubStatus, &status)) {
            logger_->error("Slave {} CAN{} timing was not applied (status {})", slave, channel,
                           status);
        }
        return false;
    }
    logger_->info("Slave {} CAN{} timing updated: {}/{} bps, {}/{} per-mille", slave, channel,
                  timing.nominal_bps, timing.data_bps, nominal_sp, data_sp);
    return true;
}

bool EthercatHandle::ReconfigureBuses(const AdapterExtend& extend) {
    if (current_loop == this) {
        throw std::runtime_error("Cannot update EtherCAT bus timing from its own PDO thread");
    }
    if (!running_.load() || (has_gateways_ && !Ok())) {
        throw std::runtime_error("Ethercat adapter is no longer running; bus timing not updated");
    }
    for (const auto& bus : extend.DeclaredBuses()) {
        if (!HasBus(bus.first, bus.second)) {
            throw std::runtime_error("Ethercat slave " + std::to_string(bus.first) +
                                     " has no CAN channel '" + std::to_string(bus.second) + "'");
        }
    }

    ReconfigureRequest request{extend, {}};
    auto completion = request.completion.get_future();
    {
        std::lock_guard<std::mutex> lock(reconfigure_mutex_);
        if (!running_.load()) {
            throw std::runtime_error("EtherCAT handle stopped; bus timing update aborted");
        }
        pending_reconfigure_.push_back(std::move(request));
    }

    // 超时只终止当前调用的等待；迟到的完成结果仍属于原请求。
    if (completion.wait_for(std::chrono::seconds(15)) != std::future_status::ready) {
        throw std::runtime_error("Ethercat bus timing update was not serviced by the loop");
    }
    completion.get();
    return true;
}

void EthercatHandle::ServicePendingReconfigure() {
    std::optional<ReconfigureRequest> request;
    {
        std::unique_lock<std::mutex> lock(reconfigure_mutex_, std::try_to_lock);
        if (!lock || pending_reconfigure_.empty()) {
            return;
        }
        request.emplace(std::move(pending_reconfigure_.front()));
        pending_reconfigure_.pop_front();
    }

    try {
        for (const auto& bus : request->extend.DeclaredBuses()) {
            if (has_gateways_ && (!Ok() || !HasBus(bus.first, bus.second))) {
                throw std::runtime_error("EtherCAT channel unavailable after reconnect");
            }
            const auto* override_json = request->extend.BusOverride(bus.first, bus.second);
            if (override_json == nullptr) {
                continue;
            }
            if (!ApplyBusTiming(bus.first + 1, static_cast<unsigned>(bus.second), *override_json)) {
                throw std::runtime_error("CAN timing update was rejected by the slave");
            }
        }
        request->completion.set_value();
    } catch (...) {
        request->completion.set_exception(std::current_exception());
    }
}

void EthercatHandle::FailPendingReconfigure(const char* reason) {
    std::lock_guard<std::mutex> lock(reconfigure_mutex_);
    for (auto& request : pending_reconfigure_) {
        request.completion.set_exception(std::make_exception_ptr(std::runtime_error(reason)));
    }
    pending_reconfigure_.clear();
}

bool EthercatHandle::ApplyChannelTimings() {
    /* 信封里显式点名的总线必须真实存在，否则是配置错误 */
    for (const auto& bus : extend_.DeclaredBuses()) {
        if (bus.first < 0 || bus.first >= ctx_.slavecount) {
            logger_->error("Ethercat adapter has no slave '{}' ({} present)", bus.first,
                           ctx_.slavecount);
            return false;
        }
        if (!HasBus(bus.first, bus.second)) {
            logger_->error("Ethercat slave {} has no CAN channel '{}'", bus.first, bus.second);
            return false;
        }
    }
    std::vector<encos::ethercat::ChannelTimingPlan> plans;
    for (int idx = 0; idx < ctx_.slavecount; ++idx) {
        const auto count = static_cast<std::size_t>(idx) < slave_configs_.size()
                               ? slave_configs_[idx].bus_count
                               : 0;
        plans.push_back(encos::ethercat::BuildChannelTimingPlan(extend_, idx, count));
    }
    for (int idx = 0; idx < ctx_.slavecount; ++idx) {
        const int slave = idx + 1; /* SOEM 从站索引从 1 起 */
        const auto& plan = plans[idx];
        for (unsigned channel = 0; channel < plan.size(); ++channel) {
            if (!plan[channel].has_value() || !HasBus(idx, static_cast<int>(channel))) {
                continue;
            }
            const auto& timing = *plan[channel];
            const std::uint16_t index =
                static_cast<std::uint16_t>(encos::ethercat::kCanTimingSdoBase + channel);
            const std::uint32_t nominal_sp =
                encos::ethercat::ToPerMille(timing.nominal_sample_point);
            const std::uint32_t data_sp = encos::ethercat::ToPerMille(timing.data_sample_point);
            if (!WriteSdo(slave, index, encos::ethercat::kCanTimingSubNominalBps,
                          timing.nominal_bps, 4) ||
                !WriteSdo(slave, index, encos::ethercat::kCanTimingSubDataBps, timing.data_bps,
                          4) ||
                !WriteSdo(slave, index, encos::ethercat::kCanTimingSubNominalSamplePoint,
                          nominal_sp, 4) ||
                !WriteSdo(slave, index, encos::ethercat::kCanTimingSubDataSamplePoint, data_sp,
                          4) ||
                !WriteSdo(slave, index, encos::ethercat::kCanTimingSubApply, 1, 1)) {
                std::uint32_t status = 0;
                if (ReadSdoU32(slave, index, encos::ethercat::kCanTimingSubStatus, &status)) {
                    logger_->error("Slave {} CAN{} timing was not applied (status {})", slave,
                                   channel, status);
                }
                return false;
            }
            logger_->info("Slave {} CAN{} timing applied: {}/{} bps, {}/{} per-mille", slave,
                          channel, timing.nominal_bps, timing.data_bps, nominal_sp, data_sp);
        }
    }
    return true;
}

int EthercatHandle::ExchangeProcessData() {
    io_.send(&ctx_);
    return io_.receive(&ctx_, EC_TIMEOUTRET);
}

bool EthercatHandle::ValidWkc() const {
    const int expected = expected_wkc_.load();
    // SOEM 的邮箱状态与输入 PDO 分帧时，实际 WKC 可以高于原生映射给出的下限。
    return expected > 0 && wkc_.load() >= std::max(expected, confirmed_wkc_);
}

void EthercatHandle::StartOperational() {
    const std::lock_guard<std::mutex> owner(owner_mutex_);
    if (!TransitionToOperational()) {
        throw std::runtime_error("EtherCAT startup failed to enter OP");
    }
}

bool EthercatHandle::TransitionToOperational() {
    if (!running_.load()) {
        return false;
    }
    // 从第一次输出开始就需要刷新看门狗，不能在两次交换之间等待线程初始化。
    last_output_ = {};
    ctx_.slavelist[0].state = EC_STATE_OPERATIONAL;
    ExchangeProcessData();
    if (!running_.load()) {
        return false;
    }
    operational_requested_ = true;
    if (io_.write_state(&ctx_, 0) != ctx_.slavecount) {
        return false;
    }
    const auto deadline = io_.now() + kOperationalTimeout;
    do {
        if (!running_.load()) {
            return false;
        }
        wkc_.store(ExchangeProcessData());
        if (!running_.load()) {
            return false;
        }
        // 保留整体等待窗口，缩短单次轮询，避免先进入 OP 的从站长时间收不到 PDO。
        io_.state_check(&ctx_, 0, EC_STATE_OPERATIONAL, EC_TIMEOUTRET);
    } while (ctx_.slavelist[0].state != EC_STATE_OPERATIONAL && io_.now() < deadline);

    if (!running_.load()) {
        return false;
    }

    if (ctx_.slavelist[0].state == EC_STATE_OPERATIONAL) {
        ENCOS_LOG_DEBUG(logger_, "Operational state reached for all slaves.");
        if (has_gateways_ && ValidWkc()) {
            confirmed_wkc_ = wkc_.load();
        }
        // 状态切换完成后仍需由运行循环确认一帧有效 PDO，避免上层初始化请求
        // 在启动瞬间进入尚未稳定的 SAFE_OP 链路。
        in_operational_.store(false);
        slaves_operational_ = true;
        return true;
    }

    logger_->error("Not all slaves reached operational state.");
    io_.read_state(&ctx_);
    for (int i = 1; i <= ctx_.slavecount; ++i) {
        if (ctx_.slavelist[i].state != EC_STATE_OPERATIONAL) {
            logger_->error("Slave {} State=0x{:#x} StatusCode=0x{:#x} : {}", i,
                           static_cast<int>(ctx_.slavelist[i].state),
                           ctx_.slavelist[i].ALstatuscode,
                           ec_ALstatuscode2string(ctx_.slavelist[i].ALstatuscode));
        }
    }
    return false;
}

void EthercatHandle::DiscardPreparedOutput() {
    pending_output_.clear();
    tx_fragments_.Reset();
}

void EthercatHandle::DegradedHandler() {
    DiscardPreparedOutput();
    const bool was_operational = in_operational_.exchange(false);
    if (has_gateways_) {
        last_output_ = {};
        ResetTraffic();
        FailPendingReconfigure("EtherCAT gateway disconnected");
    } else {
        ResetInputFragments();
    }
    SetSendQueueWarningsSuppressed(true);
    if (was_operational) {
        logger_->warn(
            "EtherCAT link degraded; continuing PDO exchange and "
            "attempting recovery.");
    }
    slaves_operational_ = false;
}

void EthercatHandle::LogBadWkc() {
    logger_->error("Dropped packet (Bad WKC: {})", wkc_.load());
}

void EthercatHandle::RequestStop() {
    running_.store(false);
    in_operational_.store(false);
    FailPendingReconfigure("EtherCAT handle stopped; bus timing update aborted");
}

bool EthercatHandle::Ok() const {
    return running_.load() && in_operational_.load();
}

bool EthercatHandle::WaitUntilOperational(std::chrono::milliseconds timeout) const {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (running_.load() && !Ok()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        platform::SleepFor(std::chrono::milliseconds(1));
    }
    return Ok();
}

void EthercatHandle::ParseWatchdogOptions() {
    auto common = extend_.Common();
    const auto it = common.find("watchdog_timeout_ms");
    if (it != common.end()) {
        if ((!it->is_number_integer() && !it->is_number_unsigned()) || *it < 1 || *it > 60000) {
            throw std::runtime_error(
                "Ethercat watchdog_timeout_ms must be an integer in [1, 60000]");
        }
        watchdog_timeout_ms_ = it->get<unsigned>();
        common.erase(it);
    }
    for (const auto& bus : extend_.DeclaredBuses()) {
        const auto& overrides = *extend_.BusOverride(bus.first, bus.second);
        if (overrides.contains("watchdog_timeout_ms")) {
            throw std::runtime_error("Ethercat watchdog_timeout_ms is an adapter-level option");
        }
        common["buses"][std::to_string(bus.first) + ":" + std::to_string(bus.second)] = overrides;
    }
    extend_ = AdapterExtend::Parse(common.dump());
}

bool EthercatHandle::ConfigureWatchdogs(int only_slave) {
    const int first = only_slave == 0 ? 1 : only_slave;
    const int last = only_slave == 0 ? ctx_.slavecount : only_slave;
    for (int slave = first; slave <= last; ++slave) {
        auto& info = ctx_.slavelist[slave];
        if (info.Obits == 0 && info.Obytes == 0) {
            continue;
        }
        if (cycle_period_ >= std::chrono::milliseconds(watchdog_timeout_ms_)) {
            logger_->error(
                "EtherCAT cycle_period_us={} must be shorter than "
                "watchdog_timeout_ms={} for slave {} with PDO outputs",
                cycle_period_.count(), watchdog_timeout_ms_, slave);
            return false;
        }
        const auto read = [&](uint16 address, auto& value) {
            if (io_.read_register(&ctx_.port, info.configadr, address, sizeof(value), &value,
                                  EC_TIMEOUTRET3) == 1) {
                return true;
            }
            logger_->error("Slave {} watchdog register {}: read failed", slave, HexWord(address));
            return false;
        };
        const auto write = [&](uint16 address, auto value) {
            if (io_.write_register(&ctx_.port, info.configadr, address, sizeof(value), &value,
                                   EC_TIMEOUTRET3) != 1) {
                logger_->error("Slave {} watchdog register {}: write failed", slave,
                               HexWord(address));
                return false;
            }
            auto actual = value;
            if (!read(address, actual)) {
                return false;
            }
            if (actual != value) {
                logger_->error("Slave {} watchdog register {}: readback mismatch", slave,
                               HexWord(address));
                return false;
            }
            return true;
        };
        uint16 divider = 0;
        if (!read(kWatchdogDividerRegister, divider)) {
            return false;
        }
        const uint64_t tick = static_cast<uint64_t>(etohs(divider)) + 2;
        const uint64_t count =
            (static_cast<uint64_t>(watchdog_timeout_ms_) * 25000 + tick - 1) / tick;
        if (count == 0 || count > 0xffff) {
            logger_->error(
                "Slave {} watchdog timeout {} ms cannot be represented "
                "with divider {}",
                slave, watchdog_timeout_ms_, etohs(divider));
            return false;
        }
        if (!write(kWatchdogTimeRegister, static_cast<uint16>(htoes(static_cast<uint16>(count))))) {
            return false;
        }
        bool has_output_sm = false;
        for (unsigned sm = 0; sm < EC_MAXSM; ++sm) {
            auto& manager = info.SM[sm];
            if (info.SMtype[sm] != 3 || manager.SMlength == 0 || manager.StartAddr == 0) {
                continue;
            }
            has_output_sm = true;
            const auto base = static_cast<uint16>(ECT_REG_SM0 + sm * sizeof(ec_smt));
            uint8 control = 0;
            uint8 activation = 0;
            if (!read(static_cast<uint16>(base + 4), control) ||
                !read(static_cast<uint16>(base + 6), activation)) {
                return false;
            }
            const auto enabled_control = static_cast<uint8>(control | kSmWatchdogTrigger);
            if ((control & kSmWatchdogTrigger) == 0) {
                if (!write(static_cast<uint16>(base + 6), static_cast<uint8>(activation & ~1U)) ||
                    !write(static_cast<uint16>(base + 4), enabled_control) ||
                    !write(static_cast<uint16>(base + 6), activation)) {
                    return false;
                }
            }
            manager.SMflags = htoel(etohl(manager.SMflags) | kSmWatchdogTrigger);
        }
        if (!has_output_sm) {
            logger_->error("Slave {} has outputs but no mapped output SyncManager", slave);
            return false;
        }
        ctx_.userdata = this;
        info.PO2SOconfig = RestoreWatchdog;
        logger_->info(
            "Slave {} process-data watchdog configured: requested {} ms, "
            "divider {}, count {}",
            slave, watchdog_timeout_ms_, etohs(divider), count);
    }
    return true;
}

int EthercatHandle::RestoreWatchdog(ecx_contextt* context, uint16 slave) {
    auto& handle = *static_cast<EthercatHandle*>(context->userdata);
    if (handle.ConfigureWatchdogs(slave)) {
        return 1;
    }
    handle.logger_->error("Slave {} watchdog restore failed; stopping EtherCAT recovery", slave);
    handle.RequestStop();
    return 0;
}

void EthercatHandle::LeaveOperational() {
    operational_requested_ = false;
    if (ctx_.slavecount <= 0) {
        return;
    }
    ctx_.slavelist[0].state = EC_STATE_SAFE_OP;
    if (io_.write_state(&ctx_, 0) != ctx_.slavecount) {
        logger_->warn("Not all slaves acknowledged the shutdown SAFE_OP request.");
    }
    const auto deadline = std::chrono::steady_clock::now() + kShutdownTimeout;
    for (int slave = 1; slave <= ctx_.slavecount; ++slave) {
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
                                   deadline - std::chrono::steady_clock::now())
                                   .count();
        if (remaining <= 0) {
            logger_->warn("Shutdown state confirmation timed out before slave {}.", slave);
            break;
        }
        const auto state =
            io_.state_check(&ctx_, slave, EC_STATE_SAFE_OP, static_cast<int>(remaining));
        if (state != EC_STATE_SAFE_OP) {
            logger_->warn(
                "Slave {} did not confirm SAFE_OP on shutdown: "
                "state={}, AL={}",
                slave, HexWord(ctx_.slavelist[slave].state),
                HexWord(ctx_.slavelist[slave].ALstatuscode));
        }
    }
}

void EthercatHandle::CloseContext() {
    if (!context_closed_.exchange(true)) {
        if (operational_requested_) {
            LeaveOperational();
        }
        ReleaseMailboxQueues();
        DiscardPreparedOutput();
        io_.close(&ctx_);
    }
}

void EthercatHandle::Stop() {
    RequestStop();
    if (current_loop != this) {
        const std::lock_guard<std::mutex> owner(owner_mutex_);
        CloseContext();
    }
}

void EthercatHandle::RebuildNetwork() {
    uint16 type = 0;
    if (io_.broadcast_read(&ctx_.port, 0, ECT_REG_TYPE, sizeof(type), &type, EC_TIMEOUTRET3) !=
        static_cast<int>(identities_.size())) {
        return;
    }
    try {
        operational_requested_ = false;
        if (ConfigureNetwork() && TransitionToOperational() && running_.load() &&
            GatewayStateConfirmed(io_.read_state(&ctx_))) {
            remap_required_ = false;
            wkc_error_count_ = 0;
            logger_->info("EtherCAT gateway mappings rebuilt, waiting for valid WKC");
        }
    } catch (const std::exception& error) {
        logger_->error("EtherCAT gateway recovery suspended: {}", error.what());
    }
    if (remap_required_ && operational_requested_) {
        LeaveOperational();
    }
}

bool EthercatHandle::GatewayStateConfirmed(int state_result) {
    bool confirmed = state_result == EC_STATE_OPERATIONAL;
    for (int slave = 1; slave <= ctx_.slavecount; ++slave) {
        const auto& info = ctx_.slavelist[slave];
        if (info.state != EC_STATE_OPERATIONAL) {
            confirmed = false;
            logger_->warn("EtherCAT slave {} left OP: state={}, AL={}", slave, HexWord(info.state),
                          HexWord(info.ALstatuscode));
        }
    }
    // ecx_readstate 的快速路径接受多于已知数量的响应站。重建或恢复时核实精确站数。
    uint16 al = 0;
    const int responders =
        io_.broadcast_read(&ctx_.port, 0, ECT_REG_ALSTAT, sizeof(al), &al, EC_TIMEOUTRET);
    if (responders != ctx_.slavecount || (etohs(al) & 0x1f) != EC_STATE_OPERATIONAL) {
        confirmed = false;
    }
    if (!confirmed) {
        logger_->warn("EtherCAT OP verification failed: AL={}, responders={}/{}",
                      HexWord(etohs(al)), responders, ctx_.slavecount);
    }
    return confirmed;
}

void EthercatHandle::CheckState() {
    if (!running_.load()) {
        return;
    }
    if (remap_required_) {
        RebuildNetwork();
        return;
    }
    const int state_result = io_.read_state(&ctx_);
    if (has_gateways_) {
        if (!running_.load()) {
            return;
        }
        const bool confirmed = GatewayStateConfirmed(state_result);
        if (!confirmed || wkc_error_count_.load() >= kWkcErrorMax) {
            DegradedHandler();
            remap_required_ = true;
            logger_->warn("EtherCAT will rediscover the complete PDO mapping in PRE-OP");
        } else {
            slaves_operational_ = true;
            ctx_.grouplist[0].docheckstate = FALSE;
        }
        return;
    }
    bool all_operational = state_result > EC_STATE_NONE && ctx_.slavecount > 0;
    if (!all_operational && in_operational_.load()) {
        DegradedHandler();
    }
    for (int slave = 1; slave <= ctx_.slavecount && running_.load(); ++slave) {
        auto& device = ctx_.slavelist[slave];
        if (device.group != 0) {
            continue;
        }
        if (device.state == EC_STATE_OPERATIONAL) {
            device.islost = false;
            continue;
        }
        all_operational = false;
        if (in_operational_.load()) {
            DegradedHandler();
        }
        if (device.state == (EC_STATE_SAFE_OP + EC_STATE_ERROR)) {
            logger_->error("Slave {} SAFE_OP + ERROR, acking.", slave);
            device.state = EC_STATE_SAFE_OP + EC_STATE_ACK;
            io_.write_state(&ctx_, slave);
        } else if (device.state == EC_STATE_SAFE_OP) {
            logger_->error("Slave {} SAFE_OP, requesting OPERATIONAL.", slave);
            device.state = EC_STATE_OPERATIONAL;
            io_.write_state(&ctx_, slave);
        } else if (device.state > EC_STATE_NONE) {
            if (io_.reconfigure(&ctx_, slave, kTimeoutMon) >= EC_STATE_PRE_OP) {
                device.islost = false;
                logger_->info("Slave {} reconfigured.", slave);
            }
        } else {
            io_.state_check(&ctx_, slave, EC_STATE_OPERATIONAL, EC_TIMEOUTRET);
            if (device.state == EC_STATE_NONE) {
                device.islost = true;
                logger_->error("Slave {} lost.", slave);
                if (io_.recover(&ctx_, slave, kTimeoutMon)) {
                    device.islost = false;
                    logger_->info("Slave {} recovered.", slave);
                }
            }
        }
    }
    // 写入 OP 请求并不表示已进入 OP；必须等待下一次实际状态读取确认。
    const bool was_all_operational = slaves_operational_;
    slaves_operational_ = all_operational;
    ctx_.grouplist[0].docheckstate = !all_operational;
    if (all_operational && !was_all_operational) {
        logger_->info("All slaves resumed OPERATIONAL.");
    }
}

void EthercatHandle::WriteOutputs(const OutputFrame& packets) {
    const auto count = static_cast<std::size_t>(ctx_.slavecount);
    for (std::size_t slave = 0; slave < count; ++slave) {
        auto* dest = reinterpret_cast<uint8_t*>(ctx_.slavelist[slave + 1].outputs);
        if (dest == nullptr) {
            continue;
        }

        const std::size_t obytes = static_cast<std::size_t>(ctx_.slavelist[slave + 1].Obytes);
        if (slave < packets.size() && !packets[slave].empty()) {
            const auto& buffer = packets[slave];
            if (slave < slave_configs_.size() && slave_configs_[slave].layout &&
                buffer.size() != obytes) {
                std::memset(dest, 0, obytes);
                logger_->error("Discarded wrong-sized 8CAN output at slave {}", slave);
                continue;
            }
            const std::size_t bytes = std::min(buffer.size(), obytes);
            std::memcpy(dest, buffer.data(), bytes);
            if (bytes < obytes) {
                std::memset(dest + bytes, 0, obytes - bytes);
            }
            continue;
        }

        std::memset(dest, 0, obytes);
    }
}

MotorMessages EthercatHandle::ReadInputs(std::chrono::microseconds period) {
    const auto count = static_cast<std::size_t>(ctx_.slavecount);
    std::vector<const uint8_t*> inputs;
    inputs.reserve(count);
    for (std::size_t slave = 0; slave < count; ++slave) {
        const auto& device = ctx_.slavelist[slave + 1];
        if (slave < slave_configs_.size() && device.Ibytes < slave_configs_[slave].message_size) {
            inputs.push_back(nullptr);
        } else {
            inputs.push_back(reinterpret_cast<const uint8_t*>(device.inputs));
        }
    }
    return DecodeInputs(inputs, count, period);
}

void EthercatHandle::Send(const MotorMessage& message) {
    const auto generation = TrafficGeneration();
    if (!running_.load() || (has_gateways_ && !Ok())) {
        return;
    }

    QueueMessage(message, generation);
}

void EthercatHandle::Send(const MotorMessages& messages) {
    const auto generation = TrafficGeneration();
    if (!running_.load() || (has_gateways_ && !Ok())) {
        return;
    }

    QueueMessages(messages, generation);
}

void EthercatHandle::SendSynchronized(const MotorMessages& messages) {
    const auto generation = TrafficGeneration();
    if (!running_.load() || (has_gateways_ && !Ok())) {
        return;
    }

    QueueSynchronizedMessages(messages, generation);
}

bool EthercatHandle::CheckOutputGap(TimePoint now) {
    if (!last_output_ || now - *last_output_ < std::chrono::milliseconds(watchdog_timeout_ms_)) {
        return false;
    }
    const auto* first = ctx_.slavelist + 1;
    if (std::none_of(first, first + ctx_.slavecount, [](const ec_slavet& slave) {
            return slave.Obytes || slave.Obits;
        })) {
        return false;
    }
    const auto gap = std::chrono::duration_cast<std::chrono::microseconds>(now - *last_output_);
    last_output_.reset();
    DegradedHandler();
    if (!has_gateways_) {
        ResetTraffic();
    }
    WriteOutputs({});
    logger_->warn(
        "EtherCAT PDO output gap {} us reached watchdog budget {} ms; "
        "discarded pending traffic, rechecking AL state and WKC",
        gap.count(), watchdog_timeout_ms_);
    return true;
}

bool EthercatHandle::PdoGrid::Due(TimePoint now, std::uint64_t& skipped) {
    if (now < next) {
        return false;
    }
    const auto past = (now - next) / period;
    next += period * past;
    skipped += static_cast<std::uint64_t>(past);
    if (now - next <= tolerance) {
        return true;
    }
    ++skipped;
    next += period;
    return false;
}

std::optional<EthercatHandle::TimePoint> EthercatHandle::SendScheduled(
    std::chrono::microseconds period, PdoGrid* grid) {
    if (Ok() && pending_output_.empty()) {
        PrepareNextFrame(pending_output_);
    }

    auto node = grid ? grid->next : timing_.start;
    discarded_tails_ += tx_fragments_.Filter(pending_output_, node, io_.now(), period);
    WriteOutputs(pending_output_);
    if (io_.prepare_output) {
        io_.prepare_output();
    }
    for (;;) {
        const auto ready = io_.now();
        timing_.send = ready;
        timing_.output_gap = CheckOutputGap(ready);
        if (timing_.output_gap || !running_.load() || (grid && !grid->Due(ready, skipped_nodes_))) {
            timing_.received = ready;
            return std::nullopt;
        }
        if (!grid || grid->next == node) {
            break;
        }
        // 跨入了更新的有效节点。仅在需要剔除续片时重新拷贝 IOmap，之后再次取时。
        node = grid->next;
        const auto removed = tx_fragments_.Filter(pending_output_, node, ready, period);
        if (removed) {
            discarded_tails_ += removed;
            WriteOutputs(pending_output_);
        }
    }
    io_.send(&ctx_);
    timing_.exchanged = true;
    last_output_ = timing_.send;
    if (grid) {
        grid->next += period;
    }
    return node;
}

void EthercatHandle::ExchangeOnce(std::chrono::microseconds period, PdoGrid* grid) {
    timing_ = {};
    timing_.start = io_.now();
    timing_.node = grid ? grid->next : timing_.start;
    if (!running_.load() || remap_required_) {
        timing_.received = timing_.send = timing_.start;
        return;
    }
    const bool was_operational = in_operational_.load();
    const auto sent_node = SendScheduled(period, grid);
    if (!sent_node) {
        return;
    }
    const int work_counter = io_.receive(&ctx_, EC_TIMEOUTRET);
    timing_.received = io_.now();
    tx_fragments_.Sent(pending_output_, *sent_node, timing_.send);
    pending_output_.clear();
    if (!running_.load()) {
        return;
    }
    wkc_.store(work_counter);
    const bool bad_wkc = !ValidWkc();
    timing_.output_gap = CheckOutputGap(timing_.received);
    if (timing_.output_gap) {
        if (bad_wkc) {
            wkc_error_count_.fetch_add(1);
            LogBadWkc();
        }
        return;
    }
    if (has_gateways_ && slaves_operational_ && !bad_wkc) {
        // 同一映射进入 OP 后计数应保持稳定，额外邮箱计数不能掩盖后续输入丢失。
        confirmed_wkc_ = work_counter;
    }
    if (has_gateways_ && bad_wkc) {
        if (was_operational || wkc_error_count_.load() == 0) {
            LogBadWkc();
            DegradedHandler();
        }
        wkc_error_count_.fetch_add(1);
        return;
    }
    if (wkc_error_iteration_.load() >= kWkcErrorPeriod) {
        wkc_error_iteration_.store(0);
        wkc_error_count_.store(0);
    }
    if (bad_wkc) {
        ResetInputFragments();
        if (!was_operational) {
            // 恢复阶段的坏 WKC 不属于正常 OP 链路错误，不能消耗降级阈值。
            slaves_operational_ = false;
            return;
        }
        wkc_error_count_.fetch_add(1);
        LogBadWkc();
    }
    wkc_error_iteration_.fetch_add(1);
    if (bad_wkc) {
        const bool reached_wkc_threshold = wkc_error_count_.load() >= kWkcErrorMax;
        if (was_operational && reached_wkc_threshold)
            logger_->error(
                "EtherCAT WKC error count exceeded threshold; entering "
                "degraded mode.");
        if (reached_wkc_threshold)
            DegradedHandler();
        return;
    }
    if (!was_operational) {
        if (running_.load() && slaves_operational_) {
            SetSendQueueWarningsSuppressed(false);
            in_operational_.store(true);
            wkc_error_count_.store(0);
            wkc_error_iteration_.store(0);
            logger_->warn("EtherCAT recovered: all slaves OPERATIONAL with valid WKC.");
        }
    }
    if (Ok()) {
        ReceiveCallback callback = CopyReceiveCallback();
        if (callback) {
            const auto messages = ReadInputs(period);
            timing_.dispatch = io_.now();
            callback(messages);
            return;
        }
    }
    ResetInputFragments();
}

void EthercatHandle::LogOverrun(std::uint64_t skipped) const {
    const auto us = [](Clock::duration duration) {
        return std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    };
    const auto dispatch = timing_.dispatch == TimePoint{} ? timing_.delivered : timing_.dispatch;
    logger_->warn(
        "EtherCAT skipped {} PDO nodes (total {}, discarded FD tails {}); last exchange: "
        "start_delay={} prepare={} SOEM={} decode={} callback={} reconfigure={} us",
        skipped, skipped_nodes_, discarded_tails_, us(timing_.start - timing_.node),
        us(timing_.send - timing_.start), us(timing_.received - timing_.send),
        us(dispatch - timing_.received), us(timing_.delivered - dispatch),
        us(timing_.serviced - timing_.delivered));
}

void EthercatHandle::Loop(std::chrono::microseconds period) {
    if (period.count() <= 0) {
        throw std::invalid_argument("EtherCAT loop period must be positive");
    }
    const std::lock_guard<std::mutex> owner(owner_mutex_);
    if (!running_.load()) {
        return;
    }
    const auto* previous_loop = std::exchange(current_loop, this);
    const auto cleanup = encos::utils::MakeScopeExit([&] {
        DiscardPreparedOutput();
        current_loop = previous_loop;
    });
    ResetInputFragments();
    const auto tick = std::chrono::duration_cast<Clock::duration>(period);
    PdoGrid grid{io_.now(), tick,
                 std::min(tick / 10, Clock::duration(std::chrono::microseconds(100)))};
    auto next_state_check = grid.next;
    auto next_warning = grid.next;
    std::uint64_t reported_skips = skipped_nodes_;
    bool starting = true;

    while (running_.load()) {
        ENCOS_TRACY_ZONE("EtherCAT::Cycle");
        auto now = io_.now();
        if (CheckOutputGap(now)) {
            next_state_check = now;
        }
        // 50 ms 仅用于异常复查。健康网络完成首轮确认后只校验过程数据 WKC。
        const bool needs_check = starting || !Ok() || ctx_.grouplist[0].docheckstate || !ValidWkc();
        if (needs_check && now >= next_state_check) {
            const bool rebuilding = remap_required_;
            CheckState();
            now = io_.now();
            if (starting || (rebuilding && !remap_required_)) {
                grid.next = now;
            }
            next_state_check = now + kStateInterval;
            if (remap_required_) {
                next_state_check = rebuilding ? now + kRetryDiscovery : now;
            }
        }
        starting = false;
        if (!running_.load()) {
            break;
        }
        if (!remap_required_ && grid.Due(now, skipped_nodes_)) {
            ExchangeOnce(period, &grid);
            now = io_.now();
            timing_.serviced = timing_.delivered = now;
            if (!running_.load()) {
                break;
            }
            if (timing_.output_gap || CheckOutputGap(now)) {
                next_state_check = now;
                continue;
            }
            if (timing_.exchanged) {
                if (!ValidWkc()) {
                    next_state_check = now;
                    if (has_gateways_) {
                        // 网关已暂停业务，先诊断映射，避免使用失效通道下发时序。
                        continue;
                    }
                }
                ServicePendingReconfigure();
                now = io_.now();
                timing_.serviced = now;
                if (!running_.load()) {
                    break;
                }
                if (CheckOutputGap(now)) {
                    next_state_check = now;
                    continue;
                }
            }
        }
        const auto wake =
            remap_required_ ? std::min(next_state_check, now + kStateInterval) : grid.next;
        if (skipped_nodes_ != reported_skips && now >= next_warning) {
            LogOverrun(skipped_nodes_ - reported_skips);
            reported_skips = skipped_nodes_;
            next_warning = now + std::chrono::seconds(1);
        }
        if (wake > io_.now()) {
            if (io_.sleep_until) {
                io_.sleep_until(wake);
            } else {
                platform::SleepUntil(wake);
            }
        }
        ENCOS_TRACY_FRAME("EtherCAT");
    }
}
