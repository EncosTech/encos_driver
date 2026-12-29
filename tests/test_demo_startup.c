// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <errno.h>
#include <time.h>

static long long elapsed_us;
static unsigned sleep_late_us;
static unsigned late_long_sleeps;
static int sleep_error;
static long long enqueue_cost_us;
static long long startup_cost_us;
static long long exchange_times[5];
static unsigned exchanges;
static unsigned fail_from;
static unsigned fail_until;

int __wrap_clock_gettime(clockid_t clock_id, struct timespec* time) {
    if (clock_id != CLOCK_MONOTONIC) {
        return -1;
    }
    time->tv_sec = elapsed_us / 1000000;
    time->tv_nsec = (elapsed_us % 1000000) * 1000;
    return 0;
}

#define main demo_main
#include "../examples/main.c"
#undef main

static bool ready;
static unsigned int startup_delay;
static bool sparse_gateway;
static bool config_seen;
static unsigned int sent;

static EcMasterOptions opened_options;
static int requested_priority;
static bool deny_fifo;
static unsigned int opens, closes, cycles, fifo_calls;
static unsigned int failing_cycle;

int __wrap_sched_setscheduler(pid_t pid, int policy, const struct sched_param* param) {
    ++fifo_calls;
    if (cycles != 0 || pid != 0 || policy != SCHED_FIFO || deny_fifo) {
        errno = EPERM;
        return -1;
    }
    requested_priority = param->sched_priority;
    return 0;
}

bool __wrap_ec_master_open_with_configs(EcMaster* master, const char* name,
                                        const EcAdapterConfig* configs, size_t count,
                                        const EcMasterOptions* options) {
    ++opens;
    cycles = 0;
    fifo_calls = 0;
    requested_priority = 0;
    opened_options = *options;
    (void) name;
    exchanges = 0;
    memset(master, 0, sizeof(*master));
    master->layout.slave_count = 1;
    if (sparse_gateway) {
        master->layout.slaves[0] = (EcSlavePdoLayout){
            .format = EC_SLAVE_FORMAT_CAN_FD_8_BUS,
            .bus_count = 8,
            .pdo_size = 420,
            .gateway = true,
            .slots = {10, 0, 20},
            .offsets = {0, 140, 140, 420, 420, 420, 420, 420},
        };
    } else {
        (void) ec_identify_pdo_layout(86, &master->layout.slaves[0]);
    }
    config_seen = configs == NULL && count == 0;
    return true;
}
bool __wrap_ec_master_cycle(EcMaster* master) {
    if (exchanges < sizeof(exchange_times) / sizeof(exchange_times[0])) {
        exchange_times[exchanges] = elapsed_us;
    }
    ++exchanges;
    if (exchanges == 1) {
        elapsed_us += startup_cost_us;
    }
    if (fail_from && exchanges >= fail_from && exchanges <= fail_until) {
        master->operational = false;
        return false;
    }
    if (startup_delay) {
        --startup_delay;
        master->operational = false;
        return false;
    }
    ++cycles;
    master->operational = ready && cycles != failing_cycle;
    return master->operational;
}
bool __wrap_ec_master_send_packet(EcMaster* master, const MotorConfig* config, uint16_t slot,
                                  const MotorPackMsg* packet) {
    (void) master;
    (void) config;
    (void) slot;
    (void) packet;
    ++sent;
    elapsed_us += enqueue_cost_us;
    return ready;
}
void __wrap_ec_master_close(EcMaster* master) {
    ++closes;
    (void) master;
}

int __wrap_clock_nanosleep(clockid_t id, int flags, const struct timespec* target,
                           struct timespec* remaining) {
    (void) remaining;
    if (id != CLOCK_MONOTONIC || flags != TIMER_ABSTIME || target->tv_nsec < 0 ||
        target->tv_nsec >= 1000000000L) {
        return EINVAL;
    }
    if (sleep_error) {
        const int error = sleep_error;
        sleep_error = 0;
        return error;
    }
    const long long requested_us = target->tv_sec * 1000000LL + target->tv_nsec / 1000;
    if (late_long_sleeps && requested_us - elapsed_us > 500) {
        --late_long_sleeps;
        sleep_late_us = 125;
    }
    elapsed_us = requested_us + sleep_late_us;
    sleep_late_us = 0;
    return 0;
}

static bool check_timing(void) {
    const struct {
        long period_us;
        long long now_us;
        unsigned oversleep_us;
        long long expected_us;
        long long expected_node;
    } cases[] = {
        {1000, 1030, 0, 1030, 1000},
        {1000, 1100, 0, 1100, 1000},
        {1000, 1101, 0, 2000, 2000},
        {1000, 2030, 0, 2030, 2000},
        {1000, 2700, 0, 3000, 3000},
        {1000, 0, 101, 2000, 2000},
        {1000, 0, 1030, 2030, 2000},
        {2000, 2101, 0, 4000, 4000},
        {5000, 5100, 0, 5100, 5000},
        {5000, 5101, 0, 10000, 10000},
        {500, 550, 0, 550, 500},
        {500, 551, 0, 1000, 1000},
        {1000, 1000500, 0, 1001000, 1001000},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        elapsed_us = cases[i].now_us;
        sleep_late_us = cases[i].oversleep_us;
        struct timespec node = {.tv_nsec = cases[i].period_us * 1000};
        if (!demo_wait_for_cycle(&node, cases[i].period_us, NULL) ||
            elapsed_us != cases[i].expected_us ||
            node.tv_sec * 1000000LL + node.tv_nsec / 1000 != cases[i].expected_node) {
            return false;
        }
        demo_wait_until_next_cycle(&node, cases[i].period_us);
        if (elapsed_us != cases[i].expected_node + cases[i].period_us) {
            return false;
        }
    }
    elapsed_us = 0;
    struct timespec node = {.tv_nsec = 1000000};
    // 长等待连续晚醒 125 µs。第 1 拍跳过，第 2 拍分段等待后准点执行。
    late_long_sleeps = 26;
    if (!demo_wait_for_cycle(&node, 1000, NULL) || elapsed_us != 2000 || node.tv_nsec != 2000000 ||
        late_long_sleeps != 24) {
        return false;
    }
    late_long_sleeps = 0;
    node.tv_nsec = 1000000;
    elapsed_us = 0;
    sleep_error = EINTR;
    if (!demo_wait_for_cycle(&node, 1000, NULL) || elapsed_us != 1000) {
        return false;
    }
    const struct timespec deadline = {.tv_nsec = 1500000};
    demo_timespec_add_us(&node, 1000);
    return !demo_wait_for_cycle(&node, 1000, &deadline) && elapsed_us == 1500;
}

int main(void) {
    if (!check_timing()) {
        fprintf(stderr, "Fixed-cycle timing failed.\n");
        return 1;
    }
    char* motor[] = {"demo", "0", "spd", "0", "0", "0", "11", "2", "1.0", "2.0", "1"};
    char* imu[] = {"demo", "0", "imu-monitor", "0", "0"};
    if (demo_main(11, motor) != 1 || !config_seen || sent != 0 || demo_main(5, imu) != 1 ||
        !config_seen) {
        fprintf(stderr, "Startup failure was not reported.\n");
        return 1;
    }
    ready = true;
    if (demo_main(11, motor) != 0 || sent != 1 || demo_main(5, imu) != 0 || !config_seen) {
        fprintf(stderr, "Successful startup failed.\n");
        return 1;
    }
    if (fifo_calls != 0 || opened_options.sync_mode != EC_SYNC_SM ||
        opened_options.cycle_period_us != 1000) {
        return 1;
    }

    char* dc_imu[] = {
        "demo",   "0",           "--sync", "dc", "--period-us", "2000", "--sync0-shift-ns",
        "-50000", "imu-monitor", "0",      "0"};
    char* dc_motor[] = {"demo", "0", "--sync", "dc", "--rt-priority", "70", "spd", "0",
                        "0",    "0", "11",     "2",  "1.0",           "2.0"};
    const long long imu_start = elapsed_us;
    if (demo_main(11, dc_imu) != 0 || requested_priority != 80 || fifo_calls != 1 ||
        opened_options.sync_mode != EC_SYNC_DC || opened_options.cycle_period_us != 2000 ||
        opened_options.sync0_shift_ns != -50000 ||
        elapsed_us - imu_start != (kDemoCycleCount - 1) * 2000LL || demo_main(14, dc_motor) != 0 ||
        requested_priority != 70 || fifo_calls != 1 || sent != 2) {
        fprintf(stderr, "DC scheduling or options incorrect.\n");
        return 1;
    }
    deny_fifo = true;
    if (demo_main(14, dc_motor) != 1 || cycles != 0 || sent != 2 || opens != closes ||
        demo_main(11, dc_imu) != 1 || cycles != 0 || opens != closes) {
        fprintf(stderr, "FIFO failure did not abort the demo.\n");
        return 1;
    }
    dc_motor[5] = "0";
    if (demo_main(14, dc_motor) != 0 || fifo_calls != 0 || sent != 3) {
        return 1;
    }
    const unsigned int previous_sends = sent;
    failing_cycle = 2;
    if (demo_main(14, dc_motor) != 1 || sent != previous_sends + 1 || opens != closes) {
        fprintf(stderr, "A failed motor command cycle was not reported.\n");
        return 1;
    }
    const unsigned int previous_opens = opens;
    dc_motor[5] = "100";
    if (demo_main(14, dc_motor) != 2) {
        return 1;
    }
    dc_imu[7] = "2000000";
    if (demo_main(11, dc_imu) != 2) {
        return 1;
    }
    dc_imu[7] = "0";
    dc_imu[3] = "sm";
    if (demo_main(11, dc_imu) != 2) {
        return 1;
    }
    dc_imu[3] = "dc";
    dc_imu[5] = "4294968";
    if (demo_main(11, dc_imu) != 2 || opens != previous_opens) {
        return 1;
    }
    failing_cycle = 0;
    sparse_gateway = true;
    const unsigned int initial_sends = sent;
    motor[4] = imu[4] = "1";
    if (demo_main(11, motor) != 1 || demo_main(5, imu) != 2 || sent != initial_sends) {
        fprintf(stderr, "A disabled CAN channel was accepted.\n");
        return 1;
    }
    motor[4] = imu[4] = "2";
    motor[5] = "20";
    if (demo_main(11, motor) != 1 || sent != initial_sends) {
        fprintf(stderr, "A slot beyond the last physical CAN2 slot was accepted.\n");
        return 1;
    }
    motor[5] = "19";
    startup_delay = 5001;
    const long long started = elapsed_us;
    if (demo_main(11, motor) != 0 ||
        elapsed_us - started != (5002 + kDemoCycleCount - 1) * 1000LL || demo_main(5, imu) != 0 ||
        sent != initial_sends + 1) {
        fprintf(stderr, "The last slot of physical CAN2 was rejected.\n");
        return 1;
    }
    startup_delay = 30001;
    const long long waiting = elapsed_us;
    if (demo_main(5, imu) != 1 || elapsed_us - waiting != 30000000 || sent != initial_sends + 1) {
        fprintf(stderr, "8CAN startup timeout was not enforced.\n");
        return 1;
    }
    startup_delay = 0;
    startup_cost_us = 30000001;
    if (demo_main(11, motor) != 1 || exchanges != 1 || sent != initial_sends + 1) {
        fprintf(stderr, "A late OP result allowed a motor command after startup timeout.\n");
        return 1;
    }
    startup_cost_us = 0;
    motor[5] = "65536";
    imu[4] = "2junk";
    if (demo_main(11, motor) != 2 || demo_main(5, imu) != 2 || sent != initial_sends + 1) {
        fprintf(stderr, "An invalid target was converted to another CAN channel or slot.\n");
        return 1;
    }
    dc_motor[5] = "0";
    dc_motor[8] = "2";
    dc_motor[9] = "19";
    if (demo_main(14, dc_motor) != 0 || sent != initial_sends + 2 ||
        opened_options.sync_mode != EC_SYNC_DC || opens != closes) {
        fprintf(stderr, "DC mode failed on the sparse gateway.\n");
        return 1;
    }
    imu[4] = "2";
    motor[5] = "19";
    const unsigned before = sent;
    const long long base = elapsed_us;
    // 入队过程错过第 1 拍，再模拟第 2 拍晚醒 101 µs。命令应只在第 3 拍交换一次。
    enqueue_cost_us = 1101;
    sleep_late_us = 101;
    if (demo_main(11, motor) != 0 || sent != before + 1 || exchange_times[0] != base ||
        exchange_times[1] != base + 3000 || exchange_times[2] != base + 4000 ||
        exchanges != 1 + kDemoCycleCount) {
        fprintf(stderr, "Overdue cycles consumed or replayed a command.\n");
        return 1;
    }
    enqueue_cost_us = 0;
    fail_from = 3;
    fail_until = 10;
    if (demo_main(11, motor) != 0 || sent != before + 2 || demo_main(5, imu) != 0) {
        fprintf(stderr, "Recovered exchange failed or replayed a command.\n");
        return 1;
    }
    fail_until = kDemoCycleCount + 1;
    if (demo_main(11, motor) != 1 || sent != before + 3 || demo_main(5, imu) != 1) {
        fprintf(stderr, "Sustained link failure was not reported.\n");
        return 1;
    }
    fail_from = 0;
    sleep_error = EINVAL;
    if (demo_main(5, imu) != 1 || exchanges != 1) {
        fprintf(stderr, "Clock failure did not stop the demo.\n");
        return 1;
    }
    return 0;
}
