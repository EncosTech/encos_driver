// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <vector>

#include "ethercat_handle.h"

namespace {

using namespace std::chrono_literals;
using encos::ethercat::TxFragmentWindow;
using TimePoint = TxFragmentWindow::TimePoint;

MotorMessage Message(int bus, std::uint32_t id, std::uint8_t length, std::uint8_t marker) {
    MotorMessage message{};
    message.bus_idx = bus;
    message.data.id = id;
    message.data.len = length;
    message.data.frame_flags = kCanFrameFlagFdMask;
    for (unsigned i = 0; i < sizeof(message.data.data); ++i) {
        message.data.data[i] = static_cast<std::uint8_t>(marker + i);
    }
    return message;
}

EthercatCanSlot Slot(const EthercatOutputFrame& frame, unsigned index) {
    EthercatCanSlot slot{};
    std::memcpy(&slot, frame[0].data() + index * sizeof(slot), sizeof(slot));
    return slot;
}

class TxFragmentWindowTests : public ::testing::Test, protected EthercatBaseHandle {
protected:
    TxFragmentWindowTests() : EthercatBaseHandle(CreateLogger("tx_fragment_test")) {
        ReplaceSlaveConfigs({GatewayConfig(ethercat::MakePdoLayout({0, 0, 4, 0, 2})),
                             ClassifyOutputPdoSize(sizeof(EthercatClassicCanMsg2))});
        window.Configure(slave_configs_, UsesCanFdSlots);
    }

    std::vector<OutputFrame> Frames() const {
        // CAN2 在第二帧内依次有两个上一拍的尾片、一条短帧和一组新首片。
        MotorMessages messages{Message(2, 17, 48, 10), Message(2, 18, 8, 20),
                               Message(2, 17, 16, 30)};
        for (unsigned i = 0; i < 4; ++i) {
            messages.push_back(Message(4, 25, 8, 40 + i));
            messages.push_back(Message(1 << 16, 1, 8, 50 + i));
        }
        return PackMessages(messages, slave_configs_.size());
    }

    TxFragmentWindow window;
    const TimePoint start{1s};
};

TEST_F(TxFragmentWindowTests, AdjacentActualSendKeepsFullTailAndRetriesDoNotConsumeIt) {
    auto frames = Frames();
    ASSERT_EQ(frames.size(), 3);
    const auto original = frames[1][0].storage;
    window.Sent(frames[0], start, start + 100us);
    EXPECT_EQ(window.Filter(frames[1], start + 1ms, start + 1ms, 1ms), 0u);
    EXPECT_EQ(window.Filter(frames[1], start + 1ms, start + 1100us, 1ms), 0u);
    EXPECT_EQ(frames[1][0].storage, original);
}

TEST_F(TxFragmentWindowTests, SkippedNodeDropsOnlyOldTailAndNewGroupCanFinish) {
    auto frames = Frames();
    ASSERT_EQ(frames.size(), 3);
    const auto original = frames[1];
    window.Sent(frames[0], start, start + 100us);
    EXPECT_EQ(window.Filter(frames[1], start + 1ms, start + 1ms, 1ms), 0u);
    EXPECT_EQ(window.Filter(frames[1], start + 2ms, start + 2ms, 1ms), 2u);
    EXPECT_EQ(Slot(frames[1], 0).data[0], 20u);
    EXPECT_EQ(Slot(frames[1], 1).data[0], 30u);
    EXPECT_EQ(Slot(frames[1], 2).len, 0u);
    EXPECT_EQ(Slot(frames[1], 3).len, 0u);
    EXPECT_EQ(
        std::memcmp(original[0].data() + 4 * sizeof(EthercatCanSlot),
                    frames[1][0].data() + 4 * sizeof(EthercatCanSlot), 2 * sizeof(EthercatCanSlot)),
        0);
    EXPECT_EQ(frames[1][1].storage, original[1].storage);
    window.Sent(frames[1], start + 2ms, start + 2ms);
    EXPECT_EQ(window.Filter(frames[2], start + 3ms, start + 3ms, 1ms), 0u);
    EXPECT_EQ(Slot(frames[2], 0).data[0], 38u);
}

TEST_F(TxFragmentWindowTests, AbsoluteDeadlineIsExclusive) {
    auto frames = Frames();
    ASSERT_EQ(frames.size(), 3);
    window.Sent(frames[0], start, start);
    EXPECT_EQ(window.Filter(frames[1], start + 1ms, start + 2ms - 1ns, 1ms), 0u);
    EXPECT_EQ(window.Filter(frames[1], start + 1ms, start + 2ms, 1ms), 2u);
}

TEST_F(TxFragmentWindowTests, PreparedHeadCannotAuthorizeTailAndResetInvalidatesSentHead) {
    auto frames = Frames();
    ASSERT_EQ(frames.size(), 3);
    auto tail = frames[1];
    EXPECT_EQ(window.Filter(frames[0], start, start, 1ms), 0u);
    EXPECT_EQ(window.Filter(tail, start + 1ms, start + 1ms, 1ms), 2u);
    window.Sent(frames[0], start, start);
    window.Reset();
    EXPECT_EQ(window.Filter(frames[1], start + 1ms, start + 1ms, 1ms), 2u);
}

TEST_F(TxFragmentWindowTests, WrongGroupOrFragmentSequenceIsDiscarded) {
    auto frames = Frames();
    ASSERT_EQ(frames.size(), 3);
    window.Sent(frames[0], start, start);
    for (const unsigned offset : {0u, 4u, 5u}) {
        auto tail = frames[1];
        tail[0].data()[offset] ^= 1;
        EXPECT_EQ(window.Filter(tail, start + 1ms, start + 1ms, 1ms), 2u) << offset;
    }
    auto tail = frames[1];
    tail[0].data()[sizeof(EthercatCanSlot) + 4] ^= 0x20;
    EXPECT_EQ(window.Filter(tail, start + 1ms, start + 1ms, 1ms), 2u);
    window.Sent({}, start + 1ms, start + 1ms);
    EXPECT_EQ(window.Filter(frames[1], start + 2ms, start + 2ms, 1ms), 2u);
}

TEST_F(TxFragmentWindowTests, ContiguousSendsPreserveRealPackingAtAllSlotBoundaries) {
    for (std::uint8_t capacity = 1; capacity <= ethercat::kPdoMaxSlots; ++capacity) {
        ReplaceSlaveConfigs({GatewayConfig(ethercat::MakePdoLayout({0, capacity}))});
        window.Configure(slave_configs_, UsesCanFdSlots);
        for (const std::uint8_t length : {9, 12, 16, 20, 24, 32, 48, 64}) {
            if ((length + 7) / 8 > 2 * capacity) {
                continue;
            }
            for (unsigned offset = 0; offset < capacity; ++offset) {
                SCOPED_TRACE(::testing::Message() << "slots=" << +capacity << ", len=" << +length
                                                  << ", offset=" << offset);
                MotorMessages messages(offset, Message(1, 18, 8, 10));
                messages.push_back(Message(1, 17, length, 30));
                messages.push_back(Message(1, 17, length, 100));
                auto frames = PackMessages(messages, 1);
                window.Reset();
                auto node = start;
                for (auto& frame : frames) {
                    const auto original = frame[0].storage;
                    EXPECT_EQ(window.Filter(frame, node, node + 10us, 1ms), 0u);
                    EXPECT_EQ(frame[0].storage, original);
                    window.Sent(frame, node, node + 10us);
                    node += 1ms;
                }
            }
        }
    }
}

}  // namespace
