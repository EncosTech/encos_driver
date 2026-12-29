// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <stdbool.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 将 timespec 时间点增加指定的微秒数
 * @param[in,out] time_point 时间指针，会被原地修改
 * @param[in] period_us 要增加的微秒数
 */
void demo_timespec_add_us(struct timespec* time_point, long period_us);

/**
 * @brief 等待可执行的固定周期节点，超过容差时跳过过期节点。
 * @param[in,out] node 本次候选节点，成功时返回实际选用的单调时钟节点。
 * @param[in] period_us 周期时长（微秒）。
 * @param[in] deadline 单调时钟的等待截止时间，传 NULL 不限制。
 * @return 在有效节点上返回 true，遇到时钟错误、无效参数或超时返回 false。
 */
bool demo_wait_for_cycle(struct timespec* node, long period_us, const struct timespec* deadline);

/**
 * @brief 等待直到下一个周期
 * @param[in,out] next_cycle 下一个周期的时间点，会被更新为下一个周期
 * @param[in] period_us 周期时长（微秒）
 */
void demo_wait_until_next_cycle(struct timespec* next_cycle, long period_us);

#ifdef __cplusplus
}
#endif
