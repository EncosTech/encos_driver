// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cmath>
#include <cstdint>
#include <future>
#include <gtest/gtest.h>
#include <memory>

#include "device/motor/pack_helper.h"
#include "test_fixtures.h"

namespace encos {
namespace {

TEST(FeedbackCurrentTests, DecodesSignedBigEndianCurrentForPositionAndSpeed) {
    constexpr struct {
        uint16_t raw;
        float amps;
    } kCases[] = {
        {0x0000, 0.00f},  {0x0001, 0.01f},   {0xFFFF, -0.01f},   {0x0026, 0.38f},
        {0xFFDA, -0.38f}, {0x0032, 0.50f},   {0xFFCE, -0.50f},   {0x0064, 1.00f},
        {0xFF9C, -1.00f}, {0x7FFF, 327.67f}, {0x8000, -327.68f},
    };
    for (const auto version : {0U, 0x26120514U}) {
        MotorProperties ranges{};
        ranges.fw_version = version;
        ranges.current = {-60.f, 60.f};
        for (const auto& [raw, amps] : kCases) {
            SCOPED_TRACE(testing::Message() << "fw=" << version << " raw=" << raw);
            // D[1..4] 为 -90.0（度或 rpm），D[0] 低五位为故障码 6。
            MotorPackMsg pack{1,
                              0,
                              8,
                              {0x46, 0xC2, 0xB4, 0, 0, static_cast<uint8_t>(raw >> 8),
                               static_cast<uint8_t>(raw), 80}};
            const auto position = AutoDecodeFeedback(pack, ranges);
            pack.data[0] = 0x66;
            const auto speed = AutoDecodeFeedback(pack, ranges);
            EXPECT_FLOAT_EQ(position.current, amps);
            EXPECT_FLOAT_EQ(speed.current, amps);
            EXPECT_FLOAT_EQ(position.position, -M_PIf / 2);
            EXPECT_FLOAT_EQ(speed.speed, -3 * M_PIf);
            EXPECT_TRUE(std::isnan(position.speed));
            EXPECT_TRUE(std::isnan(speed.position));
            for (const auto& status : {position, speed}) {
                EXPECT_TRUE(std::isnan(status.mos_temperature));
                EXPECT_FLOAT_EQ(status.motor_temperature, version == 0 ? 15.f : 25.f);
                EXPECT_EQ(status.error, version == 0 ? MotorError::BrakeVoltageHigh
                                                     : MotorError::OutputEncoderError);
            }
        }
    }
}

TEST(FeedbackCurrentTests, TypeOneUsesPackedTwelveBitRange) {
    MotorProperties ranges{};
    ranges.current = {-60.f, 60.f};
    // 0x555 占 12 位量程的三分之一，D[4] 高四位属于速度。
    const MotorPackMsg pack{1, 0, 8, {0x20, 0, 0, 0, 0xA5, 0x55, 100, 110}};
    const auto status = AutoDecodeFeedback(pack, ranges);
    EXPECT_EQ(status.error, MotorError::NoError);
    EXPECT_FLOAT_EQ(status.current, -20.f);
    EXPECT_FLOAT_EQ(status.motor_temperature, 25.f);
    EXPECT_FLOAT_EQ(status.mos_temperature, 30.f);
}

class FakeFeedbackCurrentTests : public MotorTestFixture {};

TEST_F(FakeFeedbackCurrentTests, SynchronousControlsPreserveCurrentOnCanAndCanFd) {
    const auto range = motor->GetProperties().current;
    const float step = (range.max - range.min) / 4095.f;
    for (const bool can_fd : {false, true}) {
        if (can_fd) {
            motor->EnableCanFd();
        }
        for (const float amps : {-0.5f, 0.5f, -0.5f, 0.f}) {
            SCOPED_TRACE(testing::Message() << "CAN FD=" << can_fd << " amps=" << amps);
            const auto first = motor->CurControl<1>(amps);
            const auto second = motor->CurControl<2>(amps);
            const auto third = motor->CurControl<3>(amps);
            EXPECT_EQ(first.error, MotorError::NoError);
            EXPECT_EQ(second.error, MotorError::NoError);
            EXPECT_EQ(third.error, MotorError::NoError);
            EXPECT_NEAR(first.current, amps, step);
            EXPECT_FLOAT_EQ(second.current, amps);
            EXPECT_FLOAT_EQ(third.current, amps);
            EXPECT_EQ(CanFrameFlagsUseCanFd(LastCommand(*adapter).raw_frame_flags), can_fd);
            EXPECT_FLOAT_EQ(motor->GetParameter<MotorParameter::Current>(), amps);
        }
        const auto check = [](const auto& feedback, float expected) {
            EXPECT_EQ(feedback.error, MotorError::NoError);
            EXPECT_FLOAT_EQ(feedback.current, expected);
        };
        check(motor->TorControl<2>(-0.5f), -0.5f);
        check(motor->TorControl<3>(-0.5f), -0.5f);
        check(motor->SpdControl<3>(-0.1f, 0.5f), 0.5f);
        check(motor->Stop<2>(MotorStopMode::DynamicBrake, 0.f), 0.f);
    }
}

TEST_F(FakeFeedbackCurrentTests, AsyncPositionFeedbackMatchesCallbackAndPolling) {
    // 位置命令的限流值始终为正，独立模拟实际电流的方向变化。
    motor->EnableCanFd();
    adapter->SetReplyMode(FakeReplyMode::Manual);
    for (const int type : {2, 3}) {
        for (const float amps : {0.5f, -0.5f, 0.f}) {
            auto received = std::make_shared<std::promise<MotorStatus>>();
            auto future = received->get_future();
            motor->SetOnStatus([received](const MotorStatus& status) {
                received->set_value(status);
            });
            adapter->SetDecodedCommandObserver([this, amps](const FakeCommandRecord& command) {
                const auto& pos = std::get<FakePosControlPayload>(command.payload);
                MotorStatus status{MotorError::NoError, pos.position, pos.speed, amps, 25.f, 30.f};
                auto reply = adapter->MakeFeedbackMessage(0, 1, status, pos.feedback_type);
                reply.data.frame_flags = command.raw_frame_flags;
                adapter->InjectMessage(reply);
            });
            motor->PosControl<0>(0.1f, 0.15f, 0.6f, type);
            ASSERT_EQ(future.wait_for(std::chrono::seconds(1)), std::future_status::ready);
            const auto callback = future.get();
            const auto polled = motor->GetStatus(0);
            ASSERT_TRUE(polled);
            EXPECT_EQ(callback.error, MotorError::NoError);
            EXPECT_FLOAT_EQ(callback.current, amps);
            EXPECT_FLOAT_EQ(polled->current, callback.current);
            EXPECT_EQ(std::isnan(polled->position), type == 3);
            EXPECT_EQ(std::isnan(polled->speed), type == 2);
            EXPECT_TRUE(std::isnan(polled->mos_temperature));
        }
    }
    adapter->ClearDecodedCommandObserver();
    motor->SetOnStatus(nullptr);
}

}  // namespace
}  // namespace encos
