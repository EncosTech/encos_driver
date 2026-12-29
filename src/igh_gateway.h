// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include "gateway_pdo.h"

/** @brief 检查 SII、PRE-OP 和目标 FMMU 长度，不修改从站。 */
bool igh_discover_gateway(EcMaster* master, uint16_t slave, const ec_slave_info_t* info,
                          const EcAdapterConfig* configs, size_t count, EcGatewayPlan* plan);

/** @brief 将确认过的槽位布局注册到 IgH 域，返回两方向首字节偏移。 */
bool igh_register_gateway(EcMaster* master, uint16_t slave, bool changing, int* output, int* input);

/** @brief 所有主站侧注册成功后再修改网关，并回读配置。 */
bool igh_apply_gateways(EcMaster* master, EcGatewayPlan* plans);

/** @brief 启动和恢复时以异步请求复核实际分配表，未完成前只允许空输出。 */
bool igh_gateways_ready(EcMaster* master, bool link_ready);
