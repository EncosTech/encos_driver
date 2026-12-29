// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "ethercat_igh_pdo.h"

#include <algorithm>
#include <chrono>
#include <gtest/gtest.h>
#include <stdexcept>

#include "ethercat_igh_handle.h"

class EthercatIGHHandleTestAccess {
public:
    EthercatIGHHandle handle{encos::CreateLogger("ethercat_igh_test", encos::LogLevel::Off)};

    void Attach(std::uint8_t* domain, const std::vector<ethercat::PdoLayout>& layouts) {
        std::vector<EthercatIGHHandle::SlaveConfig> configs;
        for (const auto& layout : layouts) {
            configs.push_back(EthercatIGHHandle::GatewayConfig(layout));
        }
        AttachMapped(domain, std::move(configs));
    }

    void AttachMixed(std::uint8_t* domain, const ethercat::PdoLayout& gateway) {
        AttachMapped(domain, {EthercatIGHHandle::ClassifyOutputPdoSize(84, 84),
                              EthercatIGHHandle::GatewayConfig(gateway),
                              EthercatIGHHandle::ClassifyOutputPdoSize(420, 420)});
    }

    void AttachMapped(std::uint8_t* domain, std::vector<EthercatIGHHandle::SlaveConfig> configs) {
        handle.domain_pd_ = domain;
        handle.slave_count_ = configs.size();
        handle.slave_offsets_.resize(configs.size());
        unsigned position = 0;
        for (std::size_t i = 0; i < configs.size(); ++i) {
            auto& offsets = handle.slave_offsets_[i];
            offsets.mapped_output = position;
            position += static_cast<unsigned>(configs[i].message_size);
            offsets.mapped_input = position;
            position += static_cast<unsigned>(configs[i].message_size);
        }
        handle.ReplaceSlaveConfigs(std::move(configs));
        handle.running_ = true;
        handle.in_operational_ = true;
        handle.domain_state_.wc_state = EC_WC_COMPLETE;
        handle.master_state_.link_up = true;
        handle.master_state_.al_states = EC_AL_STATE_OP;
    }

    void Exchange() {
        EthercatOutputFrame frame;
        if (handle.PrepareNextFrame(frame)) {
            handle.WriteOutputs(frame);
        } else {
            handle.ClearOutputs();
        }
    }

    MotorMessages Read() {
        return handle.ReadInputs(std::chrono::milliseconds(5));
    }
};

namespace encos::ethercat::igh {
namespace {

TEST(EthercatIghPdo, KeepsDefaultBlocksSeparateFromEqualSizeSparsePdos) {
    const auto fixed = MakePdoLayout({10, 10, 10, 10, 10, 10, 10, 10}, true);
    const auto sparse = MakePdoLayout({20, 0, 20, 0, 20, 0, 20, 0});
    ASSERT_EQ(fixed.total_bytes, sparse.total_bytes);
    const auto blocks = BuildMappings(fixed, EC_DIR_OUTPUT);
    const auto channels = BuildMappings(sparse, EC_DIR_OUTPUT);
    ASSERT_EQ(blocks.size(), 4);
    ASSERT_EQ(channels.size(), 4);
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(blocks[i].index, 0x1600 + i);
        ASSERT_EQ(blocks[i].entries.size(), i < 3 ? 255 : 115);
        EXPECT_EQ(channels[i].index, 0x1610 + 2 * i);
        ASSERT_EQ(channels[i].entries.size(), 220);
        EXPECT_EQ(channels[i].entries.back().index, 0x7010 + 2 * i);
        EXPECT_EQ(channels[i].entries.back().subindex, 220);
    }
    EXPECT_EQ(blocks[1].entries.front().index, 0x7012);
    EXPECT_EQ(blocks[1].entries.front().subindex, 36);
    EXPECT_EQ(blocks[1].entries.front().bit_length, 8);
    EXPECT_EQ(blocks[3].entries.back().index, 0x7017);
    EXPECT_EQ(blocks[3].entries.back().subindex, 110);
}

TEST(EthercatIghPdo, PreservesBlockOrChannelAssignmentWithIdenticalSlotCounts) {
    for (const auto& slots : {PdoSlots{8, 8, 8, 8, 8, 8, 8, 8}, DefaultPdoLayout().slots}) {
        const auto blocks = MakePdoLayout(slots, true);
        const auto channels = MakePdoLayout(slots);
        ASSERT_EQ(blocks.total_bytes, channels.total_bytes);
        for (const auto direction : {EC_DIR_OUTPUT, EC_DIR_INPUT}) {
            const auto base = direction == EC_DIR_OUTPUT ? 0x1600U : 0x1a00U;
            const auto fixed = BuildMappings(blocks, direction);
            ASSERT_EQ(fixed.size(), slots[0] == 8 ? 3U : 4U);
            EXPECT_EQ(fixed.back().entries.size(), slots[0] == 8 ? 194U : 115U);
            const auto per_channel = BuildMappings(channels, direction);
            ASSERT_EQ(per_channel.size(), slots.size());
            const auto fixed_checks = ExpectedAssignments(fixed, direction);
            const auto custom_checks = ExpectedAssignments(per_channel, direction);
            EXPECT_EQ(fixed_checks.at(0).value, fixed.size());
            EXPECT_EQ(fixed_checks.at(1).value, base);
            EXPECT_EQ(custom_checks.at(0).value, slots.size());
            EXPECT_EQ(custom_checks.at(1).value, base + 0x10U);
            EXPECT_EQ(custom_checks.at(2).value, slots[0] * kPdoEntriesPerSlot);
        }
    }
}

TEST(EthercatIghPdo, UsesPhysicalIndicesAndCountsForActivationReadback) {
    const auto layout = MakePdoLayout({0, 0, 10, 0, 0, 20, 0, 0});
    const auto input = BuildMappings(layout, EC_DIR_INPUT);
    ASSERT_EQ(input.size(), 2);
    EXPECT_EQ(input[0].index, 0x1a12);
    EXPECT_EQ(input[1].index, 0x1a15);
    std::size_t bits = 0;
    for (const auto& mapping : input) {
        for (std::size_t i = 0; i < mapping.entries.size(); ++i) {
            const auto& entry = mapping.entries[i];
            EXPECT_EQ(entry.index, 0x6000 + mapping.index - 0x1a10);
            EXPECT_EQ(entry.subindex, i + 1);
            EXPECT_EQ(entry.bit_length, i % 11 == 0 ? 32 : 8);
            bits += entry.bit_length;
        }
    }
    EXPECT_EQ(bits, 8 * layout.total_bytes);
    const auto checks = ExpectedAssignments(input, EC_DIR_INPUT);
    ASSERT_EQ(checks.size(), 5);
    EXPECT_EQ(checks[0].index, 0x1c13);
    EXPECT_EQ(checks[0].subindex, 0);
    EXPECT_EQ(checks[0].value, 2);
    EXPECT_EQ(checks[1].size, 2);
    EXPECT_EQ(checks[1].value, 0x1a12);
    EXPECT_EQ(checks[2].index, 0x1a12);
    EXPECT_EQ(checks[2].value, 110);
    EXPECT_EQ(checks[3].value, 0x1a15);
    EXPECT_EQ(checks[4].value, 220);
}

TEST(EthercatIghPdo, RejectsEmptyDomainAndMapsOneSlotOnLastChannel) {
    for (const auto direction : {EC_DIR_OUTPUT, EC_DIR_INPUT}) {
        EXPECT_THROW(BuildMappings(MakePdoLayout({}), direction), std::invalid_argument);
        const auto mappings = BuildMappings(MakePdoLayout({0, 0, 0, 0, 0, 0, 0, 1}), direction);
        ASSERT_EQ(mappings.size(), 1);
        EXPECT_EQ(mappings[0].index, direction == EC_DIR_OUTPUT ? 0x1617 : 0x1a17);
        EXPECT_EQ(mappings[0].entries.size(), kPdoEntriesPerSlot);
    }
}

TEST(EthercatIghPdo, CopiesSparseDomainsWithoutTouchingOtherSlavesOrGuards) {
    const auto first = MakePdoLayout({0, 1, 20, 0, 3, 15, 19, 0});
    const auto last = MakePdoLayout({0, 0, 10, 0, 0, 20, 0, 0});
    std::vector<std::uint8_t> memory(2 * (first.total_bytes + last.total_bytes) + 2, 0xa5);
    auto* domain = memory.data() + 1;
    EthercatIGHHandleTestAccess simulation;
    simulation.Attach(domain, {first, last});
    constexpr int kLastChannel = (1 << 16) | 5;
    simulation.handle.Send(MotorMessages{{6, {49, 6, 8, {1}}}, {kLastChannel, {41, 6, 8, {2}}}});
    simulation.Exchange();
    auto* second_output = domain + 2 * first.total_bytes;
    EXPECT_EQ(domain[546], 49);
    EXPECT_EQ(second_output[140], 41);
    EXPECT_EQ(domain[first.total_bytes], 0xa5);
    EXPECT_EQ(second_output[last.total_bytes], 0xa5);

    std::copy_n(domain, first.total_bytes, domain + first.total_bytes);
    std::copy_n(second_output, last.total_bytes, second_output + last.total_bytes);
    const auto received = simulation.Read();
    ASSERT_EQ(received.size(), 2);
    EXPECT_EQ(received[0].bus_idx, 6);
    EXPECT_EQ(received[0].data.id, 49);
    EXPECT_EQ(received[1].bus_idx, kLastChannel);
    EXPECT_EQ(received[1].data.id, 41);
    simulation.Exchange();
    EXPECT_EQ(domain[546], 0);
    EXPECT_EQ(second_output[140], 0);
    EXPECT_EQ(memory.front(), 0xa5);
    EXPECT_EQ(memory.back(), 0xa5);
}

TEST(EthercatIghPdo, SeparatesEqualSizeGatewayAndTwoCanNextToThreeCan) {
    const auto gateway = MakePdoLayout({0, 0, 1, 0, 0, 5, 0, 0});
    std::vector<std::uint8_t> domain(2 * (84 + 84 + 420));
    EthercatIGHHandleTestAccess simulation;
    simulation.AttachMixed(domain.data(), gateway);
    simulation.handle.Send(
        MotorMessages{{1, {9, 0, 8, {1}}}, {0x10005, {41, 6, 8, {2}}}, {0x20002, {17, 6, 8, {3}}}});
    simulation.Exchange();
    EXPECT_EQ(domain[42], 9);
    EXPECT_EQ(domain[168 + 14], 41);
    EXPECT_EQ(domain[336 + 280], 17);
    auto* output = domain.data();
    for (const auto bytes : {84, 84, 420}) {
        std::copy_n(output, bytes, output + bytes);
        output += 2 * bytes;
    }
    const auto received = simulation.Read();
    ASSERT_EQ(received.size(), 3);
    EXPECT_EQ(received[0].bus_idx, 1);
    EXPECT_EQ(received[1].bus_idx, 0x10005);
    EXPECT_EQ(received[2].bus_idx, 0x20002);
    simulation.Exchange();
    EXPECT_EQ(domain[42], 0);
    EXPECT_EQ(domain[168 + 14], 0);
    EXPECT_EQ(domain[336 + 280], 0);
}

TEST(EthercatIghPdo, DisabledChannelRejectsTimingUpdatesAndSendsNothing) {
    EthercatIGHHandleTestAccess simulation;
    std::vector<std::uint8_t> domain(2 * kPdoSlotBytes);
    simulation.Attach(domain.data(), {MakePdoLayout({0, 0, 0, 0, 0, 0, 0, 1})});
    EXPECT_EQ(simulation.handle.GetBusIndices(), (std::vector<int>{7}));
    EXPECT_FALSE(simulation.handle.ApplyCanTimingUpdates(
        AdapterExtend::Parse(R"({"buses":{"0:0":{"bitrate":1000000}}})")));
    simulation.handle.Send(MotorMessage{0, {1, 6, 8, {}}});
    simulation.Exchange();
    EXPECT_EQ(domain[0], 0);
    EXPECT_TRUE(simulation.Read().empty());
}

TEST(EthercatIghPdo, ReplacingEqualLengthDomainDropsPendingOutputsAndRefreshesPhysicalBuses) {
    const auto blocks = DefaultPdoLayout();
    const auto sparse = MakePdoLayout({20, 0, 20, 0, 20, 0, 20, 0});
    std::vector<std::uint8_t> domain(2 * blocks.total_bytes);
    EthercatIGHHandleTestAccess simulation;
    simulation.Attach(domain.data(), {blocks});
    simulation.handle.Send(MotorMessage{1, {9, 6, 8, {}}});
    simulation.Attach(domain.data(), {sparse});
    EXPECT_EQ(simulation.handle.GetBusIndices(), (std::vector<int>{0, 2, 4, 6}));
    simulation.Exchange();
    EXPECT_EQ(domain[140], 0);
    simulation.handle.Send(MotorMessage{2, {17, 6, 8, {}}});
    simulation.Exchange();
    EXPECT_EQ(domain[280], 17);
    simulation.Attach(domain.data(), {blocks});
    simulation.handle.Send(MotorMessage{1, {9, 6, 8, {}}});
    simulation.Exchange();
    EXPECT_EQ(domain[140], 9);
    EXPECT_EQ(domain[280], 0);
}

TEST(EthercatIghPdo, RejectsAnOversizedFmmuBeforeRegistration) {
    const auto supported = MakePdoLayout({20, 20, 20, 20, 20, 6, 0, 0});
    const auto too_large = MakePdoLayout({20, 20, 20, 20, 20, 7, 0, 0});
    EXPECT_NO_THROW(CheckFmmuSize(supported));
    EXPECT_THROW(CheckFmmuSize(too_large), std::runtime_error);
    EXPECT_THROW(BuildMappings(too_large, EC_DIR_OUTPUT), std::runtime_error);
}

}  // namespace
}  // namespace encos::ethercat::igh
