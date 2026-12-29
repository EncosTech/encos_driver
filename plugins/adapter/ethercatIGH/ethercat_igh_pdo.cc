// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "ethercat_igh_pdo.h"

#include <stdexcept>
#include <string>

namespace encos::ethercat::igh {

void CheckFmmuSize(const PdoLayout& layout) {
    if (layout.total_bytes == 0) {
        throw std::invalid_argument("EthercatIGH requires a nonempty gateway PDO");
    }
    if (layout.total_bytes > kMaxFmmuBytes) {
        throw std::runtime_error("EthercatIGH cannot split a single FMMU of " +
                                 std::to_string(layout.total_bytes) +
                                 " bytes. Limit is 1486 bytes (106 CAN slots). Use Ethercat/SOEM "
                                 "for larger layouts.");
    }
}

std::vector<Mapping> BuildMappings(const PdoLayout& layout, ec_direction_t direction) {
    CheckFmmuSize(layout);
    const unsigned data_base = direction == EC_DIR_OUTPUT ? 0x7010 : 0x6000;
    const unsigned mapping_base = direction == EC_DIR_OUTPUT ? 0x1600 : 0x1a00;
    std::vector<Mapping> mappings;
    for (std::size_t channel = 0; channel < layout.slots.size(); ++channel) {
        const auto count = layout.slots[channel] * kPdoEntriesPerSlot;
        if (count == 0) {
            continue;
        }
        if (!layout.uses_blocks) {
            mappings.push_back({static_cast<std::uint16_t>(mapping_base + 0x10 + channel), {}});
        }
        for (std::size_t entry = 0; entry < count; ++entry) {
            // 三块和四块布局均按 255 个条目切分，一个 CAN 槽可能跨越两个映射对象。
            if (layout.uses_blocks && (mappings.empty() || mappings.back().entries.size() == 255)) {
                mappings.push_back(
                    {static_cast<std::uint16_t>(mapping_base + mappings.size()), {}});
            }
            mappings.back().entries.push_back(
                {static_cast<std::uint16_t>(data_base + channel),
                 static_cast<std::uint8_t>(entry + 1),
                 static_cast<std::uint8_t>(entry % kPdoEntriesPerSlot == 0 ? 32 : 8)});
        }
    }
    return mappings;
}

std::vector<ExpectedSdo> ExpectedAssignments(const std::vector<Mapping>& mappings,
                                             ec_direction_t direction) {
    const std::uint16_t assignment = direction == EC_DIR_OUTPUT ? 0x1c12 : 0x1c13;
    std::vector<ExpectedSdo> checks{
        {assignment, 0, 1, static_cast<std::uint16_t>(mappings.size())}};
    std::uint8_t subindex = 1;
    for (const auto& mapping : mappings) {
        checks.push_back({assignment, subindex++, 2, mapping.index});
        checks.push_back({mapping.index, 0, 1, static_cast<std::uint16_t>(mapping.entries.size())});
    }
    return checks;
}

}  // namespace encos::ethercat::igh
