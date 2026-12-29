// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <stdio.h>
#include <string.h>

#include "../src/gateway_pdo.h"

#define CHECK(expr)                                       \
    do {                                                  \
        if (!(expr)) {                                    \
            fprintf(stderr, "%d: %s\n", __LINE__, #expr); \
            return 1;                                     \
        }                                                 \
    } while (0)

typedef struct {
    uint32_t assignment[9];
    uint32_t blocks[4][256];
    uint32_t channels[8][221];
} Dictionary;

typedef struct {
    Dictionary directions[2];
    bool fixed;
    unsigned channel_reads;
    unsigned fields_read;
    unsigned writes;
    unsigned fail_write;
    uint16_t fail_index;
    uint8_t fail_sub;
} Gateway;

static void init(Gateway* g, unsigned slots, bool fixed) {
    *g = (Gateway){.fixed = fixed};
    for (unsigned d = 0; d < 2; ++d) {
        Dictionary* dir = &g->directions[d];
        uint32_t* block = NULL;
        for (unsigned bus = 0; bus < 8; ++bus) {
            uint32_t* channel = dir->channels[bus];
            const unsigned data = (d == 0 ? 0x7010 : 0x6000) + bus;
            for (unsigned slot = 0; slot < 20; ++slot) {
                for (unsigned field = 0; field < 11; ++field) {
                    const unsigned sub = ++channel[0];
                    channel[sub] = (data << 16) | (sub << 8) | (field == 0 ? 32 : 8);
                    if (slot < slots) {
                        if (block == NULL || block[0] == 255) {
                            const unsigned pdo = dir->assignment[0]++;
                            dir->assignment[pdo + 1] = (d == 0 ? 0x1600 : 0x1A00) + pdo;
                            block = dir->blocks[pdo];
                        }
                        block[++block[0]] = channel[sub];
                    }
                }
            }
        }
    }
}

static uint32_t* object(Gateway* g, uint16_t index) {
    if (index == 0x1C12 || index == 0x1C13) {
        return g->directions[index - 0x1C12].assignment;
    }
    const bool tx = index >= 0x1A00;
    Dictionary* dir = &g->directions[tx];
    const unsigned offset = index - (tx ? 0x1A00U : 0x1600U);
    if (offset < 4) {
        return dir->blocks[offset];
    }
    if (offset >= 16 && offset < 24) {
        ++g->channel_reads;
        return g->fixed ? NULL : dir->channels[offset - 16];
    }
    return NULL;
}

static bool upload(void* context, uint16_t slave, uint16_t index, uint8_t sub, uint8_t size,
                   uint32_t* value) {
    Gateway* g = &((Gateway*) context)[slave];
    uint32_t* obj = object(g, index);
    if (!obj || sub > obj[0] ||
        size != (sub == 0          ? 1
                 : index >= 0x1C12 ? 2
                                   : 4) ||
        (g->fail_index == index && g->fail_sub == sub)) {
        return false;
    }
    if (size == 4) {
        ++g->fields_read;
    }
    *value = obj[sub];
    return true;
}

static bool download(void* context, uint16_t slave, uint16_t index, uint8_t sub, uint8_t size,
                     uint32_t value) {
    Gateway* g = &((Gateway*) context)[slave];
    uint32_t* obj = object(g, index);
    if (!obj || g->fixed || sub > 8 || size != (sub == 0 ? 1 : 2) ||
        ((sub || value) && obj[0] != 0) ||
        (index < 0x1C12 &&
         (sub || g->directions[0].assignment[0] || g->directions[1].assignment[0]))) {
        return false;
    }
    obj[sub] = value;
    return ++g->writes != g->fail_write;
}

static void configure(EcAdapterConfig configs[8], const uint8_t slots[8]) {
    for (unsigned bus = 0; bus < 8; ++bus) {
        configs[bus] = (EcAdapterConfig){.bus_id = bus, .has_slots = true, .slots = slots[bus]};
    }
}

static int fixed_layouts(void) {
    Gateway g;
    const EcGatewaySdo sdo = {&g, upload, download};
    EcGatewayPlan plan;
    EcSlavePdoLayout layout;
    for (int slots = 8; slots <= 10; slots += 2) {
        init(&g, slots, true);
        CHECK(ec_gateway_discover(&sdo, 0, NULL, 0, &layout, &plan));
        CHECK(layout.uses_blocks && layout.slots_per_bus == (size_t) slots);
        CHECK(layout.pdo_size == (size_t) slots * 8 * 14 && !plan.pending);
        CHECK(g.fields_read == (unsigned) slots * 8 * 11 * 2);
        EcAdapterConfig config = {.bus_id = 3, .slots = slots};
        CHECK(ec_gateway_discover(&sdo, 0, &config, 1, &layout, &plan));
        CHECK(ec_gateway_apply(&sdo, &plan, 1) && !g.writes && !g.channel_reads);
        config.slots = 6;
        CHECK(!ec_gateway_discover(&sdo, 0, &config, 1, &layout, &plan));
        CHECK(!g.writes);
        g.directions[0].blocks[1][1] = g.directions[0].blocks[0][255];
        CHECK(!ec_gateway_discover(&sdo, 0, NULL, 0, &layout, &plan));
    }
    return 0;
}

static int dynamic_layouts(void) {
    Gateway g;
    init(&g, 10, false);
    const EcGatewaySdo sdo = {&g, upload, download};
    EcGatewayPlan plan;
    EcSlavePdoLayout layout;
    EcAdapterConfig configs[8];
    CHECK(ec_gateway_discover(&sdo, 0, NULL, 0, &layout, &plan));
    CHECK(!g.channel_reads && layout.uses_blocks && layout.pdo_size == 1120);
    configure(configs, (uint8_t[]){20, 0, 20, 0, 20, 0, 20, 0});
    CHECK(ec_gateway_discover(&sdo, 0, configs, 8, &layout, &plan));
    CHECK(plan.pending && !g.writes && layout.pdo_size == plan.original.pdo_size);
    CHECK(!layout.uses_blocks && layout.gateway && layout.slots[1] == 0 &&
          layout.offsets[2] == 280);
    CHECK(!ec_gateway_verify(&sdo, 0, &layout));
    CHECK(ec_gateway_apply(&sdo, &plan, 1) && !plan.pending);
    CHECK(!ec_gateway_verify(&sdo, 0, &plan.original));
    const unsigned fields = g.fields_read;
    CHECK(ec_gateway_verify(&sdo, 0, &layout) && g.fields_read == fields);
    CHECK(g.directions[0].assignment[2] == 0x1612 && g.directions[1].assignment[4] == 0x1A16);
    const unsigned writes = g.writes;
    CHECK(ec_gateway_discover(&sdo, 0, configs, 8, &layout, &plan));
    CHECK(ec_gateway_apply(&sdo, &plan, 1) && g.writes == writes);

    const uint8_t sparse[] = {0, 1, 20, 0, 3, 15, 19, 0};
    const size_t offsets[] = {0, 0, 14, 294, 294, 336, 546, 812};
    configure(configs, sparse);
    CHECK(ec_gateway_discover(&sdo, 0, configs, 8, &layout, &plan));
    CHECK(ec_gateway_apply(&sdo, &plan, 1) && ec_gateway_verify(&sdo, 0, &layout));
    CHECK(layout.pdo_size == 812 && layout.slots_per_bus == 0 && layout.bus_count == 8);
    CHECK(!memcmp(layout.offsets, offsets, sizeof(offsets)));
    CHECK(!memcmp(layout.slots, sparse, sizeof(sparse)));
    CHECK(g.directions[0].assignment[1] == 0x1611 && g.directions[0].assignment[0] == 5);
    CHECK(ec_gateway_discover(&sdo, 0, NULL, 0, &layout, &plan) && plan.pending);
    CHECK(layout.uses_blocks && layout.pdo_size == 1120 && ec_gateway_apply(&sdo, &plan, 1));
    CHECK(g.directions[0].channels[0][0] == 220 && g.directions[1].channels[7][0] == 220);

    configure(configs, (uint8_t[8]){0});
    CHECK(!ec_gateway_discover(&sdo, 0, configs, 8, &layout, &plan));
    configs[7].slots = 1;
    CHECK(ec_gateway_discover(&sdo, 0, configs, 8, &layout, &plan) && layout.pdo_size == 14);
    CHECK(ec_gateway_apply(&sdo, &plan, 1));
    CHECK(g.directions[0].assignment[1] == 0x1617 && layout.offsets[7] == 0);
    for (unsigned size = 1; size <= 20; ++size) {
        for (unsigned i = 0; i < 8; ++i) {
            configs[i].slots = size;
        }
        CHECK(ec_gateway_discover(&sdo, 0, configs, 8, &layout, &plan));
        CHECK(layout.pdo_size == size * 112 && layout.slots_per_bus == size);
        CHECK(ec_gateway_apply(&sdo, &plan, 1) && ec_gateway_verify(&sdo, 0, &layout));
    }
    configs[0].slots = 21;
    CHECK(!ec_gateway_discover(&sdo, 0, configs, 8, &layout, &plan));
    configs[0].slots = -1;
    CHECK(!ec_gateway_discover(&sdo, 0, configs, 8, &layout, &plan));
    return 0;
}

static int invalid_mappings(void) {
    Gateway g;
    init(&g, 10, false);
    const EcGatewaySdo sdo = {&g, upload, download};
    EcGatewayPlan plan;
    EcSlavePdoLayout layout;
    const EcAdapterConfig configs[] = {{.bus_id = 0, .slots = 6}, {.bus_id = 1, .has_slots = true}};
    CHECK(ec_gateway_discover(&sdo, 0, configs, 2, &layout, &plan));
    CHECK(layout.slots[0] == 6 && !layout.slots[1] && layout.slots[2] == 10);
    CHECK(ec_gateway_apply(&sdo, &plan, 1));
    const unsigned writes = g.writes;
    Dictionary* tx = &g.directions[1];
    const uint16_t bad_indices[] = {0x1A00, 0x1A10, 0x1A13, 0x1A18};
    for (unsigned i = 0; i < sizeof(bad_indices) / sizeof(bad_indices[0]); ++i) {
        tx->assignment[2] = bad_indices[i];
        CHECK(!ec_gateway_discover(&sdo, 0, NULL, 0, &layout, &plan));
    }
    tx->assignment[2] = 0x1A12;
    tx->channels[2][0] = 109;
    CHECK(!ec_gateway_discover(&sdo, 0, NULL, 0, &layout, &plan));
    tx->channels[2][0] = 99;
    tx->channels[3][0] = 121;
    CHECK(!ec_gateway_discover(&sdo, 0, NULL, 0, &layout, &plan));
    tx->channels[2][0] = tx->channels[3][0] = 110;
    tx->channels[2][110] = tx->channels[3][110];
    CHECK(!ec_gateway_discover(&sdo, 0, NULL, 0, &layout, &plan));
    tx->channels[2][110] = 0x60026E20;
    CHECK(!ec_gateway_discover(&sdo, 0, NULL, 0, &layout, &plan));
    CHECK(g.writes == writes);
    return 0;
}

static int rollback(void) {
    Gateway gateways[3];
    const EcGatewaySdo sdo = {gateways, upload, download};
    EcGatewayPlan plans[3] = {0};
    EcSlavePdoLayout layout;
    const EcAdapterConfig configs[] = {{.slave_id = 0, .bus_id = 3, .slots = 8},
                                       {.slave_id = 2, .bus_id = 5, .slots = 6}};
    init(&gateways[0], 10, false);
    init(&gateways[2], 10, false);
    gateways[2].directions[0].assignment[0] = 0;
    gateways[2].directions[1].assignment[0] = 0;
    CHECK(ec_gateway_discover(&sdo, 0, configs, 2, &layout, &plans[0]));
    gateways[2].fail_index = 0x1A17;
    CHECK(!ec_gateway_discover(&sdo, 2, configs, 2, &layout, &plans[2]));
    CHECK(!gateways[0].writes && !gateways[2].writes);

    gateways[2].fail_index = 0;
    CHECK(ec_gateway_discover(&sdo, 2, configs, 2, &layout, &plans[2]));
    CHECK(!plans[2].original.pdo_size && layout.slots[5] == 6 && layout.slots[3] == 10);
    gateways[2].fail_write = 9;
    CHECK(!ec_gateway_apply(&sdo, plans, 3));
    CHECK(ec_gateway_verify(&sdo, 0, &plans[0].original));
    CHECK(!gateways[2].directions[0].assignment[0] && !gateways[2].directions[1].assignment[0]);
    CHECK(gateways[2].directions[0].channels[2][0] == 220);
    gateways[2].fail_index = 0x1A15;
    gateways[2].fail_sub = 66;
    CHECK(!ec_gateway_apply(&sdo, plans, 3));
    CHECK(ec_gateway_verify(&sdo, 0, &plans[0].original));
    CHECK(!gateways[2].directions[0].assignment[0] && !gateways[2].directions[1].assignment[0]);
    gateways[2].fail_index = 0;
    CHECK(ec_gateway_apply(&sdo, plans, 3));
    CHECK(ec_gateway_verify(&sdo, 0, &plans[0].target));
    CHECK(ec_gateway_verify(&sdo, 2, &plans[2].target));
    return 0;
}

int main(void) {
    CHECK(ec_is_gateway(0xFFEA, 2) && !ec_is_gateway(0xFFEB, 2) && !ec_is_gateway(0xFFEA, 1));
    CHECK(fixed_layouts() == 0);
    CHECK(dynamic_layouts() == 0);
    CHECK(invalid_mappings() == 0);
    CHECK(rollback() == 0);
    return 0;
}
