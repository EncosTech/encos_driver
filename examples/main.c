// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "example_soem/demo_timing.h"
#include "example_soem/ethercat_layer.h"

static const long kDemoCyclePeriodUs = 1000;
static const int kDemoCycleCount = 5000;

/**
 * @brief 打印程序用法信息
 * @param[in] program 程序名
 */
static void print_usage(const char* program) {
    fprintf(stderr,
            "Usage:\n"
            "  %s <ifname> <op> <slaveId> <busId> <slot> <motorId> <model> "
            "[--eff] [--canfd] [--flag <value>] [args...]\n"
            "\n"
            "Frame defaults are classic CAN standard frames: eff=0 canfd=0.\n"
            "Indexes are all zero based. Supported ops:\n"
            "  spd <speed_rad_s> <current_a> [feedback]\n"
            "  pos <position_rad> <speed_rad_s> <current_a> [feedback]\n"
            "  cur <current_a> [feedback]\n"
            "  tor <torque_nm> [feedback]\n"
            "  pvt <kp> <kd> <position_rad> <speed_rad_s> <torque_nm>\n"
            "  stop <mode:2|3|4> <current_a> [feedback]\n"
            "  brake <0|1>\n"
            "  reset-zero\n"
            "  get-param <parameter_id>\n"
            "  imu-monitor <slaveId> <busId> [imuIndex:0-9]\n"
            "\n"
            "Example:\n"
            "  sudo %s eth0 spd 0 0 0 1 2 1.0 2.0 1\n",
            program, program);
}

/**
 * @brief 将字符串解析为 uint16_t
 * @param[in] text 输入字符串
 * @return 解析后的 uint16_t 值
 */
static uint16_t parse_u16(const char* text) {
    return (uint16_t) strtoul(text, NULL, 0);
}

// 不允许溢出或不完整的从站、物理 CAN 及槽位编号被转换成其他有效目标。
static bool parse_target_index(const char* text, uint16_t* index) {
    char* end = NULL;
    const unsigned long value = strtoul(text, &end, 0);
    if (text[0] < '0' || text[0] > '9' || *end != '\0' || value > UINT16_MAX) {
        return false;
    }
    *index = (uint16_t) value;
    return true;
}

/**
 * @brief 将字符串解析为 float
 * @param[in] text 输入字符串
 * @return 解析后的 float 值
 */
static float parse_float(const char* text) {
    return strtof(text, NULL);
}

/**
 * @brief 解析命令行中的帧选项（--eff, --canfd, --flag）
 * @param[in] argc 参数个数
 * @param[in] argv 参数数组
 * @param[in,out] arg_index 当前参数索引，会被更新
 * @param[out] flags 解析后的帧标志
 * @return 解析成功返回 true，失败返回 false
 */
static bool parse_frame_options(int argc, char** argv, int* arg_index, uint8_t* flags) {
    while (*arg_index < argc) {
        if (strcmp(argv[*arg_index], "--eff") == 0) {
            *flags = (uint8_t) (*flags | MOTOR_CAN_FLAG_EFF);
            ++(*arg_index);
            continue;
        }
        if (strcmp(argv[*arg_index], "--canfd") == 0) {
            *flags = (uint8_t) (*flags | MOTOR_CAN_FLAG_FD_MASK);
            ++(*arg_index);
            continue;
        }
        if (strcmp(argv[*arg_index], "--flag") == 0) {
            if (*arg_index + 1 >= argc) {
                return false;
            }
            *flags = (uint8_t) parse_u16(argv[*arg_index + 1]);
            *arg_index += 2;
            continue;
        }
        break;
    }

    *flags = motor_sanitize_flags(*flags);
    return true;
}

/**
 * @brief 根据命令行参数构建操作报文
 * @param[in] argc 参数个数
 * @param[in] argv 参数数组
 * @param[in] arg_index 当前参数索引
 * @param[in] op 操作类型字符串
 * @param[in] config 电机配置
 * @param[out] packet 输出报文
 * @return 构建成功返回 true，失败返回 false
 */
static bool build_operation(int argc, char** argv, int arg_index, const char* op,
                            const MotorConfig* config, MotorPackMsg* packet) {
    if (strcmp(op, "spd") == 0 && argc >= arg_index + 2) {
        const uint8_t feedback =
            argc >= arg_index + 3 ? (uint8_t) parse_u16(argv[arg_index + 2]) : 0;
        return motor_build_spd_control(config, parse_float(argv[arg_index]),
                                       parse_float(argv[arg_index + 1]), feedback, packet);
    }
    if (strcmp(op, "pos") == 0 && argc >= arg_index + 3) {
        const uint8_t feedback =
            argc >= arg_index + 4 ? (uint8_t) parse_u16(argv[arg_index + 3]) : 0;
        return motor_build_pos_control(config, parse_float(argv[arg_index]),
                                       parse_float(argv[arg_index + 1]),
                                       parse_float(argv[arg_index + 2]), feedback, packet);
    }
    if (strcmp(op, "cur") == 0 && argc >= arg_index + 1) {
        const uint8_t feedback =
            argc >= arg_index + 2 ? (uint8_t) parse_u16(argv[arg_index + 1]) : 0;
        return motor_build_cur_control(config, parse_float(argv[arg_index]), feedback, packet);
    }
    if (strcmp(op, "tor") == 0 && argc >= arg_index + 1) {
        const uint8_t feedback =
            argc >= arg_index + 2 ? (uint8_t) parse_u16(argv[arg_index + 1]) : 0;
        return motor_build_tor_control(config, parse_float(argv[arg_index]), feedback, packet);
    }
    if (strcmp(op, "pvt") == 0 && argc >= arg_index + 5) {
        return motor_build_pvt_control(
            config, parse_float(argv[arg_index]), parse_float(argv[arg_index + 1]),
            parse_float(argv[arg_index + 2]), parse_float(argv[arg_index + 3]),
            parse_float(argv[arg_index + 4]), packet);
    }
    if (strcmp(op, "stop") == 0 && argc >= arg_index + 2) {
        const uint8_t feedback =
            argc >= arg_index + 3 ? (uint8_t) parse_u16(argv[arg_index + 2]) : 0;
        return motor_build_stop(config, (MotorStopMode) parse_u16(argv[arg_index]),
                                parse_float(argv[arg_index + 1]), feedback, packet);
    }
    if (strcmp(op, "brake") == 0 && argc >= arg_index + 1) {
        return motor_build_brake(config, parse_u16(argv[arg_index]) != 0, packet);
    }
    if (strcmp(op, "reset-zero") == 0) {
        return motor_build_reset_zero_pos(config, packet);
    }
    if (strcmp(op, "get-param") == 0 && argc >= arg_index + 1) {
        return motor_build_get_parameter(config, (MotorParameter) parse_u16(argv[arg_index]),
                                         packet);
    }

    return false;
}

// 含 8CAN 时单独等待首次有效交换，避免把网关配置与复核耗时算入演示周期。
static bool start_cycles(EcMaster* master, struct timespec* next_cycle, long period_us) {
    if (clock_gettime(CLOCK_MONOTONIC, next_cycle) != 0) {
        return false;
    }
    bool has_gateway = false;
    for (size_t i = 0; i < master->layout.slave_count; ++i) {
        has_gateway |= master->layout.slaves[i].gateway;
    }
    if (!has_gateway) {
        return true;
    }

    const struct timespec deadline = {.tv_sec = next_cycle->tv_sec + 30,
                                      .tv_nsec = next_cycle->tv_nsec};
    for (;;) {
        const bool ready = ec_master_cycle(master);
        demo_wait_until_next_cycle(next_cycle, period_us);
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 || now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
            fprintf(stderr, "8CAN startup failed. Check OP, WKC and PDO mapping.\n");
            return false;
        }
        if (ready && master->operational) {
            return true;
        }
    }
}

/**
 * @brief 程序入口
 * @param[in] argc 参数个数
 * @param[in] argv 参数数组
 * @return 成功返回 0，参数错误返回 2，运行时错误返回 1
 */
int main(int argc, char** argv) {
    // 默认不覆盖单路参数。动态 8CAN 启动时仍将未指定的通道设为 10 槽。
    const bool enableAdapterConfig = false;
    // 按实际接线修改后启用。仅改槽位时省略四项时序参数，关闭通道须显式设置 has_slots。
    const EcAdapterConfig adapterConfigs[] = {
        {.slave_id = 0, .bus_id = 0, .slots = 6},
        {.slave_id = 0, .bus_id = 1, .has_slots = true, .slots = 0},
        {.slave_id = 0, .bus_id = 2, .slots = 20},
    };
    const size_t adapterConfigCount =
        enableAdapterConfig ? sizeof(adapterConfigs) / sizeof(adapterConfigs[0]) : 0;
    const EcAdapterConfig* activeAdapterConfigs = enableAdapterConfig ? adapterConfigs : NULL;
    if (argc >= 5 && strcmp(argv[2], "imu-monitor") == 0) {
        uint16_t slave_id, bus_id, imu_index = 0;
        if (!parse_target_index(argv[3], &slave_id) || !parse_target_index(argv[4], &bus_id) ||
            (argc > 5 && !parse_target_index(argv[5], &imu_index)) ||
            imu_index >= EXTERNAL_DEVICE_MAX_INDEX) {
            print_usage(argv[0]);
            return 2;
        }
        EcMaster master = {0};
        if (!ec_master_open_with_configs(&master, argv[1], activeAdapterConfigs,
                                         adapterConfigCount)) {
            return 1;
        }
        if (!ec_validate_target(&master.layout, slave_id, bus_id, 0)) {
            fprintf(stderr, "Unavailable IMU target slave=%u CAN%u.\n", slave_id, bus_id);
            ec_master_close(&master);
            return 2;
        }
        bool communication_ready = false;
        struct timespec next_cycle;
        if (!start_cycles(&master, &next_cycle, kDemoCyclePeriodUs)) {
            ec_master_close(&master);
            return 1;
        }
        for (int i = 0; i < kDemoCycleCount; ++i) {
            if (ec_master_cycle(&master)) {
                communication_ready = true;
            }
            demo_wait_until_next_cycle(&next_cycle, kDemoCyclePeriodUs);
        }
        ec_master_close(&master);
        if (!communication_ready) {
            if (enableAdapterConfig) {
                fprintf(stderr,
                        "Check PDO slots and any CAN timing SDOs against the gateway firmware.\n");
            }
            fprintf(
                stderr,
                "No valid EtherCAT communication; check EtherCAT state and master diagnostics.\n");
            return 1;
        }
        return 0;
    }
    if (argc < 8) {
        print_usage(argv[0]);
        return 2;
    }

    const char* ifname = argv[1];
    const char* op = argv[2];
    uint16_t slave_id, bus_id, slot;
    if (!parse_target_index(argv[3], &slave_id) || !parse_target_index(argv[4], &bus_id) ||
        !parse_target_index(argv[5], &slot)) {
        print_usage(argv[0]);
        return 2;
    }
    MotorConfig config =
        motor_config_make(slave_id, bus_id, parse_u16(argv[6]), (MotorModel) parse_u16(argv[7]));
    int arg_index = 8;
    if (!parse_frame_options(argc, argv, &arg_index, &config.flag)) {
        print_usage(argv[0]);
        return 2;
    }

    MotorPackMsg packet = {0};
    if (!build_operation(argc, argv, arg_index, op, &config, &packet)) {
        print_usage(argv[0]);
        return 2;
    }

    EcMaster master;
    if (!ec_master_open_with_configs(&master, ifname, activeAdapterConfigs, adapterConfigCount)) {
        return 1;
    }

    if (!ec_validate_target(&master.layout, config.slaveId, config.busId, slot)) {
        fprintf(stderr, "Unavailable motor target slave=%u CAN%u slot=%u.\n", slave_id, bus_id,
                slot);
        ec_master_close(&master);
        return 1;
    }

    struct timespec next_cycle;
    if (!start_cycles(&master, &next_cycle, kDemoCyclePeriodUs)) {
        ec_master_close(&master);
        return 1;
    }
    bool packet_sent = false;
    for (int i = 0; i < kDemoCycleCount; ++i) {
        const bool packet_queued = !packet_sent && master.operational &&
                                   ec_master_send_packet(&master, &config, slot, &packet);
        const bool cycle_ok = ec_master_cycle(&master);
        if (packet_queued && !cycle_ok && master.layout.slaves[slave_id].gateway) {
            ec_master_close(&master);
            fprintf(stderr, "8CAN motor command cycle failed. The command will not be replayed.\n");
            return 1;
        }
        packet_sent = packet_sent || packet_queued;
        demo_wait_until_next_cycle(&next_cycle, kDemoCyclePeriodUs);
    }

    ec_master_close(&master);
    if (!packet_sent) {
        if (enableAdapterConfig) {
            fprintf(stderr,
                    "Check PDO slots and any CAN timing SDOs against the gateway firmware.\n");
        }
        fprintf(stderr, "Motor command not sent; check EtherCAT state and master diagnostics.\n");
        return 1;
    }
    return 0;
}
