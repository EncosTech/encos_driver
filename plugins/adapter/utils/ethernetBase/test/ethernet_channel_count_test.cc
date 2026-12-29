// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <atomic>
#include <future>
#include <gtest/gtest.h>
#include <thread>

#include "managed_adapter_test.h"
#include "utils/ethernetBase/ethernet_base_adapter.h"
#include "utils/ethernetBase/tsn_config.h"

namespace encos {
namespace {
class IdleTransport : public ethernet::Transport {
public:
    std::string ConfigureGate(ethernet::TsnSubscription& tsn) override {
        EXPECT_TRUE(tsn.explicit_gate_off);
        ++off_checks;
        return {};
    }
    unsigned off_checks = 0;
    bool Send(unsigned, const MotorMessages&) override {
        return true;
    }
    MotorMessages Receive(std::vector<ethernet::ReceivedPinSample>*) override {
        return {};
    }
    void Wait(int) override {}
    void Notify() override {}
};

class SampleLoopback : public IdleTransport {
public:
    std::vector<std::vector<uint8_t>> attempts;
    std::vector<uint8_t> response;
    unsigned response_number = 0;
    std::function<void()> stop;
    bool SendPayload(unsigned, const std::vector<uint8_t>& bytes) override {
        const auto packet = DecodeRelayPackets(bytes).value().front();
        if (packet.records.empty())
            return true;
        attempts.push_back(bytes);
        if (attempts.size() == 1)
            return false;
        auto records = packet.records;
        for (auto& record : records) {
            if (auto request = DecodePinSampleRequest(packet.type, record)) {
                RelayPinSampleReply reply{0xA, 0, 0, record.message.data.id};
                reply.raw_ns = {request->at(0), request->at(1), 3, 4, 5, 6};
                reply.gm_ns = {0, 14, 0, 16};
                record.extensions = {EncodePinSampleReply(reply)};
            }
        }
        RelayWireOptions options{RelayProtocol::Emr2, 512, packet.session_id};
        response = EncodeRelayPackets(RelayFrameType::HelperToRelay, records, {}, options).front();
        return true;
    }
    MotorMessages Receive(std::vector<ethernet::ReceivedPinSample>* samples) override {
        if (response.empty())
            return {};
        const auto t7 = ethernet::MonotonicTimeNs();
        auto records =
            ethernet::DecodePayload(response.data(), response.size(), nullptr, samples).value();
        ++response_number;
        for (auto& sample : *samples) {
            sample.received_ns = t7;
            if (response_number == 1) {
                ++sample.session;  // 已过期的适配器会话
                sample.reply.raw_ns[3] = 1;
            }
            if (response_number == 4)
                sample.reply.raw_ns[3] = 9;  // 队尾哨兵，确保重复包已处理
        }
        if (response_number == 4)
            stop();
        return records;
    }
};
}  // namespace
class EthernetBaseAdapterTestAccess {
public:
    static ManagedAdapterGuard<EthernetBaseAdapter> Create(
        bool multi, const ethernet::TsnSubscription& tsn = {}) {
        auto* adapter = static_cast<EthernetBaseAdapter*>(
            EncosDriverManager::Instance().CreateAdapterWithFactory("ethernet-test", [multi, tsn] {
                auto adapter = std::unique_ptr<EthernetBaseAdapter>(new EthernetBaseAdapter(tsn));
                std::thread early_management([&] {
                    EXPECT_FALSE(adapter->HasKnownMotors(multi ? 1 : 0, 0));
                });
                early_management.join();

                adapter->multi_ = multi;
                adapter->peers_[multi ? 1 : 0].channel_count = 2;
                if (multi) {
                    adapter->peers_[2].channel_count = 3;
                    adapter->peers_[3].channel_count = 8;
                }
                adapter->transport_ = std::make_unique<IdleTransport>();
                adapter->running_ = true;
                return adapter.release();
            }));
        return ManagedAdapterGuard<EthernetBaseAdapter>(adapter);
    }

    static unsigned OffChecks(EthernetBaseAdapter& adapter) {
        return static_cast<IdleTransport&>(*adapter.transport_).off_checks;
    }
    static bool HasMotors(EthernetBaseAdapter& adapter, unsigned slave, unsigned channel) {
        return adapter.HasKnownMotors(slave, channel);
    }

    static std::size_t KnownBuses(EthernetBaseAdapter& adapter) {
        return adapter.GetKnownBusesSnapshot().size();
    }

    static void Send(EthernetBaseAdapter& adapter, const MotorMessages& messages) {
        adapter.SendSynchronized(messages);
    }
    static void SetProtocol(EthernetBaseAdapter& adapter, unsigned slave, RelayProtocolMode mode) {
        adapter.peers_.at(slave).protocol_mode = mode;
        adapter.peers_.at(slave).max_payload = 256;
    }
    static std::size_t Queued(EthernetBaseAdapter& adapter, unsigned slave) {
        return adapter.peers_.at(slave).pending.Pop().size();
    }
    static SampleLoopback& InstallLoopback(EthernetBaseAdapter& adapter) {
        adapter.EnablePinSampleCallbacks();
        auto transport = std::make_unique<SampleLoopback>();
        auto& loopback = *transport;
        transport->stop = [&adapter] {
            adapter.running_ = false;
        };
        adapter.transport_ = std::move(transport);
        return loopback;
    }
    static void Run(EthernetBaseAdapter& adapter) {
        adapter.Worker();
    }
};

TEST(EthernetPinSample, RetriesPackedBytesAndDeliversEachFeedbackSampleOnce) {
    ethernet::TsnSubscription tsn;
    tsn.sample_every = 2;
    auto adapter = EthernetBaseAdapterTestAccess::Create(false, tsn);
    auto& link = EthernetBaseAdapterTestAccess::InstallLoopback(*adapter);
    EthernetBaseAdapterTestAccess::SetProtocol(*adapter, 0, RelayProtocolMode::Emr2);
    adapter->GetBus(0);
    std::promise<PinSample> completed;
    auto result = completed.get_future();
    std::promise<void> last;
    auto drained = last.get_future();
    std::atomic<unsigned> calls{0};
    adapter->SetPinSampleCallback([&](const PinSample& sample) {
        if (!calls++)
            completed.set_value(sample);
        if (sample.raw_ns[3] == 9)
            last.set_value();
    });
    MotorMessages commands(3);
    for (unsigned i = 0; i < commands.size(); ++i) {
        commands[i].bus_idx = 0;
        commands[i].data.id = 1 + i;
    }
    EthernetBaseAdapterTestAccess::Send(*adapter, commands);
    EthernetBaseAdapterTestAccess::Run(*adapter);
    ASSERT_EQ(link.attempts.size(), 2U);
    EXPECT_EQ(link.attempts[0], link.attempts[1]);
    ASSERT_EQ(result.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    auto sample = result.get();
    ASSERT_EQ(drained.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    EXPECT_EQ(sample.origin_id, 2U);
    EXPECT_EQ(sample.feedback_id, 2U);
    EXPECT_EQ(sample.raw_ns[3], 4U);
    EXPECT_LE(sample.raw_ns[0], sample.raw_ns[1]);
    EXPECT_LE(sample.raw_ns[1], sample.raw_ns[6]);
    EXPECT_LE(sample.raw_ns[6], sample.raw_ns[7]);
    EXPECT_EQ(sample.gm_valid, 0x28);
    EXPECT_EQ(sample.gm_ns[5], 16U);
    adapter->SetPinSampleCallback({});
    EXPECT_EQ(calls.load(), 2U);
}

TEST(EthernetChannelCount, ManagementLookupDoesNotCreateBusesBeforeOrAfterRegistration) {
    auto adapter = EthernetBaseAdapterTestAccess::Create(true);
    EXPECT_FALSE(EthernetBaseAdapterTestAccess::HasMotors(*adapter, 1, 0));
    EXPECT_EQ(EthernetBaseAdapterTestAccess::KnownBuses(*adapter), 0U);

    auto* bus = adapter->GetBus(1, 0);
    EXPECT_FALSE(EthernetBaseAdapterTestAccess::HasMotors(*adapter, 1, 0));
    auto& manager = EncosDriverManager::Instance();
    manager.CreateMotor(bus, 1, MotorModel::EC_A4310_P2);
    EXPECT_TRUE(EthernetBaseAdapterTestAccess::HasMotors(*adapter, 1, 0));
    EXPECT_FALSE(EthernetBaseAdapterTestAccess::HasMotors(*adapter, 1, 1));
    EXPECT_EQ(EthernetBaseAdapterTestAccess::KnownBuses(*adapter), 1U);
}

TEST(EthernetChannelCount, ManagementLookupToleratesConcurrentBusRetirement) {
    auto adapter = EthernetBaseAdapterTestAccess::Create(true);
    std::atomic<bool> running{true};
    std::atomic<unsigned> failures{0};
    std::thread management([&] {
        while (running) {
            try {
                (void) EthernetBaseAdapterTestAccess::HasMotors(*adapter, 1, 0);
            } catch (...) {
                ++failures;
            }
        }
    });

    auto& manager = EncosDriverManager::Instance();
    for (unsigned i = 0; i < 100; ++i) {
        auto* bus = adapter->GetBus(1, 0);
        manager.CreateMotor(bus, 1, MotorModel::EC_A4310_P2);
        manager.DestroyBus(bus);
    }

    running = false;
    management.join();
    EXPECT_EQ(failures, 0U);
    EXPECT_FALSE(EthernetBaseAdapterTestAccess::HasMotors(*adapter, 1, 0));
}

TEST(EthernetChannelCount, EnumeratesActualBusesOnMixedSlaves) {
    auto adapter = EthernetBaseAdapterTestAccess::Create(true);
    const auto buses = adapter->GetBuses();
    EXPECT_EQ(buses.size(), 13U);
    for (const auto [slave, count] : std::map<int, int>{{1, 2}, {2, 3}, {3, 8}}) {
        for (int channel = 0; channel < count; ++channel) {
            EXPECT_EQ(buses.count((slave << 16) | channel), 1U);
        }
        EXPECT_EQ(buses.count((slave << 16) | count), 0U);
    }
}

TEST(EthernetChannelCount, RejectsOutOfRangeBatchWithoutQueueingValidPrefix) {
    auto adapter = EthernetBaseAdapterTestAccess::Create(true);
    MotorMessage valid{}, invalid{};
    valid.bus_idx = (1 << 16) | 1;
    valid.data.id = 1;
    valid.data.len = 1;
    invalid = valid;
    invalid.bus_idx = (2 << 16) | 3;
    EXPECT_THROW(EthernetBaseAdapterTestAccess::Send(*adapter, {valid, invalid}),
                 std::invalid_argument);
    EXPECT_EQ(EthernetBaseAdapterTestAccess::Queued(*adapter, 1), 0U);
    EXPECT_NO_THROW(EthernetBaseAdapterTestAccess::Send(*adapter, {valid}));
    EXPECT_EQ(EthernetBaseAdapterTestAccess::Queued(*adapter, 1), 1U);
}

TEST(EthernetChannelCount, DirectConnectionUsesOnlyLocalActualChannels) {
    auto adapter = EthernetBaseAdapterTestAccess::Create(false);
    const auto buses = adapter->GetBuses();
    EXPECT_EQ(buses.size(), 2U);
    EXPECT_EQ(buses.count(1), 1U);
    MotorMessage message{};
    message.data.id = 1;
    message.data.len = 1;
    for (const int invalid : {-1, 2, (1 << 16) | 1}) {
        message.bus_idx = invalid;
        EXPECT_THROW(EthernetBaseAdapterTestAccess::Send(*adapter, {message}),
                     std::invalid_argument);
    }
    message.bus_idx = 1;
    EXPECT_NO_THROW(EthernetBaseAdapterTestAccess::Send(*adapter, {message}));
}

TEST(EthernetChannelCount, ReusesAdapterForSameTsnRequestAndRejectsChanges) {
    const auto tsn =
        ethernet::ReadTsnConfig(AdapterExtend::Parse(R"({"tsn":{"sample_every":37}})"));
    auto adapter = EthernetBaseAdapterTestAccess::Create(true, tsn);
    EXPECT_EQ(EncosDriverManager::Instance().CreateAdapterWithFactory(
                  "ethernet-test", R"({"tsn":{"enabled":false,"sample_every":37.0}})",
                  []() -> BaseAdapter* {
                      return nullptr;
                  }),
              adapter.get());
    EXPECT_EQ(EthernetBaseAdapterTestAccess::OffChecks(*adapter), 1U);
    EXPECT_THROW(adapter->UpdateBusExtend(R"({"tsn":{"sample_every":38}})"), std::invalid_argument);
    EXPECT_THROW(adapter->UpdateBusExtend(R"({"tsn":{"enabled":false}})"), std::invalid_argument);
    EXPECT_THROW(adapter->UpdateBusExtend(R"({"buses":{"2:0":{"tsn":{"enabled":true}}}})"),
                 std::invalid_argument);
}

TEST(EthernetChannelCount, UpdateChecksAllChannelRangesBeforeApplyingAnyBus) {
    auto adapter = EthernetBaseAdapterTestAccess::Create(true);
    try {
        adapter->UpdateBusExtend(
            R"({"buses":{"1:0":{"bitrate":500000},"2:3":{"bitrate":500000}}})");
        FAIL() << "Out-of-range channel accepted";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string(error.what()).find("2:3"), std::string::npos);
    }
}
}  // namespace encos

namespace encos {
TEST(EthernetChannelCount, MixedProtocolsValidateEntireSubmissionBeforeEnqueue) {
    auto adapter = EthernetBaseAdapterTestAccess::Create(true);
    EthernetBaseAdapterTestAccess::SetProtocol(*adapter, 1, RelayProtocolMode::Emr2);
    MotorMessage fd{};
    fd.bus_idx = 1 << 16;
    fd.data.id = 1;
    fd.data.len = 64;
    fd.data.frame_flags = kCanFrameFlagFdMask;
    auto legacy = fd;
    legacy.bus_idx = 2 << 16;
    EXPECT_THROW(EthernetBaseAdapterTestAccess::Send(*adapter, {fd, legacy}),
                 std::invalid_argument);
    EXPECT_EQ(EthernetBaseAdapterTestAccess::Queued(*adapter, 1), 0U);
    EXPECT_EQ(EthernetBaseAdapterTestAccess::Queued(*adapter, 2), 0U);
    legacy.data.len = 8;
    EXPECT_NO_THROW(EthernetBaseAdapterTestAccess::Send(*adapter, {fd, legacy}));
    EXPECT_EQ(EthernetBaseAdapterTestAccess::Queued(*adapter, 1), 1U);
    EXPECT_EQ(EthernetBaseAdapterTestAccess::Queued(*adapter, 2), 1U);
}
}  // namespace encos

namespace encos::ethernet {
static TsnSubscription TsnFields(const char* fields) {
    return ReadTsnConfig(AdapterExtend::Parse(std::string(R"({"tsn":)") + fields + "}"));
}

TEST(EthernetTsnConfig, DefaultsLeaveTransportAndManagementUntouched) {
    const auto config = ReadTsnConfig(AdapterExtend{});
    EXPECT_EQ(config.sample_every, 0U);
    EXPECT_FALSE(config.host_gate);
    EXPECT_FALSE(config.explicit_gate_off);
    EXPECT_EQ(TsnFields(R"({"sample_every":0})").sample_every, 0U);
    EXPECT_EQ(TsnFields(R"({"sample_every":3})").sample_every, 3U);
    EXPECT_THROW(TsnFields(R"({"sample_every":0.5})"), std::invalid_argument);
}
TEST(EthernetTsnConfig, OnlyExplicitOffRequestsGateCheck) {
    EXPECT_TRUE(TsnFields(R"({"enabled":false})").explicit_gate_off);
    EXPECT_FALSE(TsnFields(R"({"sample_every":1})").explicit_gate_off);
    EXPECT_FALSE(TsnFields(R"({"enabled":true})").explicit_gate_off);
    auto pin_only = AdapterExtend::Parse(R"({"tsn":{"sample_every":1}})");
    EXPECT_FALSE(ReadTsnConfig(pin_only).explicit_gate_off);
}
TEST(EthernetTsnConfig, AdapterConfigSupportsCombinedGateAndSampling) {
    const char* json = R"({"enabled":true,"motor_window_bp":5500,"sample_every":4})";
    auto cfg = TsnFields(json);
    EXPECT_TRUE(cfg.host_gate);
    EXPECT_EQ(cfg.window_bp, 5500);
    EXPECT_EQ(cfg.phase_us, UINT32_MAX);
    EXPECT_EQ(cfg.sample_every, 4U);
    cfg = ReadTsnConfig(AdapterExtend::Parse(R"({"tsn":{"sample_every":1}})"));
    EXPECT_FALSE(cfg.host_gate);
    cfg = ReadTsnConfig(AdapterExtend::Parse(R"({"tsn":{"sample_every":100.0}})"));
    EXPECT_EQ(cfg.sample_every, 100U);
}
TEST(EthernetTsnConfig, RejectsAmbiguousScopeTypeOverflowAndEmptyWindows) {
    for (const char* text :
         {R"({"enabled":true,"guard_us":450})", R"({"enabled":true,"phase_us":1000})",
          R"({"enabled":true,"period_us":0})",
          R"({"enabled":true,"period_us":18446744073709551615})", R"({"pin_rx":true})",
          R"({"sample_every":-1})", R"({"sample_every":1.2})", R"({"unknown":42})"})
        EXPECT_THROW(TsnFields(text), std::invalid_argument) << text;
    EXPECT_THROW(ReadTsnConfig(AdapterExtend::Parse(R"({"buses":{"1":{"tsn":{}}}})")),
                 std::invalid_argument);
}
}  // namespace encos::ethernet
