// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "gateway_pdo.h"

#include <stdio.h>
#include <string.h>

#include "can_fd_pdo.h"

enum {
    CHANNELS = 8,
    MAX_SLOTS = 20,
    DEFAULT_SLOTS = 10,
    SLOT_ENTRIES = 11,
    BLOCK_ENTRIES = 255,
    CHANNEL_ENTRIES = MAX_SLOTS * SLOT_ENTRIES,
};

typedef struct {
    uint16_t assignment;
    uint16_t block;
    uint16_t channel;
    uint16_t data;
} Direction;

static const Direction directions[] = {
    {0x1C12, 0x1600, 0x1610, 0x7010},
    {0x1C13, 0x1A00, 0x1A10, 0x6000},
};

typedef struct {
    uint16_t indices[CHANNELS];
    uint8_t count;
    bool blocks;
} Assignment;

bool ec_is_gateway(uint32_t vendor, uint32_t product) {
    return vendor == 0x0000FFEA && product == 0x00000002;
}

static bool mapping_error(uint16_t slave, uint16_t index, unsigned sub) {
    fprintf(stderr, "8CAN slave %u: invalid or inaccessible PDO mapping 0x%04X:%u.\n", slave, index,
            sub);
    return false;
}

static bool read_assignment(const EcGatewaySdo* sdo, uint16_t slave, const Direction* dir,
                            Assignment* assignment) {
    uint32_t value;
    if (!sdo->read(sdo->context, slave, dir->assignment, 0, 1, &value) || value > CHANNELS) {
        return mapping_error(slave, dir->assignment, 0);
    }
    assignment->count = (uint8_t) value;
    assignment->blocks = false;
    for (unsigned i = 0; i < assignment->count; ++i) {
        if (!sdo->read(sdo->context, slave, dir->assignment, i + 1, 2, &value)) {
            return mapping_error(slave, dir->assignment, i + 1);
        }
        if (i == 0 && value == dir->block) {
            if (assignment->count != 3 && assignment->count != 4) {
                return mapping_error(slave, dir->assignment, 0);
            }
            assignment->blocks = true;
        }
        if (assignment->blocks
                ? value != dir->block + i
                : value < dir->channel || value >= (unsigned) dir->channel + CHANNELS ||
                      (i > 0 && value <= assignment->indices[i - 1])) {
            return mapping_error(slave, dir->assignment, i + 1);
        }
        assignment->indices[i] = (uint16_t) value;
    }
    return true;
}

static void build_layout(EcSlavePdoLayout* layout, const uint8_t slots[CHANNELS], bool blocks) {
    *layout = (EcSlavePdoLayout){.format = EC_SLAVE_FORMAT_CAN_FD_8_BUS,
                                 .bus_count = CHANNELS,
                                 .slots_per_bus = slots[0],
                                 .gateway = true,
                                 .uses_blocks = blocks};
    for (size_t bus = 0; bus < CHANNELS; ++bus) {
        layout->slots[bus] = slots[bus];
        layout->offsets[bus] = layout->pdo_size;
        layout->pdo_size += slots[bus] * EC_CAN_SLOT_SIZE;
        if (slots[bus] != slots[0]) {
            layout->slots_per_bus = 0;
        }
    }
}

static bool read_direction(const EcGatewaySdo* sdo, uint16_t slave, const Direction* dir,
                           const Assignment* assignment, bool check_entries,
                           uint8_t slots[CHANNELS]) {
    const unsigned fixed_slots = assignment->count == 3 ? 8 : DEFAULT_SLOTS;
    const unsigned fields = fixed_slots * SLOT_ENTRIES;
    if (assignment->blocks) {
        memset(slots, fixed_slots, CHANNELS);
    }
    for (unsigned i = 0; i < assignment->count; ++i) {
        const uint16_t index = assignment->indices[i];
        uint32_t count;
        if (!sdo->read(sdo->context, slave, index, 0, 1, &count) || count == 0) {
            return mapping_error(slave, index, 0);
        }
        if (assignment->blocks) {
            const unsigned remaining = CHANNELS * fields - i * BLOCK_ENTRIES;
            if (count != (remaining < BLOCK_ENTRIES ? remaining : BLOCK_ENTRIES)) {
                return mapping_error(slave, index, 0);
            }
        } else {
            if (count > CHANNEL_ENTRIES || count % SLOT_ENTRIES != 0) {
                return mapping_error(slave, index, 0);
            }
            slots[index - dir->channel] = (uint8_t) (count / SLOT_ENTRIES);
        }
        // 固定映射按 255 项切块，同一槽的字段可能跨块，数据对象子索引只在换通道时重置。
        for (unsigned sub = 1; check_entries && sub <= count; ++sub) {
            const unsigned offset = i * BLOCK_ENTRIES + sub - 1;
            const unsigned bus =
                assignment->blocks ? offset / fields : (unsigned) (index - dir->channel);
            const unsigned field = assignment->blocks ? offset % fields : sub - 1;
            const unsigned bits = field % SLOT_ENTRIES == 0 ? 32 : 8;
            const uint32_t expected = ((dir->data + bus) << 16) | ((field + 1) << 8) | bits;
            uint32_t entry;
            if (!sdo->read(sdo->context, slave, index, (uint8_t) sub, 4, &entry) ||
                entry != expected) {
                return mapping_error(slave, index, sub);
            }
        }
    }
    return true;
}

static bool read_layout(const EcGatewaySdo* sdo, uint16_t slave, bool check_entries,
                        EcSlavePdoLayout* layout) {
    Assignment assignments[2];
    uint8_t slots[2][CHANNELS] = {0};
    for (size_t d = 0; d < 2; ++d) {
        if (!read_assignment(sdo, slave, &directions[d], &assignments[d])) {
            return false;
        }
    }
    for (size_t d = 0; d < 2; ++d) {
        if (!read_direction(sdo, slave, &directions[d], &assignments[d], check_entries, slots[d])) {
            return false;
        }
    }
    if (assignments[0].blocks != assignments[1].blocks ||
        memcmp(slots[0], slots[1], CHANNELS) != 0) {
        fprintf(stderr, "8CAN slave %u: RxPDO and TxPDO layouts differ.\n", slave);
        return false;
    }
    build_layout(layout, slots[0], assignments[0].blocks);
    return true;
}

static bool matches(const EcGatewaySdo* sdo, uint16_t slave, const EcSlavePdoLayout* layout,
                    bool check_entries) {
    EcSlavePdoLayout actual;
    if (!read_layout(sdo, slave, check_entries, &actual)) {
        return false;
    }
    if (layout->uses_blocks != actual.uses_blocks || layout->pdo_size != actual.pdo_size ||
        memcmp(layout->slots, actual.slots, CHANNELS) != 0) {
        fprintf(stderr, "8CAN slave %u: PDO readback differs from the target.\n", slave);
        return false;
    }
    return true;
}

bool ec_gateway_verify(const EcGatewaySdo* sdo, uint16_t slave, const EcSlavePdoLayout* layout) {
    return sdo && sdo->read && layout && layout->gateway && layout->pdo_size != 0 &&
           matches(sdo, slave, layout, false);
}

static bool plan_counts(const EcGatewaySdo* sdo, uint16_t slave, EcGatewayPlan* plan) {
    static const uint8_t defaults[] = {255, 255, 255, 115};
    for (size_t d = 0; d < 2; ++d) {
        const Direction* dir = &directions[d];
        const unsigned count = CHANNELS + (plan->target.uses_blocks ? 4 : 0);
        for (unsigned i = 0; i < count; ++i) {
            const bool block = i >= CHANNELS;
            const uint16_t index = block ? dir->block + i - CHANNELS : dir->channel + i;
            const uint8_t target = block ? defaults[i - CHANNELS]
                                   : plan->target.uses_blocks
                                       ? CHANNEL_ENTRIES
                                       : plan->target.slots[i] * SLOT_ENTRIES;
            uint32_t before;
            if (!sdo->read(sdo->context, slave, index, 0, 1, &before) ||
                (block ? before != 0 && before != target
                       : before > CHANNEL_ENTRIES || before % SLOT_ENTRIES != 0)) {
                return mapping_error(slave, index, 0);
            }
            if (before != target) {
                plan->changes[plan->change_count++] =
                    (EcMappingChange){index, (uint8_t) before, target};
            }
        }
    }
    return true;
}

bool ec_gateway_discover(const EcGatewaySdo* sdo, uint16_t slave, const EcAdapterConfig* configs,
                         size_t count, EcSlavePdoLayout* layout, EcGatewayPlan* plan) {
    if (!sdo || !sdo->read || !layout || !plan || (count && !configs)) {
        return false;
    }
    *plan = (EcGatewayPlan){0};
    if (!read_layout(sdo, slave, true, &plan->original)) {
        return false;
    }
    const bool fixed_eight = plan->original.uses_blocks && plan->original.slots[0] == 8;
    uint8_t slots[CHANNELS];
    memset(slots, fixed_eight ? 8 : DEFAULT_SLOTS, CHANNELS);
    for (size_t i = 0; i < count; ++i) {
        const EcAdapterConfig* cfg = &configs[i];
        if (cfg->slave_id == slave && (cfg->has_slots || cfg->slots != 0)) {
            if (cfg->bus_id >= CHANNELS || cfg->slots < 0 || cfg->slots > MAX_SLOTS) {
                return false;
            }
            slots[cfg->bus_id] = (uint8_t) cfg->slots;
        }
    }

    if (memcmp(plan->original.slots, slots, CHANNELS) == 0 && plan->original.pdo_size != 0) {
        plan->target = plan->original;
    } else {
        bool defaults = true;
        for (size_t i = 0; i < CHANNELS; ++i) {
            defaults = defaults && slots[i] == DEFAULT_SLOTS;
        }
        build_layout(&plan->target, slots, defaults);
        if (!plan->target.pdo_size || fixed_eight || !sdo->write ||
            !plan_counts(sdo, slave, plan)) {
            fprintf(stderr, "8CAN slave %u: unsupported PDO slot configuration.\n", slave);
            return false;
        }
        plan->pending = true;
    }
    *layout = plan->target;
    return true;
}

static bool set_count(const EcGatewaySdo* sdo, uint16_t slave, uint8_t count) {
    for (size_t d = 0; d < 2; ++d) {
        const uint16_t index = directions[d].assignment;
        if (!sdo->write(sdo->context, slave, index, 0, 1, count)) {
            return mapping_error(slave, index, 0);
        }
    }
    return true;
}

static bool program(const EcGatewaySdo* sdo, uint16_t slave, const EcGatewayPlan* plan,
                    bool restore) {
    const EcSlavePdoLayout* layout = restore ? &plan->original : &plan->target;
    if (!set_count(sdo, slave, 0)) {
        return false;
    }
    for (size_t i = 0; i < plan->change_count; ++i) {
        const EcMappingChange* change = &plan->changes[i];
        const uint8_t value = restore ? change->before : change->after;
        const uint16_t index = change->index;
        uint32_t actual;
        if (!sdo->write(sdo->context, slave, index, 0, 1, 0) ||
            (value && !sdo->write(sdo->context, slave, index, 0, 1, value)) ||
            !sdo->read(sdo->context, slave, index, 0, 1, &actual) || actual != value) {
            return mapping_error(slave, index, 0);
        }
    }
    uint8_t count = 0;
    const unsigned limit = layout->uses_blocks ? 4 : CHANNELS;
    for (unsigned i = 0; i < limit; ++i) {
        if (!layout->uses_blocks && !layout->slots[i]) {
            continue;
        }
        ++count;
        for (size_t d = 0; d < 2; ++d) {
            const Direction* dir = &directions[d];
            const uint16_t base = layout->uses_blocks ? dir->block : dir->channel;
            if (!sdo->write(sdo->context, slave, dir->assignment, count, 2, base + i)) {
                return mapping_error(slave, dir->assignment, count);
            }
        }
    }
    return (!count || set_count(sdo, slave, count)) && matches(sdo, slave, layout, true);
}

bool ec_gateway_apply(const EcGatewaySdo* sdo, EcGatewayPlan* plans, size_t count) {
    if (!sdo || !sdo->read || (count && !plans) || count > UINT16_MAX) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        if (plans[i].pending && (!sdo->write || !program(sdo, (uint16_t) i, &plans[i], false))) {
            fprintf(stderr, "8CAN slave %zu: failed to apply PDO configuration.\n", i);
            for (size_t j = i + 1; j > 0; --j) {
                const uint16_t slave = (uint16_t) (j - 1);
                if (plans[slave].pending && sdo->write &&
                    !program(sdo, slave, &plans[slave], true)) {
                    fprintf(stderr, "8CAN slave %u: PDO rollback failed.\n", slave);
                }
            }
            return false;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        plans[i].pending = false;
    }
    return true;
}
