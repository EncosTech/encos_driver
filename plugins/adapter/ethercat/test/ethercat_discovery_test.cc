// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <stdexcept>
#include <string>

#include "base_adapter_test_access.h"
#include "bus/bus.h"
#include "device/motor/motor.h"
#include "managed_adapter_test.h"
#include "plugins/adapter/fake/fake_adapter.h"

namespace encos {

namespace {

constexpr int kMotorScanCandidateCount = 0x7FF;
constexpr int kSeededMotorCount = 3;

constexpr int ExpectedMotorScanPositionQueries() {
    return kMotorScanCandidateCount + kSeededMotorCount;
}

class DiscoveryGateway final : public FakeAdapter {
public:
    using Slots = std::array<std::uint8_t, 8>;

    explicit DiscoveryGateway(const std::string& name,
                              std::chrono::microseconds period = std::chrono::milliseconds(1))
        : FakeAdapter(name) {
        SetPdoBusValidator(
            [this](int slave, int bus) -> std::optional<std::size_t> {
                if (slave != 0 && slave != 1) {
                    return std::nullopt;
                }
                const auto& channels = slots_[slave];
                return static_cast<std::size_t>(bus) < channels.size() ? channels[bus] : 0;
            },
            period);
    }

    void SetSlots(int slave, const Slots& slots) {
        slots_.at(slave) = slots;
    }

private:
    void Send(const MotorMessage& message) override {
        FakeAdapter::Send(message);
        // 模拟首批探测报文发送后，网关以零槽布局重连。
        slots_ = {};
    }

    std::array<Slots, 2> slots_{};
};

}  // namespace

TEST(EthercatDiscoveryTests, SlowPdoCycleOnlyThrottlesEightCanSlavesInMixedNetworks) {
    auto adapter =
        MakeManagedAdapter<DiscoveryGateway>("mixed-gateway", std::chrono::milliseconds(5));
    adapter->SetSlots(0, {2, 20});

    const auto legacy = BaseAdapterTestAccess::GetScanOptions(*adapter, 2, 0);
    EXPECT_EQ(legacy.batch_size, 3U);
    EXPECT_EQ(legacy.FirstId(), 0);
    EXPECT_FALSE(legacy.has_pdo_slots);
    EXPECT_EQ(legacy.interval, std::chrono::milliseconds(1));

    const auto gateway = BaseAdapterTestAccess::GetScanOptions(*adapter, 0, 0);
    EXPECT_EQ(gateway.batch_size, 2U);
    EXPECT_EQ(gateway.FirstId(), 1);
    EXPECT_TRUE(gateway.has_pdo_slots);
    EXPECT_EQ(gateway.interval, std::chrono::milliseconds(5));
    EXPECT_EQ(BaseAdapterTestAccess::GetScanOptions(*adapter, 0, 1).batch_size, 3U);
    EXPECT_THROW(BaseAdapterTestAccess::GetScanOptions(*adapter, 0, 2), std::out_of_range);
}

TEST(EthercatDiscoveryTests, PhysicalBusNumbersAreValidatedBeforeEncodingAndCacheLookup) {
    auto adapter = MakeManagedAdapter<DiscoveryGateway>("gateway-physical-indices");
    const DiscoveryGateway::Slots sparse{0, 0, 10, 0, 0, 20, 0, 0};
    adapter->SetSlots(1, sparse);
    EXPECT_THROW(adapter->GetBus(), std::out_of_range);
    EXPECT_THROW(adapter->GetBus(0, 0), std::out_of_range);
    EXPECT_THROW(adapter->GetBus(1, 1), std::out_of_range);
    EXPECT_THROW(adapter->GetBus(0x10001), std::out_of_range);
    EXPECT_THROW(adapter->GetBus(1, -1), std::out_of_range);
    EXPECT_THROW(adapter->GetBus(1, 8), std::out_of_range);
    EXPECT_THROW(adapter->GetBus(1, 0x102), std::out_of_range);
    auto* bus = adapter->GetBus(1, 2);
    ASSERT_NE(bus, nullptr);
    EXPECT_EQ(bus->GetBusIndex(), 0x10002);
    EXPECT_EQ(adapter->GetBus(0x10002), bus);
    EXPECT_EQ(adapter->GetBus(1, 5)->GetBusIndex(), 0x10005);
    adapter->SetSlots(1, {});
    EXPECT_THROW(adapter->GetBus(1, 2), std::out_of_range);
    EXPECT_THROW(adapter->GetBus(0x10002), std::out_of_range);
    EXPECT_THROW(bus->ScanMotors(), std::out_of_range);
    EXPECT_TRUE(adapter->GetRawSentMessages().empty());
}

TEST(EthercatDiscoveryTests, SingleSlotScanStopsBeforeSendingAnotherBatchAfterChannelCloses) {
    auto adapter = MakeManagedAdapter<DiscoveryGateway>("gateway-scan");
    adapter->SetSlots(0, {0, 0, 0, 0, 0, 1});
    auto* bus = adapter->GetBus(0, 5);
    ASSERT_NE(bus, nullptr);
    EXPECT_THROW(bus->ScanMotors(), std::out_of_range);
    const auto sent = adapter->GetRawSentMessages();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_EQ(sent.front().bus_idx, 5);
    EXPECT_EQ(sent.front().data.id, 1U);
}

TEST(EthercatDiscoveryTests, SeededMotorsDriveDiscoveryFlags) {
    auto adapter = MakeManagedAdapter<FakeAdapter>("fake-discovery");
    adapter->SeedMotor(0, 1, MotorModel::EC_A4310_P2, FakeSeedOptions{0});
    adapter->SeedMotor(0, 2, MotorModel::EC_A4310_P2, FakeSeedOptions{kCanFrameFlagEff});
    adapter->SeedMotor(
        0, 3, MotorModel::EC_A4310_P2,
        FakeSeedOptions{static_cast<uint8_t>(kCanFrameFlagEff | kCanFrameFlagFdMask)});

    auto bus = adapter->GetBus(0, 0);
    const auto discovered = bus->ScanMotors();

    ASSERT_EQ(discovered.size(), 3);
    EXPECT_FALSE(discovered.at(1)->IsCanEffEnabled());
    EXPECT_FALSE(discovered.at(1)->IsCanFdEnabled());
    EXPECT_TRUE(discovered.at(2)->IsCanEffEnabled());
    EXPECT_FALSE(discovered.at(2)->IsCanFdEnabled());
    EXPECT_TRUE(discovered.at(3)->IsCanEffEnabled());
    EXPECT_TRUE(discovered.at(3)->IsCanFdEnabled());

    int position_queries = 0;
    int range_queries = 0;
    int firmware_queries = 0;
    for (const auto& command : adapter->GetCommandRecords()) {
        if (command.kind != FakeCommandKind::GetParameter) {
            continue;
        }
        const auto* payload = std::get_if<FakeGetParameterPayload>(&command.payload);
        if (payload == nullptr) {
            continue;
        }
        if (payload->parameter == MotorParameter::Position) {
            EXPECT_EQ(CanFrameFlagsUseCanFd(command.raw_frame_flags),
                      position_queries >= kMotorScanCandidateCount);
            if (position_queries >= kMotorScanCandidateCount) {
                EXPECT_GE(command.motor_idx, 1);
                EXPECT_LE(command.motor_idx, kSeededMotorCount);
            }
            position_queries++;
            continue;
        }
        if (payload->parameter == MotorParameter::FirmwareVersion) {
            firmware_queries++;
            continue;
        }
        EXPECT_EQ(CanFrameFlagsUseCanFd(command.raw_frame_flags), command.motor_idx == 3);
        EXPECT_EQ(CanFrameFlagsUseExtendedId(command.raw_frame_flags), command.motor_idx != 1);
        range_queries++;
    }
    EXPECT_EQ(position_queries, ExpectedMotorScanPositionQueries());
    EXPECT_EQ(range_queries, 21);
    // 每台电机在构造期各查询一次固件版本（0x32）
    EXPECT_EQ(firmware_queries, kSeededMotorCount);
}

}  // namespace encos
