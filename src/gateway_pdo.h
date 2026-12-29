// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include "example_soem/ethercat_layer.h"

/** @brief 从站从 0 编号，主站回调负责小端转换并校验传输长度。 */
typedef struct {
    void* context;
    bool (*read)(void* context, uint16_t slave, uint16_t index, uint8_t sub, uint8_t size,
                 uint32_t* value);
    bool (*write)(void* context, uint16_t slave, uint16_t index, uint8_t sub, uint8_t size,
                  uint32_t value);
} EcGatewaySdo;

typedef struct {
    uint16_t index;
    uint8_t before;
    uint8_t after;
} EcMappingChange;

/** @brief 单个网关的 PRE-OP 修改计划。仅改计数和分配表，保留预填的映射条目。 */
typedef struct {
    EcSlavePdoLayout original;
    EcSlavePdoLayout target;
    EcMappingChange changes[2 * (8 + 4)];
    size_t change_count;
    bool pending;
} EcGatewayPlan;

bool ec_is_gateway(uint32_t vendor, uint32_t product);

/** @brief 只读校验当前生效的双向映射，按物理通道配置计算目标布局并预检修改。 */
bool ec_gateway_discover(const EcGatewaySdo* sdo, uint16_t slave, const EcAdapterConfig* configs,
                         size_t count, EcSlavePdoLayout* layout, EcGatewayPlan* plan);

/** @brief 按从站编号应用已预检的计划并回读，失败时逆序恢复。非网关的计划应清零。 */
bool ec_gateway_apply(const EcGatewaySdo* sdo, EcGatewayPlan* plans, size_t count);

/** @brief 主站完成映射后复核分配表与每个生效映射的条目数。 */
bool ec_gateway_verify(const EcGatewaySdo* sdo, uint16_t slave, const EcSlavePdoLayout* layout);
