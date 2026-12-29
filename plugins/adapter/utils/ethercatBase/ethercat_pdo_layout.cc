// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "ethercat_pdo_layout.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "adapter/adapter_extend.h"

namespace encos::ethercat {
namespace {

constexpr char kSlotsKey[] = "slots";
constexpr std::size_t kBlockEntries = 255;
constexpr std::size_t kChannelEntries = kPdoMaxSlots * kPdoEntriesPerSlot;
constexpr std::array<std::uint8_t, 4> kDefaultCounts{255, 255, 255, 115};

struct Direction {
    std::uint16_t assignment;
    std::uint16_t fixed;
    std::uint16_t custom;
    std::uint16_t data;
};

constexpr Direction kRx{0x1C12, 0x1600, 0x1610, 0x7010};
constexpr Direction kTx{0x1C13, 0x1A00, 0x1A10, 0x6000};

void ValidateRequests(const PdoRequests& requests) {
    for (const auto& [slave, overrides] : requests) {
        if (slave < 0 || std::any_of(overrides.begin(), overrides.end(), [](auto count) {
                return count > kPdoMaxSlots;
            })) {
            throw std::invalid_argument("Invalid EtherCAT PDO slot request");
        }
        if (std::all_of(overrides.begin(), overrides.end(), [](auto count) {
                return count == 0;
            })) {
            throw std::invalid_argument("EtherCAT slave " + std::to_string(slave) +
                                        " requires at least one enabled CAN channel");
        }
    }
}

[[noreturn]] void MappingError(std::uint16_t index, std::size_t subindex, const char* reason) {
    std::ostringstream message;
    message << "Invalid EtherCAT PDO mapping at 0x" << std::hex << index << ':' << std::dec
            << subindex << ": " << reason;
    throw std::runtime_error(message.str());
}

std::vector<std::uint16_t> ReadAssignment(const PdoSdo& sdo, std::uint16_t index) {
    const auto count = sdo.read(index, 0, 1);
    if (count > kPdoChannels) {
        MappingError(index, 0, "more than eight mappings");
    }
    std::vector<std::uint16_t> indices;
    for (std::uint8_t sub = 1; sub <= count; ++sub) {
        indices.push_back(static_cast<std::uint16_t>(sdo.read(index, sub, 2)));
    }
    return indices;
}

bool ValidBlockSlots(const PdoSlots& slots) {
    return (slots.front() == 8 || slots.front() == kPdoDefaultSlots) &&
           std::all_of(slots.begin(), slots.end(), [&](auto count) {
               return count == slots.front();
           });
}

bool ValidateAssignment(const Direction& direction, const std::vector<std::uint16_t>& indices) {
    const bool blocks = !indices.empty() && indices.front() == direction.fixed;
    if (blocks && indices.size() != 3 && indices.size() != kDefaultCounts.size()) {
        MappingError(direction.assignment, 0, "expected three or four consecutive PDO blocks");
    }
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const auto index = indices[i];
        if (blocks) {
            if (index != direction.fixed + i) {
                MappingError(direction.assignment, i + 1, "unexpected PDO block");
            }
        } else if (index < direction.custom || index >= direction.custom + kPdoChannels ||
                   (i && index <= indices[i - 1])) {
            MappingError(direction.assignment, i + 1, "unexpected or out-of-order PDO channel");
        }
    }
    return blocks;
}

PdoLayout ReadDirection(const PdoSdo& sdo, const Direction& direction,
                        const std::vector<std::uint16_t>& indices) {
    const bool blocks = ValidateAssignment(direction, indices);
    // 旧映射的 255 项分块可能切开一个槽，数据对象的子索引跨块连续。
    std::array<std::size_t, kPdoChannels> entries{};
    std::size_t last_channel = 0;
    for (const auto index : indices) {
        const auto count = sdo.read(index, 0, 1);
        if (!count || count > kBlockEntries ||
            (blocks && index != indices.back() && count != kBlockEntries) ||
            (!blocks && (count > kChannelEntries || count % kPdoEntriesPerSlot != 0))) {
            MappingError(index, 0, "invalid PDO mapping count");
        }
        for (std::size_t sub = 1; sub <= count; ++sub) {
            const auto entry = sdo.read(index, static_cast<std::uint8_t>(sub), 4);
            const auto object = entry >> 16;
            if (object < direction.data || object >= direction.data + kPdoChannels) {
                MappingError(index, sub, "invalid CAN data object");
            }
            const auto channel = object - direction.data;
            if (channel < last_channel || (!blocks && index != direction.custom + channel)) {
                MappingError(index, sub, "out-of-order or cross-channel mapping");
            }
            last_channel = channel;
            auto& field = entries[channel];
            const auto bits = field % kPdoEntriesPerSlot == 0 ? 32U : 8U;
            if (field >= kChannelEntries || ((entry >> 8) & 0xff) != field + 1 ||
                (entry & 0xff) != bits) {
                MappingError(index, sub, "invalid channel subindex or bit width");
            }
            ++field;
        }
    }

    PdoSlots slots{};
    for (std::size_t channel = 0; channel < slots.size(); ++channel) {
        if (entries[channel] % kPdoEntriesPerSlot != 0) {
            MappingError(direction.assignment, 0, "incomplete CAN slot");
        }
        slots[channel] = static_cast<std::uint8_t>(entries[channel] / kPdoEntriesPerSlot);
    }
    if (blocks && !ValidBlockSlots(slots)) {
        MappingError(direction.assignment, 0, "fixed blocks require eight or ten slots per CAN");
    }
    return MakePdoLayout(slots, blocks);
}

struct CountChange {
    std::uint16_t index;
    std::uint32_t before;
    std::uint32_t after;
};

std::vector<CountChange> PlanChanges(const PdoSdo& sdo, const PdoLayout& desired) {
    std::vector<CountChange> changes;
    for (const auto& direction : {kRx, kTx}) {
        for (std::size_t i = 0; i < kPdoChannels; ++i) {
            const auto index = static_cast<std::uint16_t>(direction.custom + i);
            const auto before = sdo.read(index, 0, 1);
            if (before > kChannelEntries || before % kPdoEntriesPerSlot != 0) {
                MappingError(index, 0, "cannot save invalid channel mapping count");
            }
            const auto slots = desired.uses_blocks ? kPdoMaxSlots : desired.slots[i];
            const auto after = static_cast<std::uint32_t>(slots * kPdoEntriesPerSlot);
            if (before != after) {
                changes.push_back({index, before, after});
            }
        }
        if (desired.uses_blocks) {
            for (std::size_t i = 0; i < kDefaultCounts.size(); ++i) {
                const auto index = static_cast<std::uint16_t>(direction.fixed + i);
                const auto count = sdo.read(index, 0, 1);
                if (count == 0) {
                    changes.push_back({index, count, kDefaultCounts[i]});
                } else if (count != kDefaultCounts[i]) {
                    MappingError(index, 0, "cannot save invalid fixed block size");
                }
            }
        }
    }
    return changes;
}

void ApplyLayout(const PdoSdo& sdo, const PdoLayout& layout,
                 const std::vector<CountChange>& changes, bool restore) {
    sdo.write(kRx.assignment, 0, 0, 1);
    sdo.write(kTx.assignment, 0, 0, 1);
    // 固件在写入 SI0 时校验预填条目，保留条目本身使回滚只需恢复计数和分配表。
    for (const auto& change : changes) {
        const auto target = restore ? change.before : change.after;
        sdo.write(change.index, 0, 0, 1);
        if (target != 0) {
            sdo.write(change.index, 0, target, 1);
        }
        if (sdo.read(change.index, 0, 1) != target) {
            MappingError(change.index, 0, "mapping count readback failed");
        }
    }
    std::uint8_t count = 0;
    const auto limit = layout.uses_blocks ? kDefaultCounts.size() : kPdoChannels;
    for (std::size_t i = 0; i < limit; ++i) {
        if (layout.uses_blocks || layout.slots[i] != 0) {
            ++count;
            for (const auto& direction : {kRx, kTx}) {
                const auto base = layout.uses_blocks ? direction.fixed : direction.custom;
                sdo.write(direction.assignment, count, static_cast<std::uint32_t>(base + i), 2);
            }
        }
    }
    if (count != 0) {
        sdo.write(kRx.assignment, 0, count, 1);
        sdo.write(kTx.assignment, 0, count, 1);
    }
    if (ReadPdoLayout(sdo) != layout) {
        throw std::runtime_error("EtherCAT PDO readback does not match requested layout");
    }
}

}  // namespace

bool operator==(const PdoLayout& lhs, const PdoLayout& rhs) {
    return lhs.slots == rhs.slots && lhs.offsets == rhs.offsets &&
           lhs.total_bytes == rhs.total_bytes && lhs.uses_blocks == rhs.uses_blocks;
}

bool operator!=(const PdoLayout& lhs, const PdoLayout& rhs) {
    return !(lhs == rhs);
}

PdoLayout MakePdoLayout(const PdoSlots& slots, bool uses_blocks) {
    if (uses_blocks && !ValidBlockSlots(slots)) {
        throw std::invalid_argument("Invalid 8CAN fixed block layout");
    }
    PdoLayout layout;
    layout.uses_blocks = uses_blocks;
    layout.slots = slots;
    for (std::size_t bus = 0; bus < slots.size(); ++bus) {
        if (slots[bus] > kPdoMaxSlots) {
            throw std::invalid_argument("Invalid 8CAN EtherCAT slot count for CAN" +
                                        std::to_string(bus));
        }
        layout.offsets[bus] = layout.total_bytes;
        layout.total_bytes += slots[bus] * kPdoSlotBytes;
    }
    return layout;
}

PdoLayout DefaultPdoLayout() {
    PdoSlots slots{};
    slots.fill(kPdoDefaultSlots);
    return MakePdoLayout(slots, true);
}

bool Is8CanGateway(std::uint32_t vendor, std::uint32_t product) {
    return vendor == 0x0000FFEA && product == 0x00000002;
}

PdoRequests ExtractPdoRequests(AdapterExtend& extend) {
    if (extend.Common().contains(kSlotsKey) || extend.Common().contains("pdo_slots")) {
        throw std::invalid_argument("EtherCAT slots must be configured per channel under buses");
    }
    PdoRequests requests;
    auto remaining = extend.Common();
    for (const auto& [slave, bus] : extend.DeclaredBuses()) {
        auto options = *extend.BusOverride(slave, bus);
        const auto key = std::to_string(slave) + ":" + std::to_string(bus);
        if (options.contains("pdo_slots")) {
            throw std::invalid_argument("Use slots under buses." + key);
        }
        const auto count = options.find(kSlotsKey);
        if (count != options.end()) {
            if (static_cast<std::size_t>(bus) >= kPdoChannels) {
                throw std::invalid_argument("EtherCAT 'slots' requires CAN0 through CAN7 at " +
                                            key);
            }
            if (!count->is_number_integer() || *count < 0 ||
                count->get<std::uint64_t>() > kPdoMaxSlots) {
                throw std::invalid_argument("EtherCAT buses." + key +
                                            ".slots must be an integer in [0, 20]");
            }
            if (*count == 0 && options.size() > 1) {
                throw std::invalid_argument("EtherCAT cannot set CAN timing on disabled bus " +
                                            key);
            }
            requests[slave][bus] = count->get<std::uint8_t>();
            options.erase(count);
            if (options.empty()) {
                continue;
            }
        }
        remaining["buses"][key] = options;
    }
    ValidateRequests(requests);
    if (!requests.empty()) {
        extend = AdapterExtend::Parse(remaining.dump());
    }
    return requests;
}

void RejectPdoUpdate(const AdapterExtend& extend) {
    const auto reject = [](const auto& fields) {
        if (fields.contains(kSlotsKey) || fields.contains("pdo_slots")) {
            throw std::invalid_argument("Changing EtherCAT 'slots' requires adapter recreation");
        }
    };
    reject(extend.Common());
    for (const auto& [slave, bus] : extend.DeclaredBuses()) {
        reject(*extend.BusOverride(slave, bus));
    }
}

PdoLayout ReadPdoLayout(const PdoSdo& sdo) {
    const auto rx = ReadAssignment(sdo, kRx.assignment);
    const auto tx = ReadAssignment(sdo, kTx.assignment);
    const auto output = ReadDirection(sdo, kRx, rx);
    const auto input = ReadDirection(sdo, kTx, tx);
    if (output != input) {
        throw std::runtime_error("EtherCAT RxPDO and TxPDO channel layouts or assignments differ");
    }
    return output;
}

void VerifyPdoAssignments(const PdoSdo& sdo, const PdoLayout& layout) {
    for (const auto& direction : {kRx, kTx}) {
        const auto indices = ReadAssignment(sdo, direction.assignment);
        if (ValidateAssignment(direction, indices) != layout.uses_blocks) {
            MappingError(direction.assignment, 0, "assignment type changed during mapping");
        }
        auto remaining = layout.total_bytes / kPdoSlotBytes * kPdoEntriesPerSlot;
        for (const auto index : indices) {
            const auto expected = layout.uses_blocks
                                      ? std::min(remaining, kBlockEntries)
                                      : layout.slots[index - direction.custom] * kPdoEntriesPerSlot;
            if (!expected || expected > remaining || sdo.read(index, 0, 1) != expected) {
                MappingError(index, 0, "mapping count changed during mapping");
            }
            remaining -= expected;
        }
        if (remaining) {
            MappingError(direction.assignment, 0, "incomplete assignment after mapping");
        }
    }
}

PdoConfiguration::PdoConfiguration(const PdoRequests& requests) : requests_(requests) {
    ValidateRequests(requests_);
}

PdoLayout PdoConfiguration::Discover(int slave, const PdoSdo& sdo, bool allow_changes) {
    if (!sdo.read || originals_.count(slave)) {
        throw std::invalid_argument("Missing or duplicate EtherCAT PDO access for slave " +
                                    std::to_string(slave));
    }
    const auto original = ReadPdoLayout(sdo);
    if (!allow_changes && !original.uses_blocks) {
        throw std::runtime_error("Invalid assignment on fixed 8CAN gateway at slave " +
                                 std::to_string(slave));
    }
    // 三块分配是旧版固定 8 槽。四块分配也可能来自动态网关，只有需要更改时才探测逐通道对象。
    const bool fixed_eight = original.uses_blocks && original.slots.front() == 8;
    const auto defaults = DefaultPdoLayout();
    auto slots = fixed_eight ? original.slots : defaults.slots;
    const auto request = requests_.find(slave);
    if (request != requests_.end()) {
        for (std::size_t bus = 0; bus < slots.size(); ++bus) {
            slots[bus] = request->second[bus].value_or(slots[bus]);
        }
    }
    if (slots == original.slots) {
        originals_.emplace(slave, original);
        return original;
    }
    if (!allow_changes || fixed_eight) {
        throw std::invalid_argument("Cannot change fixed 8CAN PDO slot counts at slave " +
                                    std::to_string(slave));
    }
    if (!sdo.write) {
        throw std::invalid_argument("Missing EtherCAT PDO write access for slave " +
                                    std::to_string(slave));
    }
    originals_.emplace(slave, original);
    const auto target = slots == defaults.slots ? defaults : MakePdoLayout(slots);
    pending_.emplace(slave, Pending{sdo, target});
    return target;
}

const PdoLayout& PdoConfiguration::Original(int slave) const {
    return originals_.at(slave);
}

bool PdoConfiguration::HasChanges(int slave) const {
    return pending_.count(slave) != 0;
}

void PdoConfiguration::Apply() {
    for (const auto& [slave, overrides] : requests_) {
        if (!originals_.count(slave)) {
            throw std::invalid_argument("EtherCAT 'slots' requires an 8CAN gateway at slave " +
                                        std::to_string(slave));
        }
    }
    struct Plan {
        int slave;
        std::vector<CountChange> changes;
    };
    std::vector<Plan> plans;
    for (const auto& [slave, pending] : pending_) {
        // 写入前先确认所有需变更的网关都有完整的逐通道映射对象。
        plans.push_back({slave, PlanChanges(pending.sdo, pending.target)});
    }
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const auto& plan = plans[i];
        try {
            const auto& pending = pending_.at(plan.slave);
            ApplyLayout(pending.sdo, pending.target, plan.changes, false);
        } catch (const std::exception& error) {
            std::ostringstream message;
            message << "EtherCAT PDO configuration failed at slave " << plan.slave << ": "
                    << error.what();
            for (std::size_t j = i + 1; j > 0; --j) {
                const auto& undo = plans[j - 1];
                try {
                    ApplyLayout(pending_.at(undo.slave).sdo, Original(undo.slave), undo.changes,
                                true);
                } catch (const std::exception& rollback) {
                    message << "; rollback failed at slave " << undo.slave << ": "
                            << rollback.what();
                }
            }
            throw std::runtime_error(message.str());
        }
    }
    pending_.clear();
}

}  // namespace encos::ethercat
