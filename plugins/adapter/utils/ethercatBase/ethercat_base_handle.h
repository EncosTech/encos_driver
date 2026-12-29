// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <soem/soem.h>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "device/motor/types.h"
#include "ethercat_pdo_layout.h"
#include "platform/log.h"
#include "platform/sync.h"
#include "utils/tracy.h"

#pragma pack(push, 1)

using namespace encos;

/** @brief EtherCAT 固定线上槽位；独立于内部消息容量，保持原 PDO 布局 */
struct EthercatCanSlot {
    uint32_t id;
    uint8_t frame_flags{0};
    uint8_t len;
    uint8_t data[8];
};

static_assert(sizeof(EthercatCanSlot) == ethercat::kPdoSlotBytes, "EtherCAT slot size changed");
static_assert(offsetof(EthercatCanSlot, id) == 0, "EtherCAT id offset changed");
static_assert(offsetof(EthercatCanSlot, frame_flags) == 4, "EtherCAT flags offset changed");
static_assert(offsetof(EthercatCanSlot, len) == 5, "EtherCAT length offset changed");
static_assert(offsetof(EthercatCanSlot, data) == 6, "EtherCAT payload offset changed");

/**
 * @brief 2 路普通 CAN 总线 EtherCAT 消息结构（每路 3 个槽位）
 */
typedef struct {
    uint8_t motor_num = 0;    /**< 电机数量 */
    uint8_t can_ide = 0;      /**< CAN 扩展帧标志 */
    EthercatCanSlot motor[6]; /**< 电机数据包 */
} EthercatClassicCanMsg2;

/** @brief 新版 2 路普通 CAN，每路 3 槽，首槽从 PDO 起始字节开始 */
struct EthercatClassicCanMsg2V2 {
    EthercatCanSlot motor[6];
};

/**
 * @brief 8 路普通 CAN 总线 EtherCAT 消息结构（每路 3 个槽位）
 */
typedef struct {
    uint8_t motor_num = 0;     /**< 电机数量 */
    uint8_t can_ide = 0;       /**< CAN 扩展帧标志 */
    EthercatCanSlot motor[24]; /**< 电机数据包 */
    uint8_t reserved[2];       /**< 保留字段 */
} EthercatClassicCanMsg8;

/**
 * @brief 3 路 CAN FD 总线 EtherCAT 网关消息结构（每路 8 个槽位）
 */
typedef struct {
    EthercatCanSlot motor[24]; /**< 电机数据包 */
} EthercatCanFdMsg3;

/** @brief 3 路 CAN FD 总线，每路 10 个固定小槽，支持跨槽分片 */
struct EthercatCanFdMsg3x10 {
    static constexpr std::size_t kBusCount = 3;
    static constexpr std::size_t kSlotsPerBus = 10;
    EthercatCanSlot motor[kBusCount * kSlotsPerBus];
};

/** @brief 手套从站 PDO：5 根手指各 10 个编码器槽位（共 50 槽），每槽位 14 字节 */
typedef struct {
    EthercatCanSlot motor[50];
} EthercatGloveSlots;

#pragma pack(pop)

static_assert(sizeof(EthercatClassicCanMsg2) == 86, "EthercatClassicCanMsg2 size changed");
static_assert(sizeof(EthercatClassicCanMsg2V2) == 84, "EthercatClassicCanMsg2V2 size changed");
static_assert(offsetof(EthercatClassicCanMsg2V2, motor) == 0, "Unexpected 2CAN V2 header");
static_assert(sizeof(EthercatClassicCanMsg8) == 340, "EthercatClassicCanMsg8 size changed");
static_assert(sizeof(EthercatCanFdMsg3) == 336, "EthercatCanFdMsg3 must match 336-byte PDO size");
static_assert(sizeof(EthercatCanFdMsg3x10) == 420,
              "EthercatCanFdMsg3x10 must match 420-byte PDO size");
static_assert(sizeof(EthercatGloveSlots) == 700, "EthercatGloveSlots must match 700-byte PDO size");

inline constexpr std::size_t kEthercatMaxMessageSize =
    ethercat::kPdoChannels * ethercat::kPdoMaxSlots * sizeof(EthercatCanSlot);
inline constexpr std::size_t kEthercatMaxIoMapSize = 1U << 20;

/**
 * @brief 校验 SOEM 从站 PDO/同步管理器描述的 I/O 映射上界
 * @param context SOEM 上下文
 * @param logger 日志记录器
 * @return 映射所需的保守字节上界，描述非法或超过限制时返回空值
 */
std::optional<std::size_t> ComputeEthercatIoMapUpperBound(const ecx_contextt& context,
                                                          LoggerPtr logger);

/**
 * @brief 校验 SOEM 实际映射长度是否为非空且位于已分配容量内
 * @param mapped_bytes SOEM 返回的实际映射字节数
 * @param capacity 已分配的 I/O map 容量
 * @return 映射长度有效时返回 true
 */
bool IsEthercatMappedSizeValid(int mapped_bytes, std::size_t capacity);

inline bool ValidateEthercatIoMap(const ecx_contextt& context, LoggerPtr logger) {
    return ComputeEthercatIoMapUpperBound(context, std::move(logger)).has_value();
}

struct EthercatOutputBuffer {
    std::array<uint8_t, kEthercatMaxMessageSize> storage{};
    std::size_t payload_size{0};
    bool active{false};

    bool empty() const {
        return !active;
    }
    std::size_t size() const {
        return active ? payload_size : 0;
    }
    uint8_t* data() {
        return storage.data();
    }
    const uint8_t* data() const {
        return storage.data();
    }

    void reset(std::size_t size) {
        if (size > storage.size()) {
            throw std::length_error("EtherCAT output exceeds PDO buffer capacity");
        }
        active = size != 0;
        payload_size = active ? size : 0;
        if (active) {
            std::memset(storage.data(), 0, payload_size);
        }
    }

    void clear() {
        active = false;
        payload_size = 0;
    }
};

using EthercatOutputFrame = std::vector<EthercatOutputBuffer>;

/**
 * @brief EtherCAT 句柄基础类，封装公共编解码、回调与发送队列能力
 *
 * 供多个 EtherCAT 插件共享，用于复用报文打包/解包、回调和发送队列管理。
 * 不负责 SOEM 主站初始化、状态迁移与循环驱动。
 */
class EthercatBaseHandle {
public:
    using ReceiveCallback = std::function<void(const MotorMessages&)>;

    /**
     * @brief 构造基础句柄
     * @param logger 日志记录器
     */
    explicit EthercatBaseHandle(LoggerPtr logger);
    virtual ~EthercatBaseHandle() = default;

    /**
     * @brief 设置输入消息回调
     * @param callback 回调函数
     */
    void SetReceiveCallback(ReceiveCallback callback);

    /**
     * @brief 获取各从站映射出的总线数量
     * @return 总线数量列表（索引与从站一致）
     */
    std::vector<int> GetBusSizes() const;

    /** @brief 返回可用总线的编码索引，低 16 位保留物理 CAN 通道号。 */
    std::vector<int> GetBusIndices() const;

    /** @brief 检查从站及物理通道是否存在且已启用，编号从 0 起。 */
    bool HasBus(int slave, int bus) const;

    /** @brief 8CAN 单通道扫描上限，禁用通道返回 0，其他从站沿用普通扫描策略。 */
    std::optional<std::size_t> GatewayScanLimit(int slave, int bus) const;

protected:
    /** @brief 降级期间抑制发送队列高水位日志，仍保留队列裁剪。 */
    void SetSendQueueWarningsSuppressed(bool suppressed);
    /**
     * @brief 从站 I/O 报文格式类型
     */
    enum class SlaveFormat {
        None,             /**< 未识别 */
        ClassicCan2Bus,   /**< 2 路普通 CAN，每路 3 槽位 */
        ClassicCan2BusV2, /**< 2 路普通 CAN，无头，每路 3 槽位 */
        ClassicCan8Bus,   /**< 8 路普通 CAN，每路 3 槽位 */
        Gateway8Can,      /**< 经 SDO 确认的 8CAN 分块或逐通道映射 */
        CanFd3Bus,        /**< 3 路 CAN FD，每路 8 槽位 */
        CanFd3Bus10Slots, /**< 3 路 CAN FD，每路 10 槽位，支持分片 */
        Glove             /**< 手套从站 PDO：50 个编码器槽位 + 1 个命令槽位 */
    };

    /**
     * @brief 单个从站的格式与容量配置
     */
    struct SlaveConfig {
        SlaveFormat format{SlaveFormat::None}; /**< 数据格式 */
        std::size_t bus_count{0};              /**< 物理通道数量，包含已关闭的通道 */
        std::size_t motors_per_bus{0};         /**< 固定布局每条总线每周期槽位数量 */
        std::size_t message_size{0};           /**< 报文大小 */
        std::optional<ethercat::PdoLayout> layout{}; /**< 网关实际生效的映射 */

        std::size_t Slots(std::size_t bus) const {
            if (bus >= bus_count) {
                return 0;
            }
            return layout ? layout->slots[bus] : motors_per_bus;
        }

        /** @brief CAN FD 通道首槽在 PDO 中的下标，调用前须验证该通道已启用。 */
        std::size_t FirstSlot(std::size_t bus) const {
            return layout ? layout->offsets[bus] / sizeof(EthercatCanSlot) : bus * motors_per_bus;
        }

        bool LegacyShortSlots() const {
            if (format == SlaveFormat::Gateway8Can) {
                return layout && layout->uses_blocks && Slots(0) == 8;
            }
            return format != SlaveFormat::CanFd3Bus10Slots;
        }
    };

    /** @brief 根据双向校验后的 SDO 映射创建 8CAN 网关配置。 */
    static SlaveConfig GatewayConfig(const ethercat::PdoLayout& layout);

    /** @brief 由周期线程在重连后发布布局并清空原有收发状态。 */
    void ReplaceSlaveConfigs(std::vector<SlaveConfig> configs);

    /** @brief 由周期线程在通信中断时清空排队消息、同步代次和未完成分片。 */
    void ResetTraffic();

    /** @brief 在检查链路可用性前获取通信代次，防止重连后迟到的命令入队。 */
    std::uint64_t TrafficGeneration() const {
        return traffic_generation_.load();
    }

    /**
     * @brief 按 PDO 字节数识别其他固定格式，8CAN 网关必须通过身份和 SDO 映射确认
     * @param output_pdo_size 输出 PDO 字节数
     * @param input_pdo_size 输入 PDO 字节数，2CAN 和 420 字节布局要求双向长度一致。仅旧版 2CAN
     * 允许省略输入长度。
     * @return 精确匹配时返回对应配置，否则返回零 Bus 的未识别配置
     */
    static SlaveConfig ClassifyOutputPdoSize(
        std::size_t output_pdo_size, std::optional<std::size_t> input_pdo_size = std::nullopt);

    /**
     * @brief 判断从站配置是否对应受支持的 PDO 格式
     * @param config 从站配置
     * @return 需要创建 Bus 和配置 PDO 时返回 true
     */
    static bool HasSupportedPdo(const SlaveConfig& config);

    /** @brief 判断是否使用支持 CAN FD 分片的固定小槽布局。 */
    static bool UsesCanFdSlots(SlaveFormat format);

    using OutputFrame = EthercatOutputFrame;

    /**
     * @brief 将即时业务消息直接填入待发送帧空槽，并统一裁剪过载队列
     * @param message 业务消息
     * @param generation 检查链路前记录的通信代次
     */
    void QueueMessage(const MotorMessage& message, std::uint64_t generation);

    /**
     * @brief 将即时业务消息批量填入待发送帧空槽，并统一裁剪过载队列
     * @param messages 业务消息列表
     * @param generation 检查链路前记录的通信代次
     */
    void QueueMessages(const MotorMessages& messages, std::uint64_t generation);

    /**
     * @brief 将软同步批次填入前序普通消息的剩余槽位，并封闭该批次涉及的总线边界
     * @param messages 完整业务消息批次
     * @param generation 检查链路前记录的通信代次
     */
    void QueueSynchronizedMessages(const MotorMessages& messages, std::uint64_t generation);

    /**
     * @brief 将业务电机消息打包为新的 EtherCAT 输出帧序列
     * @param messages 业务消息列表
     * @param slave_count 当前从站数量
     * @return 按周期发送顺序组织的输出帧
     */
    std::vector<OutputFrame> PackMessages(const MotorMessages& messages,
                                          std::size_t slave_count) const;

    using InputClock = std::chrono::steady_clock;

    /**
     * @brief 从 EtherCAT 输入区解码为业务消息列表
     * @param inputs 每个从站的输入缓冲区指针
     * @param slave_count 当前从站数量
     * @param cycle_period 主站交换周期，用于限制分片重组期限
     * @param now 当前 PDO 快照的采样时刻
     * @return 解码后的业务消息列表
     */
    MotorMessages DecodeInputs(const std::vector<const uint8_t*>& inputs, std::size_t slave_count,
                               std::chrono::microseconds cycle_period,
                               InputClock::time_point now = InputClock::now());

    /** @brief 由接收线程在链路中断时丢弃全部未完成的输入分片。 */
    void ResetInputFragments();

    /**
     * @brief 从统一的待发送帧队列取出一帧
     * @param frame 输出参数，成功时写入帧数据
     * @return true 表示成功取出
     */
    bool PrepareNextFrame(OutputFrame& frame);

    /**
     * @brief 线程安全复制当前接收回调
     * @return 回调函数副本
     */
    ReceiveCallback CopyReceiveCallback() const;

    /** @brief 从站格式配置表 */
    std::vector<SlaveConfig> slave_configs_;
    /** @brief 主循环运行标志 */
    std::atomic<bool> running_{false};
    /** @brief EtherCAT 是否处于 OP 状态 */
    std::atomic<bool> in_operational_{false};
    /** @brief 日志记录器 */
    LoggerPtr logger_;

private:
    struct InputFragment {
        MotorPackMsg message{};
        InputClock::time_point deadline{};
        unsigned received{0};
        unsigned previous_received{0};
        std::size_t remaining_pdos{0};
    };

    void DecodeFragmentedInputs(const uint8_t* input, std::size_t slave,
                                std::chrono::microseconds cycle_period, InputClock::time_point now,
                                MotorMessages& result);

    std::vector<std::vector<std::array<InputFragment, 5>>> input_fragments_;

    struct QueuedFrame {
        OutputFrame frame;
        std::unordered_map<int, std::size_t> bus_generations;
    };

    /**
     * @brief 按总线填充已有帧空槽，不覆盖已占用槽位；容量不足时追加新帧
     * @param synchronized_buses 收集实际打包的软同步总线；nullptr 表示即时请求，不受代次限制
     */
    void PackMessagesIntoQueue(const MotorMessages& messages, std::size_t slave_count,
                               std::deque<QueuedFrame>& send_queue,
                               std::unordered_set<int>* synchronized_buses = nullptr) const;

    /**
     * @brief 裁剪时保留最新帧及其依赖的前一帧，清理失去首片的续片。
     * @return 丢弃的待发送帧数，供释放发送锁后记录告警。
     */
    std::size_t TrimSendQueueLocked();

    void ResetTrafficLocked();

    /** @brief 到达时打包并裁剪；软同步批次完成后递增其涉及总线的代次 */
    void QueueBatch(const MotorMessages& messages, std::uint64_t generation, bool synchronized);

    /** @brief 回调读写互斥锁 */
    mutable ENCOS_TRACY_LOCKABLE(platform::Mutex, callback_mutex_, "EtherCAT::callback_mutex");
    /** @brief 接收回调函数 */
    ReceiveCallback receive_callback_;
    /** @brief 发送队列互斥锁 */
    mutable ENCOS_TRACY_LOCKABLE(platform::Mutex, send_mutex_, "EtherCAT::send_mutex");
    /** @brief 即时请求与已 commit 控制消息共用的待发送帧队列 */
    std::deque<QueuedFrame> send_frames_;
    /** @brief 每条总线当前的控制消息打包代次 */
    std::unordered_map<int, std::size_t> bus_generations_;
    std::atomic<std::uint64_t> traffic_generation_{0};
    std::atomic<bool> send_queue_warnings_suppressed_{false};
};
