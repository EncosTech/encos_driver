// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "example_soem/ethercat_layer.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "adapter_config.h"
#include "can_fd_pdo.h"
#include "gateway_pdo.h"

enum {
    EC_CLASSIC_CAN_2_BUS_V2_SIZE = 84,
    EC_CLASSIC_CAN_2_BUS_SIZE = 86,
    EC_CAN_FD_3_BUS_SIZE = 336,
    EC_CAN_FD_3_BUS_10_SLOTS_SIZE = 420,
    EC_CAN_FD_8_BUS_SIZE = 896,
    EC_CAN_FD_8_BUS_10_SLOTS_SIZE = 1120,
    EC_MAX_LAYOUT_SLAVES = 16,
};

_Static_assert(sizeof(MotorPackMsg) == EC_CAN_SLOT_SIZE, "Motor PDO slot must stay 14 bytes");

/**
 * @brief 获取 PDO 格式的名称字符串
 * @param[in] format 格式枚举
 * @return 格式名称
 */
static const char* format_name(EcSlaveFormat format) {
    switch (format) {
        case EC_SLAVE_FORMAT_CLASSIC_CAN_2_BUS:
            return "ClassicCan2Bus";
        case EC_SLAVE_FORMAT_CLASSIC_CAN_2_BUS_V2:
            return "ClassicCan2BusV2";
        case EC_SLAVE_FORMAT_CAN_FD_3_BUS:
            return "CanFd3Bus";
        case EC_SLAVE_FORMAT_CAN_FD_3_BUS_10_SLOTS:
            return "CanFd3Bus10Slots";
        case EC_SLAVE_FORMAT_CAN_FD_8_BUS:
            return "CanFd8Bus";
        case EC_SLAVE_FORMAT_CAN_FD_8_BUS_10_SLOTS:
            return "CanFd8Bus10Slots";
        case EC_SLAVE_FORMAT_NONE:
        default:
            return "Unsupported";
    }
}

/**
 * @brief 根据输出 PDO 字节数识别从站布局格式
 * @param[in] obytes 输出 PDO 字节数
 * @param[out] layout 布局信息输出
 * @return 识别成功返回 true，不支持返回 false
 */
bool ec_identify_pdo_layout(size_t obytes, EcSlavePdoLayout* layout) {
    const size_t ibytes = obytes == EC_CLASSIC_CAN_2_BUS_SIZE ? obytes : 0;
    return ec_identify_pdo_layout_sizes(obytes, ibytes, layout);
}

bool ec_identify_pdo_layout_sizes(size_t obytes, size_t ibytes, EcSlavePdoLayout* layout) {
    if (layout == NULL) {
        return false;
    }

    memset(layout, 0, sizeof(*layout));
    layout->pdo_size = obytes;

    if ((obytes == EC_CLASSIC_CAN_2_BUS_SIZE || obytes == EC_CLASSIC_CAN_2_BUS_V2_SIZE) &&
        ibytes == obytes) {
        const bool legacy = obytes == EC_CLASSIC_CAN_2_BUS_SIZE;
        layout->format =
            legacy ? EC_SLAVE_FORMAT_CLASSIC_CAN_2_BUS : EC_SLAVE_FORMAT_CLASSIC_CAN_2_BUS_V2;
        layout->bus_count = 2;
        layout->slots_per_bus = 3;
        layout->motor_offset = legacy ? 2 : 0;
        return true;
    }
    if (obytes == EC_CAN_FD_3_BUS_SIZE) {
        layout->format = EC_SLAVE_FORMAT_CAN_FD_3_BUS;
        layout->bus_count = 3;
        layout->slots_per_bus = 8;
        layout->motor_offset = 0;
        return true;
    }
    if (obytes == EC_CAN_FD_3_BUS_10_SLOTS_SIZE && ibytes == obytes) {
        layout->format = EC_SLAVE_FORMAT_CAN_FD_3_BUS_10_SLOTS;
        layout->bus_count = 3;
        layout->slots_per_bus = 10;
        return true;
    }
    if (obytes == EC_CAN_FD_8_BUS_SIZE) {
        layout->format = EC_SLAVE_FORMAT_CAN_FD_8_BUS;
        layout->bus_count = 8;
        layout->slots_per_bus = 8;
        layout->motor_offset = 0;
        return true;
    }
    if (obytes == EC_CAN_FD_8_BUS_10_SLOTS_SIZE) {
        layout->format = EC_SLAVE_FORMAT_CAN_FD_8_BUS_10_SLOTS;
        layout->bus_count = 8;
        layout->slots_per_bus = 10;
        layout->motor_offset = 0;
        return true;
    }

    layout->format = EC_SLAVE_FORMAT_NONE;
    return false;
}

static bool validate_slot(const EcSlavePdoLayout* layout, uint16_t bus_id, uint16_t slot) {
    return layout != NULL && layout->format != EC_SLAVE_FORMAT_NONE && bus_id < layout->bus_count &&
           slot < ec_bus_slots(layout, bus_id) &&
           ec_motor_slot_offset(layout, bus_id, slot) + EC_CAN_SLOT_SIZE <= layout->pdo_size;
}

bool ec_validate_target(const EcLayoutTable* table, uint16_t slave_id, uint16_t bus_id,
                        uint16_t slot) {
    return table != NULL && slave_id < table->slave_count && slave_id < EC_MAX_LAYOUT_SLAVES &&
           validate_slot(&table->slaves[slave_id], bus_id, slot);
}

/**
 * @brief 计算指定槽位在 PDO 中的字节偏移
 * @param[in] layout 从站布局
 * @param[in] bus_id 总线编号
 * @param[in] slot 槽位编号
 * @return 字节偏移量
 */
size_t ec_motor_slot_offset(const EcSlavePdoLayout* layout, uint16_t bus_id, uint16_t slot) {
    if (slot >= ec_bus_slots(layout, bus_id)) {
        return SIZE_MAX;
    }
    return ec_bus_offset(layout, bus_id) + (size_t) slot * EC_CAN_SLOT_SIZE;
}

static MotorPackMsg to_motor_packet(const EcCanFrame* frame) {
    MotorPackMsg packet = {.id = frame->id, .frame_flags = frame->frame_flags, .len = frame->len};
    memcpy(packet.data, frame->data, sizeof(packet.data));
    return packet;
}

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
                           uint16_t slot, const MotorPackMsg* packet) {
    if (slave_output == NULL || packet == NULL || packet->len == 0 ||
        packet->len > EC_CAN_SLOT_PAYLOAD_SIZE || !validate_slot(layout, bus_id, slot)) {
        return false;
    }

    const size_t offset = ec_motor_slot_offset(layout, bus_id, slot);
    if (ec_is_can_fd_layout(layout)) {
        EcCanFrame frame = {
            .id = packet->id,
            .frame_flags = motor_sanitize_flags(packet->frame_flags),
            .len = packet->len,
        };
        if ((layout->gateway || layout->format == EC_SLAVE_FORMAT_CAN_FD_3_BUS_10_SLOTS) &&
            (frame.frame_flags != packet->frame_flags || !ec_can_fd_frame_is_valid(&frame))) {
            return false;
        }
        memcpy(frame.data, packet->data, packet->len);
        ec_can_fd_write_frame(slave_output + offset, &frame);
        return true;
    }

    if (layout->format == EC_SLAVE_FORMAT_CLASSIC_CAN_2_BUS) {
        uint8_t* motor_num = slave_output;
        uint8_t* can_ide = slave_output + 1;
        if (*motor_num < layout->bus_count * layout->slots_per_bus) {
            ++(*motor_num);
        }
        if ((packet->frame_flags & MOTOR_CAN_FLAG_EFF) != 0) {
            *can_ide = 1;
        }
    }

    memcpy(slave_output + offset, packet, sizeof(*packet));
    return true;
}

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
                          uint16_t bus_id, uint16_t slot, MotorPackMsg* packet) {
    if (slave_input == NULL || packet == NULL || !validate_slot(layout, bus_id, slot)) {
        return false;
    }

    const size_t offset = ec_motor_slot_offset(layout, bus_id, slot);
    if (ec_is_can_fd_layout(layout)) {
        EcCanFrame frame;
        const bool legacy_short_slots =
            !layout->gateway && layout->format != EC_SLAVE_FORMAT_CAN_FD_3_BUS_10_SLOTS;
        if (!ec_can_fd_read_slot(slave_input + offset, legacy_short_slots, &frame) ||
            frame.len > EC_CAN_SLOT_PAYLOAD_SIZE) {
            return false;
        }
        *packet = to_motor_packet(&frame);
        return true;
    }

    memcpy(packet, slave_input + offset, sizeof(*packet));
    return packet->len != 0 && packet->len <= EC_CAN_SLOT_PAYLOAD_SIZE;
}

static bool read_gateway_sdo(void* context, uint16_t slave, uint16_t index, uint8_t sub,
                             uint8_t size, uint32_t* value) {
    uint32_t data = 0;
    int actual = sizeof(data);
    if (ecx_SDOread(context, slave + 1, index, sub, FALSE, &actual, &data, EC_TIMEOUTRXM) <= 0 ||
        actual != size) {
        fprintf(stderr, "slaveId=%u cannot read %u bytes at PDO SDO 0x%04x:%u.\n", slave, size,
                index, sub);
        return false;
    }
    *value = etohl(data);
    return true;
}

static bool write_gateway_sdo(void* context, uint16_t slave, uint16_t index, uint8_t sub,
                              uint8_t size, uint32_t value) {
    const uint32_t data = htoel(value);
    if (ecx_SDOwrite(context, slave + 1, index, sub, FALSE, size, &data, EC_TIMEOUTRXM) <= 0) {
        fprintf(stderr, "slaveId=%u cannot write PDO SDO 0x%04x:%u.\n", slave, index, sub);
        return false;
    }
    return true;
}

static bool check_gateway_sm(ecx_contextt* ctx, uint16_t slave) {
    ec_slavet* device = &ctx->slavelist[slave];
    // SOEM 2.0 复用同身份首站的 SII；新旧 8CAN 可能同版本却使用不同的 SM3 地址。
    for (uint16_t previous = 1; previous < slave; ++previous) {
        const ec_slavet* other = &ctx->slavelist[previous];
        if (other->eep_man != device->eep_man || other->eep_id != device->eep_id ||
            other->eep_rev != device->eep_rev) {
            continue;
        }
        ec_eepromSMt sm = {0};
        if (ecx_siiSM(ctx, slave, &sm) < 4 || !ecx_siiSMnext(ctx, slave, &sm, 2) ||
            sm.PhStart != 0x1100 || !ecx_siiSMnext(ctx, slave, &sm, 3)) {
            return false;
        }
        device->SM[3].StartAddr = htoes(sm.PhStart);
        const int general = ecx_siifind(ctx, slave, ECT_SII_GENERAL);
        if (general > 0 && (ecx_siigetbyte(ctx, slave, general + 0x0D) & 2)) {
            device->blockLRW = 1;
        }
        break;
    }
    const uint16_t input = etohs(device->SM[3].StartAddr);
    return etohs(device->SM[2].StartAddr) == 0x1100 &&
           (input == 0x1B80 || input == 0x1E20 || input == 0x2B40) && device->SMtype[2] == 3 &&
           device->SMtype[3] == 4 && device->mbx_l && device->mbx_rl &&
           (device->mbx_proto & ECT_MBXPROT_COE) &&
           ecx_statecheck(ctx, slave, EC_STATE_PRE_OP, EC_TIMEOUTSTATE) == EC_STATE_PRE_OP &&
           device->state == EC_STATE_PRE_OP;
}

static bool prepare_mappings(EcMaster* master, const EcGatewaySdo* sdo) {
    ecx_contextt* ctx = &master->ctx;
    EcGatewayPlan plans[EC_MAX_LAYOUT_SLAVES] = {0};
    const size_t count = (size_t) ctx->slavecount;
    if (count == 0 || count > EC_MAX_LAYOUT_SLAVES ||
        (master->remap_required && master->layout.slave_count != count)) {
        fprintf(stderr, "Invalid or changed slave count: %zu.\n", count);
        return false;
    }
    master->layout.slave_count = count;
    size_t process_bytes = 0;
    for (uint16_t i = 0; i < count; ++i) {
        ec_slavet* device = &ctx->slavelist[i + 1];
        const bool gateway = ec_is_gateway(device->eep_man, device->eep_id);
        if (gateway && !check_gateway_sm(ctx, i + 1)) {
            fprintf(stderr, "slaveId=%u invalid 8CAN SII, mailbox or PRE-OP state.\n", i);
            return false;
        }
        const uint16_t input = etohs(device->SM[3].StartAddr);
        const uint32_t identity[] = {device->eep_man, device->eep_id, device->eep_rev,
                                     device->eep_ser, gateway ? input : 0};
        if (master->remap_required &&
            memcmp(identity, master->identities[i], sizeof(identity)) != 0) {
            fprintf(stderr, "slaveId=%u identity changed. Reopen the master.\n", i);
            return false;
        }
        memcpy(master->identities[i], identity, sizeof(identity));
        EcSlavePdoLayout* layout = &master->layout.slaves[i];
        *layout = (EcSlavePdoLayout){0};
        if (!gateway) {
            if ((!device->eep_man || !device->eep_id) && input == 0x2B40 &&
                etohs(device->SM[2].StartAddr) == 0x1100) {
                fprintf(stderr, "slaveId=%u missing 8CAN identity.\n", i);
                return false;
            }
            for (unsigned sm = 0; sm < EC_MAXSM; ++sm) {
                if (device->SMtype[sm] == 3 || device->SMtype[sm] == 4) {
                    process_bytes += etohs(device->SM[sm].SMlength);
                }
            }
            continue;
        }
        master->has_gateways = true;
        // 单项读取避免 Complete Access 分段上传期间断线导致初始化长时间阻塞。
        device->CoEdetails &= ~ECT_COEDET_SDOCA;
        if (!ec_gateway_discover(sdo, i, master->configs, master->config_count, layout,
                                 &plans[i])) {
            fprintf(stderr, "slaveId=%u failed to discover 8CAN PDO layout.\n", i);
            return false;
        }
        const EcSlavePdoLayout* original = &plans[i].original;
        if ((input != 0x2B40 && (!original->uses_blocks || plans[i].pending)) ||
            (original->uses_blocks && original->slots[0] != (input == 0x1B80 ? 8 : 10))) {
            fprintf(stderr, "slaveId=%u 8CAN layout conflicts with SM3 at 0x%04x.\n", i, input);
            return false;
        }
        process_bytes += 2 * layout->pdo_size;
    }
    if (process_bytes > EC_MAXBUF * EC_MAXLRWDATA ||
        process_bytes + 3 * count > sizeof(master->io_map)) {
        fprintf(stderr, "PDOs exceed SOEM process data capacity.\n");
        return false;
    }
    return ec_validate_adapter_configs(&master->layout, master->configs, master->config_count) &&
           ec_gateway_apply(sdo, plans, count);
}

static bool validate_group(const ec_groupt* group) {
    // 同一段含读写时，禁止 LRW 的从站额外需要一个帧缓冲区。
    const bool split = group->blockLRW && group->Ioffset && group->Ibytes && group->Obytes;
    if (group->nsegments == 0 || group->nsegments + split > EC_MAXBUF) {
        return false;
    }
    // SOEM 在第一个 LRD 后附加 DC 数据报，必须留足空间。
    return !(group->blockLRW && group->hasdc && group->Ibytes) ||
           (group->Isegment < group->nsegments &&
            group->IOsegment[group->Isegment] - group->Ioffset <=
                EC_MAXLRWDATA - EC_FIRSTDCDATAGRAM);
}

static bool map_process_data(EcMaster* master) {
    ecx_contextt* ctx = &master->ctx;
    const EcGatewaySdo sdo = {.context = ctx, .read = read_gateway_sdo, .write = write_gateway_sdo};
    if (!prepare_mappings(master, &sdo)) {
        return false;
    }
    // 8CAN 先在 PRE-OP 验证 SOEM 映射结果，再请求 SAFE-OP。
    ctx->manualstatechange = master->has_gateways;
    memset(master->io_map, 0, sizeof(master->io_map));
    const int mapped = ecx_config_map_group(ctx, master->io_map, 0);
    if (mapped <= 0 || (size_t) mapped > sizeof(master->io_map)) {
        fprintf(stderr, "Invalid SOEM IOmap size: %d.\n", mapped);
        return false;
    }
    ecx_configdc(ctx);
    const ec_groupt* group = &ctx->grouplist[0];
    if (!validate_group(group) ||
        (master->has_gateways && (!group->outputsWKC || !group->inputsWKC))) {
        fprintf(stderr, "Invalid SOEM process data segmentation or WKC.\n");
        return false;
    }
    master->expected_wkc = 2 * group->outputsWKC + group->inputsWKC;
    master->confirmed_wkc = 0;
    for (uint16_t i = 0; i < master->layout.slave_count; ++i) {
        const ec_slavet* device = &ctx->slavelist[i + 1];
        const size_t obytes = device->Obytes;
        const size_t ibytes = device->Ibytes;
        EcSlavePdoLayout* layout = &master->layout.slaves[i];
        const bool whole = device->Obits == 8 * obytes && device->Ibits == 8 * ibytes;
        if (layout->gateway) {
            if (!whole || !device->outputs || !device->inputs || device->Ostartbit ||
                device->Istartbit || device->SMtype[2] != 3 || device->SMtype[3] != 4 ||
                etohs(device->SM[2].SMlength) != obytes ||
                etohs(device->SM[3].SMlength) != ibytes || obytes != layout->pdo_size ||
                ibytes != layout->pdo_size || !ec_gateway_verify(&sdo, i, layout)) {
                fprintf(stderr, "slaveId=%u SOEM mapping disagrees with 8CAN configuration.\n", i);
                return false;
            }
            continue;
        }
        if (!whole &&
            (obytes == EC_CLASSIC_CAN_2_BUS_SIZE || obytes == EC_CLASSIC_CAN_2_BUS_V2_SIZE)) {
            layout->pdo_size = obytes;
            fprintf(stderr, "slaveId=%u invalid 2CAN PDO bits: output=%u input=%u\n", i,
                    device->Obits, device->Ibits);
        } else if (obytes == EC_CAN_FD_8_BUS_SIZE || obytes == EC_CAN_FD_8_BUS_10_SLOTS_SIZE ||
                   !ec_identify_pdo_layout_sizes(obytes, ibytes, layout)) {
            // 固定尺寸识别函数保留给已知布局的调用者，发现时不按长度猜测 8CAN。
            layout->pdo_size = obytes;
            fprintf(stderr, "slaveId=%u unsupported pdo output bytes=%zu input bytes=%zu\n", i,
                    obytes, ibytes);
        }
    }
    return true;
}

// ecx_config_init 每次重建都分配组邮箱锁，ecx_close 仅释放共享池的锁。
static void release_mailbox_queues(ecx_contextt* ctx) {
    for (unsigned i = 0; i < EC_MAXGROUP; ++i) {
        ec_mbxqueuet* queue = &ctx->grouplist[i].mbxtxqueue;
        if (queue->mbxmutex != NULL) {
            osal_mutex_destroy(queue->mbxmutex);
            queue->mbxmutex = NULL;
        }
    }
}

static bool gateways_operational(ecx_contextt* ctx) {
    if (ecx_readstate(ctx) != EC_STATE_OPERATIONAL) {
        return false;
    }
    for (int slave = 1; slave <= ctx->slavecount; ++slave) {
        if (ctx->slavelist[slave].state != EC_STATE_OPERATIONAL) {
            return false;
        }
    }
    // ecx_readstate 可接受超出预期的响应站数。
    uint16_t al = 0;
    return ecx_BRD(&ctx->port, 0, ECT_REG_ALSTAT, sizeof(al), &al, EC_TIMEOUTRET) ==
               ctx->slavecount &&
           (etohs(al) & 0x1F) == EC_STATE_OPERATIONAL;
}

static bool valid_counter(const EcMaster* master) {
    return master->expected_wkc > 0 && master->last_wkc >= master->expected_wkc &&
           master->last_wkc >= master->confirmed_wkc;
}

static bool configure_network(EcMaster* master) {
    ecx_contextt* ctx = &master->ctx;
    release_mailbox_queues(ctx);
    ctx->manualstatechange = 0;
    if (ecx_config_init(ctx) <= 0 || !map_process_data(master)) {
        fprintf(stderr, "EtherCAT discovery or PDO mapping failed.\n");
        return false;
    }
    if (master->has_gateways) {
        ctx->slavelist[0].state = EC_STATE_SAFE_OP;
        if (ecx_writestate(ctx, 0) != ctx->slavecount) {
            return false;
        }
    }
    for (uint16_t slave = 1; slave <= ctx->slavecount; ++slave) {
        if (ecx_statecheck(ctx, slave, EC_STATE_SAFE_OP, EC_TIMEOUTSTATE * 4) != EC_STATE_SAFE_OP ||
            ctx->slavelist[slave].state != EC_STATE_SAFE_OP) {
            fprintf(stderr, "slaveId=%u failed to reach SAFE-OP.\n", slave - 1);
            return false;
        }
    }
    if (!ec_master_configure_adapters(master, master->configs, master->config_count)) {
        return false;
    }

    ecx_send_processdata(ctx);
    ecx_receive_processdata(ctx, EC_TIMEOUTRET);
    ctx->slavelist[0].state = EC_STATE_OPERATIONAL;
    if (ecx_writestate(ctx, 0) != ctx->slavecount) {
        ctx->slavelist[0].state = EC_STATE_SAFE_OP;
        ecx_writestate(ctx, 0);
        return false;
    }
    // 等待其余从站期间持续交换空 PDO，避免已进 OP 的从站看门狗超时。
    for (unsigned i = 0; i < EC_TIMEOUTSTATE / EC_TIMEOUTRET; ++i) {
        ecx_send_processdata(ctx);
        master->last_wkc = ecx_receive_processdata(ctx, EC_TIMEOUTRET);
        if (ecx_statecheck(ctx, 0, EC_STATE_OPERATIONAL, EC_TIMEOUTRET) == EC_STATE_OPERATIONAL &&
            ctx->slavelist[0].state == EC_STATE_OPERATIONAL) {
            if (master->has_gateways) {
                if (!gateways_operational(ctx)) {
                    break;
                }
                if (valid_counter(master)) {
                    master->confirmed_wkc = master->last_wkc;
                }
            }
            master->slaves_operational = true;
            master->operational = false;
            master->wkc_error_count = 0;
            return true;
        }
    }
    fprintf(stderr, "Not all slaves reached OPERATIONAL state.\n");
    ctx->slavelist[0].state = EC_STATE_SAFE_OP;
    ecx_writestate(ctx, 0);
    return false;
}

bool ec_master_open(EcMaster* master, const char* ifname) {
    return ec_master_open_with_configs(master, ifname, NULL, 0);
}

bool ec_master_open_with_configs(EcMaster* master, const char* ifname,
                                 const EcAdapterConfig* configs, size_t count) {
    if (master == NULL || ifname == NULL || count > EC_MAX_LAYOUT_SLAVES * 8 ||
        (count != 0 && configs == NULL)) {
        return false;
    }
    memset(master, 0, sizeof(*master));
    if (count) {
        memcpy(master->configs, configs, count * sizeof(*configs));
    }
    master->config_count = count;
    if (ecx_init(&master->ctx, ifname) <= 0) {
        fprintf(stderr, "ecx_init failed on interface '%s'. Try running as root or setcap.\n",
                ifname);
        ecx_close(&master->ctx);
        return false;
    }
    if (!configure_network(master)) {
        release_mailbox_queues(&master->ctx);
        ecx_close(&master->ctx);
        return false;
    }
    master->initialized = true;
    return true;
}

/**
 * @brief 关闭 SOEM EtherCAT 主站
 * @param[in,out] master 主站句柄
 */
void ec_master_close(EcMaster* master) {
    if (master != NULL && master->initialized) {
        release_mailbox_queues(&master->ctx);
        ecx_close(&master->ctx);
        master->initialized = false;
        master->operational = false;
        master->can_tx_count = 0;
        memset(master->can_rx, 0, sizeof(master->can_rx));
    }
}

/**
 * @brief 发送电机报文到指定槽位
 * @param[in,out] master 主站句柄
 * @param[in] config 电机配置
 * @param[in] slot 槽位编号
 * @param[in] packet 要发送的报文
 * @return 成功返回 true，失败返回 false
 */
bool ec_master_send_packet(EcMaster* master, const MotorConfig* config, uint16_t slot,
                           const MotorPackMsg* packet) {
    if (master == NULL || config == NULL || packet == NULL || !master->initialized) {
        return false;
    }
    if (!master->operational) {
        return false;
    }
    if (!ec_validate_target(&master->layout, config->slaveId, config->busId, slot) ||
        ec_can_fd_slot_reserved(master, config->slaveId, config->busId, slot)) {
        fprintf(stderr, "Invalid target: slaveId=%u busId=%u slot=%u\n", config->slaveId,
                config->busId, slot);
        return false;
    }

    const int soem_slave = (int) config->slaveId + 1;
    uint8_t* outputs = (uint8_t*) master->ctx.slavelist[soem_slave].outputs;
    if (outputs == NULL) {
        fprintf(stderr, "Slave %u has no output buffer.\n", config->slaveId);
        return false;
    }

    return ec_write_motor_packet(outputs, &master->layout.slaves[config->slaveId], config->busId,
                                 slot, packet);
}

bool ec_master_send_can_frame(EcMaster* master, uint16_t slave_id, uint16_t bus_id,
                              const EcCanFrame* frame) {
    if (master == NULL || !master->initialized || !master->operational || frame == NULL ||
        master->can_tx_count == EC_CAN_TX_QUEUE_CAPACITY ||
        !ec_validate_target(&master->layout, slave_id, bus_id, 0) ||
        !ec_is_can_fd_layout(&master->layout.slaves[slave_id]) ||
        !ec_can_fd_frame_is_valid(frame) ||
        ec_can_slots_for_length(frame->len) >
            2 * ec_bus_slots(&master->layout.slaves[slave_id], bus_id) ||
        master->ctx.slavelist[slave_id + 1].outputs == NULL) {
        return false;
    }
    master->can_tx[master->can_tx_count++] =
        (EcCanTxEntry){.frame = *frame, .slave_id = slave_id, .bus_id = bus_id};
    return true;
}

static void pack_queued_can_frames(EcMaster* master, uint64_t now_ns, uint32_t period_us) {
    size_t next[EC_MAX_LAYOUT_SLAVES][8] = {{0}};
    size_t pending = 0;
    for (size_t i = 0; i < master->can_tx_count; ++i) {
        EcCanTxEntry* entry = &master->can_tx[i];
        const uint16_t slave = entry->slave_id;
        const uint16_t bus = entry->bus_id;
        const EcSlavePdoLayout* layout = &master->layout.slaves[slave];
        uint8_t* outputs = master->ctx.slavelist[slave + 1].outputs;
        const size_t offset = ec_motor_slot_offset(layout, bus, 0);
        if (outputs != NULL &&
            ec_can_fd_insert_frame(outputs + offset, ec_bus_slots(layout, bus), &next[slave][bus],
                                   entry, now_ns, period_us)) {
            continue;
        }
        master->can_tx[pending++] = *entry;
    }
    master->can_tx_count = pending;
}

static void clear_outputs(EcMaster* master) {
    for (int slave = 1; slave <= master->ctx.slavecount; ++slave) {
        ec_slavet* device = &master->ctx.slavelist[slave];
        if (device->outputs != NULL) {
            memset(device->outputs, 0, device->Obytes);
        }
    }
}

static uint64_t monotonic_now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) now.tv_sec * 1000000000ULL + (uint64_t) now.tv_nsec;
}

// 含 8CAN 时物理通道偏移依赖整网本次映射，不能在失联后复用旧 FMMU。
static bool gateway_link_ready(EcMaster* master) {
    if (master->remap_required) {
        const uint64_t now_ns = monotonic_now_ns();
        if (now_ns < master->next_state_check_ns) {
            return false;
        }
        uint16_t type = 0;
        const int stations =
            ecx_BRD(&master->ctx.port, 0, ECT_REG_TYPE, sizeof(type), &type, EC_TIMEOUTRET3);
        if (stations == (int) master->layout.slave_count) {
            master->initialized = false;
            master->remap_required = !configure_network(master);
            master->initialized = true;
        }
        master->next_state_check_ns = monotonic_now_ns() + 500000000ULL;
        return !master->remap_required;
    }
    if (master->slaves_operational && !master->ctx.grouplist[0].docheckstate) {
        return true;
    }
    master->operational = false;
    master->can_tx_count = 0;
    memset(master->can_rx, 0, sizeof(master->can_rx));
    memset(master->external_devices, 0, sizeof(master->external_devices));
    clear_outputs(master);
    if (gateways_operational(&master->ctx) && master->wkc_error_count < 20) {
        master->ctx.grouplist[0].docheckstate = FALSE;
        master->slaves_operational = true;
        return true;
    }
    master->remap_required = true;
    master->slaves_operational = false;
    master->next_state_check_ns = 0;
    return false;
}

static void check_states(EcMaster* master) {
    const uint64_t now_ns = monotonic_now_ns();
    if (now_ns < master->next_state_check_ns && master->last_wkc >= master->expected_wkc &&
        master->expected_wkc > 0) {
        return;
    }
    master->next_state_check_ns = now_ns + 50000000ULL;
    const int state = ecx_readstate(&master->ctx);
    bool all_operational = state > EC_STATE_NONE && master->ctx.slavecount > 0;
    for (int slave = 1; slave <= master->ctx.slavecount; ++slave) {
        ec_slavet* device = &master->ctx.slavelist[slave];
        if (device->state == EC_STATE_OPERATIONAL) {
            device->islost = false;
            continue;
        }
        all_operational = false;
        if (device->state == (EC_STATE_SAFE_OP + EC_STATE_ERROR)) {
            device->state = EC_STATE_SAFE_OP + EC_STATE_ACK;
            ecx_writestate(&master->ctx, (uint16_t) slave);
        } else if (device->state == EC_STATE_SAFE_OP) {
            device->state = EC_STATE_OPERATIONAL;
            ecx_writestate(&master->ctx, (uint16_t) slave);
        } else if (device->state > EC_STATE_NONE) {
            if (ecx_reconfig_slave(&master->ctx, (uint16_t) slave, 500) >= EC_STATE_PRE_OP) {
                device->islost = false;
            }
        } else {
            ecx_statecheck(&master->ctx, (uint16_t) slave, EC_STATE_OPERATIONAL, EC_TIMEOUTRET);
            if (device->state == EC_STATE_NONE) {
                device->islost = true;
                if (ecx_recover_slave(&master->ctx, (uint16_t) slave, 500)) {
                    device->islost = false;
                }
            }
        }
    }
    master->slaves_operational = all_operational;
    master->ctx.grouplist[0].docheckstate = !all_operational;
}

static void update_link(EcMaster* master, bool all_operational, bool valid_wkc) {
    const bool was_operational = master->operational;
    if (!all_operational) {
        master->operational = false;
    }
    if (master->wkc_error_iteration >= 100) {
        master->wkc_error_count = 0;
        master->wkc_error_iteration = 0;
    }
    if (was_operational) {
        ++master->wkc_error_iteration;
        if (!valid_wkc) {
            ++master->wkc_error_count;
            if (master->wkc_error_count >= 20) {
                master->operational = false;
            }
        }
    } else if (all_operational && valid_wkc) {
        master->operational = true;
        master->wkc_error_count = 0;
        master->wkc_error_iteration = 0;
    }
    if (was_operational && !master->operational) {
        memset(master->external_devices, 0, sizeof(master->external_devices));
        master->can_tx_count = 0;
    }
}

static void process_inputs(EcMaster* master, uint32_t cycle_period_us, EcCanFrameHandler handler,
                           void* user_data) {
    const uint64_t now_ns = monotonic_now_ns();
    const uint64_t deadline_ns = now_ns + 2000ULL * cycle_period_us;
    for (uint16_t slave = 0; slave < master->layout.slave_count; ++slave) {
        const EcSlavePdoLayout* layout = &master->layout.slaves[slave];
        const ec_slavet* device = &master->ctx.slavelist[slave + 1];
        if (device->inputs == NULL || layout->format == EC_SLAVE_FORMAT_NONE ||
            device->Ibytes < layout->pdo_size) {
            memset(master->can_rx[slave], 0, sizeof(master->can_rx[slave]));
            continue;
        }
        const bool can_fd = ec_is_can_fd_layout(layout);
        const bool legacy_short_slots =
            !layout->gateway && layout->format != EC_SLAVE_FORMAT_CAN_FD_3_BUS_10_SLOTS;
        for (uint16_t bus = 0; bus < layout->bus_count; ++bus) {
            EcCanFdGroup* groups = master->can_rx[slave][bus];
            if (can_fd) {
                ec_can_fd_begin_input(groups, now_ns);
            }
            for (uint16_t slot = 0; slot < ec_bus_slots(layout, bus); ++slot) {
                MotorPackMsg packet;
                if (can_fd) {
                    const size_t offset = ec_motor_slot_offset(layout, bus, slot);
                    EcCanFrame frame;
                    if (!ec_can_fd_receive_slot(device->inputs + offset, legacy_short_slots, groups,
                                                deadline_ns, &frame)) {
                        continue;
                    }
                    if (handler != NULL) {
                        handler(slave, bus, &frame, user_data);
                    }
                    if (frame.len > EC_CAN_SLOT_PAYLOAD_SIZE) {
                        continue;
                    }
                    packet = to_motor_packet(&frame);
                } else if (!ec_read_motor_packet(device->inputs, layout, bus, slot, &packet)) {
                    continue;
                }
                external_device_process_packet(&master->external_devices[slave][bus], &packet);
            }
        }
    }
}

/**
 * @brief 执行一次 EtherCAT 周期循环（发送、接收、读取回包）
 * @param[in,out] master 主站句柄
 * @return 工作计数器完整返回 true，否则返回 false
 */
bool ec_master_cycle(EcMaster* master) {
    return ec_master_cycle_with_can_handler(master, EC_DEFAULT_CYCLE_PERIOD_US, NULL, NULL);
}

bool ec_master_cycle_with_can_handler(EcMaster* master, uint32_t cycle_period_us,
                                      EcCanFrameHandler handler, void* user_data) {
    if (master == NULL || !master->initialized || cycle_period_us == 0) {
        return false;
    }

    if (master->has_gateways) {
        if (!gateway_link_ready(master)) {
            return false;
        }
    } else {
        check_states(master);
    }
    if (!master->operational || !master->slaves_operational) {
        clear_outputs(master);
    } else {
        pack_queued_can_frames(master, monotonic_now_ns(), cycle_period_us);
    }
    ecx_send_processdata(&master->ctx);
    master->last_wkc = ecx_receive_processdata(&master->ctx, EC_TIMEOUTRET);
    clear_outputs(master);
    const bool valid_wkc = valid_counter(master);
    if (master->has_gateways) {
        if (!valid_wkc) {
            ++master->wkc_error_count;
            master->slaves_operational = false;
            gateway_link_ready(master);
            return false;
        }
        master->confirmed_wkc = master->last_wkc;
        master->operational = true;
        master->wkc_error_count = 0;
    } else {
        update_link(master, master->slaves_operational, valid_wkc);
        if (!valid_wkc) {
            master->slaves_operational = false;
            master->next_state_check_ns = 0;
        }
        if (!master->operational || !valid_wkc) {
            memset(master->can_rx, 0, sizeof(master->can_rx));
            return false;
        }
    }
    process_inputs(master, cycle_period_us, handler, user_data);
    return true;
}

/**
 * @brief 打印主站布局信息
 * @param[in] master 主站句柄
 */
void ec_print_layout(const EcMaster* master) {
    if (master == NULL) {
        return;
    }
    for (size_t slave = 0; slave < master->layout.slave_count; ++slave) {
        const EcSlavePdoLayout* layout = &master->layout.slaves[slave];
        if (layout->gateway) {
            printf("slaveId=%zu soemSlave=%zu format=8CAN pdo=%zu slots=[", slave, slave + 1,
                   layout->pdo_size);
            for (size_t bus = 0; bus < 8; ++bus) {
                printf("%s%u", bus ? "," : "", layout->slots[bus]);
            }
            puts("]");
            continue;
        }
        printf("slaveId=%zu soemSlave=%zu format=%s busCount=%zu slotsPerBus=%zu pdo=%zu\n", slave,
               slave + 1, format_name(layout->format), layout->bus_count, layout->slots_per_bus,
               layout->pdo_size);
    }
}
