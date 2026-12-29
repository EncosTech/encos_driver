// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "ethercat_pdo_layout.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "adapter/adapter_extend.h"
#include "ethercat_can_timing.h"
#include "ethercat_cycle_options.h"

namespace encos::ethercat {
namespace {

constexpr PdoSlots kEight{8, 8, 8, 8, 8, 8, 8, 8};
constexpr PdoSlots kDefault{10, 10, 10, 10, 10, 10, 10, 10};
constexpr PdoSlots kSparse{0, 1, 20, 0, 3, 15, 19, 0};
constexpr PdoSlots kEqualBytes{20, 0, 20, 0, 20, 0, 20, 0};
constexpr PdoSlots kMax{20, 20, 20, 20, 20, 20, 20, 20};

class Gateway {
public:
    using Address = std::pair<std::uint16_t, std::uint8_t>;
    using Object = std::array<std::uint32_t, 256>;

    explicit Gateway(const PdoSlots& block_slots = kDefault) {
        for (const auto base : {0x1600, 0x1A00}) {
            const auto data = base == 0x1600 ? 0x7010U : 0x6000U;
            auto& assignment = objects[base == 0x1600 ? 0x1C12 : 0x1C13];
            unsigned block = base;
            assignment[++assignment[0]] = block;
            for (unsigned bus = 0; bus < 8; ++bus) {
                auto& channel = objects[base + 0x10 + bus];
                for (unsigned slot = 0; slot < 20; ++slot) {
                    for (unsigned field = 0; field < 11; ++field) {
                        const auto sub = ++channel[0];
                        const auto entry =
                            ((data + bus) << 16) | (sub << 8) | (field == 0 ? 32U : 8U);
                        channel[sub] = entry;
                        if (slot < block_slots[bus]) {
                            if (objects[block][0] == 255) {
                                assignment[++assignment[0]] = ++block;
                            }
                            auto& fixed = objects[block];
                            fixed[++fixed[0]] = entry;
                        }
                    }
                }
            }
        }
    }

    bool ReadChannelObjects() const {
        return std::any_of(reads.begin(), reads.end(), [](const Address& address) {
            const auto index = address.first;
            return (index >= 0x1610 && index <= 0x1617) || (index >= 0x1A10 && index <= 0x1A17);
        });
    }

    void SetCustom(const PdoSlots& slots) {
        for (const auto base : {0x1610, 0x1A10}) {
            auto& assignment = objects[base == 0x1610 ? 0x1C12 : 0x1C13];
            assignment[0] = 0;
            for (std::size_t bus = 0; bus < slots.size(); ++bus) {
                if (slots[bus] != 0) {
                    assignment[++assignment[0]] = base + bus;
                    objects[base + bus][0] = slots[bus] * 11;
                }
            }
        }
    }

    PdoSdo Sdo() {
        return {
            [this](std::uint16_t index, std::uint8_t sub, std::uint8_t size) {
                reads.emplace_back(index, sub);
                EXPECT_EQ(size, sub == 0 ? 1 : index >= 0x1C12 ? 2 : 4);
                const auto object = objects.find(index);
                if (object == objects.end() || sub > object->second[0] ||
                    fail_read == Address{index, sub}) {
                    throw std::runtime_error("SDO upload failed");
                }
                return object->second[sub];
            },
            [this](std::uint16_t index, std::uint8_t sub, std::uint32_t value, std::uint8_t size) {
                writes.emplace_back(index, sub);
                auto& object = objects.at(index);
                EXPECT_EQ(size, sub == 0 ? 1 : 2);
                if (index < 0x1C12) {
                    EXPECT_EQ(sub, 0);
                    EXPECT_EQ(objects.at(0x1C12)[0], 0U);
                    EXPECT_EQ(objects.at(0x1C13)[0], 0U);
                }
                if (sub != 0 || value != 0) {
                    EXPECT_EQ(object[0], 0U);
                }
                object[sub] = value;
                if (writes.size() == fail_write) {
                    throw std::runtime_error("SDO download timeout after update");
                }
            }};
    }

    std::map<std::uint16_t, Object> objects;
    std::vector<Address> reads;
    std::vector<Address> writes;
    Address fail_read{};
    std::size_t fail_write{};
};

PdoSlotOverrides OverrideAll(const PdoSlots& slots) {
    PdoSlotOverrides overrides{};
    std::copy(slots.begin(), slots.end(), overrides.begin());
    return overrides;
}

PdoLayout ConfigurePdoLayout(const PdoSdo& sdo, const PdoSlots& desired) {
    PdoConfiguration plan({{0, OverrideAll(desired)}});
    const auto layout = plan.Discover(0, sdo);
    plan.Apply();
    return layout;
}

void ConfigurePdoLayouts(const std::map<int, PdoSdo>& sdos, const PdoRequests& requests) {
    PdoConfiguration plan(requests);
    for (const auto& [slave, sdo] : sdos) {
        plan.Discover(slave, sdo);
    }
    plan.Apply();
}

TEST(EthercatPdoLayout, MatchesGatewayIdentityOnly) {
    EXPECT_TRUE(Is8CanGateway(0xFFEA, 2));
    EXPECT_FALSE(Is8CanGateway(0xFFEA, 0x201));
    EXPECT_FALSE(Is8CanGateway(0xFFEB, 2));
}

TEST(EthercatPdoLayout, ReadsThreeAndFourBlocksWithoutProbingPrefilledChannels) {
    for (const auto& slots : {kEight, kDefault}) {
        SCOPED_TRACE(slots[0]);
        Gateway gateway(slots);
        const auto layout = ReadPdoLayout(gateway.Sdo());
        EXPECT_EQ(layout, MakePdoLayout(slots, true));
        EXPECT_TRUE(layout.uses_blocks);
        EXPECT_EQ(layout.total_bytes, slots == kEight ? 896U : 1120U);
        const std::size_t assignment_reads = slots == kEight ? 4 : 5;
        ASSERT_GE(gateway.reads.size(), 2 * assignment_reads);
        for (std::size_t i = 0; i < 2 * assignment_reads; ++i) {
            EXPECT_EQ(gateway.reads[i].first, i < assignment_reads ? 0x1C12 : 0x1C13);
        }
        EXPECT_EQ(ConfigurePdoLayout(gateway.Sdo(), slots), layout);
        EXPECT_FALSE(gateway.ReadChannelObjects());
        EXPECT_TRUE(gateway.writes.empty());
    }
}

TEST(EthercatPdoLayout, DetectsSparseChannelsAndEqualLengthLayouts) {
    Gateway gateway;
    gateway.SetCustom(kSparse);
    const auto sparse = ReadPdoLayout(gateway.Sdo());
    EXPECT_EQ(sparse.slots, kSparse);
    EXPECT_EQ(sparse.total_bytes, 812U);
    EXPECT_EQ(sparse.offsets, (std::array<std::size_t, 8>{0, 0, 14, 294, 294, 336, 546, 812}));
    gateway.SetCustom(kEqualBytes);
    const auto alternating = ReadPdoLayout(gateway.Sdo());
    EXPECT_EQ(alternating.total_bytes, 1120U);
    EXPECT_FALSE(alternating.uses_blocks);
    EXPECT_EQ(alternating.slots, kEqualBytes);
    for (const auto& slots : {kEight, kDefault}) {
        gateway.SetCustom(slots);
        const auto channels = ReadPdoLayout(gateway.Sdo());
        EXPECT_EQ(channels, MakePdoLayout(slots));
        EXPECT_NE(channels, MakePdoLayout(slots, true));
        EXPECT_FALSE(channels.uses_blocks);
    }
    EXPECT_TRUE(gateway.writes.empty());
}

TEST(EthercatPdoLayout, ZeroAssignmentsIgnoreAllUnreferencedMappings) {
    Gateway gateway;
    gateway.SetCustom({});
    EXPECT_EQ(ReadPdoLayout(gateway.Sdo()), MakePdoLayout({}));
    EXPECT_EQ(gateway.reads.size(), 2U);
    EXPECT_TRUE(gateway.writes.empty());
}

TEST(EthercatPdoLayout, ValidatesCountsAssignmentsAndAllActiveEntries) {
    for (const auto count : {0U, 1U, 10U, 12U, 221U, 231U, 255U}) {
        Gateway gateway;
        gateway.SetCustom(kMax);
        gateway.objects[0x1617][0] = count;
        gateway.objects[0x1A17][0] = count;
        EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error) << count;
    }
    for (const auto index : {0x1601, 0x1610, 0x1613, 0x1618}) {
        Gateway gateway;
        gateway.SetCustom(kMax);
        gateway.objects[0x1C12][2] = index;
        gateway.objects[0x1C13][2] = index + 0x400;
        EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error) << index;
    }
    Gateway gateway;
    gateway.objects[0x1C13][0] = 0;
    EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
    gateway.objects[0x1C13][0] = 4;
    gateway.objects[0x1C12][0] = 9;
    EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
    gateway.objects[0x1C12][0] = 4;
    gateway.objects[0x1603][0] = 114;
    gateway.objects[0x1A03][0] = 114;
    EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
    gateway.SetCustom(kSparse);
    gateway.objects[0x1C13][1] = 0x1A10;
    EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
    gateway.SetCustom(kSparse);
    gateway.objects[0x1A11][0] = 22;
    EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
    gateway.SetCustom(kMax);
    for (const auto value : {0x6006DC08U, 0x6007DB08U, 0x6007DC20U}) {
        gateway.objects[0x1A17][220] = value;
        EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error) << value;
    }
}

TEST(EthercatPdoLayout, ValidatesSlotFieldsAcrossThe255EntryBoundary) {
    for (const auto& slots : {kEight, kDefault}) {
        SCOPED_TRACE(slots[0]);
        Gateway gateway(slots);
        // 第 255、256 项均属于 CAN2 的同一槽，切块不得重置数据对象子索引。
        auto& last = gateway.objects.at(0x1600)[255];
        auto& next = gateway.objects.at(0x1601)[1];
        EXPECT_EQ(last, slots == kEight ? 0x70124F08U : 0x70122308U);
        EXPECT_EQ(next, last + 0x100U);
        const auto saved = next;
        next = last;
        EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
        next = saved;
        last = (last & ~0xffU) | 32U;
        EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
    }
}

TEST(EthercatPdoLayout, RejectsNonuniformBlockLayoutsEvenWithTheExpectedTotal) {
    for (const auto& slots :
         {PdoSlots{7, 9, 8, 8, 8, 8, 8, 8}, PdoSlots{9, 11, 10, 10, 10, 10, 10, 10}, kEqualBytes}) {
        SCOPED_TRACE(::testing::PrintToString(slots));
        Gateway gateway(slots);
        EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
        EXPECT_THROW(MakePdoLayout(slots, true), std::invalid_argument);
    }
}

TEST(EthercatPdoLayout, RejectsOutOfOrderAndCrossChannelDataObjectsInBothDirections) {
    Gateway blocks;
    for (const auto index : {0x1600, 0x1A00}) {
        auto first = blocks.objects.at(index).begin() + 1;
        std::swap_ranges(first, first + 110, first + 110);
    }
    EXPECT_THROW(ReadPdoLayout(blocks.Sdo()), std::runtime_error);

    Gateway channels;
    channels.SetCustom({0, 0, 1});
    for (const auto index : {0x1612, 0x1A12}) {
        auto& object = channels.objects.at(index);
        for (unsigned sub = 1; sub <= object[0]; ++sub) {
            object[sub] += 3U << 16;
        }
    }
    EXPECT_THROW(ReadPdoLayout(channels.Sdo()), std::runtime_error);
}

TEST(EthercatPdoLayout, RejectsDifferentDirectionsWithIdenticalWireLengths) {
    Gateway gateway;
    gateway.SetCustom(kDefault);
    gateway.objects.at(0x1C13) = Gateway().objects.at(0x1C13);
    EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
    gateway.SetCustom({1, 2});
    gateway.objects.at(0x1A10)[0] = 22;
    gateway.objects.at(0x1A11)[0] = 11;
    EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
}

TEST(EthercatPdoLayout, SparseLayoutsIgnoreInactiveChannelsAndUnmappedTails) {
    Gateway gateway;
    gateway.SetCustom(kSparse);
    gateway.fail_read = {0x1A10, 0};
    gateway.objects[0x1611][12] = 0;
    EXPECT_EQ(ReadPdoLayout(gateway.Sdo()), MakePdoLayout(kSparse));
    gateway.objects[0x1611][11] = 0;
    EXPECT_THROW(ReadPdoLayout(gateway.Sdo()), std::runtime_error);
}

TEST(EthercatPdoLayout, ChangingFixedSlotsFailsBeforeWritingToAnySlave) {
    Gateway eight(kEight);
    EXPECT_THROW(ConfigurePdoLayout(eight.Sdo(), kDefault), std::invalid_argument);
    EXPECT_FALSE(eight.ReadChannelObjects());
    EXPECT_TRUE(eight.writes.empty());

    Gateway first;
    Gateway ten;
    ten.objects.erase(0x1A17);
    const PdoRequests requests{{0, OverrideAll(kSparse)}, {1, OverrideAll(kEqualBytes)}};
    EXPECT_THROW(ConfigurePdoLayouts({{0, first.Sdo()}, {1, ten.Sdo()}}, requests),
                 std::runtime_error);
    EXPECT_TRUE(ten.ReadChannelObjects());
    EXPECT_TRUE(first.writes.empty());
    EXPECT_TRUE(ten.writes.empty());
}

TEST(EthercatPdoLayout, OmittedRequestRestoresDefaultBlocksEvenAtEqualCapacity) {
    for (const auto& previous : {kSparse, kEqualBytes, kEight, kMax, PdoSlots{}}) {
        SCOPED_TRACE(::testing::PrintToString(previous));
        Gateway gateway;
        gateway.SetCustom(previous);
        PdoConfiguration plan({});
        EXPECT_EQ(plan.Discover(0, gateway.Sdo()), DefaultPdoLayout());
        EXPECT_EQ(plan.Original(0), MakePdoLayout(previous));
        EXPECT_TRUE(plan.HasChanges(0));
        EXPECT_TRUE(gateway.writes.empty());
        plan.Apply();
        EXPECT_EQ(ReadPdoLayout(gateway.Sdo()), DefaultPdoLayout());
        EXPECT_FALSE(plan.HasChanges(0));

        gateway.writes.clear();
        ConfigurePdoLayouts({{0, gateway.Sdo()}}, {});
        EXPECT_TRUE(gateway.writes.empty());
    }
}

TEST(EthercatPdoLayout, OmittedRequestLeavesFixedBlocksUntouched) {
    for (const auto& slots : {kEight, kDefault}) {
        Gateway fixed(slots);
        auto read_only = fixed.Sdo();
        read_only.write = {};
        PdoConfiguration plan({});
        EXPECT_EQ(plan.Discover(0, read_only, false), MakePdoLayout(slots, true));
        EXPECT_EQ(plan.Discover(1, read_only), MakePdoLayout(slots, true));
        plan.Apply();
        EXPECT_FALSE(fixed.ReadChannelObjects());
        EXPECT_TRUE(fixed.writes.empty());
    }
}

TEST(EthercatPdoLayout, ImplicitDefaultsAndExplicitRequestsShareOneRollback) {
    Gateway omitted;
    omitted.SetCustom(kEqualBytes);
    Gateway explicit_target;
    explicit_target.SetCustom({});
    const PdoRequests requests{{2, OverrideAll(kSparse)}};
    const std::map<int, PdoSdo> sdos{{0, omitted.Sdo()}, {2, explicit_target.Sdo()}};
    explicit_target.fail_write = 2;
    EXPECT_THROW(ConfigurePdoLayouts(sdos, requests), std::runtime_error);
    EXPECT_FALSE(omitted.writes.empty());
    EXPECT_EQ(ReadPdoLayout(omitted.Sdo()), MakePdoLayout(kEqualBytes));
    EXPECT_EQ(ReadPdoLayout(explicit_target.Sdo()), MakePdoLayout({}));

    ConfigurePdoLayouts(sdos, requests);
    EXPECT_EQ(ReadPdoLayout(omitted.Sdo()), DefaultPdoLayout());
    EXPECT_EQ(ReadPdoLayout(explicit_target.Sdo()), MakePdoLayout(kSparse));
}

TEST(EthercatPdoLayout, EqualSlotCountsKeepCurrentAssignmentWithOrWithoutOverrides) {
    Gateway gateway;
    gateway.SetCustom(kDefault);
    const auto channels = MakePdoLayout(kDefault);
    EXPECT_EQ(ConfigurePdoLayout(gateway.Sdo(), kDefault), channels);
    ConfigurePdoLayouts({{0, gateway.Sdo()}}, {});
    EXPECT_TRUE(gateway.writes.empty());
    EXPECT_EQ(ReadPdoLayout(gateway.Sdo()), channels);
}

TEST(EthercatPdoLayout, PlansEqualByteChangesByPhysicalSlotsAndPreservesUnchangedSlave) {
    Gateway fixed(kEight);
    Gateway dynamic;
    const auto desired = MakePdoLayout(kEqualBytes);
    PdoConfiguration plan({{0, OverrideAll(kEight)}, {1, OverrideAll(kEqualBytes)}});
    EXPECT_EQ(plan.Discover(0, fixed.Sdo(), false), MakePdoLayout(kEight, true));
    EXPECT_FALSE(plan.HasChanges(0));
    EXPECT_EQ(plan.Discover(1, dynamic.Sdo()), desired);
    EXPECT_EQ(plan.Original(1), DefaultPdoLayout());
    EXPECT_TRUE(plan.HasChanges(1));
    EXPECT_TRUE(dynamic.writes.empty());
    plan.Apply();
    EXPECT_FALSE(plan.HasChanges(1));
    EXPECT_EQ(ReadPdoLayout(dynamic.Sdo()), desired);
    EXPECT_FALSE(fixed.ReadChannelObjects());
    EXPECT_TRUE(fixed.writes.empty());
}

TEST(EthercatPdoLayout, AppliesAndVerifiesAllSizesAndRestoresDefaultBlocks) {
    Gateway gateway;
    const auto sdo = gateway.Sdo();
    const auto initial = ReadPdoLayout(sdo);
    EXPECT_EQ(ConfigurePdoLayout(sdo, initial.slots), initial);
    EXPECT_TRUE(gateway.writes.empty());
    for (std::uint8_t size = 1; size <= 20; ++size) {
        PdoSlots slots{};
        slots.fill(size);
        const auto layout = ConfigurePdoLayout(sdo, slots);
        EXPECT_EQ(layout.total_bytes, 8U * size * 14);
        EXPECT_EQ(gateway.objects.at(0x1C12)[0], size == 10 ? 4U : 8U);
        EXPECT_EQ(ReadPdoLayout(sdo).slots, slots);
    }
    EXPECT_EQ(ConfigurePdoLayout(sdo, kSparse).slots, kSparse);
    EXPECT_EQ(gateway.objects.at(0x1C12)[0], 5U);
    EXPECT_EQ(gateway.objects.at(0x1C12)[1], 0x1611U);
    EXPECT_EQ(gateway.objects.at(0x1C13)[5], 0x1A16U);
    EXPECT_EQ(ConfigurePdoLayout(sdo, initial.slots), initial);
    EXPECT_EQ(gateway.objects.at(0x1C13)[1], 0x1A00U);
    for (unsigned bus = 0; bus < 8; ++bus) {
        EXPECT_EQ(gateway.objects.at(0x1610 + bus)[0], 220U);
        EXPECT_EQ(gateway.objects.at(0x1A10 + bus)[0], 220U);
    }
}

TEST(EthercatPdoLayout, InvalidRequestOrSnapshotCannotStartWrites) {
    Gateway gateway;
    auto invalid = kSparse;
    invalid[3] = 21;
    EXPECT_THROW(ConfigurePdoLayout(gateway.Sdo(), invalid), std::invalid_argument);
    EXPECT_THROW(MakePdoLayout(kSparse, true), std::invalid_argument);
    EXPECT_THROW(MakePdoLayout({21}), std::invalid_argument);
    for (const auto& address : std::vector<Gateway::Address>{
             {0x1C12, 0}, {0x1C13, 4}, {0x1600, 0}, {0x1A03, 115}, {0x1617, 0}}) {
        gateway.fail_read = address;
        EXPECT_THROW(ConfigurePdoLayout(gateway.Sdo(), kSparse), std::runtime_error);
    }
    EXPECT_TRUE(gateway.writes.empty());
}

TEST(EthercatPdoLayout, RestoresOriginalActiveAndInactiveCountsAfterEachFailedWrite) {
    Gateway success;
    success.SetCustom(kEqualBytes);
    ConfigurePdoLayout(success.Sdo(), kSparse);
    ASSERT_FALSE(success.writes.empty());
    for (std::size_t failure = 1; failure <= success.writes.size(); ++failure) {
        SCOPED_TRACE(failure);
        Gateway gateway;
        gateway.SetCustom(kEqualBytes);
        gateway.fail_write = failure;
        EXPECT_THROW(ConfigurePdoLayout(gateway.Sdo(), kSparse), std::runtime_error);
        EXPECT_EQ(ReadPdoLayout(gateway.Sdo()), MakePdoLayout(kEqualBytes));
        for (unsigned bus = 0; bus < 8; ++bus) {
            EXPECT_EQ(gateway.objects.at(0x1610 + bus)[0], 220U);
            EXPECT_EQ(gateway.objects.at(0x1A10 + bus)[0], 220U);
        }
    }
}

TEST(EthercatPdoLayout, RollsBackReadbackFailuresAndReportsUnrecoverableState) {
    Gateway gateway;
    gateway.fail_read = {0x1A16, 209};
    EXPECT_THROW(ConfigurePdoLayout(gateway.Sdo(), kSparse), std::runtime_error);
    EXPECT_EQ(ReadPdoLayout(gateway.Sdo()), MakePdoLayout(kDefault, true));
    auto sdo = gateway.Sdo();
    sdo.write = [](auto...) {
        throw std::runtime_error("no link");
    };
    try {
        ConfigurePdoLayout(sdo, kSparse);
        FAIL() << "connection loss must stop configuration";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string(error.what()).find("rollback failed"), std::string::npos);
    }
}

TEST(EthercatPdoLayout, ValidatesEverySlaveBeforeWritingAndRollsBackEarlierSlaves) {
    Gateway first;
    Gateway second;
    second.SetCustom(kEqualBytes);
    const PdoRequests desired{{0, OverrideAll(kSparse)}, {3, OverrideAll(kMax)}};
    const std::map<int, PdoSdo> sdos{{0, first.Sdo()}, {3, second.Sdo()}};
    EXPECT_THROW(ConfigurePdoLayouts({{0, first.Sdo()}}, desired), std::invalid_argument);
    second.fail_read = {0x1A16, 220};
    EXPECT_THROW(ConfigurePdoLayouts(sdos, desired), std::runtime_error);
    EXPECT_TRUE(first.writes.empty());
    EXPECT_TRUE(second.writes.empty());
    second.fail_read = {};
    second.fail_write = 5;
    EXPECT_THROW(ConfigurePdoLayouts(sdos, desired), std::runtime_error);
    EXPECT_FALSE(first.writes.empty());
    EXPECT_EQ(ReadPdoLayout(first.Sdo()), MakePdoLayout(kDefault, true));
    EXPECT_EQ(ReadPdoLayout(second.Sdo()), MakePdoLayout(kEqualBytes));
    ConfigurePdoLayouts(sdos, desired);
    EXPECT_EQ(ReadPdoLayout(first.Sdo()), MakePdoLayout(kSparse));
    EXPECT_EQ(ReadPdoLayout(second.Sdo()), MakePdoLayout(kMax));
}

TEST(EthercatPdoLayout, SeparatesSlotOverridesFromCommonAndExplicitCanTiming) {
    auto extend = AdapterExtend::Parse(
        R"({"cycle_period_us":2000,"bitrate":1000000,"buses":{)"
        R"("0:0":{"slots":6,"dbitrate":2000000},"0:1":{"slots":0},)"
        R"("0:2":{"slots":20},"0:3":{"bitrate":500000},"65541":{"slots":4}}})");
    EXPECT_EQ(ExtractCyclePeriod(extend).count(), 2000);
    EXPECT_THROW(RejectPdoUpdate(extend), std::invalid_argument);
    const auto requests = ExtractPdoRequests(extend);
    ASSERT_EQ(requests.size(), 2U);
    EXPECT_EQ(requests.at(0)[1], 0);
    EXPECT_FALSE(requests.at(0)[3].has_value());
    EXPECT_EQ(requests.at(1)[5], 4);
    EXPECT_EQ(extend.DeclaredBuses().size(), 2U);
    EXPECT_EQ(extend.BusOverride(0, 1), nullptr);
    EXPECT_TRUE(ExtractPdoRequests(extend).empty());
    EXPECT_NO_THROW(RejectPdoUpdate(extend));
    const auto timing = BuildChannelTimingPlan(extend, 0, 8);
    ASSERT_TRUE(timing[0] && timing[3]);
    EXPECT_EQ(timing[0]->nominal_bps, 1000000U);
    EXPECT_EQ(timing[0]->data_bps, 2000000U);
    EXPECT_EQ(timing[3]->nominal_bps, 500000U);

    Gateway first;
    Gateway second;
    first.SetCustom(kSparse);
    second.SetCustom({});
    ConfigurePdoLayouts({{0, first.Sdo()}, {1, second.Sdo()}}, requests);
    EXPECT_EQ(ReadPdoLayout(first.Sdo()).slots, (PdoSlots{6, 0, 20, 10, 10, 10, 10, 10}));
    EXPECT_EQ(ReadPdoLayout(second.Sdo()).slots, (PdoSlots{10, 10, 10, 10, 10, 4, 10, 10}));
}

TEST(EthercatPdoLayout, SlotOnlyDoesNotRequestTimingAndTimingOnlyRestoresDefaults) {
    auto slots = AdapterExtend::Parse(R"({"buses":{"0:2":{"slots":4},"0:5":{"slots":0}}})");
    const auto requests = ExtractPdoRequests(slots);
    EXPECT_TRUE(slots.Empty());
    const auto plan = BuildChannelTimingPlan(slots, 0, 8);
    EXPECT_TRUE(std::none_of(plan.begin(), plan.end(), [](const auto& timing) {
        return timing.has_value();
    }));
    Gateway gateway;
    ConfigurePdoLayouts({{0, gateway.Sdo()}}, requests);
    EXPECT_EQ(ReadPdoLayout(gateway.Sdo()).slots, (PdoSlots{10, 10, 4, 10, 10, 0, 10, 10}));

    auto timing = AdapterExtend::Parse(R"({"buses":{"0:5":{"bitrate":1000000}}})");
    ConfigurePdoLayouts({{0, gateway.Sdo()}}, ExtractPdoRequests(timing));
    EXPECT_EQ(ReadPdoLayout(gateway.Sdo()), DefaultPdoLayout());
    EXPECT_TRUE(BuildChannelTimingPlan(timing, 0, 8)[5].has_value());
}

TEST(EthercatPdoLayout, PartialOverridesOnlyCheckExplicitChannelsOnFixedGateways) {
    for (const auto& slots : {kEight, kDefault}) {
        Gateway fixed(slots);
        PdoRequests requests;
        requests[0][5] = slots[5];
        PdoConfiguration compatible(requests);
        EXPECT_EQ(compatible.Discover(0, fixed.Sdo(), false), MakePdoLayout(slots, true));
        compatible.Apply();
        requests[0][2] = 0;
        PdoConfiguration invalid(requests);
        EXPECT_THROW(invalid.Discover(0, fixed.Sdo(), false), std::invalid_argument);
        EXPECT_FALSE(fixed.ReadChannelObjects());
        EXPECT_TRUE(fixed.writes.empty());
    }
}

TEST(EthercatPdoLayout, RejectsAllZeroTargetPerSlaveButAcceptsOneSlotOnLastBus) {
    nlohmann::json options;
    options["buses"]["0:0"]["slots"] = 1;
    for (int i = 0; i < 8; ++i) {
        options["buses"]["3:" + std::to_string(i)]["slots"] = 0;
    }
    auto extend = AdapterExtend::Parse(options.dump());
    EXPECT_THROW(ExtractPdoRequests(extend), std::invalid_argument);
    Gateway gateway;
    EXPECT_THROW(ConfigurePdoLayout(gateway.Sdo(), {}), std::invalid_argument);
    EXPECT_TRUE(gateway.reads.empty());
    EXPECT_TRUE(gateway.writes.empty());

    options["buses"]["3:7"]["slots"] = 1;
    extend = AdapterExtend::Parse(options.dump());
    Gateway first;
    ConfigurePdoLayouts({{0, first.Sdo()}, {3, gateway.Sdo()}}, ExtractPdoRequests(extend));
    const auto layout = ReadPdoLayout(gateway.Sdo());
    EXPECT_EQ(layout.total_bytes, 14U);
    EXPECT_EQ(layout.slots, (PdoSlots{0, 0, 0, 0, 0, 0, 0, 1}));
    EXPECT_EQ(gateway.objects.at(0x1C12)[1], 0x1617U);
    EXPECT_EQ(gateway.objects.at(0x1C13)[1], 0x1A17U);
}

TEST(EthercatPdoLayout, RejectsInvalidSlotsAndDisabledBusTimingBeforeStartup) {
    for (const auto* value : {"null", "[]", "{}", "true", "false", "-1", "1.0", "0.5", "21",
                              "18446744073709551615", R"("10")"}) {
        auto extend =
            AdapterExtend::Parse(std::string(R"({"buses":{"0:1":{"slots":)") + value + "}}}");
        EXPECT_THROW(ExtractPdoRequests(extend), std::invalid_argument) << value;
    }
    for (const auto* text :
         {R"({"pdo_slots":{"0":"default"}})", R"({"slots":10})",
          R"({"buses":{"0:1":{"pdo_slots":10}}})", R"({"buses":{"0:8":{"slots":10}}})",
          R"({"buses":{"0:1":{"slots":0,"bitrate":1000000}}})",
          R"({"buses":{"0:1":{"slots":0,"dsample_point":0.875}}})"}) {
        auto extend = AdapterExtend::Parse(text);
        EXPECT_THROW(ExtractPdoRequests(extend), std::invalid_argument) << text;
        EXPECT_THROW(RejectPdoUpdate(extend), std::invalid_argument) << text;
    }
}

TEST(EthercatPdoLayout, RollsBackIfReadbackPlacesEqualBytesOnDifferentChannels) {
    Gateway gateway;
    auto sdo = gateway.Sdo();
    sdo.write = [&gateway, write = sdo.write](auto index, auto sub, auto value, auto size) {
        write(index, sub, value, size);
        if (index == 0x1C13 && sub == 0 && value == 4 && gateway.objects.at(0x1C12)[1] == 0x1610) {
            gateway.SetCustom({0, 20, 0, 20, 0, 20, 0, 20});
        }
    };
    EXPECT_THROW(ConfigurePdoLayout(sdo, kEqualBytes), std::runtime_error);
    EXPECT_EQ(ReadPdoLayout(gateway.Sdo()), DefaultPdoLayout());
}

}  // namespace
}  // namespace encos::ethercat
