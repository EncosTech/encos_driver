// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include "example_soem/ethercat_layer.h"

/** @brief 在修改 PDO 前校验整组配置，SOEM 的非网关时序目标在映射后再次核对。 */
bool ec_validate_adapter_configs(const EcLayoutTable* table, const EcAdapterConfig* configs,
                                 size_t count);
