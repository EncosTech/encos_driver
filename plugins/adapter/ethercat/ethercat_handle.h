// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <mutex>
#include <optional>
#include <soem/soem.h>
#include <string>
#include <vector>

#include "ethercat_base_handle.h"
#include "ethercat_can_timing.h"
#include "ethercat_cycle_options.h"

namespace encos::ethercat {

/** @brief 同身份网关混接时按各站 SII 核对 SM 起点与 LRW 限制。 */
void CheckRepeatedGatewaySii(ecx_contextt& context, uint16 slave);
/** @brief 校验 SOEM 分段所需的收发缓冲区数量以及首条 LRD 的载荷空间。 */
void ValidateProcessDataGroup(const ec_groupt& group);

/** @brief 记录 SOEM 实际发出的跨周期 CAN FD 首片，仅允许下一节点续发同组尾片。 */
class TxFragmentWindow {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    /** @brief 在映射建立时保存启用的分片通道范围；周期收发期间不分配内存。 */
    template <typename Configs, typename UsesFd>
    void Configure(const Configs& configs, UsesFd uses_fd) {
        Reset();
        channels_.clear();
        for (std::size_t slave = 0; slave < configs.size(); ++slave) {
            const auto& config = configs[slave];
            if (!uses_fd(config.format)) {
                continue;
            }
            for (std::size_t bus = 0; bus < config.bus_count; ++bus) {
                if (const auto count = config.Slots(bus)) {
                    channels_.push_back(
                        {slave, config.message_size, config.FirstSlot(bus), count, {}});
                }
            }
        }
    }

    /** @brief 故障或关闭使上一拍的全部续片资格失效。 */
    void Reset() {
        previous_node_.reset();
    }

    /** @brief 仅剔除已失去首片或超过发送期限的续片，返回剔除的槽数。 */
    std::size_t Filter(EthercatOutputFrame& frame, TimePoint node, TimePoint now,
                       Clock::duration period) const;
    /** @brief 在实际提交 SOEM 后记录下一拍仍可续发的组。 */
    void Sent(const EthercatOutputFrame& frame, TimePoint node, TimePoint actual);

private:
    struct Channel {
        std::size_t slave;
        std::size_t message_size;
        std::size_t first_slot;
        std::size_t count;
        EthercatCanSlot previous;

        bool HasBuffer(const EthercatOutputFrame& frame) const {
            return slave < frame.size() && frame[slave].size() == message_size;
        }
    };

    std::vector<Channel> channels_;
    std::optional<TimePoint> previous_node_;
    TimePoint previous_send_{};
};

}  // namespace encos::ethercat

class EthercatHandle final : public EthercatBaseHandle {
public:
    static constexpr auto kDefaultLoopPeriod = encos::ethercat::kDefaultCyclePeriod;

    /**
     * @brief 构造主站并完成 SAFE_OP 配置，暂不启动输出
     * @param ifname 网络接口名
     * @param logger 日志记录器
     * @param extend 已解析的扩展配置信封；给出位时序字段的通道在 SAFE_OP 下发 SDO
     */
    EthercatHandle(std::string ifname, LoggerPtr logger, AdapterExtend extend = {});
    ~EthercatHandle();

    std::chrono::microseconds CyclePeriod() const {
        return cycle_period_;
    }
    void Send(const MotorMessage& message);
    void Send(const MotorMessages& messages);
    void SendSynchronized(const MotorMessages& messages);
    /** @brief 工作线程完成优先级和内存准备后请求 OP；失败时向启动方抛出异常 */
    void StartOperational();
    /** @brief 使用构造时配置的通信周期运行 */
    void Loop() {
        Loop(cycle_period_);
    }
    /** @brief 使用显式指定的正数周期运行 */
    void Loop(std::chrono::microseconds period);

    EthercatHandle(const EthercatHandle&) = delete;
    EthercatHandle& operator=(const EthercatHandle&) = delete;
    void RequestStop();
    /** @brief 请求停止，等待周期线程释放端口后降至 SAFE_OP 并关闭；循环内仅请求停止。 */
    void Stop();
    /** @brief 仅在运行且已确认 OP 与有效过程数据时返回 true */
    bool Ok() const;
    /** @brief 等待启动循环确认从站处于 OP 且过程数据 WKC 有效 */
    bool WaitUntilOperational(std::chrono::milliseconds timeout) const;

    /**
     * @brief 在循环线程上把 extend 中 `buses` 点名的通道重新下发时序
     * @param extend 已解析的增量配置信封
     * @return 全部点名通道都成功时返回 true
     * @throws std::runtime_error 通道或实例不可用，或在本适配器的 PDO 线程上同步调用
     *
     * SOEM 非线程安全，因此本函数只把请求交给循环线程执行，不自作 I/O。
     */
    bool ReconfigureBuses(const AdapterExtend& extend);

private:
    friend class EthercatHandleTestAccess;
    explicit EthercatHandle(LoggerPtr logger) : EthercatBaseHandle(std::move(logger)) {}
    bool Initialize();
    bool ConfigureNetwork();
    void RebuildNetwork();
    void ReleaseMailboxQueues();
    void MapProcessData();
    ethercat::PdoSdo GatewaySdo(uint16 slave);
    bool UsesLegacySm(uint16 slave);
    void DiscoverGateways(std::vector<SlaveConfig>& configs);
    int ExchangeProcessData();
    bool ValidWkc() const;
    /** @brief 按 extend_ 逐通道下发 CAN 位时序 SDO；未配置时直接成功 */
    bool ApplyChannelTimings();
    /** @brief 写一个 SDO；失败时记录并返回 false */
    bool WriteSdo(int slave, std::uint16_t index, std::uint8_t subindex, std::uint32_t value,
                  std::uint8_t size);
    /** @brief 读一个 32 位 SDO；仅用于失败时的诊断，失败不改变调用结果 */
    bool ReadSdoU32(int slave, std::uint16_t index, std::uint8_t subindex, std::uint32_t* out);

    /**
     * @brief 把一条通道的时序下发到从站（只在循环线程上调用）
     * @param slave SOEM 从站索引（从 1 起）
     * @param channel CAN 通道号
     * @param override_json 该总线在 `buses` 中的覆盖条目
     * @return 下发并被从站接受时返回 true
     *
     * 固件先暂存子索引 1..4、由 `apply`（5）提交，所以这里先读回 1..4
     * 作为种子、用条目 覆盖后写全四项，再写 `apply=1`，最后读
     * `status`（6）判断是否被拒。
     */
    bool ApplyBusTiming(int slave, unsigned channel, const nlohmann::json& override_json);

    /** @brief 由循环线程取出并执行挂起的重配请求 */
    void ServicePendingReconfigure();
    /** @brief 让挂起的请求以异常结束，避免被阻塞的调用方活过关闭流程 */
    void FailPendingReconfigure(const char* reason);

    /** @brief 提取主站级看门狗选项，剩余 extend_ 只含 CAN 时序配置 */
    void ParseWatchdogOptions();
    /** @brief 在 PREOP 配置输出 SM 看门狗并读回验证；保留原分频 */
    bool ConfigureWatchdogs(int only_slave = 0);
    /** @brief 从站复位后的 PREOP→SAFEOP 回调；配置失败停止主站恢复 */
    static int RestoreWatchdog(ecx_contextt* context, uint16 slave);
    /** @brief 在同一个有限等待窗口内确认各从站退出 OP */
    void LeaveOperational();
    void CloseContext();
    bool TransitionToOperational();
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    /** @brief 仅在循环线程维护，便于在超期时区分准备、SOEM 收发和同步反馈耗时。 */
    struct CycleTiming {
        TimePoint node;
        TimePoint start;
        TimePoint send;
        TimePoint received;
        TimePoint dispatch;
        TimePoint delivered;
        TimePoint serviced;
        bool exchanged = false;
        bool output_gap = false;
    };
    bool CheckOutputGap(TimePoint now);
    void LogOverrun(std::uint64_t skipped) const;
    bool GatewayStateConfirmed(int state_result);
    void CheckState();
    struct PdoGrid {
        TimePoint next;
        Clock::duration period;
        Clock::duration tolerance;
        /** @brief 前进到最近可发送的固定节点，累计已错过的节点数。 */
        bool Due(TimePoint now, std::uint64_t& skipped);
    };
    void ExchangeOnce(std::chrono::microseconds period, PdoGrid* grid = nullptr);
    std::optional<TimePoint> SendScheduled(std::chrono::microseconds period, PdoGrid* grid);
    void DiscardPreparedOutput();
    void DegradedHandler();
    void LogBadWkc();

    /** @brief 使用当前平台的网络后端打开 SOEM 端口 */
    bool OpenPort();

    void WriteOutputs(const OutputFrame& packets);
    MotorMessages ReadInputs(std::chrono::microseconds period);

    std::string ifname_;
    AdapterExtend extend_;
    ethercat::PdoRequests pdo_requests_;
    /** @brief 标识、版本、序列号及 8CAN 输入 SM 地址，重连时防止错用其他固件布局。 */
    std::vector<std::array<uint32, 5>> identities_;
    bool has_gateways_{false};
    bool remap_required_{false};
    CycleTiming timing_{};
    /** @brief 由启动和循环线程持有，防止 Stop 并发关闭 SOEM 端口。 */
    std::mutex owner_mutex_;
    OutputFrame pending_output_;
    ethercat::TxFragmentWindow tx_fragments_;
    std::uint64_t skipped_nodes_ = 0;
    std::uint64_t discarded_tails_ = 0;
    std::optional<TimePoint> last_output_;
    std::chrono::microseconds cycle_period_{encos::ethercat::kDefaultCyclePeriod};
    ecx_contextt ctx_{};
    std::vector<char> io_map_;
    std::atomic<int> expected_wkc_{0};
    /** @brief 本次映射在 OP 确认过的网关 WKC，包含可能独立分帧的邮箱贡献。 */
    int confirmed_wkc_{0};
    std::atomic<int> wkc_{0};
    std::atomic<int> wkc_error_count_{0};
    std::atomic<int> wkc_error_iteration_{0};
    std::atomic<bool> context_closed_{true};
    bool slaves_operational_{false};
    bool operational_requested_{false};
    unsigned watchdog_timeout_ms_{100};
    /** @brief 重配请求的交接：调用方入队并等待，循环线程执行 */
    std::mutex reconfigure_mutex_;
    struct ReconfigureRequest {
        AdapterExtend extend;
        std::promise<void> completion;
    };
    std::deque<ReconfigureRequest> pending_reconfigure_;
    /** @brief SOEM 调用边界；生产使用默认实现，测试可替换为确定性链路模拟 */
    struct IoOperations {
        TimePoint (*now)() = Clock::now;
        void (*sleep_until)(TimePoint) = nullptr;
        void (*prepare_output)() = nullptr;
        decltype(&ecx_config_init) config_init = ecx_config_init;
        decltype(&ecx_config_map_group) map_group = ecx_config_map_group;
        decltype(&ecx_configdc) config_dc = ecx_configdc;
        decltype(&ecx_BRD) broadcast_read = ecx_BRD;
        decltype(&ecx_FPRD) read_register = ecx_FPRD;
        decltype(&ecx_FPWR) write_register = ecx_FPWR;
        decltype(&ecx_close) close = ecx_close;
        decltype(&ecx_readstate) read_state = ecx_readstate;
        decltype(&ecx_writestate) write_state = ecx_writestate;
        decltype(&ecx_statecheck) state_check = ecx_statecheck;
        decltype(&ecx_reconfig_slave) reconfigure = ecx_reconfig_slave;
        decltype(&ecx_recover_slave) recover = ecx_recover_slave;
        decltype(&ecx_send_processdata) send = ecx_send_processdata;
        decltype(&ecx_receive_processdata) receive = ecx_receive_processdata;
        decltype(&ecx_SDOwrite) sdo_write = ecx_SDOwrite;
        decltype(&ecx_SDOread) sdo_read = ecx_SDOread;
    } io_;
};
