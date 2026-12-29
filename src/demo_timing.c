// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "example_igh/demo_timing.h"

#include <errno.h>
#include <stdint.h>

enum {
    kNanosecondsPerSecond = 1000000000L,
    kNanosecondsPerMicrosecond = 1000L,
};

void demo_timespec_add_us(struct timespec* time_point, long period_us) {
    if (time_point == NULL || period_us <= 0) {
        return;
    }

    time_point->tv_sec += period_us / 1000000L;
    time_point->tv_nsec += (period_us % 1000000L) * kNanosecondsPerMicrosecond;
    if (time_point->tv_nsec >= kNanosecondsPerSecond) {
        time_point->tv_nsec -= kNanosecondsPerSecond;
        ++time_point->tv_sec;
    }
}

static int64_t to_ns(const struct timespec* value) {
    return (int64_t) value->tv_sec * kNanosecondsPerSecond + value->tv_nsec;
}

bool demo_wait_for_cycle(struct timespec* node, long period_us, const struct timespec* deadline) {
    if (node == NULL || period_us <= 0 || period_us > INT64_MAX / kNanosecondsPerMicrosecond) {
        return false;
    }
    const int64_t period = (int64_t) period_us * kNanosecondsPerMicrosecond;
    const int64_t tolerance = period_us < 1000 ? period / 10 : 100 * kNanosecondsPerMicrosecond;
    const int64_t limit = deadline == NULL ? INT64_MAX : to_ns(deadline);
    int64_t target = to_ns(node);
    bool slept = false;
    for (;;) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 || to_ns(&now) >= limit) {
            return false;
        }
        bool missed_wake = false;
        if (to_ns(&now) >= target) {
            // 跨过多个节点时只考察最近的一拍，始终沿用原来的时间基准。
            const int64_t late = (to_ns(&now) - target) % period;
            target = to_ns(&now) - late;
            if (late <= tolerance) {
                node->tv_sec = target / kNanosecondsPerSecond;
                node->tv_nsec = target % kNanosecondsPerSecond;
                return true;
            }
            if (period > INT64_MAX - target) {
                return false;
            }
            target += period;
            missed_wake = slept;
        }

        // 晚醒跳拍后，把下一次长等待分成两段，减少连续深睡晚醒。仍在原节点复核。
        int64_t wake = target < limit ? target : limit;
        if (missed_wake && target < limit && target - to_ns(&now) > 2 * tolerance) {
            wake -= 2 * tolerance;
        }
        const struct timespec when = {.tv_sec = wake / kNanosecondsPerSecond,
                                      .tv_nsec = wake % kNanosecondsPerSecond};
        const int error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &when, NULL);
        slept = error == 0;
        if (error != 0 && error != EINTR) {
            return false;
        }
    }
}

void demo_wait_until_next_cycle(struct timespec* next_cycle, long period_us) {
    demo_timespec_add_us(next_cycle, period_us);
    (void) demo_wait_for_cycle(next_cycle, period_us, NULL);
}
