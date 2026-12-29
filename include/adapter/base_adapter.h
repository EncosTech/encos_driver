// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "adapter/adapter_statistics.h"
#include "adapter/pin_sample.h"
#include "device/motor/types.h"
#include "encos/export.h"
#include "platform/log.h"

namespace encos {

class Bus;
class EncosDriverManager;
class FakeAdapterControl;
class Glove;
class RelayServer;
class BaseAdapterTestAccess;

/**
 * @brief 传输层适配器抽象基类（如 CAN、EtherCAT 等）
 *
 * `BaseAdapter` 仅负责底层 `MotorMessage` 的传输和接收入口；对象生命周期、
 * 已知总线和消息路由均由 `EncosDriverManager` 统一管理。
 * 具体的适配器必须实现 `Send` 和 `GetBuses` 方法。
 */
class ENCOS_BASE_API BaseAdapter {
public:
    friend class EncosDriverManager;
    friend class Bus;
    friend class Motor;
    friend class RelayServer;
    friend class BaseAdapterTestAccess;

    /**
     * @brief 获取（或创建）指定适配器索引的 `Bus` 实例
     * @param idx 对应的总线索引
     * @throws std::out_of_range 所选 8CAN 网关通道已关闭或不在物理通道范围内
     * @return 非拥有的 `Bus` 裸指针
     */
    Bus* GetBus(int idx = 0);

    /**
     * @brief 获取（或创建）指定从站和总线索引的 `Bus` 实例
     * @param slave_idx 网络中的从站索引
     * @param bus_idx 从站上的总线索引
     * @throws std::out_of_range 所选 8CAN 网关通道已关闭或不在物理通道范围内
     * @return 非拥有的 `Bus` 裸指针
     */
    Bus* GetBus(int slave_idx, int bus_idx);

    /**
     * @brief 获取（或创建）指定从站索引的 `Glove` 手套整手视图
     * @param slave_idx 网络中的手套从站索引
     * @return 非拥有的 `Glove` 裸指针
     *
     * 同一从站重复调用会返回同一存活对象。返回指针由驱动管理器拥有；调用
     * `DeleteGlove()` 后不得再使用。
     */
    Glove* GetGlove(int slave_idx);

    /**
     * @brief 返回此适配器管理的所有已知 `Bus` 实例
     * @return 总线索引到非拥有 `Bus` 裸指针的映射
     *
     * 实现应返回适配器总线的快照。
     */
    virtual std::unordered_map<int, Bus*> GetBuses() = 0;

    /**
     * @brief 检查适配器是否正常运行
     * @return 如果适配器正常返回 true，否则返回 false
     */
    virtual bool Ok() = 0;

    /**
     * @brief 用扩展配置信封中的 `buses` 增量更新已初始化实例的总线参数
     * @param extend_json 宿主规范化的扩展配置串；空串表示没有更新请求
     * @return 该适配器支持运行期总线重配置并已处理本次配置时返回 true；默认实现
     *         （不支持该能力）在非空配置下返回 false
     * @throws std::runtime_error 信封或字段非法、指向不存在的总线，或配置被设备拒绝
     *
     * 只应用 `buses` 中显式点名的总线，顶层公共参数 MUST 被忽略并记录诊断。不做跨总线
     * 回滚：已成功的总线保持新配置。重配会中断目标总线上正在传输的报文，调用方负责
     * 先停止该总线的流量。
     *
     * 默认实现只记录一条诊断并返回 false，因此不支持的适配器无需改动。
     */
    virtual bool UpdateBusExtend(const std::string& extend_json);

    /**
     * @brief 查询 Fake 适配器控制能力
     * @return 如果适配器支持 Fake 控制则返回非空指针，否则返回空
     */
    virtual FakeAdapterControl* GetFakeAdapterControl();

    /** @brief 返回线程安全值快照；不支持统计的适配器返回空。读取不执行 IO。 */
    std::optional<AdapterStatistics> GetStatistics() const;

    /** @brief 为已开启 PIN 采样的 Ethernet 会话注册回调，传入空函数注销。
     * 回调在独立线程按投递顺序执行。替换或注销时丢弃旧订阅的排队项，并等待当前调用完成。
     * 从回调内注销或销毁时，当前调用可以正常返回。
     */
    void SetPinSampleCallback(std::function<void(const PinSample&)> callback);

    virtual ~BaseAdapter();

    /**
     * @brief 提交所有总线当前保留的消息并进入软同步模式
     *
     * 本函数只等待具体 Adapter 接收该批次，不等待物理链路发送或设备响应完成。
     * 电机五类运动 Control 等待提交；Stop、Brake、参数、扫描、ID 管理、IMU 和 PMS 即时发送。
     * Battery、Glove 与自定义 Device 保持原有发送策略。
     */
    void Commit();

    /**
     * @brief 批量设置所有总线的软同步发送模式
     * @param enabled true 时运动控制等待对应 Bus 或 Adapter Commit；false 时恢复直接提交
     * PVTControl、PosControl、SpdControl、CurControl、TorControl
     * 等待提交，带反馈的调用也不会自动提交。 Stop、Brake、参数、扫描、ID 管理、IMU 和 PMS
     * 即时发送；其他设备保持原有策略。
     */
    void SetSyncMode(bool enabled);

    /**
     * @brief 获取适配器使用的网络接口名称
     * @return 接口名称字符串
     */
    std::string GetInterfaceName() const;

    /**
     * @brief 获取所有电机的最后已知状态
     * @return 电机唯一ID -> MotorStatus 的映射
     */
    std::map<std::int64_t, MotorStatus> GetMotorStatus();

    /**
     * @brief 获取指定电机的最后已知状态
     * @param bus_idx 总线索引
     * @param motor_idx 电机索引
     * @param life_cycle_deduction 本次读取扣减的生命周期值，<=0 时不扣减
     * @return 电机状态，如果不可用则返回空
     */
    std::optional<MotorStatus> GetMotorStatus(int bus_idx, int motor_idx,
                                              int life_cycle_deduction = 1);

    /**
     * @brief 设置该适配器下所有电机的状态缓存最大生命周期默认值
     * @param max_life_cycle 最大生命周期，INT_MAX 表示禁用生命周期清理
     *
     * 已创建的电机会立即应用，后续新创建的电机也会自动继承此默认值。
     * 若需对单个电机进行配置，请使用 `Motor::SetMaxStatusLifeCycle`。
     */
    void SetMaxStatusLifeCycle(int max_life_cycle);

    /**
     * @brief 获取该适配器的状态缓存最大生命周期默认值
     * @return 当前最大生命周期
     */
    int GetMaxStatusLifeCycle() const;

    /**
     * @brief 设置该适配器下所有电机的中值滤波窗口长度默认值
     * @param window_size 窗口长度；0 或 1 时关闭中值滤波，至少为 2
     * 时启用；每次设置都会清空已有中值窗口
     *
     * 已创建的电机会立即应用，后续新创建的电机也会自动继承此默认值。
     * 若需对单个电机进行配置，请使用 `Motor::SetStatusMedianFilterWindowSize`。
     */
    void SetStatusMedianFilterWindowSize(std::size_t window_size);

    /**
     * @brief 设置该适配器下所有电机的状态限幅滤波最大帧间变化默认值
     * @param position 位置最大变化；负值、NaN 或无穷大时关闭该量的限幅
     * @param speed 速度最大变化；负值、NaN 或无穷大时关闭该量的限幅
     * @param current 电流最大变化；负值、NaN 或无穷大时关闭该量的限幅
     * @param motor_temperature 电机温度最大变化；负值、NaN 或无穷大时关闭该量的限幅
     * @param mos_temperature MOS 温度最大变化；负值、NaN 或无穷大时关闭该量的限幅
     *
     * 已创建的电机会立即应用，后续新创建的电机也会自动继承此默认值。
     * 若需对单个电机进行配置，请使用 `Motor::SetStatusLimitFilterMaxDeltas`。
     */
    void SetStatusLimitFilterMaxDeltas(float position, float speed, float current,
                                       float motor_temperature, float mos_temperature);

    /**
     * @brief 为指定电机注册状态回调
     * @param bus_idx 总线索引
     * @param motor_idx 电机索引
     * @param callback 状态回调函数，传入 nullptr 可取消注册
     */
    void SetOnStatus(int bus_idx, int motor_idx, std::function<void(const MotorStatus&)> callback);

protected:
    /** @brief 注册通道检查回调。返回扫描批量上限，0 表示禁用，空值沿用普通总线策略。 */
    void SetPdoBusValidator(std::function<std::optional<std::size_t>(int, int)> validator,
                            std::chrono::microseconds period);

    /** @brief 由采样适配器在启动收发线程前启用回调入口。 */
    void EnablePinSampleCallbacks();
    /** @brief 将完整采样交给当前订阅，用户回调在接收线程以外执行。 */
    void PublishPinSample(const PinSample& sample);
    /** @brief 初始化有界统计槽；仅在启动来源线程前调用。 */
    void InitializeStatistics(const AdapterStatistics& statistics, std::uint64_t stale_after_ms);

    /** @brief 更新已初始化总线槽；自动记录单调采样时间，未知总线被忽略。 */
    void UpdateStatistics(const BusStatistics& statistics);

    /**
     * @brief 构造适配器基类
     * @param interface_name 传输接口名称
     * @param logger_name 日志记录器名称
     * @param log_level 日志过滤级别
     */
    BaseAdapter(const std::string& interface_name, const std::string& logger_name,
                LogLevel log_level = LogLevel::Info);

    /**
     * @brief 传输层实现收到新消息时调用
     * @param messages 接收到的消息集合
     *
     * 此方法将传入消息交由管理器执行已注册路由和总线未知帧投递。
     */
    void OnMessage(const MotorMessages& messages);
    /** @brief 每条消息完成总线投递时，在接收线程调用 after_delivery，参数是包内记录下标。 */
    void OnMessage(const MotorMessages& messages,
                   const std::function<void(std::size_t)>& after_delivery);

    /**
     * @brief 通过传输层发送底层电机消息
     * @param message 要发送的消息
     *
     * 具体适配器必须实现此方法以执行实际的 IO 操作。
     */
    virtual void Send(const MotorMessage& message) = 0;

    /**
     * @brief 批量发送底层电机消息
     * @param messages 要发送的消息集合
     *
     * 默认逐条调用单条发送入口，支持批量队列的适配器可重载此方法。
     */
    virtual void Send(const MotorMessages& messages);

    /**
     * @brief 提交需要保留边界的软同步批次
     * @param messages 要发送的完整批次
     *
     * 默认委托批量 Send；需要区分同步批次的周期型传输可重载此方法。
     */
    virtual void SendSynchronized(const MotorMessages& messages);

    /** @brief 获取该适配器使用的日志记录器 */
    LoggerPtr Logger() const;

    /**
     * @brief 获取已创建 Bus 的快照
     * @return 总线索引到 Bus 的映射
     */
    std::unordered_map<int, Bus*> GetKnownBusesSnapshot();

private:
    struct ScanOptions {
        std::size_t batch_size{3};
        std::chrono::microseconds interval{1000};
        bool has_pdo_slots{false};

        std::uint16_t FirstId() const {
            return has_pdo_slots ? 1 : 0;
        }
    };

    std::optional<std::size_t> ValidatePdoBus(int slave, int bus) const;
    ScanOptions GetScanOptions(int slave, int bus) const;
    std::function<void(const MotorPackMsg&)> MakeDeviceWriter(Bus* bus, bool immediate = false);
    void InitializeBusSyncMode(Bus* bus, std::function<void()> publish);
    void SubmitDeviceMessage(Bus* bus, void* channel, const MotorMessage& message, bool immediate);
    void SubmitBusMessages(Bus* bus, const MotorMessages& messages, bool immediate = false);
    void CommitBus(Bus* bus);
    void SetBusSyncMode(Bus* bus, bool enabled);

    /**
     * @brief helper 核心使用的原始发送钩子，非公开 API
     * @param message 要转发的原始消息
     *
     * 仅通过 RelayServer 友元访问，调用具体适配器的 Send 实现。
     */
    void RelaySendRaw(const MotorMessage& message);

    /**
     * @brief helper 核心使用的原始批量发送钩子，非公开 API
     * @param messages 要转发的原始消息集合
     *
     * 仅通过 RelayServer 友元访问，调用具体适配器的批量 Send 实现。
     */
    void RelaySendRaw(const MotorMessages& messages);

    /**
     * @brief helper 核心使用的原始消息接收回调注册，非公开 API
     * @param callback 回调函数，传入空函数可取消注册
     *
     * 仅通过 RelayServer 友元访问。回调在接收线程中、路由和邮箱分类前同步触发；
     * 回调必须保持轻量且不得阻塞。
     */
    void SetRelayRawMessageCallback(std::function<void(const MotorMessages&)> callback);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/** @brief 非拥有型适配器指针，生命周期由 EncosDriverManager 管理 */
using BaseAdapterPtr = BaseAdapter*;

}  // namespace encos
