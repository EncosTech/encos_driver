// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ecrt.h>
#include <mutex>
#include <string>
#include <vector>

#include "ethercat_base_handle.h"
#include "ethercat_can_timing.h"
#include "ethercat_cycle_options.h"
#include "ethercat_igh_pdo.h"

/**
 * @brief IGH 主站版 EtherCAT handle（直连模式）。
 *
 * 该类负责主站相关逻辑：
 * 1) 通过 ecrt 初始化/激活 IGH master + domain；
 * 2) 建立 PDO 映射与偏移量表；
 * 3) 在实时循环中完成 domain 收发。
 *
 * 主站无关逻辑（消息打包、解包、回调/队列管理）全部复用 EthercatBaseHandle。
 */
class EthercatIGHHandle final : public EthercatBaseHandle {
public:
    /**
     * @param interface_name IGH master ID 的十进制字符串，例如 "0" -> master0。
     *                      为空或非纯数字时抛出异常。
     * @param logger        上层注入的日志器。
     * @param extend        已解析的扩展配置信封；含位时序字段的通道注册 CAN 时序 SDO。
     */
    explicit EthercatIGHHandle(std::string interface_name, LoggerPtr logger,
                               AdapterExtend extend = {});
    ~EthercatIGHHandle();

    /**
     * @brief 入队发送消息。真正下发在 Loop() 周期线程中执行。
     */
    void Send(const MotorMessage& message);
    void Send(const MotorMessages& messages);
    void SendSynchronized(const MotorMessages& messages);

    /** @brief 使用构造时配置的通信周期运行 */
    void Loop() {
        Loop(cycle_period_);
    }
    /** @brief 使用显式指定的正数周期运行 */
    void Loop(std::chrono::microseconds period);

    EthercatIGHHandle(const EthercatIGHHandle&) = delete;
    EthercatIGHHandle& operator=(const EthercatIGHHandle&) = delete;

    void Stop();

    bool Ok() const {
        return running_.load() && in_operational_.load();
    }

    std::chrono::microseconds CyclePeriod() const {
        return cycle_period_;
    }

    /**
     * @brief 在周期线程退出后释放 IGH 主站资源。
     *
     * 可重复调用；调用方必须先请求 Stop 并等待 Loop 返回。
     */
    void Release();

    /**
     * @brief 在运行中的主站上把 extend 中 `buses` 点名的通道重新下发时序
     * @param extend 已解析的增量配置信封
     * @return 全部点名通道都成功时返回 true
     *
     * 只应用 `buses` 中显式点名的总线。用 `ecrt_master_sdo_download`——
     * `ecrt_slave_config_sdo*` 在 `ecrt_master_activate()` 之后调用是静默无效的。
     */
    bool ApplyCanTimingUpdates(const AdapterExtend& extend);

private:
    friend class EthercatIGHHandleTestAccess;
    explicit EthercatIGHHandle(LoggerPtr logger) : EthercatBaseHandle(std::move(logger)) {}

    /**
     * @brief 单个“电机槽位”在 process data 中的字节偏移。
     */
    struct MotorOffsets {
        unsigned int id{0};
        unsigned int frame_flags{0};
        unsigned int dlc{0};
        std::array<unsigned int, 8> data{};
    };

    /**
     * @brief 单个 slave 在 process data 中的全部偏移（输入 + 输出）。
     */
    struct SlaveOffsets {
        unsigned int out_motor_num{0};
        unsigned int out_can_ide{0};
        std::vector<MotorOffsets> out_motor{};

        unsigned int in_motor_num{0};
        unsigned int in_can_ide{0};
        std::vector<MotorOffsets> in_motor{};

        uint8_t mapped_output_sync{0};
        uint8_t mapped_input_sync{0};
        unsigned int mapped_output{0};
        unsigned int mapped_input{0};
    };

    struct GatewayCheck {
        ec_sdo_request_t* request;
        std::size_t slave;
        ethercat::igh::ExpectedSdo expected;
    };

    /** @brief 按已注册的连续字节区读写整个 PDO，其他固定格式逐项访问。 */
    static bool UsesMappedRegion(const SlaveConfig& config) {
        return config.layout.has_value() || config.format == SlaveFormat::ClassicCan2BusV2 ||
               config.format == SlaveFormat::CanFd3Bus10Slots;
    }

    bool Initialize();
    /** @brief 在 PRE-OP 校验生效的分配和条目，选择本次应注册的布局。 */
    SlaveConfig ReadGatewayConfig(std::uint16_t slave, ec_slave_info_t info,
                                  ethercat::PdoConfiguration& plan);
    ethercat::PdoSdo GatewaySdo(std::uint16_t slave);
    /** @brief 注册一个 SM 和对应的连续域，记录 OP 后需要复核的对象。 */
    void RegisterGatewaySync(std::uint16_t slave, ec_direction_t direction, bool changing_layout);
    /** @brief 主站重放 PDO 配置时持续交换全零数据，待 OP、WKC 及映射均验证后才允许业务。 */
    bool WaitForGateway();
    bool GatewaysOperational() const;
    bool RecoverGateway();
    void CloseMaster();
    bool ConfigureDomainEntries(const ethercat::PdoConfiguration& plan);
    void ConfigureSlaveConfigs(ethercat::PdoConfiguration& plan);
    /** @brief 下发一个 SDO；被从站拒绝时记录 abort code 并返回 false */
    bool DownloadSdo(std::size_t slave, std::uint16_t index, std::uint8_t subindex,
                     std::uint32_t value, std::size_t size);
    /** @brief 读一个 32 位 SDO；失败不改变调用结果 */
    bool UploadSdoU32(std::size_t slave, std::uint16_t index, std::uint8_t subindex,
                      std::uint32_t* out);
    /**
     * @brief 把一条通道的时序下发到从站
     *
     * 固件先暂存子索引 1..4、由 `apply`（5）提交，所以先回读 1..4 作为种子，
     * 用条目覆盖后写全四项，再写 apply，最后读 status（6）判断是否被拒。
     */
    bool DownloadBusTiming(std::size_t slave, unsigned channel,
                           const nlohmann::json& override_json);
    /**
     * @brief 为配置了位时序的通道注册 SDO 下载
     *
     * IGH 在主站进入 SAFE_OP 时下发这些 SDO，因此在激活前注册即可。
     *
     * @return 所有 SDO 都成功注册时返回 true
     */
    bool ApplyCanTimingSdos();
    MotorMessages ReadInputs(std::chrono::microseconds period);
    void WriteOutputs(const OutputFrame& packets);
    void ClearOutput(std::size_t slave);
    void ClearOutputs();
    void CheckMasterState();
    void CheckDomainState();
    void CheckSlaveStates();

    // ENC28 手套整包从站 (vendor/product)；与新固件一致。
    static constexpr uint32_t kSlaveVendorId = 0x0000ffea;
    static constexpr uint32_t kSlaveProductCode = 0x00000201;

    // 原始输入的 IGH master ID 字符串。
    std::string interface_name_;
    // 已解析的扩展配置信封（CAN 位时序）。
    AdapterExtend extend_;
    ethercat::PdoRequests pdo_requests_;
    std::vector<GatewayCheck> gateway_checks_;
    bool has_gateway_{false};
    std::chrono::microseconds cycle_period_{encos::ethercat::kDefaultCyclePeriod};
    // IGH master index（ecrt_request_master 入参）。
    unsigned int master_index_{0};
    // 参与 PDO 映射的 slave 数量（来自主站实时扫描结果）。
    std::size_t slave_count_{1};

    // IGH 运行时对象。
    ec_master_t* master_{nullptr};
    ec_domain_t* domain_{nullptr};
    uint8_t* domain_pd_{nullptr};
    ec_master_state_t master_state_{};
    ec_domain_state_t domain_state_{};
    std::vector<ec_slave_config_t*> slave_config_handles_;
    std::vector<ec_slave_config_state_t> slave_states_;
    // 从站首次达到 OP 前，PREOP/SAFEOP 属于正常初始化过程。
    std::vector<bool> slave_reached_operational_;
    std::chrono::steady_clock::time_point last_slave_state_check_{};

    // 每个 slave 的 PDO 偏移缓存，避免循环中查表/解析对象字典。
    std::vector<SlaveOffsets> slave_offsets_;
    // 每个 slave 实际扫描到的 identity。IGH 注册 PDO entry 时必须匹配具体 slave。
    std::vector<uint32_t> slave_vendor_ids_;
    std::vector<uint32_t> slave_product_codes_;
    // 连续空闲周期下避免重复清零 PDO 输出区。
    bool outputs_cleared_{false};
    std::mutex release_mutex_;
};
