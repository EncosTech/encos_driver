// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <stdio.h>
#include <string.h>

#include "../src/igh_gateway.h"

#define CHECK(expr)                                       \
    do {                                                  \
        if (!(expr)) {                                    \
            fprintf(stderr, "%d: %s\n", __LINE__, #expr); \
            return 1;                                     \
        }                                                 \
    } while (0)

struct ec_sdo_request {
    uint16_t value;
    size_t size;
    uint8_t bytes[2];
    ec_request_state_t state;
};

typedef struct {
    uint16_t indices[8];
    unsigned count, fields, bytes;
} Registered;

static EcMaster master;
static ec_slave_info_t info;
static ec_sdo_request_t requests[34];
static Registered registered[2];
static unsigned request_count, reads, writes, bad_sync;
static bool bad_cache;

static void reset(void) {
    memset(&master, 0, sizeof(master));
    master.layout.slave_count = 1;
    info = (ec_slave_info_t){
        .vendor_id = 0xFFEA, .product_code = 2, .sync_count = 4, .al_state = EC_AL_STATE_PREOP};
    memset(registered, 0, sizeof(registered));
    request_count = reads = writes = bad_sync = 0;
    bad_cache = false;
}

int __wrap_ecrt_master_get_slave(ec_master_t* m, uint16_t pos, ec_slave_info_t* result) {
    (void) m;
    *result = info;
    return pos == 0 ? 0 : -1;
}

int __wrap_ecrt_master_get_sync_manager(ec_master_t* m, uint16_t pos, uint8_t sm,
                                        ec_sync_info_t* sync) {
    (void) m;
    *sync = (ec_sync_info_t){.n_pdos = 4, .dir = sm == 2 ? EC_DIR_OUTPUT : EC_DIR_INPUT};
    return pos == 0 && (sm == 2 || sm == 3) ? 0 : -1;
}

int __wrap_ecrt_master_get_pdo(ec_master_t* m, uint16_t pos, uint8_t sm, uint16_t pdo,
                               ec_pdo_info_t* result) {
    (void) m;
    *result = (ec_pdo_info_t){.index = (sm == 2 ? 0x1600 : 0x1A00) + pdo,
                              .n_entries = pdo == 3 ? 115 : 255};
    return pos == 0 && pdo < 4 ? 0 : -1;
}

static ec_pdo_entry_info_t block_entry(bool tx, unsigned field) {
    return (ec_pdo_entry_info_t){.index = (tx ? 0x6000 : 0x7010) + field / 110,
                                 .subindex = field % 110 + 1,
                                 .bit_length = field % 11 ? 8 : 32};
}

int __wrap_ecrt_master_get_pdo_entry(ec_master_t* m, uint16_t pos, uint8_t sm, uint16_t pdo,
                                     uint16_t field, ec_pdo_entry_info_t* entry) {
    (void) m;
    *entry = block_entry(sm == 3, 255U * pdo + field);
    if (bad_cache && pdo == 1 && field == 0) {
        entry->subindex = 1;
    }
    return pos == 0 ? 0 : -1;
}

// 模拟四块默认映射和预填的逐路映射对象。发现阶段不得写入从站。
int __wrap_ecrt_master_sdo_upload(ec_master_t* m, uint16_t pos, uint16_t idx, uint8_t sub,
                                  uint8_t* data, size_t capacity, size_t* size,
                                  uint32_t* abort_code) {
    (void) m;
    (void) abort_code;
    if (capacity != 4 || pos) {
        return -1;
    }
    *size = sub == 0 ? 1 : idx >= 0x1C12 ? 2 : 4;
    if (idx == 0x1C12 || idx == 0x1C13) {
        EC_WRITE_U16(data, sub ? (idx == 0x1C12 ? 0x1600 : 0x1A00) + sub - 1 : 4);
    } else {
        const unsigned pdo = idx - (idx >= 0x1A00 ? 0x1A00U : 0x1600U);
        if (!sub) {
            data[0] = pdo >= 16 ? 220 : pdo == 3 ? 115 : 255;
        } else {
            const ec_pdo_entry_info_t entry = block_entry(idx >= 0x1A00, pdo * 255 + sub - 1);
            data[0] = entry.bit_length;
            data[1] = entry.subindex;
            EC_WRITE_U16(data + 2, entry.index);
        }
    }
    return 0;
}

int __wrap_ecrt_master_sdo_download(ec_master_t* m, uint16_t pos, uint16_t idx, uint8_t sub,
                                    const uint8_t* data, size_t size, uint32_t* abort_code) {
    (void) m;
    (void) pos;
    (void) idx;
    (void) sub;
    (void) data;
    (void) size;
    (void) abort_code;
    ++writes;
    return -1;
}

int __wrap_ecrt_slave_config_sync_manager(ec_slave_config_t* sc, uint8_t sm, ec_direction_t dir,
                                          ec_watchdog_mode_t mode) {
    (void) sc;
    return sm == 2 ? !(dir == EC_DIR_OUTPUT && mode == EC_WD_ENABLE)
                   : !(sm == 3 && dir == EC_DIR_INPUT && mode == EC_WD_DISABLE);
}

int __wrap_ecrt_slave_config_pdo_assign_clear(ec_slave_config_t* sc, uint8_t sm) {
    (void) sc;
    registered[sm - 2] = (Registered){0};
    return 0;
}

int __wrap_ecrt_slave_config_pdo_assign_add(ec_slave_config_t* sc, uint8_t sm, uint16_t idx) {
    (void) sc;
    Registered* reg = &registered[sm - 2];
    if (reg->count == 8) {
        return -1;
    }
    reg->indices[reg->count++] = idx;
    return 0;
}

int __wrap_ecrt_slave_config_pdo_mapping_clear(ec_slave_config_t* sc, uint16_t idx) {
    (void) sc;
    registered[idx >= 0x1A00].fields = 0;
    return 0;
}

int __wrap_ecrt_slave_config_pdo_mapping_add(ec_slave_config_t* sc, uint16_t idx, uint16_t object,
                                             uint8_t sub, uint8_t bits) {
    (void) sc;
    const bool tx = idx >= 0x1A00;
    Registered* reg = &registered[tx];
    const unsigned pdo = idx - (tx ? 0x1A00U : 0x1600U);
    const ec_pdo_entry_info_t expected =
        pdo < 4 ? block_entry(tx, pdo * 255 + reg->fields)
                : (ec_pdo_entry_info_t){.index = (tx ? 0x6000 : 0x7010) + pdo - 16,
                                        .subindex = reg->fields + 1,
                                        .bit_length = reg->fields % 11 ? 8 : 32};
    if (!reg->count || idx != reg->indices[reg->count - 1] || object != expected.index ||
        sub != expected.subindex || bits != expected.bit_length) {
        return -1;
    }
    ++reg->fields;
    reg->bytes += bits / 8;
    return 0;
}

int __wrap_ecrt_slave_config_reg_pdo_entry_pos(ec_slave_config_t* sc, uint8_t sm, unsigned pdo,
                                               unsigned field, ec_domain_t* domain, unsigned* bit) {
    (void) sc;
    (void) domain;
    const int base = sm == 2 ? 17 : 2048;
    const Registered* reg = &registered[sm - 2];
    if (!pdo && !field && !bit) {
        return base;
    }
    if (pdo + 1 != (reg->count ? reg->count : 4) || field + 1 != (reg->count ? reg->fields : 115)) {
        return -1;
    }
    return base + (reg->count ? (int) reg->bytes : 1120) - 1 - (sm == bad_sync);
}

ec_sdo_request_t* __wrap_ecrt_slave_config_create_sdo_request(ec_slave_config_t* sc, uint16_t idx,
                                                              uint8_t sub, size_t size) {
    (void) sc;
    if (request_count == 34 || size != (sub ? 2U : 1U)) {
        return NULL;
    }
    const bool tx = idx == 0x1C13 || (idx >= 0x1A00 && idx < 0x1C12);
    const Registered* reg = &registered[tx];
    const unsigned base = tx ? 0x1A00 : 0x1600;
    uint16_t value;
    if (idx >= 0x1C12) {
        if (sub > 8) {
            return NULL;
        }
        value = sub ? (reg->count ? reg->indices[sub - 1] : base + sub - 1)
                    : (reg->count ? reg->count : 4);
    } else if (idx >= base + 16 && idx < base + 24) {
        value = master.layout.slaves[0].slots[idx - base - 16] * 11;
    } else {
        value = idx == base + 3 ? 115 : 255;
    }
    ec_sdo_request_t* req = &requests[request_count++];
    *req = (ec_sdo_request_t){.value = value, .size = size};
    return req;
}

int __wrap_ecrt_sdo_request_timeout(ec_sdo_request_t* req, uint32_t ms) {
    (void) req;
    return ms > 0 ? 0 : -1;
}

int __wrap_ecrt_sdo_request_read(ec_sdo_request_t* req) {
    ++reads;
    req->state = EC_REQUEST_SUCCESS;
    req->bytes[0] = (uint8_t) req->value;
    req->bytes[1] = (uint8_t) (req->value >> 8);
    return 0;
}

ec_request_state_t __wrap_ecrt_sdo_request_state(ec_sdo_request_t* req) {
    return req->state;
}

uint8_t* __wrap_ecrt_sdo_request_data(const ec_sdo_request_t* req) {
    return (uint8_t*) req->bytes;
}

size_t __wrap_ecrt_sdo_request_data_size(const ec_sdo_request_t* req) {
    return req->size;
}

static int limits(void) {
    reset();
    EcGatewayPlan plan;
    EcAdapterConfig configs[8];
    for (unsigned i = 0; i < 8; ++i) {
        configs[i] = (EcAdapterConfig){.bus_id = i, .slots = i < 3 ? 14 : 13};
    }
    info.sync_count = 3;
    CHECK(!igh_discover_gateway(&master, 0, &info, configs, 8, &plan));
    info.sync_count = 4;
    CHECK(!igh_discover_gateway(&master, 0, &info, configs, 8, &plan));
    CHECK(master.layout.slaves[0].pdo_size == 1498);
    configs[2].slots = 13;
    CHECK(igh_discover_gateway(&master, 0, &info, configs, 8, &plan));
    CHECK(plan.pending && master.layout.slaves[0].pdo_size == 1484);
    int out, in;
    CHECK(igh_register_gateway(&master, 0, true, &out, &in));
    CHECK(request_count == 34 && registered[0].bytes == 1484 && registered[1].bytes == 1484);
    info.al_state = EC_AL_STATE_SAFEOP;
    CHECK(!igh_apply_gateways(&master, &plan));
    info.al_state = EC_AL_STATE_PREOP;
    info.product_code = 3;
    CHECK(!igh_apply_gateways(&master, &plan) && !writes);
    return 0;
}

static int blocks(void) {
    for (unsigned fault = 0; fault < 4; ++fault) {
        reset();
        bad_sync = fault;
        EcGatewayPlan plan;
        int out, in;
        CHECK(igh_discover_gateway(&master, 0, &info, NULL, 0, &plan));
        CHECK(!plan.pending && plan.original.uses_blocks);
        bad_cache = fault == 1;
        CHECK(igh_register_gateway(&master, 0, false, &out, &in) == !fault);
        CHECK(!registered[0].count && !registered[1].count && !writes);
        if (!fault) {
            CHECK(out == 17 && in == 2048 && request_count == 18);
            CHECK(!igh_gateways_ready(&master, true) && igh_gateways_ready(&master, true));
        }
    }
    // 从逐路映射切回默认布局时，必须完整注册四块，而非复用旧缓存。
    reset();
    EcGatewayPlan plan;
    int out, in;
    CHECK(igh_discover_gateway(&master, 0, &info, NULL, 0, &plan));
    CHECK(igh_register_gateway(&master, 0, true, &out, &in));
    CHECK(registered[0].count == 4 && registered[1].count == 4);
    CHECK(registered[0].bytes == 1120 && registered[1].bytes == 1120 && !writes);
    CHECK(!igh_gateways_ready(&master, true) && igh_gateways_ready(&master, true));
    return 0;
}

static int sparse(void) {
    reset();
    const uint8_t slots[] = {0, 1, 20, 0, 3, 15, 19, 0};
    EcAdapterConfig configs[8];
    for (unsigned i = 0; i < 8; ++i) {
        configs[i] = (EcAdapterConfig){.bus_id = i, .has_slots = true, .slots = slots[i]};
    }
    EcGatewayPlan plan;
    int out, in;
    CHECK(igh_discover_gateway(&master, 0, &info, configs, 8, &plan));
    CHECK(igh_register_gateway(&master, 0, true, &out, &in));
    CHECK(out == 17 && in == 2048 && request_count == 22);
    const uint16_t rx[] = {0x1611, 0x1612, 0x1614, 0x1615, 0x1616};
    const uint16_t tx[] = {0x1A11, 0x1A12, 0x1A14, 0x1A15, 0x1A16};
    CHECK(!memcmp(registered[0].indices, rx, sizeof(rx)) && registered[0].bytes == 812);
    CHECK(!memcmp(registered[1].indices, tx, sizeof(tx)) && registered[1].bytes == 812);

    CHECK(!igh_gateways_ready(&master, true) && reads == 22);
    requests[1].state = EC_REQUEST_BUSY;
    CHECK(!igh_gateways_ready(&master, true) && master.checks_done == 1);
    CHECK(!igh_gateways_ready(&master, false) && !master.checks_done);
    CHECK(!igh_gateways_ready(&master, true) && reads == 22);
    requests[1].state = EC_REQUEST_SUCCESS;
    CHECK(!igh_gateways_ready(&master, true) && reads == 44);
    // 分配表指向了其他通道、条目数改变或请求失败时，必须拒绝业务并重新读取。
    requests[0].bytes[0] ^= 1;
    CHECK(!igh_gateways_ready(&master, true) && !master.checks_started);
    CHECK(!igh_gateways_ready(&master, true));
    requests[1].bytes[0] = 22;
    CHECK(!igh_gateways_ready(&master, true) && !master.checks_started);
    CHECK(!igh_gateways_ready(&master, true));
    requests[11].size = 1;
    CHECK(!igh_gateways_ready(&master, true) && !master.checks_started);
    requests[11].size = 2;
    CHECK(!igh_gateways_ready(&master, true));
    requests[21].state = EC_REQUEST_ERROR;
    CHECK(!igh_gateways_ready(&master, true) && !master.checks_started);
    CHECK(!igh_gateways_ready(&master, true));
    CHECK(igh_gateways_ready(&master, true) && master.checks_done == request_count);
    CHECK(!igh_gateways_ready(&master, false));
    CHECK(!igh_gateways_ready(&master, true) && igh_gateways_ready(&master, true));
    return 0;
}

int main(void) {
    CHECK(limits() == 0);
    CHECK(blocks() == 0);
    CHECK(sparse() == 0);
    return 0;
}
