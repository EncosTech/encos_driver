// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "example_soem/ethercat_layer.h"

#define CHECK(expr)                                       \
    do {                                                  \
        if (!(expr)) {                                    \
            fprintf(stderr, "%d: %s\n", __LINE__, #expr); \
            exit(1);                                      \
        }                                                 \
    } while (0)

// 仅替换 SOEM 网卡层。SII/CoE 解析、配置、FMMU 映射与分段传输使用仓库中的 SOEM。
typedef struct {
    uint16_t sii[128];
    uint8_t address;
    uint8_t state;
    uint8_t reply[16];
    uint16_t assignment[2][9];
    uint8_t counts[2][8];
    ec_fmmut fmmu[3];
    unsigned writes;
    unsigned timing_writes;
} Station;

static Station stations[2];
static unsigned station_count;
static uint8_t sent[4480];
static uint8_t inputs[4480];
static bool bad_wkc;
static bool corrupt_mapping;
static unsigned al_reads;
static unsigned data_frames;
static EcMaster master;

static void boot(Station* station, uint16_t input_sm) {
    *station = (Station){.state = EC_STATE_INIT};
    station->sii[ECT_SII_MANUF] = 0xFFEA;
    station->sii[ECT_SII_ID] = 2;
    station->sii[ECT_SII_REV] = 2;
    station->sii[ECT_SII_RXMBXADR] = 0x1000;
    station->sii[ECT_SII_TXMBXADR] = 0x1080;
    station->sii[ECT_SII_RXMBXADR + 1] = 128;
    station->sii[ECT_SII_TXMBXADR + 1] = 128;
    station->sii[ECT_SII_MBXPROTO] = ECT_MBXPROT_COE;
    const uint16_t sm[] = {ECT_SII_SM, 16,   0x1000, 128, 0x26,     1,    0x1080, 128, 0x22,  1,
                           0x1100,     1120, 0x64,   1,   input_sm, 1120, 0x20,   1,   0xffff};
    memcpy(&station->sii[ECT_SII_START], sm, sizeof(sm));
    for (unsigned d = 0; d < 2; ++d) {
        station->assignment[d][0] = 4;
        for (unsigned i = 0; i < 4; ++i) {
            station->assignment[d][i + 1] = (d ? 0x1A00 : 0x1600) + i;
        }
        memset(station->counts[d], 220, 8);
    }
}

static void coe(Station* station, const uint8_t* request) {
    const unsigned index = request[9] + (request[10] << 8);
    const unsigned sub = request[11];
    const bool input = index == 0x1C13 || (index >= 0x1A00 && index < 0x1B00);
    const unsigned offset = index - (input ? 0x1A00 : 0x1600);
    uint8_t* reply = station->reply;
    memcpy(reply, request, 16);
    reply[7] = ECT_COES_SDORES << 4;
    if (request[8] != ECT_SDO_UP_REQ) {
        if (index >= 0x2300 && index <= 0x2307) {
            CHECK(station->state == EC_STATE_SAFE_OP);
            ++station->timing_writes;
        } else {
            CHECK(station->state == EC_STATE_PRE_OP);
            ++station->writes;
            if (index == 0x1C12 || index == 0x1C13) {
                CHECK(sub <= 8);
                station->assignment[input][sub] = request[12] + (request[13] << 8);
            } else {
                CHECK(!sub && offset >= 16 && offset < 24);
                station->counts[input][offset - 16] = request[12];
            }
        }
        reply[8] = 0x60;
        return;
    }
    uint32_t value = 0;
    unsigned width = 1;
    if (index == 0x1C00) {
        value = sub ? sub : 4;
    } else if (index == 0x1C12 || index == 0x1C13) {
        CHECK(sub <= 8);
        width = sub ? 2 : 1;
        value = station->assignment[input][sub];
        if (corrupt_mapping && sub == 1 && station->fmmu[0].FMMUactive) {
            ++value;
        }
    } else {
        CHECK(offset < 4 || (offset >= 16 && offset < 24));
        if (!sub) {
            value = offset < 4 ? (offset == 3 ? 115 : 255) : station->counts[input][offset - 16];
        } else {
            const unsigned linear = 255 * offset + sub - 1;
            const unsigned bus = offset < 4 ? linear / 110 : offset - 16;
            const unsigned field = offset < 4 ? linear % 110 : sub - 1;
            value = (((input ? 0x6000U : 0x7010U) + bus) << 16) | ((field + 1) << 8) |
                    (field % 11 ? 8 : 32);
            width = 4;
        }
    }
    reply[8] = 0x43 | ((4 - width) << 2);
    value = htoel(value);
    memcpy(reply + 12, &value, 4);
}

int __wrap_ecx_setupnic(ecx_portt* port, const char* name, int secondary) {
    CHECK(strcmp(name, "offline") == 0 && !secondary);
    port->sockhandle = -1;
    CHECK(!pthread_mutex_init(&port->getindex_mutex, NULL));
    return 1;
}

int __wrap_ecx_closenic(ecx_portt* port) {
    CHECK(!pthread_mutex_destroy(&port->getindex_mutex));
    return 0;
}

static ec_comt header(ecx_portt* port, uint8_t idx) {
    ec_comt result;
    memcpy(&result, port->txbuf[idx] + ETH_HEADERSIZE, sizeof(result));
    return result;
}

int __wrap_ecx_srconfirm(ecx_portt* port, uint8_t idx, int timeout) {
    (void) timeout;
    const ec_comt h = header(port, idx);
    const unsigned reg = etohs(h.ADO);
    const uint8_t* tx = port->txbuf[idx] + ETH_HEADERSIZE + EC_HEADERSIZE;
    uint8_t* rx = port->rxbuf[idx] + EC_HEADERSIZE;
    memset(rx, 0, etohs(h.dlength) & 0x7ff);
    if (h.command == EC_CMD_BRD || h.command == EC_CMD_BWR) {
        if (reg == ECT_REG_ALSTAT) {
            ++al_reads;
        }
        for (unsigned i = 0; i < station_count; ++i) {
            if (reg == ECT_REG_ALCTL) {
                stations[i].state = tx[0] & 0xf;
            } else if (reg == ECT_REG_ALSTAT) {
                rx[0] |= stations[i].state;
            }
        }
        return (int) station_count;
    }
    if (h.command == EC_CMD_APRD || h.command == EC_CMD_APWR) {
        if (reg == ECT_REG_STADR) {
            const uint16_t address = htoes(EC_NODEOFFSET + 1 - etohs(h.ADP));
            memcpy(rx, &address, 2);
        }
        return 1;
    }
    const unsigned position = etohs(h.ADP) - EC_NODEOFFSET - 1;
    if (position >= station_count) {
        return 0;
    }
    Station* station = &stations[position];
    if (h.command == EC_CMD_FPWR) {
        if (reg == ECT_REG_ALCTL) {
            station->state = tx[0] & 0xf;
        } else if (reg == ECT_REG_EEPCTL) {
            station->address = tx[2];
        } else if (reg == 0x1000) {
            coe(station, tx);
        } else if (reg >= ECT_REG_FMMU0 && reg < ECT_REG_SM0) {
            unsigned n = (reg - ECT_REG_FMMU0) / sizeof(ec_fmmut);
            CHECK(n < 3);
            memcpy(&station->fmmu[n], tx, sizeof(ec_fmmut));
        }
    } else {
        CHECK(h.command == EC_CMD_FPRD);
        if (reg == ECT_REG_ALSTAT) {
            rx[0] = station->state;
        } else if (reg == ECT_REG_EEPDAT) {
            CHECK(station->address < 127);
            const uint32_t word = htoel(station->sii[station->address] |
                                        ((uint32_t) station->sii[station->address + 1] << 16));
            memcpy(rx, &word, 4);
        } else if (reg == ECT_REG_SM1STAT) {
            rx[0] = station->reply[0] ? 8 : 0;
        } else if (reg == 0x1080) {
            memcpy(rx, station->reply, 16);
            station->reply[0] = 0;
        }
    }
    return 1;
}

int __wrap_ecx_outframe_red(ecx_portt* port, uint8_t idx) {
    const ec_comt h = header(port, idx);
    const unsigned start = etohs(h.ADP);
    const unsigned length = etohs(h.dlength) & 0x7ff;
    CHECK(h.command == EC_CMD_LRW && length <= EC_MAXLRWDATA && !h.ADO);
    ++data_frames;
    uint8_t* rx = port->rxbuf[idx];
    memcpy(rx, port->txbuf[idx] + ETH_HEADERSIZE, port->txbuflength[idx] - ETH_HEADERSIZE);
    unsigned wkc = 0;
    for (unsigned station = 0; station < station_count; ++station) {
        unsigned access = 0;
        for (unsigned n = 0; n < 3; ++n) {
            const ec_fmmut* m = &stations[station].fmmu[n];
            const unsigned base = etohl(m->LogStart);
            const unsigned end = base + etohs(m->LogLength);
            for (unsigned pos = start > base ? start : base; pos < end && pos < start + length;
                 ++pos) {
                uint8_t* byte = rx + EC_HEADERSIZE + pos - start;
                access |= m->FMMUtype;
                if (n == 0) {
                    CHECK(pos < sizeof(sent));
                    sent[pos] = *byte;
                } else if (n == 1) {
                    const size_t offset = pos - master.ctx.grouplist[0].Obytes;
                    CHECK(offset < sizeof(inputs));
                    *byte = inputs[offset];
                }
            }
        }
        wkc += access;
    }
    rx[EC_HEADERSIZE + length] = bad_wkc ? 0 : wkc;
    return port->txbuflength[idx];
}

int __wrap_ecx_waitinframe(ecx_portt* port, uint8_t idx, int timeout) {
    (void) timeout;
    return port->rxbuf[idx][port->txbuflength[idx] - ETH_HEADERSIZE - EC_WKCSIZE];
}

static void config(EcAdapterConfig* configs, uint16_t slave, const uint8_t slots[8]) {
    for (unsigned i = 0; i < 8; ++i) {
        configs[i] =
            (EcAdapterConfig){.slave_id = slave, .bus_id = i, .slots = slots[i], .has_slots = true};
    }
}

typedef struct {
    unsigned count;
    bool valid;
} Feedback;

static void check_feedback(uint16_t slave, uint16_t bus, const EcCanFrame* frame, void* user_data) {
    Feedback* feedback = user_data;
    const unsigned i = feedback->count++;
    feedback->valid &= slave == 0 && bus == i / 8 && frame->id == i + 1;
    feedback->valid &= frame->frame_flags == 0x06 && frame->len == 8 && frame->data[0] == 0x20;
}

static void silent_feedback_cycle(void) {
    // 默认每路 10 槽，单拍模拟 8 路各 8 个电机同时反馈。
    for (unsigned i = 0; i < 64; ++i) {
        const MotorPackMsg packet = {.id = i + 1, .frame_flags = 0x06, .len = 8, .data = {0x20}};
        memcpy(inputs + (i / 8 * 10 + i % 8) * 14, &packet, sizeof(packet));
    }
    FILE* log = tmpfile();
    CHECK(log && fflush(NULL) == 0);
    const int out = dup(STDOUT_FILENO);
    const int err = dup(STDERR_FILENO);
    CHECK(out >= 0 && err >= 0);
    CHECK(dup2(fileno(log), STDOUT_FILENO) >= 0 && dup2(fileno(log), STDERR_FILENO) >= 0);
    Feedback feedback = {.valid = true};
    const bool ok = ec_master_cycle_with_can_handler(&master, 1000, check_feedback, &feedback);
    const MotorPackMsg battery = {.id = 0x3F4, .frame_flags = 0x06, .len = 8, .data = {1}};
    memcpy(inputs + 79 * 14, &battery, sizeof(battery));
    const bool ok_without_handler = ec_master_cycle(&master);
    const int flushed = fflush(NULL);
    CHECK(dup2(out, STDOUT_FILENO) >= 0 && dup2(err, STDERR_FILENO) >= 0);
    close(out);
    close(err);
    CHECK(flushed == 0 && lseek(fileno(log), 0, SEEK_END) == 0);
    fclose(log);
    CHECK(ok && ok_without_handler && master.last_wkc == 3);
    CHECK(feedback.valid && feedback.count == 64);
    CHECK(master.external_devices[0][7].batteries[0].has_state);
    memset(inputs, 0, sizeof(inputs));
}

static void roundtrip(unsigned slots, unsigned segments, int wkc) {
    station_count = 1;
    boot(stations, 0x2B40);
    uint8_t counts[8];
    memset(counts, slots, sizeof(counts));
    EcAdapterConfig configs[8];
    config(configs, 0, counts);
    CHECK(ec_master_open_with_configs(&master, "offline", configs, 8));
    CHECK(!master.operational);
    CHECK(master.expected_wkc == wkc && master.last_wkc == wkc);
    CHECK(master.ctx.grouplist[0].nsegments == segments);
    CHECK(master.ctx.grouplist[0].Obytes == slots * 8 * 14 &&
          master.ctx.grouplist[0].Ibytes == slots * 8 * 14);
    CHECK(master.ctx.grouplist[0].mbxstatuslength == 1);
    CHECK(stations[0].timing_writes == 0);
    CHECK((stations[0].writes == 0) == (slots == 10));
    CHECK(ec_master_cycle(&master));
    const unsigned reads = al_reads;
    const MotorPackMsg packet = {
        .id = 0x123, .frame_flags = 6, .len = 8, .data = {1, 2, 3, 4, 5, 6, 7, 8}};
    const MotorConfig target = {.busId = 7};
    CHECK(ec_master_send_packet(&master, &target, slots - 1, &packet));
    CHECK(!ec_master_send_packet(&master, &target, slots, &packet));
    if (slots == 20) {
        // 第一条 LRW 在 1466 B 处分段，跨过 CAN5 的第 5 个槽。
        const MotorConfig split = {.busId = 5};
        CHECK(ec_master_send_packet(&master, &split, 4, &packet));
        memcpy(inputs + 50 * 14, &packet, sizeof(packet));
    }
    data_frames = 0;
    CHECK(ec_master_cycle(&master));
    CHECK(data_frames == segments);
    CHECK(!memcmp(sent + slots * 8 * 14 - 14, &packet, 14));
    if (slots == 20) {
        CHECK(!memcmp(sent + 104 * 14, &packet, 14));
        MotorPackMsg back;
        CHECK(ec_read_motor_packet(master.ctx.slavelist[1].inputs, &master.layout.slaves[0], 2, 10,
                                   &back));
        CHECK(!memcmp(&packet, &back, 14));
        memset(inputs, 0, sizeof(inputs));
    }
    if (slots == 10) {
        silent_feedback_cycle();
    }
    CHECK(al_reads == reads);
    ec_master_close(&master);
}

static void sparse_and_recovery(void) {
    boot(stations, 0x2B40);
    EcAdapterConfig configs[8];
    config(configs, 0, (uint8_t[]){10, 0, 20, 0, 0, 0, 0, 0});
    configs[2].bitrate = 1000000;
    configs[2].dbitrate = 5000000;
    configs[2].sample_point = 0.75;
    configs[2].dsample_point = 0.875;
    CHECK(ec_master_open_with_configs(&master, "offline", configs, 8));
    CHECK(master.layout.slaves[0].gateway && master.layout.slaves[0].pdo_size == 420);
    CHECK(stations[0].timing_writes == 5);
    CHECK(ec_master_cycle(&master));
    const EcCanFrame frame = {.id = 23, .frame_flags = 6, .len = 64, .data = {[63] = 0xFA}};
    CHECK(!ec_master_send_can_frame(&master, 0, 1, &frame));
    CHECK(ec_master_send_can_frame(&master, 0, 2, &frame));
    CHECK(ec_master_cycle(&master));
    CHECK(sent[140] == 23 && sent[140 + 7 * 14 + 13] == 0xFA);
    CHECK(ec_master_send_can_frame(&master, 0, 2, &frame));
    master.can_rx[0][2][0].received = 1;
    bad_wkc = true;
    CHECK(!ec_master_cycle(&master));
    CHECK(!master.operational && !master.remap_required && master.can_tx_count == 0 &&
          !master.can_rx[0][2][0].received);
    bad_wkc = false;
    CHECK(ec_master_cycle(&master) && master.operational);
    CHECK(ec_master_send_can_frame(&master, 0, 2, &frame));
    master.ctx.grouplist[0].docheckstate = TRUE;
    station_count = 0;
    data_frames = 0;
    CHECK(!ec_master_cycle(&master));
    CHECK(master.remap_required && !master.operational && !master.can_tx_count);
    CHECK(!ec_master_cycle(&master) && data_frames == 0);
    CHECK(!ec_master_send_can_frame(&master, 0, 2, &frame));
    station_count = 1;
    boot(stations, 0x2B40);
    stations[0].sii[ECT_SII_SER] = 99;
    master.next_state_check_ns = 0;
    CHECK(!ec_master_cycle(&master) && !stations[0].writes && !data_frames);
    stations[0].sii[ECT_SII_SER] = 0;
    memset(configs, 0, sizeof(configs));
    master.next_state_check_ns = 0;
    CHECK(ec_master_cycle(&master) && !master.remap_required);
    CHECK(stations[0].writes && stations[0].timing_writes == 5);
    CHECK(master.layout.slaves[0].pdo_size == 420 && master.ctx.grouplist[0].Obytes == 420);
    CHECK(!sent[140] && !master.can_tx_count);
    ec_master_close(&master);
}

static void mixed_network(void) {
    station_count = 2;
    EcAdapterConfig configs[8];
    config(configs, 0, (uint8_t[]){0, 0, 0, 0, 0, 0, 0, 1});
    for (unsigned buses = 2; buses <= 3; ++buses) {
        boot(stations, 0x2B40);
        Station* other = &stations[1];
        boot(other, 0x1E20);
        other->sii[ECT_SII_ID] = 0x1234;
        for (unsigned d = 0; d < 2; ++d) {
            other->assignment[d][0] = buses;
            for (unsigned i = 0; i < buses; ++i) {
                other->assignment[d][i + 1] = (d ? 0x1A10 : 0x1610) + i;
                other->counts[d][i] = (buses == 2 ? 3 : 10) * 11;
            }
        }
        CHECK(ec_master_open_with_configs(&master, "offline", configs, 8));
        CHECK(ec_master_cycle(&master));
        CHECK(master.layout.slaves[0].gateway && !master.layout.slaves[1].gateway);
        CHECK(master.layout.slaves[1].bus_count == buses);
        CHECK(master.layout.slaves[1].pdo_size == (buses == 2 ? 84 : 420));
        CHECK(master.ctx.slavelist[2].outputs == master.io_map + 14);
        const EcCanFrame frame = {.id = 0x125, .len = 17, .frame_flags = 6};
        CHECK(!ec_master_send_can_frame(&master, 0, 7, &frame) && !master.can_tx_count);
        const MotorPackMsg packet = {.id = 0x45, .len = 8, .data = {[7] = 0x76}};
        const MotorConfig target = {.busId = 7};
        CHECK(!ec_master_send_packet(&master, &target, 1, &packet));
        CHECK(ec_master_send_packet(&master, &target, 0, &packet));
        CHECK(ec_master_cycle(&master));
        CHECK(!memcmp(sent, &packet, 14) && sent[14] == 0 && !other->writes);
        ec_master_close(&master);
    }
    boot(stations + 1, 0x1E20);
    stations[1].sii[ECT_SII_ID] = 0x1234;
    CHECK(ec_master_open_with_configs(&master, "offline", configs, 8));
    CHECK(master.layout.slaves[1].format == EC_SLAVE_FORMAT_NONE);
    CHECK(!ec_validate_target(&master.layout, 1, 0, 0));
    ec_master_close(&master);
}

static void same_revision(void) {
    station_count = 2;
    boot(stations, 0x1E20);
    boot(stations + 1, 0x2B40);
    EcAdapterConfig configs[8];
    config(configs, 1, (uint8_t[]){20, 0, 20, 0, 20, 0, 20, 0});
    CHECK(ec_master_open_with_configs(&master, "offline", configs, 8));
    CHECK(ec_master_cycle(&master));
    CHECK(etohs(stations[0].fmmu[1].PhysStart) == 0x1E20 &&
          etohs(stations[1].fmmu[1].PhysStart) == 0x2B40);
    CHECK(master.layout.slaves[0].uses_blocks && !master.layout.slaves[1].uses_blocks);
    CHECK(master.layout.slaves[0].pdo_size == 1120 && master.layout.slaves[1].pdo_size == 1120);
    CHECK(ec_validate_target(&master.layout, 0, 1, 0) &&
          !ec_validate_target(&master.layout, 1, 1, 0));
    CHECK(master.confirmed_wkc > master.expected_wkc);
    ec_master_close(&master);
    station_count = 1;
    boot(stations, 0x2B40);
    corrupt_mapping = true;
    data_frames = 0;
    CHECK(!ec_master_open(&master, "offline") && !data_frames);
    CHECK(!master.initialized);
}

int main(void) {
    roundtrip(4, 1, 3);
    roundtrip(6, 1, 3);
    roundtrip(10, 2, 3);
    roundtrip(20, 4, 7);
    sparse_and_recovery();
    mixed_network();
    same_revision();
    return 0;
}
