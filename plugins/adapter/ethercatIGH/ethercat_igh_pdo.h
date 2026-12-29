// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <ecrt.h>
#include <vector>

#include "ethercat_pdo_layout.h"

namespace encos::ethercat::igh {

/** @brief 本机 IgH 只在 FMMU 之间分割数据报，一个 SM 对应的 FMMU 必须放得下。 */
inline constexpr std::size_t kMaxFmmuBytes = 1486;

struct Mapping {
    std::uint16_t index;
    std::vector<ec_pdo_entry_info_t> entries;
};

/** @brief 用于 OP 后校验内核重放的分配表与生效映射计数。 */
struct ExpectedSdo {
    std::uint16_t index;
    std::uint8_t subindex;
    std::uint8_t size;
    std::uint16_t value;
};

/** @brief 在写入从站和注册 domain 之前，拒绝无法整块传输的 PDO。 */
void CheckFmmuSize(const PdoLayout& layout);

/** @brief 按生效的连续分块或逐通道分配构造一个方向的 SM 描述，保留物理通道号。 */
std::vector<Mapping> BuildMappings(const PdoLayout& layout, ec_direction_t direction);

/** @brief 生成单个方向的 SDO 回读清单，校验分配表与逐对象的条目数。 */
std::vector<ExpectedSdo> ExpectedAssignments(const std::vector<Mapping>& mappings,
                                             ec_direction_t direction);

}  // namespace encos::ethercat::igh
