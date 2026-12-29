// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include "example_igh/ethercat_layer.h"

/** @brief 在修改 PDO 前校验整组配置。 */
bool ec_validate_adapter_configs(const EcLayoutTable* table, const EcAdapterConfig* configs,
                                 size_t count);
