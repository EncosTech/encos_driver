// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "adapter_config.h"

#include <math.h>
#include <stdio.h>

static bool has_timing(const EcAdapterConfig* config) {
    return config->bitrate || config->dbitrate || config->sample_point != 0.0 ||
           config->dsample_point != 0.0;
}

static bool valid_config(const EcLayoutTable* table, const EcAdapterConfig* config) {
    if (config->slave_id >= table->slave_count || config->slave_id >= 16 || config->bus_id >= 8) {
        return false;
    }
    const EcSlavePdoLayout* layout = &table->slaves[config->slave_id];
    const bool slots = config->has_slots || config->slots != 0;
    if (slots && (!layout->gateway || config->slots < 0 || config->slots > 20 ||
                  (size_t) config->slots != ec_bus_slots(layout, config->bus_id))) {
        return false;
    }
    if (!has_timing(config)) {
        return slots;
    }
    return (!layout->gateway || ec_bus_slots(layout, config->bus_id) != 0) && config->bitrate > 0 &&
           config->dbitrate > 0 && isfinite(config->sample_point) && config->sample_point > 0.0 &&
           config->sample_point < 1.0 && isfinite(config->dsample_point) &&
           config->dsample_point > 0.0 && config->dsample_point < 1.0;
}

bool ec_validate_adapter_configs(const EcLayoutTable* table, const EcAdapterConfig* configs,
                                 size_t count) {
    if (!table || count > 16 * 8 || (count && !configs)) {
        return false;
    }
    bool seen[16][8] = {0};
    for (size_t i = 0; i < count; ++i) {
        const EcAdapterConfig* cfg = &configs[i];
        if (!valid_config(table, cfg) || seen[cfg->slave_id][cfg->bus_id]) {
            fprintf(stderr, "Invalid or duplicate CAN configuration at slave %u bus %u.\n",
                    cfg->slave_id, cfg->bus_id);
            return false;
        }
        seen[cfg->slave_id][cfg->bus_id] = true;
    }
    return true;
}

bool ec_master_configure_adapters(EcMaster* master, const EcAdapterConfig* configs, size_t count) {
    if (!master || master->initialized ||
        !ec_validate_adapter_configs(&master->layout, configs, count)) {
        return false;
    }
    for (size_t i = 0; i < count; ++i) {
        const EcAdapterConfig* cfg = &configs[i];
        if (cfg->bus_id >= master->layout.slaves[cfg->slave_id].bus_count) {
            fprintf(stderr, "Unmapped CAN target at entry %zu.\n", i);
            return false;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        const EcAdapterConfig* config = &configs[i];
        if (!has_timing(config)) {
            continue;
        }
        const uint16_t index = (uint16_t) (0x2300U + config->bus_id);
        const uint32_t values[] = {
            config->bitrate,
            config->dbitrate,
            (uint32_t) (config->sample_point * 1000.0 + 0.5),
            (uint32_t) (config->dsample_point * 1000.0 + 0.5),
            1,
        };
        for (uint8_t sub = 1; sub <= 5; ++sub) {
            const uint32_t value = values[sub - 1];
            uint8_t data[4] = {(uint8_t) value, (uint8_t) (value >> 8), (uint8_t) (value >> 16),
                               (uint8_t) (value >> 24)};
            const bool ok = ecx_SDOwrite(&master->ctx, (uint16_t) (config->slave_id + 1), index,
                                         sub, FALSE, sub == 5 ? 1 : 4, data, EC_TIMEOUTRXM) > 0;
            if (!ok) {
                fprintf(stderr, "CAN timing SDO failed: slave=%u bus=%u index=0x%04x sub=%u.\n",
                        config->slave_id, config->bus_id, index, sub);
                fprintf(stderr,
                        "Check the EC-to-CAN model and firmware version. If the version "
                        "is too old or CAN timing SDO is unsupported, remove the timing "
                        "fields but retain any slot overrides in examples/main.c.\n");
                return false;
            }
        }
    }
    return true;
}
