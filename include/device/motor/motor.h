// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "device/motor/can_address.h"
#include "device/motor/types.h"
#include "encos/export.h"
#include "platform/log.h"

namespace encos {

/**
 * @brief 设置全局电机参数读取重试次数，线程安全；默认 1，0 表示仅尝试一次。
 * @param retry_count 首次发送超时后允许的额外尝试次数，每次等待最多 200ms。
 *
 * 每次 GetParameter 调用开始时读取一次配置，不影响已开始的调用。
 * 仅控制参数读取的超时重试，不重复控制、写参数、扫描或日志操作。
 */
ENCOS_BASE_API void SetMotorRetryCount(unsigned int retry_count);

/** @brief 获取全局电机参数读取重试次数。 */
ENCOS_BASE_API unsigned int GetMotorRetryCount();

class Bus;
class EncosDriverManager;
class MotorWaiterTestAccess;
namespace wasm {
class RuntimeStore;
}

/**
 * @brief 电机接口类，表示总线上的单个电机
 *
 * 此类提供配置和控制电机的方法，以及获取参数/反馈。
 * 通过内部互斥锁保证线程安全。
 */
class ENCOS_BASE_API Motor {
    friend class EncosDriverManager;
    friend class Bus;
    friend class MotorWaiterTestAccess;
    friend class wasm::RuntimeStore;

private:
    explicit Motor(Bus* bus, uint32_t motor_idx, MotorModel model, LoggerPtr logger,
                   std::function<void(const MotorPackMsg&)> writer, uint8_t frame_flags = 0);
    explicit Motor(Bus* bus, uint32_t motor_idx, MotorModel model, LoggerPtr logger,
                   std::function<void(const MotorPackMsg&)> writer, uint8_t frame_flags,
                   bool canfd);
    explicit Motor(Bus* bus, uint32_t motor_idx, MotorProperties ranges, LoggerPtr logger,
                   std::function<void(const MotorPackMsg&)> writer, uint8_t frame_flags = 0);
    explicit Motor(Bus* bus, uint32_t motor_idx, MotorProperties ranges, LoggerPtr logger,
                   std::function<void(const MotorPackMsg&)> writer, uint8_t frame_flags,
                   bool canfd);
    explicit Motor(Bus* bus, uint32_t motor_idx, LoggerPtr logger,
                   std::function<void(const MotorPackMsg&)> writer, uint8_t frame_flags = 0);
    explicit Motor(Bus* bus, uint32_t motor_idx, LoggerPtr logger,
                   std::function<void(const MotorPackMsg&)> writer, uint8_t frame_flags,
                   bool canfd);

    /**
     * @brief 在调用方持有电机事务锁时发送 CAN 报文，并附带当前配置的帧标志
     * @param msg 要发送的电机消息
     * @param control 是否为等待软同步提交的五类运动控制命令
     */
    void SendMessageLocked(const MotorPackMsg& msg, bool control = false);

public:
    ~Motor();

    /**
     * @brief 设置当前设备的状态缓存超时，与读取次数限制同时生效，不影响 CAN 通信超时。
     * @param timeout 超时时间，默认 0 ms，0 表示关闭时间限制。
     * @throws std::invalid_argument 超时时间为负数。
     */
    void SetStatusTimeout(std::chrono::milliseconds timeout);

    /** @brief 获取当前设备的状态缓存超时，0 表示关闭时间限制。 */
    std::chrono::milliseconds GetStatusTimeout() const;

    /**
     * @brief 启用状态与控制命令文件日志
     * @param base_name 不含状态/命令标识和文件后缀的基础名称
     */
    void EnableLog(const std::string& base_name);

    /**
     * @brief 刷新并关闭状态与控制命令文件日志
     */
    void DisableLog();

    /**
     * @brief 查询当前是否启用了完整的状态与控制命令日志
     * @return 两个日志写入器均存在时返回 true
     */
    bool IsLogged() const;

    /**
     * @brief 获取此电机包装器当前使用的属性与范围
     * @return 当前的 MotorProperties 结构
     */
    MotorProperties GetProperties() const;

    /**
     * @brief 查询电机是否带机械抱闸
     * @return 仅当该电机以 MotorModel 初始化且型号表标注带抱闸时返回 true
     *
     * 等价于 `GetProperties().brake`；其他初始化方式一律返回 false。
     */
    bool HasBrake() const;

    /**
     * @brief 从电机固件初始化 PVT 参数
     *
     * 查询电机配置的 PVT 范围，并刷新当前包装器使用的范围与电流量程。
     */
    void InitMotorPVTParam();

    /**
     * @brief 设置此电机包装器使用的属性与范围
     * @param properties 要应用的新属性
     *
     * 此函数仅更新用于 PVT 控制输入的上层范围与量程。
     * 不会向电机本身发送任何命令，也不会覆盖 `kt`、`brake` 与固件版本。
     */
    void SetProperties(const MotorProperties& properties);

    /** @cond DEPRECATED */
    /** @deprecated 已更名为 GetProperties */
    [[deprecated("Use GetProperties() instead")]] MotorProperties GetPVTRanges() const;
    /** @deprecated 已更名为 SetProperties */
    [[deprecated("Use SetProperties() instead")]] void SetDriverPVTRanges(
        const MotorProperties& properties);
    /** @endcond */

    /**
     * @brief 设置电流反馈满量程范围
     * @param range 新的电流范围（单位：安培）
     *
     * 此函数更新本地电流范围为 {-range, range}。
     * @deprecated 请通过 SetProperties 设置明确的电流最小值、最大值。
     * 不会向电机本身发送任何命令。
     */
    [[deprecated("Use SetProperties to set current.min and current.max")]]
    void SetCurrentRange(float range);

    /**
     * @brief 后续发送启用 CAN FD 帧标志
     */
    void EnableCanFd();

    /**
     * @brief 后续发送禁用 CAN FD 帧标志；子电机保持必需的 FD 标志
     */
    void DisableCanFd();

    /**
     * @brief 查询后续发送是否启用 CAN FD 帧标志
     */
    bool IsCanFdEnabled() const;

    /**
     * @brief 后续发送启用 CAN 扩展帧标志
     */
    void EnableCanEff();

    /**
     * @brief 后续发送禁用 CAN 扩展帧标志；物理 ID 超过 11 位时保持扩展标志
     */
    void DisableCanEff();

    /**
     * @brief 查询后续发送是否启用 CAN 扩展帧标志
     */
    bool IsCanEffEnabled() const;

    /** @name 电机设置
     * 用于配置电机地址和零位置的函数
     */
    /** @{ */

    /**
     * @brief 将电机 ID 更改为新索引；子电机或超出 16 位的地址返回 false
     * @param new_idx 要分配的新电机索引，仅支持 16 位物理 ID
     * @param wait_for_ack 如果为 true，等待确认包
     * @return 成功返回 true
     */
    bool SetId(uint32_t new_idx, bool wait_for_ack = true);

    /**
     * @brief 设置当前位置读数。普通电机沿用广播，子电机通过标准帧槽位发送 F0 40
     * @param now_pos 当前物理位置应写入的坐标值（rad）
     * @return 收到确认包返回 true，超时返回 false
     *
     * 子电机要求 11 位物理 ID，输出轴角度由 rad 转换为度，成功后写入 Flash。
     */
    bool SetPos(double now_pos);

    /**
     * @brief 重置电机零位。子电机采用两字节 F0 40，地址限制同 SetPos
     * @param wait_for_ack 如果为 true，等待确认包
     * @return 成功返回 true
     */
    bool ResetZeroPos(bool wait_for_ack = true);

    /**
     * @brief 获取电机状态
     * @param life_cycle_deduction 本次读取扣减的生命周期值，<=0 时不扣减
     * @return 电机状态，如果不可用则返回空
     */
    std::optional<MotorStatus> GetStatus(int life_cycle_deduction = 1);

    /**
     * @brief 注册电机状态回调
     *
     * 每当适配器接收到此电机的新状态数据时，回调将被调用。
     * 回调在传输接收线程中同步执行，不应执行耗时或阻塞工作。
     * 传入 nullptr 可取消注册。
     * @param callback 回调函数，参数为最新的 MotorStatus
     */
    void SetOnStatus(std::function<void(const MotorStatus&)> callback);

    /**
     * @brief 设置状态缓存最大生命周期
     * @param max_life_cycle 最大生命周期，INT_MAX 表示禁用生命周期清理
     */
    void SetMaxStatusLifeCycle(int max_life_cycle);

    /**
     * @brief 设置状态中值滤波窗口长度
     * @param window_size 窗口长度；0 或 1 时关闭中值滤波，至少为 2
     * 时启用；每次设置都会清空已有中值窗口
     */
    void SetStatusMedianFilterWindowSize(std::size_t window_size);

    /**
     * @brief 设置状态限幅滤波的各连续量最大帧间变化
     * @param position 位置最大变化；负值、NaN 或无穷大时关闭该量的限幅
     * @param speed 速度最大变化；负值、NaN 或无穷大时关闭该量的限幅
     * @param current 电流最大变化；负值、NaN 或无穷大时关闭该量的限幅
     * @param motor_temperature 电机温度最大变化；负值、NaN 或无穷大时关闭该量的限幅
     * @param mos_temperature MOS 温度最大变化；负值、NaN 或无穷大时关闭该量的限幅
     */
    void SetStatusLimitFilterMaxDeltas(float position, float speed, float current,
                                       float motor_temperature, float mos_temperature);

    /**
     * @brief 设置状态限幅滤波的各连续量最大帧间变化
     * @param limit_max_deltas 各连续量允许的最大帧间变化量结构
     */
    void SetStatusLimitFilterMaxDeltas(const MotorStatus& limit_max_deltas);

    /** @} */

    /** @name 电机控制
     * 电机控制函数，可选择返回反馈
     */
    /** @{ */

    /**
     * @brief 力位混控控制命令
     *
     * 发送前将输入限制在配置的范围内。
     * @tparam FeedbackType 如果为 0，指令发送后立即返回void，但PVT控制在任何情况下都会请求反馈；
     *                      如果为 1，指令发送后阻塞等待返回包含反馈的 MotorFeedbackMsg1
     * @param kp 比例增益（无量纲）
     * @param kd 微分增益（无量纲）
     * @param pos 目标位置（rad）
     * @param spd 目标速度（rad/s）
     * @param torque 目标扭矩（Nm）
     * @return 电机填充的反馈结构
     *
     * 返回的反馈字段在适用时使用 SI 单位：位置为弧度，
     * 速度为 rad/s，电流为 A，温度为摄氏度。
     */
    template <int FeedbackType>
    std::conditional_t<FeedbackType == 0, void, MotorFeedbackMsg1> PVTControl(float kp, float kd,
                                                                              float pos, float spd,
                                                                              float torque);

    /**
     * @brief 位置控制命令
     * @tparam FeedbackType 指令发送后立即返回void，是否请求反馈及反馈类型由feedback参数决定；
     *                      如果为 1/2/3，指令发送后阻塞等待返回包含不同反馈字段的
     * FeedbackStruct<FeedbackType>
     * @param position 目标位置（rad）
     * @param speed 最大速度（rad/s）
     * @param current 最大电流（A）
     * @param feedback 请求的反馈类型；默认与 FeedbackType 一致
     * @return 参见 @tparam 描述
     */
    template <int FeedbackType>
    std::conditional_t<FeedbackType == 0, void, FeedbackStruct<FeedbackType>> PosControl(
        float position, float speed, float current, int feedback = FeedbackType);

    /**
     * @brief 速度控制命令
     * @tparam FeedbackType 反馈行为参见 `PosControl`
     * @param speed 目标速度（rad/s）
     * @param current 最大电流（A）
     * @param feedback 请求的反馈类型；默认与 FeedbackType 一致
     * @return 参见 `PosControl`
     */
    template <int FeedbackType>
    std::conditional_t<FeedbackType == 0, void, FeedbackStruct<FeedbackType>> SpdControl(
        float speed, float current, int feedback = FeedbackType);

    /**
     * @brief 电流控制命令
     * @tparam FeedbackType 反馈行为参见 `PosControl`
     * @param current 目标电流（A）
     * @param feedback 请求的反馈类型；默认与 FeedbackType 一致
     * @return 参见 `PosControl`
     */
    template <int FeedbackType>
    std::conditional_t<FeedbackType == 0, void, FeedbackStruct<FeedbackType>> CurControl(
        float current, int feedback = FeedbackType);

    /**
     * @brief 扭矩控制命令
     * @tparam FeedbackType 反馈行为参见 `PosControl`
     * @param torque 目标扭矩（Nm）
     * @param feedback 请求的反馈类型；默认与 FeedbackType 一致
     * @return 参见 `PosControl`
     */
    template <int FeedbackType>
    std::conditional_t<FeedbackType == 0, void, FeedbackStruct<FeedbackType>> TorControl(
        float torque, int feedback = FeedbackType);

    /**
     * @brief 使用选定的模式使电机刹车
     * @tparam FeedbackType 反馈行为参见 `PosControl`
     * @param mode 停止模式（参见 MotorStopMode 枚举）
     * @param current 停止/制动期间使用的最大电流（A）
     * @param feedback 请求的反馈类型；默认与 FeedbackType 一致
     * @return 参见 `PosControl`
     *
     * 行为随固件版本不同：
     * - 旧版固件按 `mode` 原样发送 CTRL_MODE 2/3/4：2 为变阻尼控制模式（忽略电流）、
     *   3 为能耗制动、4 为再生制动（后两者电流为刹车过程最大电流）；
     * - 新版固件三种模式统一发送 CTRL_MODE 2（阻尼制动），`current` 作为制动电流上限。
     */
    template <int FeedbackType>
    std::conditional_t<FeedbackType == 0, void, FeedbackStruct<FeedbackType>> Stop(
        MotorStopMode mode, float current, int feedback = FeedbackType);

    /**
     * @brief 控制机械抱闸，兼容两字节 A0/C0 状态回报
     * @param enabled true 抱紧（协议状态 0），false 释放（协议状态 1）
     * @param wait_for_ack 仅控制是否等待确认包，不改变发送内容
     * @return 等待确认时，收到无错误且状态匹配的确认包返回 true；不等待时，发送流程完成返回 true
     *
     * 旧版固件（fw_version == 0）发送 75 00 状态，新版发送 74 00 状态。
     * 两版均应答 A0 或 C0 后跟状态字节。
     */
    bool Brake(bool enabled, bool wait_for_ack = true);

    /** @} */

    /** @name 控制参数
     * 用于配置控制增益、范围和超时的函数
     */
    /** @{ */

    /**
     * @brief 设置 PVT Kp 范围
     * @param kp_range Kp 范围
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     */
    bool SetPVTKpRange(Range<uint16_t> kp_range, bool wait_for_ack = true);

    /**
     * @brief 设置 PVT Kd 范围
     * @param kd_range Kd 范围
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     */
    bool SetPVTKdRange(Range<uint16_t> kd_range, bool wait_for_ack = true);

    /**
     * @brief 设置 PVT 位置范围（浮点，根据系统为米/弧度）
     * @param pos_range 位置范围
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     */
    bool SetPVTPosRange(Range<float> pos_range, bool wait_for_ack = true);

    /**
     * @brief 设置 PVT 速度范围
     * @param spd_range 速度范围（单位：rad/s）
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     */
    bool SetPVTSpdRange(Range<float> spd_range, bool wait_for_ack = true);

    /**
     * @brief 设置 PVT 扭矩范围
     * @param tor_range 扭矩范围（单位：Nm）
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     */
    bool SetPVTTorRange(Range<float> tor_range, bool wait_for_ack = true);

    /**
     * @brief 设置 PVT 电流范围
     * @param cur_range 电流范围（单位：A）
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     * @warning 如果使用自动反馈模式，反馈范围在适配器重新初始化之前不会更新
     */
    bool SetPVTCurRange(Range<float> cur_range, bool wait_for_ack = true);

    /**
     * @brief 设置电流环 PI 增益
     * @param kp 比例增益
     * @param ki 积分增益
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     */
    bool SetCurPI(float kp, float ki, bool wait_for_ack = true);

    /**
     * @brief 设置速度环 PI 增益
     * @param kp 比例增益
     * @param ki 积分增益
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     */
    bool SetSpdPI(float kp, float ki, bool wait_for_ack = true);

    /**
     * @brief 设置位置环 PD 增益
     * @param kp 比例增益
     * @param kd 微分增益
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     */
    bool SetPosPD(float kp, float kd, bool wait_for_ack = true);

    /**
     * @brief 设置电机使用的 CAN 超时时间（毫秒）
     * @param timeout_ms 超时时间（ms）
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     */
    bool SetCanTimeout(uint16_t timeout_ms, bool wait_for_ack = true);

    /**
     * @brief 设置电机重启后使用的通信模式
     * @param mode 通信模式配置值
     * @param wait_for_ack 如果为 true，等待确认
     * @return 成功返回 true
     *
     * 此配置按固件协议重启后生效，不修改当前 `Motor` 对象的本地帧标志。
     *
     * 该命令只存在于旧版固件协议：新版固件上本函数不发送任何报文并直接返回 `false`。
     * 可先用 `GetProperties().fw_version` 判断固件版本。
     */
    bool SetCommunicationMode(MotorCommunicationMode mode, bool wait_for_ack = true);

    /**
     * @brief 从电机获取参数
     * @tparam Param 要查询的参数（参见 MotorParameter 枚举）
     * @return 类型化的返回值，由 `MotorParameterTraits` 和 `MotorParameterRetType` 定义
     *
     * 支持的参数及其返回类型/单位：
     * - `MotorParameter::Position`        -> `float` (rad)
     * - `MotorParameter::Speed`           -> `float` (rad/s)
     * - `MotorParameter::Current`         -> `float` (A)
     * - `MotorParameter::Power`           -> `float` (W)
     * - `MotorParameter::Kt`              -> `float` (Nm/A)
     * - `MotorParameter::PVTKpRange`      -> `Range<uint16_t>` (原始范围表示)
     * - `MotorParameter::PVTKdRange`      -> `Range<uint16_t>` (原始范围表示)
     * - `MotorParameter::PVTPosRange`     -> `Range<float>` (rad)
     * - `MotorParameter::PVTSpdRange`     -> `Range<float>` (rad/s)
     * - `MotorParameter::PVTTorRange`     -> `Range<float>` (Nm)
     * - `MotorParameter::PVTCurRange`     -> `Range<float>` (A)
     * - `MotorParameter::UUID`            -> `int`
     * - `MotorParameter::CanTimeout`      -> `uint16_t` (ms)
     * - `MotorParameter::CurKpKi`         -> `KpKi` (kp, ki 浮点数)
     * - `MotorParameter::SpdKpKi`         -> `KpKi` (kp, ki 浮点数)
     * - `MotorParameter::PosKpKd`         -> `KpKd` (kp, kd 浮点数)
     * - `MotorParameter::BrakeStatus`     -> `uint16_t` (协议状态：0 抱紧，1 释放)
     * - `MotorParameter::EncoderAngle`    -> `MotorEncoderAngle` (校准标志与角度)
     * - `MotorParameter::ProductId`       -> `uint32_t` (完整产品标识)
     * - `MotorParameter::HardwareVersion` -> `uint32_t` (BCD `0xYYMMDDHH`)
     * - `MotorParameter::FirmwareVersion` -> `uint32_t` (BCD `0xYYMMDDHH`)
     *
     * 注意事项：
     * - 模板返回上面列出的类型；调用者应相应选择 `Param`
     * - 此函数会在等待电机响应时阻塞，超时抛出 `std::runtime_error`
     * - `EncoderAngle`、`ProductId`、`HardwareVersion`、`FirmwareVersion` 与
     *   `BrakeStatus` 只在新版固件以外可用：旧版固件不响应这些子命令，调用会超时。
     *   可先用 `GetProperties().fw_version` 判断后再调用
     */
    template <MotorParameter Param>
    auto GetParameter() -> MotorParameterRetType<Param>;

    /** @} */

private:
    /**
     * @brief 查询固件版本并记入属性（0x32）
     *
     * 所有初始化路径都会调用一次。旧版固件不响应该命令，此时固件版本记 0，
     * 该值也是所有版本相关分支（温度解码、故障码映射、停止/抱闸语义、环路增益倍率）的判据。
     * 探测使用 `kFirmwareProbeTimeout` 短超时且不抛异常。
     */
    void QueryFirmwareVersion();

    std::optional<MotorStatus> GetStatusImpl(int life_cycle_deduction);
    void SetOnStatusImpl(std::function<void(const MotorStatus&)> callback);
    void OnMessage(const MotorPackMsg& message);
    void CancelWaiters() noexcept;
    void CancelWaitersWithoutDrain() noexcept;
    bool WaitersDrained() const noexcept;
    bool SendAndWaitErased(const MotorPackMsg& message,
                           std::function<bool(const MotorPackMsg&)> checker,
                           std::shared_ptr<void> content,
                           std::function<void(const MotorPackMsg&, void*)> writer,
                           std::chrono::milliseconds timeout = detail::kMotorResponseTimeout,
                           bool control = false);

    template <typename Result, typename Checker, typename Writer>
    std::optional<Result> SendAndWaitTyped(
        const MotorPackMsg& message, Checker checker, Writer writer,
        std::chrono::milliseconds timeout = detail::kMotorResponseTimeout, bool control = false) {
        auto content = std::make_shared<Result>();
        const bool completed = SendAndWaitErased(
            message, std::move(checker), content,
            [writer = std::move(writer)](const MotorPackMsg& packet, void* raw_content) {
                writer(packet, *static_cast<Result*>(raw_content));
            },
            timeout, control);
        if (!completed) {
            return std::nullopt;
        }
        return *content;
    }

    std::optional<MotorPackMsg> SendAndWait(
        const MotorPackMsg& message, std::function<bool(const MotorPackMsg&)> checker,
        std::chrono::milliseconds timeout = detail::kMotorResponseTimeout, bool control = false);
    bool SetSubMotorPositionLocked(double radians, bool wait_for_ack);
    bool SendParameterAndWait(const MotorPackMsg& message, uint8_t parameter_id,
                              std::vector<uint8_t> expected_payload);
    void UpdateStatusDispatcher();
    void HandleStatus(const MotorStatus& status);
    void RecordCommand(const char* type, std::optional<float> kp, std::optional<float> kd,
                       std::optional<float> position, std::optional<float> speed,
                       std::optional<float> current, std::optional<float> torque,
                       std::optional<MotorStopMode> stop_mode, std::optional<bool> brake_enabled,
                       std::optional<int> feedback) noexcept;
    void DisableLogImpl(bool update_dispatcher);
    bool RecoverLogSession(const char* context) noexcept;
    void SetStatusLifeCycle(int max_life_cycle);
    void SetStatusMedianFilterWindowSizeImpl(std::size_t median_window_size);
    void SetStatusLimitFilterMaxDeltasImpl(const MotorStatus& limit_max_deltas);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace encos
