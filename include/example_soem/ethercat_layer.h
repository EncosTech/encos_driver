// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <soem/soem.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "example_soem/external_device.h"
#include "example_soem/motor_layer.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 单路 CAN 启动配置，时序四项可一起省略。从站和总线编号从 0 开始，速率单位 bit/s */
typedef struct {
    uint16_t slave_id;    /**< 从站编号 */
    uint16_t bus_id;      /**< CAN 通道编号 */
    uint32_t bitrate;     /**< 仲裁段波特率 */
    uint32_t dbitrate;    /**< 数据段波特率 */
    double sample_point;  /**< 仲裁段采样点，范围 (0, 1) */
    double dsample_point; /**< 数据段采样点，范围 (0, 1) */
    int slots;            /**< 8CAN 每路 1～20 槽。关闭通道时须同时设置 has_slots */
    bool has_slots; /**< 区分显式关闭（true 且 slots=0）和未配置（false 且 slots=0） */
} EcAdapterConfig;

/** @brief EtherCAT 从站 PDO 格式 */
typedef enum {
    EC_SLAVE_FORMAT_NONE = 0,              /**< 未知/不支持 */
    EC_SLAVE_FORMAT_CLASSIC_CAN_2_BUS,     /**< Classic CAN，2 路总线 */
    EC_SLAVE_FORMAT_CAN_FD_3_BUS,          /**< CAN FD，3 路总线 */
    EC_SLAVE_FORMAT_CAN_FD_8_BUS,          /**< CAN FD，8 路总线 */
    EC_SLAVE_FORMAT_CAN_FD_8_BUS_10_SLOTS, /**< CAN FD，8 路总线，每路 10 槽位 */
    EC_SLAVE_FORMAT_CAN_FD_3_BUS_10_SLOTS, /**< CAN FD，3 路总线，每路 10 槽位 */
    EC_SLAVE_FORMAT_CLASSIC_CAN_2_BUS_V2,  /**< Classic CAN，2 路总线，84 字节无头布局 */
} EcSlaveFormat;

/** @brief 单个从站的 PDO 布局信息 */
typedef struct {
    EcSlaveFormat format; /**< 格式类型 */
    size_t bus_count;     /**< 总线数量 */
    size_t slots_per_bus; /**< 每路槽位相同时的槽数，非均匀时为 0 */
    size_t pdo_size;      /**< PDO 字节数 */
    size_t motor_offset;  /**< 电机数据偏移量 */
    bool gateway;         /**< 由 8CAN 身份和 SDO 分配表确认的布局 */
    bool uses_blocks;     /**< 使用旧版连续分块映射 */
    uint8_t slots[8];     /**< 8CAN 各物理通道槽数，0 表示禁用 */
    size_t offsets[8];    /**< 8CAN 各物理通道的 PDO 字节偏移 */
} EcSlavePdoLayout;

/** @brief 按物理通道读取实际槽数，禁用或无效通道返回 0。 */
size_t ec_bus_slots(const EcSlavePdoLayout* layout, size_t bus);

/** @brief 按物理通道读取 PDO 起始字节偏移，访问前应先验证槽位。 */
size_t ec_bus_offset(const EcSlavePdoLayout* layout, size_t bus);

/** @brief 整个主站的布局表 */
typedef struct {
    EcSlavePdoLayout slaves[16]; /**< 各从站布局 */
    size_t slave_count;          /**< 从站数量 */
} EcLayoutTable;

/** @brief 完整的 CAN 报文，FRAME 仅含 EXT、FD、BRS 和 RTR 位 */
typedef struct {
    uint32_t id;         /**< CAN ID */
    uint8_t frame_flags; /**< 低四位 CAN 标志 */
    uint8_t len;         /**< 整帧有效载荷字节数 */
    uint8_t data[64];    /**< 整帧数据，RTR 数据清零 */
} EcCanFrame;

/** @brief 每周期在收到完整 CAN 报文时调用，报文指针仅在本次调用中有效 */
typedef void (*EcCanFrameHandler)(uint16_t slave_id, uint16_t bus_id, const EcCanFrame* frame,
                                  void* user_data);

enum {
    EC_CAN_FD_GROUPS_PER_BUS = 5,
    EC_CAN_TX_QUEUE_CAPACITY = 64,
    EC_DEFAULT_CYCLE_PERIOD_US = 1000,
};

/** @brief 主站内部 CAN FD 分片重组状态 */
typedef struct {
    EcCanFrame frame;
    uint64_t deadline_ns;
    unsigned int received;
    bool from_previous_pdo;
} EcCanFdGroup;

/** @brief 主站内部 CAN 发送队列项 */
typedef struct {
    EcCanFrame frame;
    uint16_t slave_id;
    uint16_t bus_id;
    uint64_t tail_deadline_ns; /**< 非零表示本帧只剩下一周期的尾片 */
} EcCanTxEntry;

/** @brief SOEM EtherCAT 主站句柄 */
typedef struct {
    ecx_contextt ctx;                            /**< SOEM 上下文 */
    EcLayoutTable layout;                        /**< 布局表 */
    ExternalDeviceState external_devices[16][8]; /**< 各从站总线的外设状态 */
    uint8_t io_map[16 * (2 * 8 * 20 * 14 + 3)]; /**< 双向最大布局、邮箱状态和字节对齐 */
    EcAdapterConfig configs[16 * 8]; /**< 重连时重放启动参数，不引用调用者的临时数组 */
    size_t config_count;
    uint32_t identities[16][5]; /**< 厂商、产品、版本、序列号和 8CAN 输入 SM 地址 */
    bool has_gateways;
    bool remap_required;
    int confirmed_wkc;            /**< 进入 OP 后包含邮箱独立分段的实测下限 */
    int expected_wkc;             /**< 期望的工作计数器 */
    int last_wkc;                 /**< 上次工作计数器 */
    bool operational;             /**< 全部从站已进入 OP 且 WKC 有效 */
    unsigned int wkc_error_count; /**< 8CAN 连续坏 WKC 次数，其他网络按 100 周期窗口计数 */
    unsigned int wkc_error_iteration; /**< 当前错误统计窗口的周期数 */
    bool slaves_operational;      /**< 最近一次实际读取的从站状态是否全部为 OP */
    uint64_t next_state_check_ns; /**< 下次状态检查的单调时钟时间 */
    bool initialized;             /**< 是否已初始化 */
    EcCanFdGroup can_rx[16][8][EC_CAN_FD_GROUPS_PER_BUS]; /**< 各通道的接收重组区 */
    EcCanTxEntry can_tx[EC_CAN_TX_QUEUE_CAPACITY]; /**< 尚未放入输出 PDO 的 CAN 报文 */
    size_t can_tx_count;                           /**< 待发送报文数量 */
} EcMaster;

/**
 * @brief 根据输出 PDO 字节数识别既有从站布局，84 和 420 字节布局请使用双向接口
 * @param[in] obytes 输出 PDO 字节数
 * @param[out] layout 布局信息输出
 * @return 识别成功返回 true，不支持返回 false
 */
bool ec_identify_pdo_layout(size_t obytes, EcSlavePdoLayout* layout);

/**
 * @brief 根据双向 PDO 字节数识别从站布局，2CAN 和 420 字节布局要求双向尺寸一致
 * @param[in] obytes 输出 PDO 字节数
 * @param[in] ibytes 输入 PDO 字节数
 * @param[out] layout 布局信息输出
 * @return 识别成功返回 true
 */
bool ec_identify_pdo_layout_sizes(size_t obytes, size_t ibytes, EcSlavePdoLayout* layout);

/**
 * @brief 验证目标从站/总线/槽位是否有效
 * @param[in] table 布局表
 * @param[in] slave_id 从站编号
 * @param[in] bus_id 总线编号
 * @param[in] slot 槽位编号
 * @return 有效返回 true，无效返回 false
 */
bool ec_validate_target(const EcLayoutTable* table, uint16_t slave_id, uint16_t bus_id,
                        uint16_t slot);

/**
 * @brief 计算指定槽位在 PDO 中的字节偏移
 * @param[in] layout 从站布局
 * @param[in] bus_id 总线编号
 * @param[in] slot 槽位编号
 * @return 字节偏移量
 */
size_t ec_motor_slot_offset(const EcSlavePdoLayout* layout, uint16_t bus_id, uint16_t slot);

/**
 * @brief 将电机报文写入从站输出 PDO
 * @param[in,out] slave_output 从站输出缓冲区
 * @param[in] layout 从站布局
 * @param[in] bus_id 总线编号
 * @param[in] slot 槽位编号
 * @param[in] packet 要写入的报文
 * @return 成功返回 true，失败返回 false
 */
bool ec_write_motor_packet(uint8_t* slave_output, const EcSlavePdoLayout* layout, uint16_t bus_id,
                           uint16_t slot, const MotorPackMsg* packet);

/**
 * @brief 从从站输入 PDO 读取电机报文
 * @param[in] slave_input 从站输入缓冲区
 * @param[in] layout 从站布局
 * @param[in] bus_id 总线编号
 * @param[in] slot 槽位编号
 * @param[out] packet 读取到的报文
 * @return 成功读取到有效数据返回 true，否则返回 false
 */
bool ec_read_motor_packet(const uint8_t* slave_input, const EcSlavePdoLayout* layout,
                          uint16_t bus_id, uint16_t slot, MotorPackMsg* packet);

/**
 * @brief 打开 SOEM EtherCAT 主站
 * @param[out] master 主站句柄
 * @param[in] ifname 网卡接口名（如 "eth0"）
 * @return 成功返回 true，失败返回 false
 */
bool ec_master_open(EcMaster* master, const char* ifname);

/**
 * @brief 打开主站，配置 8CAN 槽位和可选 CAN 时序
 * @param master 主站句柄
 * @param interface_name SOEM 网卡名或 IgH 主站编号
 * @param configs 配置数组；数量为零可传 NULL，动态 8CAN 未指定通道默认 10 槽，时序不变
 * @param count 配置项数量
 * @return 初始化及配置成功返回 true
 */
bool ec_master_open_with_configs(EcMaster* master, const char* interface_name,
                                 const EcAdapterConfig* configs, size_t count);

/**
 * @brief 初始化期间配置 CAN 时序；SOEM 立即写入，IgH 在激活前注册状态切换 SDO
 * @param master 已发现从站布局、尚未完成初始化的主站
 * @param configs 配置数组；同一从站同一通道不能重复
 * @param count 配置项数量
 * @return 校验和写入或注册成功返回 true；失败时应关闭主站，不开始 PDO 通信
 * @note 仅供初始化阶段调用，不支持运行时修改；下发失败不会回滚已写入项
 */
bool ec_master_configure_adapters(EcMaster* master, const EcAdapterConfig* configs, size_t count);

/**
 * @brief 关闭 SOEM EtherCAT 主站
 * @param[in,out] master 主站句柄
 */
void ec_master_close(EcMaster* master);

/**
 * @brief 发送电机报文到指定槽位
 * @param[in,out] master 主站句柄
 * @param[in] config 电机配置
 * @param[in] slot 槽位编号
 * @param[in] packet 要发送的报文
 * @return 已就绪且写入成功返回 true，未就绪或参数无效返回 false
 */
bool ec_master_send_packet(EcMaster* master, const MotorConfig* config, uint16_t slot,
                           const MotorPackMsg* packet);

/**
 * @brief 按总线 FIFO 提交完整 CAN 报文，8CAN 单拍放不下时最多连续发送两拍
 * @param[in,out] master 主站句柄
 * @param[in] slave_id 从站编号
 * @param[in] bus_id 总线编号
 * @param[in] frame 长度为 1～64 字节的报文，超过 8 字节需要 FD 标志
 * @return 就绪且成功入队返回 true，参数无效、非 CAN FD PDO 布局、容量不足或队列已满返回 false
 */
bool ec_master_send_can_frame(EcMaster* master, uint16_t slave_id, uint16_t bus_id,
                              const EcCanFrame* frame);

/**
 * @brief 执行一次 EtherCAT 周期循环（发送、接收、读取回包）
 * @param[in,out] master 主站句柄
 * @return 全部从站为 OP 且本周期 WKC 有效返回 true，恢复期间返回 false
 * @note 断联后应继续调用本函数以驱动自动恢复；恢复期间丢弃新命令并交换空 PDO
 */
bool ec_master_cycle(EcMaster* master);

/**
 * @brief 按指定周期执行 EtherCAT 交换，并回调 CAN FD 布局上收到的完整 CAN 报文
 * @param[in,out] master 主站句柄
 * @param[in] cycle_period_us 调用者配置的循环周期，单位微秒，必须大于 0
 * @param[in] handler 原始 CAN 报文回调，可为 NULL
 * @param[in,out] user_data 传给回调的应用数据
 * @return 全部从站为 OP 且本周期 WKC 有效返回 true
 */
bool ec_master_cycle_with_can_handler(EcMaster* master, uint32_t cycle_period_us,
                                      EcCanFrameHandler handler, void* user_data);

/**
 * @brief 打印主站布局信息
 * @param[in] master 主站句柄
 */
void ec_print_layout(const EcMaster* master);

#ifdef __cplusplus
}
#endif
