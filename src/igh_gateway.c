// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "igh_gateway.h"

#include <stdio.h>
#include <unistd.h>

#include "can_fd_pdo.h"

static bool upload(void* context, uint16_t slave, uint16_t index, uint8_t sub, uint8_t size,
                   uint32_t* value) {
    uint8_t bytes[4] = {0};
    uint32_t abort_code = 0;
    size_t actual = 0;
    if (ecrt_master_sdo_upload(context, slave, index, sub, bytes, sizeof(bytes), &actual,
                               &abort_code) ||
        actual != size) {
        fprintf(stderr, "IgH slave %u SDO upload %04x:%u got %zu/%u bytes, abort 0x%08x.\n", slave,
                index, sub, actual, size, abort_code);
        return false;
    }
    *value = bytes[0] | ((uint32_t) bytes[1] << 8) | ((uint32_t) bytes[2] << 16) |
             ((uint32_t) bytes[3] << 24);
    return true;
}

static bool download(void* context, uint16_t slave, uint16_t index, uint8_t sub, uint8_t size,
                     uint32_t value) {
    uint8_t bytes[] = {(uint8_t) value, (uint8_t) (value >> 8)};
    uint32_t abort_code = 0;
    if (size > sizeof(bytes) ||
        ecrt_master_sdo_download(context, slave, index, sub, bytes, size, &abort_code)) {
        fprintf(stderr, "IgH slave %u SDO download %04x:%u failed, abort 0x%08x.\n", slave, index,
                sub, abort_code);
        return false;
    }
    return true;
}

bool igh_discover_gateway(EcMaster* master, uint16_t slave, const ec_slave_info_t* info,
                          const EcAdapterConfig* configs, size_t count, EcGatewayPlan* plan) {
    ec_sync_info_t rx, tx;
    if (info->sync_count < 4 || ecrt_master_get_sync_manager(master->master, slave, 2, &rx) ||
        ecrt_master_get_sync_manager(master->master, slave, 3, &tx) || rx.dir != EC_DIR_OUTPUT ||
        tx.dir != EC_DIR_INPUT) {
        fprintf(stderr, "IgH slave %u lacks SM2/SM3. Check SII (EC_MAX_SII_SIZE >= 16384).\n",
                slave);
        return false;
    }
    ec_slave_info_t current = *info;
    for (unsigned i = 0; current.al_state != EC_AL_STATE_PREOP; ++i) {
        if (i == 600 || ecrt_master_get_slave(master->master, slave, &current)) {
            fprintf(stderr, "IgH slave %u did not reach PRE-OP.\n", slave);
            return false;
        }
        usleep(5000);
    }
    const EcGatewaySdo sdo = {master->master, upload, download};
    EcSlavePdoLayout* layout = &master->layout.slaves[slave];
    if (!ec_gateway_discover(&sdo, slave, configs, count, layout, plan)) {
        return false;
    }
    if (layout->pdo_size > EC_IGH_FMMU_MAX_BYTES) {
        fprintf(stderr,
                "IgH slave %u requires %zu bytes per FMMU, maximum %d bytes (%d slots). Use "
                "SOEM for larger layouts.\n",
                slave, layout->pdo_size, EC_IGH_FMMU_MAX_BYTES, EC_IGH_MAX_SLOTS);
        return false;
    }
    return true;
}

bool igh_apply_gateways(EcMaster* master, EcGatewayPlan* plans) {
    for (uint16_t i = 0; i < master->layout.slave_count; ++i) {
        ec_slave_info_t info;
        if (plans[i].pending && (ecrt_master_get_slave(master->master, i, &info) ||
                                 info.al_state != EC_AL_STATE_PREOP ||
                                 !ec_is_gateway(info.vendor_id, info.product_code))) {
            fprintf(stderr, "IgH gateway %u changed or left PRE-OP before PDO setup.\n", i);
            return false;
        }
    }
    const EcGatewaySdo sdo = {master->master, upload, download};
    return ec_gateway_apply(&sdo, plans, master->layout.slave_count);
}

static bool add_check(EcMaster* master, uint16_t slave, uint16_t index, uint8_t sub, uint8_t size,
                      uint16_t expected) {
    if (master->check_count >= sizeof(master->checks) / sizeof(master->checks[0])) {
        return false;
    }
    ec_sdo_request_t* request =
        ecrt_slave_config_create_sdo_request(master->slave_configs[slave], index, sub, size);
    if (!request || ecrt_sdo_request_timeout(request, 2000)) {
        return false;
    }
    master->checks[master->check_count++] =
        (EcGatewayCheck){request, slave, index, sub, size, expected};
    return true;
}

static bool register_sync(EcMaster* master, uint16_t slave, bool output, bool changing,
                          int* start) {
    const EcSlavePdoLayout* layout = &master->layout.slaves[slave];
    ec_slave_config_t* sc = master->slave_configs[slave];
    const uint8_t sync = output ? 2 : 3;
    const uint16_t assignment = output ? 0x1c12 : 0x1c13;
    const uint16_t base = output ? 0x1600 : 0x1a00;
    const uint16_t data = output ? 0x7010 : 0x6000;
    if (ecrt_slave_config_sync_manager(sc, sync, output ? EC_DIR_OUTPUT : EC_DIR_INPUT,
                                       output ? EC_WD_ENABLE : EC_WD_DISABLE)) {
        return false;
    }
    // 已生效的只读块不重写，逐项核对 IgH 扫描缓存。切换布局时更新主站配置。
    const bool reuse = layout->uses_blocks && !changing;
    if (!reuse && ecrt_slave_config_pdo_assign_clear(sc, sync)) {
        return false;
    }
    unsigned pdo_count = 0;
    unsigned entries = 0;
    uint16_t index = 0;
    for (unsigned bus = 0; bus < 8; ++bus) {
        for (unsigned field = 0; field < layout->slots[bus] * 11U; ++field) {
            if (!pdo_count || (layout->uses_blocks ? entries == 255 : field == 0)) {
                if (pdo_count && !add_check(master, slave, index, 0, 1, entries)) {
                    return false;
                }
                index = (uint16_t) (base + (layout->uses_blocks ? pdo_count : 0x10 + bus));
                if (!reuse && (ecrt_slave_config_pdo_assign_add(sc, sync, index) ||
                               ecrt_slave_config_pdo_mapping_clear(sc, index))) {
                    return false;
                }
                ++pdo_count;
                entries = 0;
                if (!add_check(master, slave, assignment, pdo_count, 2, index)) {
                    return false;
                }
            }
            const uint8_t bits = field % 11 == 0 ? 32 : 8;
            if (reuse) {
                ec_pdo_entry_info_t entry;
                if (ecrt_master_get_pdo_entry(master->master, slave, sync, pdo_count - 1, entries,
                                              &entry) ||
                    entry.index != data + bus || entry.subindex != field + 1 ||
                    entry.bit_length != bits) {
                    return false;
                }
            } else if (ecrt_slave_config_pdo_mapping_add(sc, index, data + bus, field + 1, bits)) {
                return false;
            }
            ++entries;
        }
    }
    if (!pdo_count || !add_check(master, slave, index, 0, 1, entries) ||
        !add_check(master, slave, assignment, 0, 1, pdo_count)) {
        return false;
    }
    if (reuse) {
        ec_sync_info_t info;
        if (ecrt_master_get_sync_manager(master->master, slave, sync, &info) ||
            info.n_pdos != pdo_count) {
            return false;
        }
        for (unsigned i = 0; i < pdo_count; ++i) {
            ec_pdo_info_t pdo;
            if (ecrt_master_get_pdo(master->master, slave, sync, i, &pdo) ||
                pdo.index != base + i || pdo.n_entries != (i + 1 == pdo_count ? entries : 255)) {
                return false;
            }
        }
    }
    *start = ecrt_slave_config_reg_pdo_entry_pos(sc, sync, 0, 0, master->domain, NULL);
    const int end = ecrt_slave_config_reg_pdo_entry_pos(sc, sync, pdo_count - 1, entries - 1,
                                                        master->domain, NULL);
    return *start >= 0 && end >= *start && (size_t) (end - *start) + 1 == layout->pdo_size;
}

bool igh_register_gateway(EcMaster* master, uint16_t slave, bool changing, int* output,
                          int* input) {
    if (!register_sync(master, slave, true, changing, output) ||
        !register_sync(master, slave, false, changing, input)) {
        fprintf(stderr, "IgH slave %u PDO assignment, entry or domain length mismatch.\n", slave);
        return false;
    }
    return true;
}

bool igh_gateways_ready(EcMaster* master, bool link_ready) {
    if (!link_ready) {
        master->checks_started = false;
        master->checks_done = 0;
        return false;
    }
    if (!master->check_count || master->checks_done == master->check_count) {
        return true;
    }
    if (!master->checks_started) {
        // 上一轮断线前发出的请求可能还在途，不能沿用它的读数。
        for (size_t i = 0; i < master->check_count; ++i) {
            if (ecrt_sdo_request_state(master->checks[i].request) == EC_REQUEST_BUSY) {
                return false;
            }
        }
        for (size_t i = 0; i < master->check_count; ++i) {
            if (ecrt_sdo_request_read(master->checks[i].request)) {
                return false;
            }
        }
        master->checks_started = true;
        return false;
    }
    while (master->checks_done < master->check_count) {
        EcGatewayCheck* check = &master->checks[master->checks_done];
        const ec_request_state_t state = ecrt_sdo_request_state(check->request);
        if (state == EC_REQUEST_BUSY) {
            return false;
        }
        const uint8_t* bytes = ecrt_sdo_request_data(check->request);
        if (state != EC_REQUEST_SUCCESS || !bytes ||
            ecrt_sdo_request_data_size(check->request) != check->size ||
            (bytes[0] | (check->size == 2 ? bytes[1] << 8 : 0)) != check->expected) {
            fprintf(stderr, "IgH slave %u PDO readback failed at %04x:%u, holding empty outputs.\n",
                    check->slave, check->index, check->sub);
            master->checks_started = false;
            master->checks_done = 0;
            return false;
        }
        ++master->checks_done;
    }
    return true;
}
