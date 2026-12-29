// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <time.h>

static long long elapsed_us;
static int test_clock_gettime(clockid_t clock_id, struct timespec* time) {
    if (clock_id != CLOCK_MONOTONIC) {
        return -1;
    }
    time->tv_sec = elapsed_us / 1000000;
    time->tv_nsec = (elapsed_us % 1000000) * 1000;
    return 0;
}

#define clock_gettime test_clock_gettime
#define main demo_main
#include "../examples/main.c"
#undef main
#undef clock_gettime

static bool ready;
static unsigned int startup_delay;
static bool sparse_gateway;
static bool fail_command_cycle;
static bool config_seen;
static unsigned int sent;

bool __wrap_ec_master_open_with_configs(EcMaster* master, const char* name,
                                        const EcAdapterConfig* configs, size_t count) {
    (void) name;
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
    if (startup_delay) {
        --startup_delay;
        master->operational = false;
        return false;
    }
    master->operational = ready;
    return master->operational;
}
bool __wrap_ec_master_send_packet(EcMaster* master, const MotorConfig* config, uint16_t slot,
                                  const MotorPackMsg* packet) {
    (void) master;
    (void) config;
    (void) slot;
    (void) packet;
    ++sent;
    if (fail_command_cycle) {
        ready = false;
    }
    return true;
}
void __wrap_ec_master_close(EcMaster* master) {
    (void) master;
}
void __wrap_demo_wait_until_next_cycle(struct timespec* next_cycle, long period_us) {
    (void) next_cycle;
    elapsed_us += period_us;
}
int main(void) {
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
    if (demo_main(11, motor) != 0 || elapsed_us - started != (5002 + kDemoCycleCount) * 1000LL ||
        demo_main(5, imu) != 0 || sent != initial_sends + 1) {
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
    motor[5] = "65536";
    imu[4] = "2junk";
    if (demo_main(11, motor) != 2 || demo_main(5, imu) != 2 || sent != initial_sends + 1) {
        fprintf(stderr, "An invalid target was converted to another CAN channel or slot.\n");
        return 1;
    }
    motor[5] = "19";
    fail_command_cycle = true;
    if (demo_main(11, motor) != 1 || sent != initial_sends + 2) {
        fprintf(stderr, "A failed 8CAN command cycle was not reported.\n");
        return 1;
    }
    return 0;
}
