// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "example_igh/ethercat_layer.h"

#define CHECK(expr)                                       \
    do {                                                  \
        if (!(expr)) {                                    \
            fprintf(stderr, "%d: %s\n", __LINE__, #expr); \
            return 1;                                     \
        }                                                 \
    } while (0)

static ec_master_state_t observed = {.slaves_responding = 1, .al_states = 8, .link_up = 1};
static ec_slave_config_state_t configured = {.online = 1, .operational = 1, .al_state = 8};
static ec_domain_state_t domain = {.working_counter = 3, .wc_state = EC_WC_COMPLETE};
static uint8_t output[2240];
static uint8_t sent[2240];
static long now_ns = 10000000;

int __wrap_clock_gettime(clockid_t clock_id, struct timespec* now) {
    (void) clock_id;
    *now = (struct timespec){.tv_sec = 1, .tv_nsec = now_ns};
    return 0;
}
static bool simulate_lrw;

int __wrap_ecrt_master_receive(ec_master_t* master) {
    (void) master;
    if (simulate_lrw) {
        memcpy(output + 8, sent + 8, 14);
    }
    return 0;
}
int __wrap_ecrt_domain_process(ec_domain_t* value) {
    (void) value;
    return 0;
}
int __wrap_ecrt_domain_queue(ec_domain_t* value) {
    (void) value;
    return 0;
}
int __wrap_ecrt_master_send(ec_master_t* master) {
    (void) master;
    memcpy(sent, output, sizeof(sent));
    return 0;
}
int __wrap_ecrt_domain_state(const ec_domain_t* value, ec_domain_state_t* state) {
    (void) value;
    *state = domain;
    return 0;
}
int __wrap_ecrt_master_state(const ec_master_t* master, ec_master_state_t* state) {
    (void) master;
    *state = observed;
    return 0;
}
int __wrap_ecrt_slave_config_state(const ec_slave_config_t* config,
                                   ec_slave_config_state_t* state) {
    (void) config;
    *state = configured;
    return 0;
}
static void set_offset(EcMotorOffsets* offsets, unsigned int base) {
    offsets->id = base;
    offsets->frame_flags = base + 4;
    offsets->dlc = base + 5;
    for (unsigned int i = 0; i < 8; ++i) {
        offsets->data[i] = base + 6 + i;
    }
}

static void write_input_slot(size_t base, size_t slot, uint32_t id, uint8_t flags, uint8_t dlc,
                             uint8_t data) {
    uint8_t* raw = output + base + slot * 14;
    for (unsigned int i = 0; i < 4; ++i) {
        raw[i] = (uint8_t) (id >> (8U * i));
    }
    raw[4] = flags;
    raw[5] = dlc;
    memset(raw + 6, data, 8);
}

typedef struct {
    EcCanFrame frames[64];
    uint16_t buses[64];
    size_t count;
} ReceivedFrames;

static void collect_frame(uint16_t slave, uint16_t bus, const EcCanFrame* frame, void* user) {
    ReceivedFrames* received = user;
    if (slave == 0 && received->count < sizeof(received->frames) / sizeof(received->frames[0])) {
        received->frames[received->count] = *frame;
        received->buses[received->count] = bus;
    }
    ++received->count;
}

static int test_can_fd_layout(size_t size) {
    EcMaster master = {0};
    master.initialized = true;
    master.domain_pd = output;
    master.slave_configs[0] = (ec_slave_config_t*) &master;
    master.layout.slave_count = 1;
    observed = (ec_master_state_t){.slaves_responding = 1, .al_states = 8, .link_up = 1};
    configured = (ec_slave_config_state_t){.online = 1, .operational = 1, .al_state = 8};
    domain = (ec_domain_state_t){.working_counter = 3, .wc_state = EC_WC_COMPLETE};
    CHECK(ec_identify_pdo_layout_sizes(size, size, &master.layout.slaves[0]));
    const size_t slots_per_bus = master.layout.slaves[0].slots_per_bus;
    for (size_t i = 0; i < size / 14; ++i) {
        set_offset(&master.offsets[0].out_motor[i], (unsigned int) (i * 14));
        set_offset(&master.offsets[0].in_motor[i], (unsigned int) (size + i * 14));
    }
    memset(output, 0, sizeof(output));
    CHECK(ec_master_cycle(&master));

    EcCanFrame frame = {.id = 0x1234567, .frame_flags = 0x03, .len = 64};
    for (size_t i = 0; i < sizeof(frame.data); ++i) {
        frame.data[i] = (uint8_t) i;
    }
    EcCanFrame short_frame = {.id = 0x354, .frame_flags = 0x08, .len = 3, .data = {1, 2, 3}};
    EcCanFrame invalid_frame = {.id = 0x123, .frame_flags = 0x0a, .len = 20};
    CHECK(!ec_master_send_can_frame(&master, 0, 0, &invalid_frame));
    invalid_frame.frame_flags = 0x04;
    invalid_frame.len = 3;
    CHECK(!ec_master_send_can_frame(&master, 0, 0, &invalid_frame));
    invalid_frame.frame_flags = 0x02;
    invalid_frame.len = 65;
    CHECK(!ec_master_send_can_frame(&master, 0, 0, &invalid_frame));
    CHECK(ec_master_send_can_frame(&master, 0, 0, &frame));
    CHECK(ec_master_send_can_frame(&master, 0, 0, &short_frame));
    CHECK(ec_master_send_can_frame(&master, 0, 1, &short_frame));
    MotorConfig motor = {0};
    MotorPackMsg packet = {.id = 0x455, .frame_flags = 0x06, .len = 3, .data = {4, 5, 6}};
    CHECK(ec_master_send_packet(&master, &motor, 3, &packet));
    packet.id = 0x466;
    CHECK(ec_master_send_packet(&master, &motor, 3, &packet));
    CHECK(ec_master_cycle(&master));
    for (size_t i = 0; i < slots_per_bus; ++i) {
        CHECK(sent[i * 14 + 5] == (i == 3 ? 3 : 0));
    }
    CHECK(sent[3 * 14] == 0x66 && sent[3 * 14 + 6] == 4);
    CHECK(sent[slots_per_bus * 14] == 0x54);
    CHECK(ec_master_cycle(&master));
    for (size_t i = 0; i < 8; ++i) {
        const uint8_t* slot = sent + i * 14;
        CHECK(slot[0] == 0x67 && slot[1] == 0x45 && slot[2] == 0x23 && slot[3] == 0x01);
        CHECK(slot[4] == (0x13 | i << 5) && slot[5] == 64);
        CHECK(memcmp(slot + 6, frame.data + i * 8, 8) == 0);
    }
    if (slots_per_bus == 8) {
        CHECK(ec_master_cycle(&master));
    }
    const uint8_t* tail = sent + (slots_per_bus == 8 ? 0 : 8 * 14);
    CHECK(tail[0] == 0x54 && tail[4] == 0x08 && tail[5] == 3 && tail[6] == 0);
    frame.len = 9;
    CHECK(ec_master_send_can_frame(&master, 0, 0, &frame));
    CHECK(ec_master_cycle(&master));
    CHECK(sent[14 + 4] == 0x33 && sent[14 + 5] == 9 && sent[14 + 6] == 8);
    for (size_t i = 7; i < 14; ++i) {
        CHECK(sent[14 + i] == 0);
    }

    ReceivedFrames received = {0};
    write_input_slot(size, 0, 0x123, 0x16, 20, 0xAA);
    write_input_slot(size, 1, 0x123, 0x56, 20, 0xCC);
    write_input_slot(size, 2, 0x124, 0x02, 3, 0xDD);
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    CHECK(received.count == 1 && received.frames[0].id == 0x124);
    CHECK(received.frames[0].frame_flags == 0x02);
    memset(output + size, 0, size);
    write_input_slot(size, 0, 0x123, 0x56, 20, 0xCC);
    output[size + 10] = 0xEE;
    write_input_slot(size, 1, 0x123, 0x32, 20, 0xBB);
    write_input_slot(size, slots_per_bus, 0x123, 0x36, 20, 0xBB);
    write_input_slot(size, 2, 0x123, 0x36, 20, 0xBB);
    now_ns += 2000000;
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    CHECK(received.count == 2 && received.buses[1] == 0);
    const EcCanFrame* assembled = &received.frames[1];
    CHECK(assembled->id == 0x123 && assembled->frame_flags == 0x06 && assembled->len == 20);
    CHECK(assembled->data[0] == 0xAA && assembled->data[8] == 0xBB && assembled->data[19] == 0xCC);
    CHECK(assembled->data[20] == 0);

    memset(output + size, 0, size);
    write_input_slot(size, 0, 0x123, 0x16, 20, 0xAA);
    write_input_slot(size, 1, 0x123, 0x56, 20, 0xCC);
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    now_ns += 4000000;
    memset(output + size, 0, size);
    write_input_slot(size, 0, 0x123, 0x36, 20, 0xBB);
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    CHECK(received.count == 2);

    memset(output + size, 0, size);
    write_input_slot(size, 0, 0x123, 0x16, 20, 0xAA);
    write_input_slot(size, 1, 0x123, 0x56, 20, 0xCC);
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    domain.wc_state = EC_WC_INCOMPLETE;
    CHECK(!ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    domain.wc_state = EC_WC_COMPLETE;
    memset(output + size, 0, size);
    write_input_slot(size, 0, 0x123, 0x36, 20, 0xBB);
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    CHECK(received.count == 2);

    CHECK(ec_master_send_can_frame(&master, 0, 0, &frame));
    configured.operational = 0;
    CHECK(!ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    configured.operational = 1;
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    CHECK(sent[5] == 0);

    memset(output + size, 0, size);
    for (size_t i = 0; i < 4; ++i) {
        write_input_slot(size, i, 0x1FFFFFFF, (uint8_t) (0x13 | i << 5), 64, (uint8_t) i);
    }
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    memset(output + size, 0, size);
    for (size_t i = 4; i < 8; ++i) {
        write_input_slot(size, i - 4, 0x1FFFFFFF, (uint8_t) (0x13 | i << 5), 64, (uint8_t) i);
    }
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    CHECK(received.count == 3);
    CHECK(received.frames[2].id == 0x1FFFFFFF && received.frames[2].len == 64);
    CHECK(received.frames[2].frame_flags == 0x03);
    for (size_t i = 0; i < 64; ++i) {
        CHECK(received.frames[2].data[i] == i / 8);
    }

    memset(output + size, 0, size);
    write_input_slot(size, 0, 0x123, 0x16, 20, 0xAA);
    write_input_slot(size, 1, 0x123, 0x56, 20, 0xCC);
    write_input_slot(size, 2, 0x123, 0x56, 20, 0xEE);
    write_input_slot(size, 3, 0x123, 0x36, 20, 0xBB);
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    CHECK(received.count == 3);

    memset(output + size, 0, size);
    write_input_slot(size, 0, 0x123, 0x16, 20, 0xAA);
    write_input_slot(size, 1, 0x123, 0x56, 20, 0xCC);
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    memset(output + size, 0, size);
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    write_input_slot(size, 0, 0x123, 0x36, 20, 0xBB);
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, collect_frame, &received));
    CHECK(received.count == 3);
    return 0;
}

static int test_2can_v2_cycle(void) {
    EcMaster master = {0};
    master.initialized = true;
    master.layout.slave_count = 1;
    CHECK(ec_identify_pdo_layout_sizes(84, 84, &master.layout.slaves[0]));
    master.domain_pd = output;
    master.slave_configs[0] = (ec_slave_config_t*) &master;
    const size_t start = 2;
    uint8_t* input = output + 100;
    for (unsigned int i = 0; i < 6; ++i) {
        set_offset(&master.offsets[0].out_motor[i], 2 + i * 14);
        set_offset(&master.offsets[0].in_motor[i], 100 + i * 14);
    }
    memset(output, 0, sizeof(output));
    output[0] = 0xCC;
    output[86] = 0xDD;
    CHECK(ec_master_cycle(&master));
    const MotorConfig config = {.busId = 1};
    const MotorPackMsg packet = {.id = 0x456, .len = 8, .data = {[7] = 0xA5}};
    CHECK(ec_master_send_packet(&master, &config, 2, &packet));
    const EcCanFrame long_frame = {.id = 0x123, .frame_flags = MOTOR_CAN_FLAG_FD_MASK, .len = 16};
    CHECK(!ec_master_send_can_frame(&master, 0, 1, &long_frame));
    input[70] = 0xF4;
    input[71] = 0x03;
    input[75] = 8;
    CHECK(ec_master_cycle(&master));
    CHECK(master.external_devices[0][1].batteries[0].has_state);
    CHECK(!master.external_devices[0][0].batteries[0].has_state);
    CHECK(sent[start] == 0 && sent[start + 70] == 0x56 && sent[start + 83] == 0xA5);
    CHECK(ec_master_cycle(&master));
    for (size_t i = start; i < start + 84; ++i) {
        CHECK(sent[i] == 0);
    }
    CHECK(output[0] == 0xCC && output[86] == 0xDD);
    return 0;
}

static int test_gateway_fd_tx(void) {
    EcMaster master = {0};
    master.initialized = true;
    master.domain_pd = output;
    master.slave_configs[0] = (ec_slave_config_t*) &master;
    master.layout.slave_count = 1;
    master.layout.slaves[0] = (EcSlavePdoLayout){
        .format = EC_SLAVE_FORMAT_CAN_FD_8_BUS,
        .bus_count = 8,
        .pdo_size = 7 * 14,
        .gateway = true,
        .slots = {[2] = 3, [5] = 4},
        .offsets = {0, 0, 0, 42, 42, 42, 98, 98},
    };
    for (unsigned int i = 0; i < 7; ++i) {
        set_offset(&master.offsets[0].out_motor[i], i * 14);
        set_offset(&master.offsets[0].in_motor[i], (7 + i) * 14);
    }
    memset(output, 0, sizeof(output));
    CHECK(ec_master_cycle(&master));

    EcCanFrame frame = {.id = 0x123, .frame_flags = 0x06, .len = 64};
    for (size_t i = 0; i < sizeof(frame.data); ++i) {
        frame.data[i] = (uint8_t) i;
    }
    const EcCanFrame next = {.id = 0x42, .frame_flags = 0x06, .len = 1, .data = {0x67}};
    const MotorConfig motor = {.busId = 5};
    const MotorConfig other = {.busId = 2};
    const MotorPackMsg packet = {.id = 0x55, .frame_flags = 0x06, .len = 1, .data = {0xAA}};
    const uint8_t* can5 = sent + 3 * 14;
    CHECK(!ec_master_send_can_frame(&master, 0, 2, &frame));
    CHECK(master.can_tx_count == 0);
    CHECK(ec_master_send_can_frame(&master, 0, 5, &frame));
    CHECK(ec_master_send_can_frame(&master, 0, 5, &next));

    // 固定电机槽优先，首片等整路空闲，后续同路短帧不能插队。
    CHECK(ec_master_send_packet(&master, &motor, 1, &packet));
    CHECK(ec_master_cycle(&master));
    CHECK(master.can_tx_count == 2 && can5[14] == packet.id && can5[14 + 6] == 0xAA);
    CHECK(can5[5] == 0 && can5[2 * 14 + 5] == 0 && can5[3 * 14 + 5] == 0);

    for (size_t half = 0; half < 2; ++half) {
        now_ns += 1000000;
        CHECK(ec_master_cycle(&master));
        for (size_t i = 0; i < 4; ++i) {
            const size_t part = half * 4 + i;
            const uint8_t* slot = can5 + i * 14;
            CHECK(slot[0] == 0x23 && slot[1] == 1 && slot[2] == 0 && slot[3] == 0);
            CHECK(slot[4] == (0x16 | part << 5) && slot[5] == 64);
            CHECK(memcmp(slot + 6, frame.data + part * 8, 8) == 0);
        }
        if (half == 0) {
            CHECK(master.can_tx_count == 2);
            CHECK(!ec_master_send_packet(&master, &motor, 0, &packet));
            CHECK(!ec_master_send_packet(&master, &motor, 3, &packet));
            CHECK(ec_master_send_packet(&master, &other, 0, &packet));
        }
    }
    CHECK(master.can_tx_count == 1 && sent[0] == packet.id);
    now_ns += 1000000;
    CHECK(ec_master_cycle(&master));
    CHECK(master.can_tx_count == 0 && can5[0] == next.id && can5[6] == 0x67);

    // 48 字节尾片只占前两槽，其他电机槽仍可用。
    frame.len = 48;
    CHECK(ec_master_send_can_frame(&master, 0, 5, &frame));
    now_ns += 2000000;
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, NULL, NULL));
    CHECK(!ec_master_send_packet(&master, &motor, 1, &packet));
    CHECK(ec_master_send_packet(&master, &motor, 2, &packet));
    now_ns += 2000000;
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, NULL, NULL));
    CHECK(can5[4] == 0x96 && can5[14 + 4] == 0xB6);
    CHECK(can5[2 * 14] == packet.id && can5[3 * 14 + 5] == 0);

    // 到达两倍周期的期限时丢弃过期尾片，并释放保留槽。
    CHECK(ec_master_send_can_frame(&master, 0, 5, &frame));
    now_ns += 2000000;
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, NULL, NULL));
    CHECK(can5[4] == 0x16 && master.can_tx_count == 1);
    now_ns += 4000000;
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, NULL, NULL));
    CHECK(master.can_tx_count == 0);
    for (size_t i = 0; i < 4; ++i) {
        CHECK(can5[i * 14 + 5] == 0);
    }
    CHECK(ec_master_send_packet(&master, &motor, 0, &packet));
    now_ns += 2000000;
    CHECK(ec_master_cycle_with_can_handler(&master, 2000, NULL, NULL));
    CHECK(can5[0] == packet.id && can5[14 + 5] == 0);

    // 断线时一并清理未发尾片和同路排队短帧，恢复后不得重放。
    CHECK(ec_master_send_can_frame(&master, 0, 5, &frame));
    CHECK(ec_master_send_can_frame(&master, 0, 5, &next));
    now_ns += 1000000;
    CHECK(ec_master_cycle(&master));
    CHECK(master.can_tx_count == 2 && can5[4] == 0x16);
    observed.link_up = 0;
    now_ns += 1000000;
    CHECK(!ec_master_cycle(&master));
    CHECK(master.can_tx_count == 0 && can5[5] == 0);
    observed.link_up = 1;
    now_ns += 1000000;
    CHECK(ec_master_cycle(&master));
    CHECK(can5[5] == 0 && can5[14 + 5] == 0);
    return 0;
}

static int test_gateway_feedback(void) {
    EcMaster master = {0};
    master.initialized = true;
    master.domain_pd = output;
    master.slave_configs[0] = (ec_slave_config_t*) &master;
    master.layout.slave_count = 1;
    master.layout.slaves[0] = (EcSlavePdoLayout){
        .format = EC_SLAVE_FORMAT_CAN_FD_8_BUS, .gateway = true, .bus_count = 8, .pdo_size = 1120};
    memset(output, 0, sizeof(output));
    for (unsigned int bus = 0; bus < 8; ++bus) {
        master.layout.slaves[0].slots[bus] = 10;
        master.layout.slaves[0].offsets[bus] = bus * 140;
        for (unsigned int slot = 0; slot < 10; ++slot) {
            const unsigned int index = bus * 10 + slot;
            set_offset(&master.offsets[0].out_motor[index], index * 14);
            set_offset(&master.offsets[0].in_motor[index], 1120 + index * 14);
            if (slot < 8) {
                write_input_slot(1120, index, bus * 8 + slot + 1, 0x06, 8, 0x20);
            }
        }
    }

    // 同一拍收到 64 条反馈，周期函数不得向标准输出和标准错误写入日志。
    ReceivedFrames received = {0};
    FILE* log = tmpfile();
    CHECK(log && fflush(NULL) == 0);
    const int out = dup(STDOUT_FILENO);
    const int err = dup(STDERR_FILENO);
    CHECK(out >= 0 && err >= 0);
    CHECK(dup2(fileno(log), STDOUT_FILENO) >= 0 && dup2(fileno(log), STDERR_FILENO) >= 0);
    const bool ready = ec_master_cycle_with_can_handler(&master, 1000, collect_frame, &received);
    write_input_slot(1120, 79, 0x3F4, 0x06, 8, 1);
    const bool ready_without_handler = ec_master_cycle(&master);
    const int flushed = fflush(NULL);
    CHECK(dup2(out, STDOUT_FILENO) >= 0 && dup2(err, STDERR_FILENO) >= 0);
    close(out);
    close(err);
    CHECK(flushed == 0 && lseek(fileno(log), 0, SEEK_END) == 0);
    fclose(log);

    CHECK(ready && ready_without_handler && master.operational && received.count == 64);
    for (size_t i = 0; i < received.count; ++i) {
        const EcCanFrame* frame = &received.frames[i];
        CHECK(received.buses[i] == i / 8 && frame->id == i + 1);
        CHECK(frame->frame_flags == 0x06 && frame->len == 8 && frame->data[0] == 0x20);
    }
    CHECK(master.external_devices[0][7].batteries[0].has_state);
    return 0;
}

static int test_gateway_lrw(void) {
    EcMaster master = {0};
    master.initialized = true;
    master.domain_pd = output;
    master.slave_configs[0] = (ec_slave_config_t*) &master;
    master.layout.slave_count = 1;
    master.layout.slaves[0] = (EcSlavePdoLayout){.format = EC_SLAVE_FORMAT_CAN_FD_8_BUS,
                                                 .gateway = true,
                                                 .bus_count = 8,
                                                 .slots = {[7] = 1},
                                                 .pdo_size = 14};
    set_offset(&master.offsets[0].out_motor[0], 8);
    set_offset(&master.offsets[0].in_motor[0], 22);
    memset(output, 0, sizeof(output));
    memset(sent, 0, sizeof(sent));
    simulate_lrw = true;
    CHECK(ec_master_cycle(&master));
    const MotorConfig config = {.busId = 7};
    const MotorPackMsg packet = {.id = 57, .frame_flags = 6, .len = 8, .data = {12}};
    CHECK(ec_master_send_packet(&master, &config, 0, &packet));
    CHECK(ec_master_cycle(&master));
    CHECK(sent[8] == 57 && sent[12] == 6 && sent[13] == 8 && sent[14] == 12);
    CHECK(ec_master_cycle(&master));
    CHECK(memcmp(sent + 8, (uint8_t[14]){0}, 14) == 0);
    simulate_lrw = false;
    return 0;
}

int main(void) {
    CHECK(test_gateway_feedback() == 0);
    CHECK(test_gateway_lrw() == 0);
    CHECK(test_gateway_fd_tx() == 0);
    CHECK(test_2can_v2_cycle() == 0);
    EcMaster master = {0};
    master.initialized = true;
    master.domain_pd = output;
    master.slave_configs[0] = (ec_slave_config_t*) &master;
    master.layout.slave_count = 1;
    CHECK(ec_identify_pdo_layout(86, &master.layout.slaves[0]));
    master.offsets[0].out_motor_num = 0;
    master.offsets[0].out_can_ide = 1;
    for (size_t i = 0; i < 6; ++i) {
        EcMotorOffsets* out = &master.offsets[0].out_motor[i];
        EcMotorOffsets* in = &master.offsets[0].in_motor[i];
        out->id = (unsigned int) (2 + i * 14);
        out->frame_flags = out->id + 4;
        out->dlc = out->id + 5;
        in->id = out->id + 86;
        in->frame_flags = out->frame_flags + 86;
        in->dlc = out->dlc + 86;
        for (size_t j = 0; j < 8; ++j) {
            out->data[j] = out->id + 6 + (unsigned int) j;
            in->data[j] = out->data[j] + 86;
        }
    }
    MotorConfig startup_config = {0};
    MotorPackMsg startup_packet = {0};
    CHECK(!ec_master_send_packet(&master, &startup_config, 0, &startup_packet));
    domain.working_counter = 0;
    CHECK(!ec_master_cycle(&master));
    CHECK(!master.operational);
    domain.working_counter = 3;
    CHECK(ec_master_cycle(&master));
    observed.link_up = 0;
    memset(output, 0x55, 86);
    CHECK(!ec_master_cycle(&master));
    for (size_t i = 0; i < 86; ++i) {
        CHECK(sent[i] == 0);
    }
    observed.link_up = 1;
    observed.al_states = 4;
    configured.operational = 0;
    configured.al_state = 4;
    CHECK(!ec_master_cycle(&master));
    observed.al_states = 12;
    CHECK(!ec_master_cycle(&master));
    observed.al_states = 8;
    configured.operational = 1;
    configured.al_state = 8;
    observed.slaves_responding = 0;
    CHECK(!ec_master_cycle(&master));
    observed.slaves_responding = 1;
    domain.wc_state = EC_WC_INCOMPLETE;
    CHECK(!ec_master_cycle(&master));
    domain.wc_state = EC_WC_COMPLETE;
    CHECK(ec_master_cycle(&master));
    CHECK(master.operational);
    master.wkc_error_count = 0;
    master.wkc_error_iteration = 0;
    domain.wc_state = EC_WC_INCOMPLETE;
    for (int i = 0; i < 19; ++i) {
        CHECK(!ec_master_cycle(&master));
        CHECK(master.operational);
    }
    CHECK(!ec_master_cycle(&master));
    CHECK(!master.operational);
    MotorConfig config = {0};
    MotorPackMsg packet = {0};
    CHECK(!ec_master_send_packet(&master, &config, 0, &packet));
    for (int i = 0; i < 25; ++i) {
        CHECK(!ec_master_cycle(&master));
    }
    CHECK(master.wkc_error_count == 20);
    domain.wc_state = EC_WC_COMPLETE;
    CHECK(ec_master_cycle(&master));
    CHECK(master.operational);
    CHECK(master.wkc_error_count == 0);
    for (int i = 0; i < 19; ++i) {
        domain.wc_state = EC_WC_INCOMPLETE;
        CHECK(!ec_master_cycle(&master));
        domain.wc_state = EC_WC_COMPLETE;
        CHECK(ec_master_cycle(&master));
    }
    for (int i = 38; i < 100; ++i) {
        CHECK(ec_master_cycle(&master));
    }
    domain.wc_state = EC_WC_INCOMPLETE;
    CHECK(!ec_master_cycle(&master));
    CHECK(master.operational);
    CHECK(master.wkc_error_count == 1);
    domain.wc_state = EC_WC_COMPLETE;
    master.layout.slave_count = 2;
    observed.slaves_responding = 2;
    observed.al_states = 10;
    CHECK(ec_master_cycle(&master));
    configured.online = 0;
    CHECK(!ec_master_cycle(&master));
    configured.online = 1;
    CHECK(ec_master_cycle(&master));

    CHECK(test_can_fd_layout(336) == 0);
    CHECK(test_can_fd_layout(420) == 0);
    CHECK(test_can_fd_layout(896) == 0);
    CHECK(test_can_fd_layout(1120) == 0);
    return 0;
}
