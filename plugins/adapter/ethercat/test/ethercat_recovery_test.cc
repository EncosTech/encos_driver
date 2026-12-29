// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <gtest/gtest.h>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "ethercat_handle.h"

namespace {
struct SimulatedLink {
    uint16 state = EC_STATE_OPERATIONAL;
    uint16 requested = EC_STATE_NONE;
    int wkc = 3;
    unsigned exchanges = 0;
    unsigned reconfigurations = 0;
    unsigned recoveries = 0;
    unsigned callbacks = 0;
    unsigned stop_after = 0;
    EthercatHandle* owner = nullptr;
    std::array<uint8_t, kEthercatMaxMessageSize> output{};
    std::array<uint8_t, kEthercatMaxMessageSize> last_output{};
};
SimulatedLink* simulated_link = nullptr;

using namespace std::chrono_literals;
struct CycleSimulation : SimulatedLink {
    using Time = std::chrono::steady_clock::time_point;
    Time now{};
    std::chrono::microseconds state_latency = 400us;
    std::chrono::microseconds exchange_time = 700us;
    std::vector<Time> starts;
    std::vector<Time> reads;
    std::vector<std::chrono::nanoseconds> wake_delays;
    std::function<void()> on_prepare;
    unsigned al_reads = 0;
    std::optional<int> al_responders;
    unsigned closes = 0;
    std::vector<uint32_t> output_ids;
    unsigned sleeps = 0;
    std::function<void(ecx_contextt&)> on_receive;
};

thread_local CycleSimulation* cycle = nullptr;
struct LifecycleSimulation {
    std::map<std::pair<uint16, uint16>, std::vector<uint8>> registers;
    std::vector<std::string> events;
    unsigned operations = 0;
    unsigned fail_operation = 0;
    bool discard_writes = false;
    bool disconnected = false;
    bool stall_state_check = false;
    int state_timeout = 0;
    uint16 requested = EC_STATE_NONE;
    void Set(uint16 slave, uint16 address, uint16 value) {
        registers[{slave, address}] = {static_cast<uint8>(value), static_cast<uint8>(value >> 8)};
    }
    uint16 Get(uint16 slave, uint16 address) {
        const auto& bytes = registers.at({slave, address});
        return bytes[0] | (bytes.size() > 1 ? static_cast<uint16>(bytes[1] << 8) : 0);
    }
};
LifecycleSimulation* lifecycle = nullptr;
std::vector<std::pair<uint16, uint16>> timing_writes;

struct GatewaySimulation {
    explicit GatewaySimulation(const ethercat::PdoSlots& slots, bool blocks = false)
        : initial_slots(slots) {
        const unsigned block_slots = blocks ? slots.front() : 10;
        for (const auto base : {0x1600, 0x1a00}) {
            const auto data = base == 0x1600 ? 0x7010U : 0x6000U;
            auto& assignment = objects[base == 0x1600 ? 0x1c12 : 0x1c13];
            unsigned block = base;
            for (unsigned bus = 0; bus < slots.size(); ++bus) {
                const auto custom = base + 0x10 + bus;
                auto& channel = objects[custom];
                channel[0] = blocks ? 220U : 11U * slots[bus];
                if (!blocks && slots[bus]) {
                    assignment[++assignment[0]] = custom;
                }
                for (unsigned sub = 1; sub <= 220; ++sub) {
                    const auto bits = sub % 11 == 1 ? 32U : 8U;
                    const auto entry = ((data + bus) << 16) | (sub << 8) | bits;
                    channel[sub] = entry;
                    if (sub <= 11 * block_slots) {
                        if (objects[block][0] == 255) {
                            ++block;
                        }
                        auto& current = objects[block];
                        if (blocks && !current[0]) {
                            assignment[++assignment[0]] = block;
                        }
                        current[++current[0]] = entry;
                    }
                }
            }
        }
    }

    static int ConfigInit(ecx_contextt* context) {
        context->slavecount = 1;
        context->grouplist[0] = {};
        const auto& gateway = *static_cast<GatewaySimulation*>(context->userdata);
        auto& info = context->slavelist[1];
        info = {};
        info.configadr = 1;
        info.eep_man = gateway.vendor;
        info.eep_id = 2;
        info.eep_rev = 2;
        info.blockLRW = gateway.block_lrw;
        info.state = EC_STATE_PRE_OP;
        info.mbx_l = info.mbx_rl = 128;
        info.mbx_proto = ECT_MBXPROT_COE;
        info.SMtype[2] = 3;
        info.SMtype[3] = 4;
        info.SM[2].StartAddr = htoes(0x1100);
        info.SM[3].StartAddr = htoes(gateway.input_start);
        info.SM[2].SMlength = info.SM[3].SMlength = htoes(1120);
        info.SM[2].SMflags = htoel(0x10024);
        info.SM[3].SMflags = htoel(0x10020);
        if (gateway.second_gateway) {
            auto& second = context->slavelist[++context->slavecount];
            second = info;
            second.configadr = 2;
            second.eep_rev = 4;
            second.SM[3].StartAddr = htoes(gateway.second_gateway->input_start);
            second.blockLRW = gateway.second_gateway->block_lrw;
        } else if (gateway.other_bytes) {
            auto& other = context->slavelist[++context->slavecount];
            other = {};
            other.configadr = 2;
            other.eep_man = 0xffea;
            other.eep_id = 1;
            other.SMtype[2] = 3;
            other.SMtype[3] = 4;
            other.SM[2].SMlength = other.SM[3].SMlength = htoes(gateway.other_bytes);
        }
        return context->slavecount;
    }

    static GatewaySimulation& ForSlave(ecx_contextt* context, uint16 slave) {
        auto& first = *static_cast<GatewaySimulation*>(context->userdata);
        return slave == 2 && first.second_gateway ? *first.second_gateway : first;
    }

    int Upload(uint16 index, uint8 sub, boolean ca, int* length, void* data) {
        ++uploads[index];
        if (index == timeout || !objects.count(index)) {
            return 0;
        }
        const auto& entries = objects.at(index);
        EXPECT_FALSE(ca);
        const int size = sub == 0 ? 1 : (index >= 0x1c12 ? 2 : 4);
        if (sub > entries[0] || *length < size) {
            return 0;
        }
        const uint32 value = htoel(entries[sub]);
        *length = size - static_cast<int>(short_read == std::make_pair(index, sub));
        std::memcpy(data, &value, *length);
        return 1;
    }

    const ethercat::PdoSlots initial_slots;
    std::map<uint16, std::array<uint32, 256>> objects;
    std::map<uint16, unsigned> uploads;
    std::vector<std::pair<uint16, uint16>> registers;
    std::vector<uint16> downloads;
    std::pair<uint16, uint8> short_read{};
    uint16 timeout{};
    uint32 vendor{0xffea};
    uint16 input_start{0x2b40};
    uint32 mapped_bytes{};
    uint16 other_bytes{};
    GatewaySimulation* second_gateway{};
    bool block_lrw{};
    uint16 watchdog{};
    bool short_output{};
    bool short_input{};
    unsigned map_calls{};
    std::function<void(ec_slavet&)> after_mapping;
};
}  // namespace

class EthercatHandleTestAccess {
public:
    static const ecx_contextt& MapGateway(EthercatHandle& handle, GatewaySimulation& gateway) {
        handle.ctx_.userdata = &gateway;
        handle.has_gateways_ = true;
        handle.io_.config_init = GatewaySimulation::ConfigInit;
        handle.io_.config_init(&handle.ctx_);
        handle.io_.state_check = [](ecx_contextt* context, uint16 slave, uint16 state, int) {
            EXPECT_EQ(state, EC_STATE_PRE_OP);
            return context->slavelist[slave].state;
        };
        handle.io_.sdo_read = [](ecx_contextt* context, uint16 slave, uint16 index, uint8 sub,
                                 boolean ca, int* length, void* data, int) {
            EXPECT_EQ(context->slavelist[slave].state, EC_STATE_PRE_OP);
            return GatewaySimulation::ForSlave(context, slave).Upload(index, sub, ca, length, data);
        };
        handle.io_.sdo_write = [](ecx_contextt* context, uint16 slave, uint16 index, uint8 sub,
                                  boolean ca, int size, const void* data, int) {
            auto& simulated = GatewaySimulation::ForSlave(context, slave);
            simulated.downloads.push_back(index);
            if (index < 0x2300) {
                EXPECT_EQ(context->slavelist[slave].state, EC_STATE_PRE_OP);
                EXPECT_FALSE(ca);
                if (size != (sub == 0 ? 1 : 2)) {
                    return 0;
                }
                uint32 value = 0;
                std::memcpy(&value, data, size);
                simulated.objects.at(index)[sub] = etohl(value);
            }
            return 1;
        };
        handle.io_.read_register = [](ecx_portt* port, uint16, uint16 address, uint16 length,
                                      void* data, int) {
            auto* context = reinterpret_cast<ecx_contextt*>(port);
            auto& simulated = *static_cast<GatewaySimulation*>(context->userdata);
            if (address == 0x0400 || address == 0x0420) {
                EXPECT_EQ(length, 2);
                *static_cast<uint16*>(data) = address == 0x0400 ? htoes(2498) : simulated.watchdog;
            } else {
                EXPECT_TRUE(address == 0x0814 || address == 0x0816);
                EXPECT_EQ(length, 1);
                *static_cast<uint8*>(data) = address == 0x0814 ? 0x64 : 1;
            }
            return 1;
        };
        handle.io_.write_register = [](ecx_portt* port, uint16 slave, uint16 address, uint16 length,
                                       void* data, int) {
            static_assert(offsetof(ecx_contextt, port) == 0);
            auto* context = reinterpret_cast<ecx_contextt*>(port);
            EXPECT_EQ(slave, 1);
            if (address == 0x0420) {
                EXPECT_EQ(length, 2);
                static_cast<GatewaySimulation*>(context->userdata)->watchdog =
                    *static_cast<uint16*>(data);
                return 1;
            }
            ADD_FAILURE() << "Unexpected direct register write to " << address;
            static_cast<GatewaySimulation*>(context->userdata)
                ->registers.emplace_back(address, length);
            return 1;
        };
        handle.io_.map_group = [](ecx_contextt* context, void* buffer, uint8 group) {
            EXPECT_EQ(group, 0);
            auto& first = *static_cast<GatewaySimulation*>(context->userdata);
            ++first.map_calls;
            auto* cursor = static_cast<uint8*>(buffer);
            for (int slave = 1; slave <= context->slavecount; ++slave) {
                auto& info = context->slavelist[slave];
                EXPECT_EQ(info.group, group);
                auto& device = GatewaySimulation::ForSlave(context, slave);
                const bool other = slave == 2 && first.other_bytes;
                uint32 bytes = other ? first.other_bytes : device.mapped_bytes;
                if (!bytes) {
                    const auto& assignment = device.objects.at(0x1c12);
                    unsigned entries = 0;
                    for (unsigned i = 1; i <= assignment[0]; ++i) {
                        entries += device.objects.at(assignment[i])[0];
                    }
                    bytes = entries / 11 * 14;
                }
                info.Obytes = info.Ibytes = bytes;
                info.SM[2].SMlength = info.SM[3].SMlength = htoes(static_cast<uint16>(bytes));
                info.Obits = bytes * 8 - (other && device.short_output);
                info.Ibits = bytes * 8 - (other && device.short_input);
                info.outputs = cursor;
                cursor += bytes;
            }
            for (int slave = 1; slave <= context->slavecount; ++slave) {
                auto& info = context->slavelist[slave];
                info.inputs = cursor;
                cursor += info.Ibytes;
            }
            auto& mapped = context->grouplist[group];
            mapped.outputsWKC = mapped.inputsWKC = context->slavecount;
            if (first.after_mapping) {
                first.after_mapping(context->slavelist[1]);
            }
            return static_cast<int>(cursor - static_cast<uint8*>(buffer));
        };
        handle.MapProcessData();
        return handle.ctx_;
    }
    static encos::MotorMessages ReadGatewayInput(EthercatHandle& handle) {
        return handle.ReadInputs(handle.cycle_period_);
    }
    static void RequestLayout(EthercatHandle& handle, const ethercat::PdoLayout& layout,
                              int position = 0) {
        for (std::size_t bus = 0; bus < layout.slots.size(); ++bus) {
            handle.pdo_requests_[position][bus] = layout.slots[bus];
        }
    }
    static const ecx_contextt& MapRequestedGateway(EthercatHandle& handle,
                                                   GatewaySimulation& gateway) {
        RequestLayout(handle, ethercat::MakePdoLayout(gateway.initial_slots));
        if (gateway.second_gateway) {
            RequestLayout(handle, ethercat::MakePdoLayout(gateway.second_gateway->initial_slots),
                          1);
        }
        return MapGateway(handle, gateway);
    }
    static int ExpectedWkc(const EthercatHandle& handle) {
        return handle.expected_wkc_.load();
    }
    static std::size_t BufferCapacity(const EthercatHandle& handle) {
        return handle.io_map_.size();
    }
    static bool WriteQueuedOutput(EthercatHandle& handle) {
        EthercatHandle::OutputFrame frame;
        const bool available = handle.PrepareNextFrame(frame);
        handle.WriteOutputs(frame);
        return available;
    }
    static void AttachLifecycle(EthercatHandle& handle, LifecycleSimulation& simulation,
                                bool operational = true) {
        lifecycle = &simulation;
        handle.context_closed_.store(false);
        handle.operational_requested_ = operational;
        handle.ctx_.slavecount = 2;
        for (int slave = 1; slave <= 2; ++slave) {
            auto& info = handle.ctx_.slavelist[slave];
            info.configadr = static_cast<uint16>(slave);
            info.Obytes = 1120;
            info.SMtype[2] = 3;
            info.SM[2].StartAddr = htoes(0x1100);
            info.SM[2].SMlength = htoes(1120);
            info.SM[2].SMflags = htoel(0x10024);
            simulation.Set(slave, 0x0400, 2498);
            simulation.Set(slave, 0x0420, 0);
            simulation.registers[{slave, 0x0814}] = {0x24};
            simulation.registers[{slave, 0x0816}] = {1};
        }
        handle.io_.read_register = [](ecx_portt*, uint16 slave, uint16 address, uint16 length,
                                      void* data, int) {
            if (++lifecycle->operations == lifecycle->fail_operation) {
                return 0;
            }
            const auto& bytes = lifecycle->registers.at({slave, address});
            EXPECT_EQ(length, bytes.size());
            std::memcpy(data, bytes.data(), length);
            return 1;
        };
        handle.io_.write_register = [](ecx_portt*, uint16 slave, uint16 address, uint16 length,
                                       void* data, int) {
            if (++lifecycle->operations == lifecycle->fail_operation) {
                return 0;
            }
            if (address == 0x0814) {
                EXPECT_EQ(lifecycle->Get(slave, 0x0816) & 1, 0);
            }
            if (!lifecycle->discard_writes) {
                const auto* bytes = static_cast<const uint8*>(data);
                lifecycle->registers[{slave, address}] = {bytes, bytes + length};
            }
            return 1;
        };
        handle.io_.write_state = [](ecx_contextt* context, uint16 slave) {
            EXPECT_EQ(slave, 0);
            lifecycle->requested = context->slavelist[slave].state;
            lifecycle->events.emplace_back("request");
            return lifecycle->disconnected ? 0 : context->slavecount;
        };
        handle.io_.state_check = [](ecx_contextt* context, uint16 slave, uint16 state,
                                    int timeout) {
            lifecycle->state_timeout = timeout;
            if (lifecycle->stall_state_check) {
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::microseconds(timeout);
                do {
                    std::this_thread::sleep_until(deadline);
                } while (std::chrono::steady_clock::now() < deadline);
            }
            lifecycle->events.push_back("check" + std::to_string(slave));
            context->slavelist[slave].state =
                lifecycle->disconnected ? static_cast<uint16>(EC_STATE_NONE) : state;
            return context->slavelist[slave].state;
        };
        handle.io_.close = [](ecx_contextt*) {
            lifecycle->events.emplace_back("close");
        };
    }
    static bool ConfigureWatchdogs(EthercatHandle& handle) {
        return handle.ConfigureWatchdogs();
    }
    static int RestoreWatchdog(EthercatHandle& handle, uint16 slave) {
        return handle.ctx_.slavelist[slave].PO2SOconfig(&handle.ctx_, slave);
    }
    static void SetInputOnly(EthercatHandle& handle, int slave) {
        handle.ctx_.slavelist[slave].Obytes = 0;
        handle.ctx_.slavelist[slave].Obits = 0;
    }
    static void RemoveOutputSm(EthercatHandle& handle) {
        handle.ctx_.slavelist[1].SMtype[2] = 4;
    }
    static uint32 SmFlags(EthercatHandle& handle) {
        return etohl(handle.ctx_.slavelist[1].SM[2].SMflags);
    }
    static AdapterExtend ParseOptions(EthercatHandle& handle, const std::string& json) {
        handle.extend_ = AdapterExtend::Parse(json);
        handle.cycle_period_ = encos::ethercat::ExtractCyclePeriod(handle.extend_);
        handle.ParseWatchdogOptions();
        return handle.extend_;
    }
    static void ConfigureTimingSlaves(EthercatHandle& handle,
                                      const std::vector<std::size_t>& counts,
                                      const std::string& json) {
        handle.ctx_.slavecount = static_cast<int>(counts.size());
        handle.slave_configs_.resize(counts.size());
        for (std::size_t slave = 0; slave < counts.size(); ++slave) {
            handle.slave_configs_[slave].bus_count = counts[slave];
            handle.slave_configs_[slave].motors_per_bus = 8;
        }
        handle.extend_ = AdapterExtend::Parse(json);
        timing_writes.clear();
        handle.io_.sdo_write = [](ecx_contextt*, uint16 slave, uint16 index, uint8, boolean, int,
                                  const void*, int) {
            timing_writes.emplace_back(slave, index);
            return 1;
        };
    }
    static bool ApplyTimings(EthercatHandle& handle) {
        return handle.ApplyChannelTimings();
    }
    static bool WaitForRequests(EthercatHandle& handle, std::size_t count) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard<std::mutex> lock(handle.reconfigure_mutex_);
                if (handle.pending_reconfigure_.size() == count) {
                    return true;
                }
            }
            std::this_thread::yield();
        }
        handle.RequestStop();
        return false;
    }
    static void ServiceRequest(EthercatHandle& handle) {
        handle.ServicePendingReconfigure();
    }
    static std::unique_ptr<EthercatHandle> Create() {
        auto handle = std::unique_ptr<EthercatHandle>(new EthercatHandle(
            encos::CreateLogger("ethercat_recovery_test", encos::LogLevel::Off)));
        handle->running_.store(true);
        handle->in_operational_.store(true);
        handle->ctx_.slavecount = 1;
        // 仅测试普通 SOEM 恢复时，使用每路 8 槽的固定 3CAN。
        handle->slave_configs_ = {EthercatHandle::ClassifyOutputPdoSize(sizeof(EthercatCanFdMsg3))};
        handle->io_.broadcast_read = [](ecx_portt* port, uint16, uint16 reg, uint16 size,
                                        void* data, int) {
            if (reg == ECT_REG_ALSTAT) {
                EXPECT_EQ(size, sizeof(uint16));
                *static_cast<uint16*>(data) = htoes(EC_STATE_OPERATIONAL);
                if (cycle) {
                    ++cycle->al_reads;
                    if (cycle->al_responders) {
                        return *cycle->al_responders;
                    }
                }
            } else {
                EXPECT_EQ(reg, ECT_REG_TYPE);
            }
            return static_cast<int>(reinterpret_cast<ecx_contextt*>(port)->slavecount);
        };
        return handle;
    }
    static void Attach(EthercatHandle& handle, SimulatedLink& simulation) {
        simulated_link = &simulation;
        simulation.owner = &handle;
        handle.expected_wkc_.store(3);
        handle.slaves_operational_ = true;
        handle.ctx_.slavelist[1].outputs = simulation.output.data();
        handle.ctx_.slavelist[1].Obytes = handle.slave_configs_.front().message_size;
        handle.io_.read_state = [](ecx_contextt* context) {
            context->slavelist[1].state = simulated_link->state;
            return static_cast<int>(simulated_link->state);
        };
        handle.io_.write_state = [](ecx_contextt* context, uint16 slave) {
            simulated_link->requested = context->slavelist[slave].state;
            return 1;
        };
        handle.io_.state_check = [](ecx_contextt* context, uint16 slave, uint16, int) {
            context->slavelist[slave].state = simulated_link->state;
            return simulated_link->state;
        };
        handle.io_.reconfigure = [](ecx_contextt*, uint16, int) {
            ++simulated_link->reconfigurations;
            simulated_link->state = EC_STATE_SAFE_OP;
            return static_cast<int>(EC_STATE_SAFE_OP);
        };
        handle.io_.recover = [](ecx_contextt*, uint16, int) {
            ++simulated_link->recoveries;
            return 0;
        };
        handle.io_.send = [](ecx_contextt*) {
            ++simulated_link->exchanges;
            simulated_link->last_output = simulated_link->output;
            return 1;
        };
        handle.io_.receive = [](ecx_contextt*, int) {
            if (simulated_link->stop_after != 0 &&
                simulated_link->exchanges >= simulated_link->stop_after) {
                simulated_link->owner->RequestStop();
            }
            return simulated_link->wkc;
        };
        handle.SetReceiveCallback([](const encos::MotorMessages&) {
            ++simulated_link->callbacks;
        });
    }
    static void PrepareRediscovery(EthercatHandle& handle, GatewaySimulation& gateway) {
        handle.ctx_.userdata = &gateway;
        handle.io_.config_dc = [](ecx_contextt*) -> boolean {
            return TRUE;
        };
        handle.io_.state_check = [](ecx_contextt* ctx, uint16 slave, uint16 state, int) {
            ctx->slavelist[slave].state = state;
            return state;
        };
    }
    static bool PrepareStartup(EthercatHandle& handle, GatewaySimulation& gateway) {
        MapGateway(handle, gateway);
        PrepareRediscovery(handle, gateway);
        handle.in_operational_.store(false);
        handle.slaves_operational_ = false;
        return handle.ConfigureNetwork();
    }
    static void AttachClock(EthercatHandle& handle, CycleSimulation& simulation, unsigned count) {
        cycle = &simulation;
        cycle->stop_after = count;
        handle.io_.now = [] {
            return cycle->now;
        };
        handle.io_.sleep_until = [](CycleSimulation::Time deadline) {
            EXPECT_GE(deadline, cycle->now);
            cycle->now = deadline;
            if (cycle->sleeps < cycle->wake_delays.size()) {
                cycle->now += cycle->wake_delays[cycle->sleeps];
            }
            if (++cycle->sleeps > 2 * cycle->stop_after + 1000) {
                ADD_FAILURE() << "Recovery did not resume PDO exchange";
                cycle->owner->RequestStop();
            }
        };
        handle.io_.prepare_output = [] {
            if (cycle->on_prepare) {
                cycle->on_prepare();
            }
        };
        handle.io_.read_state = [](ecx_contextt* ctx) {
            cycle->reads.push_back(cycle->now);
            cycle->now += cycle->state_latency;
            for (int i = 1; i <= ctx->slavecount; ++i) {
                ctx->slavelist[i].state = cycle->state;
            }
            return static_cast<int>(cycle->state);
        };
        handle.io_.send = [](ecx_contextt* ctx) {
            cycle->starts.push_back(cycle->now);
            const auto* outputs = ctx->slavelist[1].outputs;
            uint32_t id = 0;
            if (outputs && ctx->slavelist[1].Obytes >= sizeof(id)) {
                std::memcpy(&id, outputs, sizeof(id));
            }
            cycle->output_ids.push_back(etohl(id));
            return 1;
        };
        handle.io_.receive = [](ecx_contextt* ctx, int) {
            ++cycle->exchanges;
            cycle->now += cycle->exchange_time;
            if (cycle->on_receive) {
                cycle->on_receive(*ctx);
            }
            if (cycle->exchanges == cycle->stop_after) {
                cycle->owner->RequestStop();
            }
            return cycle->wkc;
        };
    }
    static void RunCycles(EthercatHandle& handle, CycleSimulation& simulation,
                          std::chrono::microseconds period, unsigned count) {
        AttachClock(handle, simulation, count);
        handle.Loop(period);
        cycle = nullptr;
    }
    static void ConfirmProcessWkc(EthercatHandle& handle) {
        handle.wkc_.store(handle.expected_wkc_.load());
    }
    static auto SkippedNodes(const EthercatHandle& handle) {
        return handle.skipped_nodes_;
    }
    static void ObserveClose(EthercatHandle& handle) {
        handle.context_closed_.store(false);
        handle.io_.close = [](ecx_contextt*) {
            ++static_cast<CycleSimulation*>(simulated_link)->closes;
        };
    }
    static void Check(EthercatHandle& handle) {
        handle.CheckState();
    }
    static void Exchange(EthercatHandle& handle) {
        handle.ExchangeOnce(handle.cycle_period_);
    }
    static void SetInput(EthercatHandle& handle, uint8_t* input, uint32 bytes) {
        handle.slave_configs_ = {EthercatHandle::ClassifyOutputPdoSize(bytes, bytes)};
        handle.ctx_.slavelist[1].Obytes = bytes;
        handle.ctx_.slavelist[1].Ibytes = bytes;
        handle.ctx_.slavelist[1].inputs = input;
        handle.cycle_period_ = std::chrono::seconds(1);
    }
    static void SetInputSize(EthercatHandle& handle, uint32 bytes) {
        handle.ctx_.slavelist[1].Ibytes = bytes;
    }
    static void AddSecondSlave(EthercatHandle& handle, uint16 state) {
        handle.ctx_.slavecount = 2;
        handle.ctx_.slavelist[2].state = state;
    }
    static void FailStateReadWithCachedOp(EthercatHandle& handle) {
        handle.ctx_.slavelist[1].state = EC_STATE_OPERATIONAL;
        handle.io_.read_state = [](ecx_contextt*) {
            return 0;
        };
    }
    static void Degrade(EthercatHandle& handle) {
        handle.DegradedHandler();
    }
    static bool Running(EthercatHandle& handle) {
        return handle.running_.load();
    }
    static bool Operational(EthercatHandle& handle) {
        return handle.in_operational_.load();
    }
    static int WkcErrorCount(EthercatHandle& handle) {
        return handle.wkc_error_count_.load();
    }
    static bool TakeFrame(EthercatHandle& handle) {
        EthercatHandle::OutputFrame frame;
        return handle.PrepareNextFrame(frame);
    }
};

TEST(EthercatScheduleTests, WorkerPreparationDoesNotConsumeTheOutputWatchdog) {
    CycleSimulation simulation;
    GatewaySimulation gateway({10, 10, 10, 10, 10, 10, 10, 10}, true);
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::AttachClock(*handle, simulation, 6);
    ASSERT_TRUE(EthercatHandleTestAccess::PrepareStartup(*handle, gateway));
    EXPECT_EQ(etohs(gateway.watchdog), 1000);
    simulation.now += 150ms;
    EXPECT_EQ(simulation.requested, EC_STATE_SAFE_OP);
    EXPECT_TRUE(simulation.starts.empty());
    EXPECT_FALSE(handle->Ok());

    handle->StartOperational();
    EXPECT_EQ(simulation.requested, EC_STATE_OPERATIONAL);
    EXPECT_FALSE(handle->Ok());
    EXPECT_EQ(simulation.starts.size(), 2U);
    handle->Loop(1ms);
    ASSERT_EQ(simulation.starts.size(), 6U);
    EXPECT_EQ(simulation.starts.front().time_since_epoch(), 150ms);
    EXPECT_EQ(simulation.starts[2] - simulation.starts[1], 1100us);
    EXPECT_EQ(simulation.reads.size(), 1U);
    EXPECT_EQ(simulation.callbacks, 3U);
    cycle = nullptr;
}

TEST(EthercatScheduleTests, FirstCallbackRequiresTheWkcObservedWhenEnteringOp) {
    CycleSimulation simulation;
    GatewaySimulation gateway({20, 20, 20, 20, 20, 5});
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::AttachClock(*handle, simulation, 6);
    EthercatHandleTestAccess::RequestLayout(*handle,
                                            ethercat::MakePdoLayout(gateway.initial_slots));
    ASSERT_TRUE(EthercatHandleTestAccess::PrepareStartup(*handle, gateway));
    const auto minimum = EthercatHandleTestAccess::ExpectedWkc(*handle);
    simulation.wkc = minimum + 1;
    handle->StartOperational();
    simulation.wkc = minimum;
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_FALSE(handle->Ok());
    EXPECT_EQ(simulation.callbacks, 0U);
    EthercatHandleTestAccess::Check(*handle);
    simulation.wkc = minimum + 1;
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_TRUE(handle->Ok());
    EXPECT_EQ(simulation.callbacks, 1U);
    cycle = nullptr;
}

TEST(EthercatScheduleTests, StopDuringPrimingPreventsOpRequest) {
    CycleSimulation simulation;
    GatewaySimulation gateway({0, 0, 10, 0, 0, 20, 0, 0});
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::AttachClock(*handle, simulation, 1);
    EthercatHandleTestAccess::RequestLayout(*handle,
                                            ethercat::MakePdoLayout(gateway.initial_slots));
    ASSERT_TRUE(EthercatHandleTestAccess::PrepareStartup(*handle, gateway));
    EXPECT_THROW(handle->StartOperational(), std::runtime_error);
    EXPECT_EQ(simulation.requested, EC_STATE_SAFE_OP);
    EXPECT_FALSE(handle->Ok());
    EXPECT_EQ(simulation.starts.size(), 1U);
    cycle = nullptr;
}

TEST(EthercatScheduleTests, SynchronousTimingUpdateCannotWaitOnItsOwnCallback) {
    CycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    handle->SetReceiveCallback([&](const encos::MotorMessages&) {
        ++simulation.callbacks;
        EXPECT_THROW(handle->ReconfigureBuses(AdapterExtend{}), std::runtime_error);
    });
    EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 4);
    EXPECT_EQ(simulation.callbacks, 3U);
    EXPECT_EQ(simulation.starts.back() - simulation.starts.front(), 3ms);
}

TEST(EthercatScheduleTests, HealthyGatewayOnlyChecksStateAtStartupAndPreservesEveryNode) {
    for (const auto period : {1ms, 2ms, 5ms}) {
        SCOPED_TRACE(period.count());
        CycleSimulation simulation;
        GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::Attach(*handle, simulation);
        EthercatHandleTestAccess::MapGateway(*handle, gateway);
        const unsigned count = period == 1ms ? 60000U : 250U;
        EthercatHandleTestAccess::RunCycles(*handle, simulation, period, count);
        ASSERT_EQ(simulation.starts.size(), count);
        ASSERT_EQ(simulation.reads.size(), 1U);
        const auto first = simulation.starts.front();
        EXPECT_EQ(first - simulation.reads.front(), 400us);
        for (unsigned i = 1; i < count; ++i) {
            ASSERT_EQ(simulation.starts[i], first + i * period) << i;
        }
        EXPECT_EQ(simulation.al_reads, 1U);
        EXPECT_EQ(simulation.sleeps, count - 1);
        const auto suffix = "_" + std::to_string(period.count()) + "ms";
        const auto skipped = EthercatHandleTestAccess::SkippedNodes(*handle);
        RecordProperty("pdo_sends" + suffix, std::to_string(count));
        RecordProperty("skipped_nodes" + suffix, std::to_string(skipped));
        RecordProperty("sync_state_reads" + suffix, std::to_string(simulation.reads.size()));
        RecordProperty("al_broadcasts" + suffix, std::to_string(simulation.al_reads));
        EXPECT_EQ(skipped, 0U);
        EXPECT_EQ(simulation.callbacks, count - 1);
    }
}

TEST(EthercatScheduleTests, HealthyGatewayDoesNotWakeBetweenLongCyclesOrNearWatchdogLimit) {
    for (const auto& [period, watchdog] :
         {std::pair{80ms, 200ms}, std::pair{50ms, 100ms}, std::pair{5ms, 8ms}}) {
        SCOPED_TRACE(period.count());
        CycleSimulation simulation;
        GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::Attach(*handle, simulation);
        EthercatHandleTestAccess::MapGateway(*handle, gateway);
        const nlohmann::json options{
            {"cycle_period_us",
             std::chrono::duration_cast<std::chrono::microseconds>(period).count()},
            {"watchdog_timeout_ms", watchdog.count()}};
        EthercatHandleTestAccess::ParseOptions(*handle, options.dump());
        ASSERT_TRUE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
        simulation.on_receive = [&](ecx_contextt&) {
            EXPECT_TRUE(handle->Ok());
        };
        const unsigned count = 1s / period + 1;
        EthercatHandleTestAccess::RunCycles(*handle, simulation, period, count);
        ASSERT_EQ(simulation.starts.size(), count);
        for (unsigned i = 1; i < count; ++i) {
            EXPECT_EQ(simulation.starts[i], simulation.starts.front() + i * period);
        }
        EXPECT_EQ(simulation.sleeps, count - 1);
        EXPECT_EQ(simulation.reads.size(), 1U);
        EXPECT_EQ(simulation.al_reads, 1U);
        EXPECT_EQ(EthercatHandleTestAccess::SkippedNodes(*handle), 0U);
        EXPECT_EQ(simulation.callbacks, count - 1);
    }
}

TEST(EthercatScheduleTests, OneInclusiveToleranceAtSendForWorkWakeAndPreparation) {
    enum class DelaySource { PreviousExchange, Wake, Prepare };
    for (const auto period : {500us, 1000us, 2000us, 5000us}) {
        const auto tolerance = std::min(period / 10, 100us);
        for (const auto source :
             {DelaySource::PreviousExchange, DelaySource::Wake, DelaySource::Prepare}) {
            using Duration = std::chrono::nanoseconds;
            struct Sample {
                Duration late;
                Duration second_entry;
                unsigned next_node;
                unsigned skipped;
            };
            for (auto sample :
                 {Sample{30us, period + 30us, 2, 0}, Sample{tolerance, period + tolerance, 2, 0},
                  Sample{tolerance + 1ns, period * 2, 3, 1},
                  Sample{tolerance + 1us, period * 2, 3, 1},
                  Sample{period + 30us, period * 2 + 30us, 3, 1},
                  Sample{period + period * 7 / 10, period * 3, 4, 2}}) {
                SCOPED_TRACE(::testing::Message()
                             << period.count() << " us, source " << static_cast<int>(source)
                             << ", late " << sample.late.count() << " ns");
                CycleSimulation simulation;
                simulation.exchange_time = 100us;
                auto handle = EthercatHandleTestAccess::Create();
                EthercatHandleTestAccess::Attach(*handle, simulation);
                EthercatHandleTestAccess::ConfirmProcessWkc(*handle);
                simulation.on_receive = [&](ecx_contextt&) {
                    if (simulation.exchanges == 1) {
                        for (uint32_t id : {1U, 2U, 3U}) {
                            handle->SendSynchronized({{0, {id, 6, 8, {}}}});
                        }
                        if (source == DelaySource::PreviousExchange) {
                            simulation.now += period - simulation.exchange_time + sample.late;
                        }
                    }
                };
                bool prepared = false;
                simulation.on_prepare = [&] {
                    if (source == DelaySource::Prepare && simulation.exchanges == 1 && !prepared) {
                        prepared = true;
                        simulation.now += sample.late;
                    }
                };
                if (source == DelaySource::Wake) {
                    simulation.wake_delays = {sample.late};
                }
                EthercatHandleTestAccess::RunCycles(*handle, simulation, period, 5);
                ASSERT_EQ(simulation.starts.size(), 5U);
                const auto first = simulation.starts[0];
                EXPECT_EQ(simulation.starts[1] - first, sample.second_entry);
                EXPECT_EQ(simulation.starts[2] - first, sample.next_node * period);
                EXPECT_EQ(simulation.starts[3] - first, (sample.next_node + 1) * period);
                EXPECT_EQ(EthercatHandleTestAccess::SkippedNodes(*handle), sample.skipped);
                EXPECT_EQ(simulation.output_ids, (std::vector<uint32_t>{0, 1, 2, 3, 0}));
            }
        }
    }
}

TEST(EthercatScheduleTests, ConsecutiveMissesPreserveOriginalPhaseAndQueuedCommands) {
    CycleSimulation simulation;
    simulation.exchange_time = 100us;
    simulation.wake_delays.assign(7, 101us);
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::ConfirmProcessWkc(*handle);
    handle->SendSynchronized({{0, {7, 6, 8, {}}}});
    handle->SendSynchronized({{0, {8, 6, 8, {}}}});
    EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 4);
    ASSERT_EQ(simulation.starts.size(), 4U);
    EXPECT_EQ(simulation.starts[1] - simulation.starts[0], 8ms);
    EXPECT_EQ(simulation.starts[2] - simulation.starts[0], 9ms);
    EXPECT_EQ(simulation.output_ids, (std::vector<uint32_t>{7, 8, 0, 0}));
    EXPECT_EQ(EthercatHandleTestAccess::SkippedNodes(*handle), 7U);
}

TEST(EthercatScheduleTests, LostTailNodeDropsOnlyExpiredFdContinuationsAtTheSendEntry) {
    for (bool skip_tail_node : {false, true}) {
        CycleSimulation simulation;
        GatewaySimulation gateway({1, 1, 0, 0, 0, 0, 0, 0});
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::Attach(*handle, simulation);
        EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
        EthercatHandleTestAccess::ConfirmProcessWkc(*handle);
        simulation.on_receive = [&](ecx_contextt& ctx) {
            const auto* out = ctx.slavelist[1].outputs;
            if (simulation.exchanges == 1) {
                handle->SendSynchronized(
                    {{0, {7, 6, 12, {}}}, {1, {21, 6, 8, {}}}, {1, {22, 6, 8, {}}}});
            } else if (simulation.exchanges == 2) {
                EXPECT_EQ(out[0], 7);
                EXPECT_EQ(out[4], 0x16);
                EXPECT_EQ(out[14], 21);
                if (skip_tail_node) {
                    simulation.now += 401us;
                }
            } else if (simulation.exchanges == 3) {
                EXPECT_EQ(out[0], skip_tail_node ? 0 : 7);
                EXPECT_EQ(out[4], skip_tail_node ? 0 : 0x36);
                EXPECT_EQ(out[14], 22);
            }
        };
        EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 4);
        EXPECT_EQ(EthercatHandleTestAccess::SkippedNodes(*handle), skip_tail_node ? 1U : 0U);
    }
}

TEST(EthercatScheduleTests, ReservedHeadSurvivesQueuePruningAndDropsOnlyItsExpiredTail) {
    CycleSimulation simulation;
    GatewaySimulation gateway({1, 1, 0, 0, 0, 0, 0, 0});
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
    EthercatHandleTestAccess::ConfirmProcessWkc(*handle);
    bool overloaded = false;
    simulation.on_prepare = [&] {
        if (simulation.exchanges == 2 && !overloaded) {
            overloaded = true;
            // 队首已提取；五个新批次触发原有高水位裁剪，第六个随后正常入队。
            for (uint32_t id = 20; id <= 25; ++id) {
                handle->SendSynchronized({{1, {id, 6, 8, {}}}});
            }
            simulation.now += 101us;
        }
    };
    std::vector<unsigned> second_bus_ids;
    simulation.on_receive = [&](ecx_contextt& ctx) {
        second_bus_ids.push_back(ctx.slavelist[1].outputs[14]);
        if (simulation.exchanges == 1) {
            handle->SendSynchronized(
                {{0, {7, 6, 12, {}}}, {1, {11, 6, 8, {}}}, {1, {12, 6, 8, {}}}});
        }
    };
    EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 6);
    EXPECT_EQ(EthercatHandleTestAccess::SkippedNodes(*handle), 1U);
    EXPECT_EQ(simulation.output_ids, (std::vector<uint32_t>{0, 7, 0, 0, 0, 0}));
    EXPECT_EQ(second_bus_ids, (std::vector<unsigned>{0, 11, 12, 24, 25, 0}));
}

TEST(EthercatScheduleTests, WatchdogGapRequiresNeutralExchangeAndFreshCommands) {
    for (const bool late_wake : {false, true}) {
        SCOPED_TRACE(late_wake);
        CycleSimulation simulation;
        GatewaySimulation gateway({0, 0, 10, 0, 0, 20, 0, 0});
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::Attach(*handle, simulation);
        EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
        if (late_wake) {
            simulation.wake_delays = {0us, 0us, 112800us};
        }
        handle->SetReceiveCallback([&](const encos::MotorMessages&) {
            if (simulation.exchanges == 3) {
                handle->Send(encos::MotorMessages(20, {2, {17, 6, 8, {}}}));
                if (!late_wake) {
                    simulation.now += 112800us;
                }
            }
            if (simulation.exchanges == 4) {
                EXPECT_TRUE(handle->Ok());
                handle->Send(encos::MotorMessage{2, {18, 6, 8, {}}});
            }
        });
        simulation.on_receive = [&](ecx_contextt& ctx) {
            if (simulation.exchanges == 4) {
                EXPECT_FALSE(handle->Ok());
                EXPECT_EQ(simulation.reads.size(), 2U);
                EXPECT_FALSE(EthercatHandleTestAccess::TakeFrame(*handle));
                const auto& slave = ctx.slavelist[1];
                EXPECT_TRUE(
                    std::all_of(slave.outputs, slave.outputs + slave.Obytes, [](uint8 value) {
                        return value == 0;
                    }));
            }
            if (simulation.exchanges == 5) {
                EXPECT_EQ(ctx.slavelist[1].outputs[0], 18);
            }
        };
        EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 9);
        ASSERT_EQ(simulation.starts.size(), 9U);
        EXPECT_EQ(simulation.reads.size(), 2U);
        for (unsigned i = 4; i < simulation.starts.size(); ++i) {
            EXPECT_EQ(simulation.starts[i] - simulation.starts[i - 1], 1ms);
        }
    }
}

TEST(EthercatScheduleTests, OutputGapUsesConfiguredWatchdog) {
    CycleSimulation simulation;
    GatewaySimulation gateway({0, 0, 10, 0, 0, 20, 0, 0});
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
    EthercatHandleTestAccess::ParseOptions(*handle, R"({"watchdog_timeout_ms":5})");
    simulation.wake_delays = {3ms, 4ms};
    EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 6);
    ASSERT_EQ(simulation.reads.size(), 2U);
    EXPECT_EQ(simulation.starts[1] - simulation.starts[0], 4ms);
    // 诊断结束时已超出容差，空业务帧等到原网格上的下一节点。
    EXPECT_EQ(simulation.starts[2] - simulation.starts[1], 6ms);
}

TEST(EthercatScheduleTests, WatchdogErrorAfterReceiveRebuildsSparseMappingOrStopsInSafeOp) {
    for (bool stop_during_rebuild : {false, true}) {
        SCOPED_TRACE(stop_during_rebuild);
        CycleSimulation simulation;
        GatewaySimulation initial({0, 0, 10, 0, 0, 0, 0, 10});
        GatewaySimulation rebooted({0, 0, 0, 0, 0, 0, 0, 20});
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::Attach(*handle, simulation);
        EthercatHandleTestAccess::MapRequestedGateway(*handle, initial);
        EthercatHandleTestAccess::PrepareRediscovery(*handle, rebooted);
        simulation.on_receive = [&](ecx_contextt& ctx) {
            if (simulation.exchanges == 3) {
                handle->Send(encos::MotorMessage{2, {17, 6, 8, {}}});
                simulation.now += 112800us;
                simulation.state = EC_STATE_SAFE_OP | EC_STATE_ERROR;
                ctx.slavelist[1].ALstatuscode = 0x001b;
            } else if (simulation.exchanges == 4) {
                EXPECT_FALSE(handle->Ok());
                EXPECT_FALSE(rebooted.uploads.empty());
                EXPECT_FALSE(rebooted.downloads.empty());
                EXPECT_FALSE(EthercatHandleTestAccess::TakeFrame(*handle));
                EXPECT_EQ(ctx.slavelist[1].Obytes, 280U);
                simulation.state = EC_STATE_OPERATIONAL;
            } else if (simulation.exchanges == 6) {
                EXPECT_FALSE(handle->Ok());
                EXPECT_EQ(ctx.slavelist[1].outputs[0], 0U);
            } else if (simulation.exchanges == 7) {
                EXPECT_TRUE(handle->Ok());
                EXPECT_EQ(ctx.slavelist[1].outputs[140], 57U);
            }
        };
        handle->SetReceiveCallback([&](const encos::MotorMessages&) {
            if (simulation.exchanges == 6) {
                handle->Send(encos::MotorMessage{7, {57, 6, 8, {}}});
            }
        });
        EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, stop_during_rebuild ? 5 : 8);
        EXPECT_EQ(simulation.reads.size(), stop_during_rebuild ? 2U : 3U);
        EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{2, 7}));
        EXPECT_EQ(simulation.requested,
                  stop_during_rebuild ? EC_STATE_SAFE_OP : EC_STATE_OPERATIONAL);
    }
}

TEST(EthercatScheduleTests, HealthyMixedNetworkOnlyChecksStateAtStartup) {
    CycleSimulation simulation;
    GatewaySimulation gateway({0, 0, 1, 0, 0, 5, 0, 0});
    gateway.other_bytes = 84;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
    simulation.wkc = 6;
    EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 120);
    EXPECT_EQ(simulation.reads.size(), 1U);
    EXPECT_EQ(simulation.al_reads, 1U);
    EXPECT_EQ(EthercatHandleTestAccess::SkippedNodes(*handle), 0U);
    EXPECT_EQ(simulation.starts.size(), 120U);
    EXPECT_EQ(simulation.callbacks, 119U);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{2, 5, 0x10000, 0x10001}));
}

TEST(EthercatScheduleTests, SeparateMailboxDoesNotMaskLaterWkcLoss) {
    CycleSimulation simulation;
    GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
    gateway.other_bytes = 420;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::MapGateway(*handle, gateway);
    ASSERT_EQ(EthercatHandleTestAccess::ExpectedWkc(*handle), 6);
    simulation.wkc = 7;
    simulation.on_receive = [&](ecx_contextt&) {
        if (simulation.exchanges == 2) {
            EXPECT_TRUE(handle->Ok());
            simulation.wkc = 6;
        } else if (simulation.exchanges == 3) {
            EXPECT_FALSE(handle->Ok());
            EXPECT_EQ(simulation.callbacks, 1U);
            simulation.wkc = 7;
        } else if (simulation.exchanges == 4) {
            EXPECT_TRUE(handle->Ok());
        }
    };
    EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 5);
    EXPECT_EQ(simulation.reads.size(), 2U);
    EXPECT_EQ(simulation.callbacks, 3U);
}

TEST(EthercatScheduleTests, MixedNetworkClearsBothOutputsAfterBadWkcOrWatchdogGap) {
    for (bool bad_wkc : {false, true}) {
        CycleSimulation simulation;
        GatewaySimulation gateway({0, 0, 1, 0, 0, 5, 0, 0});
        gateway.other_bytes = 84;
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::Attach(*handle, simulation);
        EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
        simulation.wkc = 6;
        const encos::MotorMessages commands{{2, {17, 6, 8, {}}}, {0x10000, {1, 6, 8, {}}}};
        handle->Send(commands);
        simulation.on_receive = [&](ecx_contextt& ctx) {
            if (simulation.exchanges == 1) {
                EXPECT_EQ(ctx.slavelist[1].outputs[0], 17);
                EXPECT_EQ(ctx.slavelist[2].outputs[0], 1);
                handle->Send(commands);
                if (bad_wkc) {
                    simulation.wkc = 5;
                } else {
                    simulation.now += 100ms;
                }
            } else {
                if (simulation.exchanges == 2) {
                    EXPECT_FALSE(handle->Ok());
                }
                EXPECT_EQ(ctx.slavelist[1].outputs[0], 0);
                EXPECT_EQ(ctx.slavelist[2].outputs[0], 0);
                simulation.wkc = 6;
            }
        };
        EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 6);
        EXPECT_EQ(simulation.reads.size(), 2U);
    }
}

TEST(EthercatScheduleTests, HealthyNonGatewayOnlyChecksStateAtStartup) {
    CycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::ConfirmProcessWkc(*handle);
    EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 60000);
    ASSERT_EQ(simulation.starts.size(), 60000U);
    const auto start = simulation.starts.front();
    for (unsigned i = 0; i < simulation.starts.size(); ++i) {
        ASSERT_EQ(simulation.starts[i], start + i * 1ms) << i;
    }
    EXPECT_EQ(simulation.reads.size(), 1U);
    EXPECT_EQ(simulation.al_reads, 0U);
    EXPECT_EQ(EthercatHandleTestAccess::SkippedNodes(*handle), 0U);
}

TEST(EthercatScheduleTests, HealthyGatewayHasNoExtraStateChecksOnShortCycles) {
    CycleSimulation simulation;
    GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::MapGateway(*handle, gateway);
    simulation.exchange_time = 30us;
    EthercatHandleTestAccess::RunCycles(*handle, simulation, 50us, 2100);
    EXPECT_EQ(simulation.reads.size(), 1U);
    EXPECT_EQ(simulation.al_reads, 1U);
    EXPECT_EQ(simulation.sleeps, 2099U);
    EXPECT_EQ(EthercatHandleTestAccess::SkippedNodes(*handle), 0U);
}

TEST(EthercatScheduleTests, CheckStateFlagIsThrottledAndClearedAfterSuccessfulDiagnosis) {
    for (const bool with_gateway : {false, true}) {
        SCOPED_TRACE(with_gateway);
        CycleSimulation simulation;
        GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::Attach(*handle, simulation);
        if (with_gateway) {
            EthercatHandleTestAccess::MapGateway(*handle, gateway);
        }
        EthercatHandleTestAccess::ConfirmProcessWkc(*handle);
        simulation.on_receive = [&](ecx_contextt& ctx) {
            if (simulation.exchanges == 2 || simulation.exchanges == 55) {
                ctx.grouplist[0].docheckstate = TRUE;
            }
            if (simulation.exchanges == 54 || simulation.exchanges == 110) {
                EXPECT_FALSE(ctx.grouplist[0].docheckstate);
            }
        };
        EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 225);
        ASSERT_EQ(simulation.reads.size(), 3U);
        EXPECT_EQ(simulation.reads[1] - simulation.starts.front(), 50ms);
        const auto elapsed = simulation.reads[2] - simulation.reads[1] - simulation.state_latency;
        EXPECT_GE(elapsed, 50ms);
        EXPECT_LT(elapsed, 51ms);
        EXPECT_EQ(simulation.al_reads, with_gateway ? 3U : 0U);
    }
}

TEST(EthercatScheduleTests, RequestedStateCheckRebuildsSparseMappingOnExitOrCountChange) {
    using Access = EthercatHandleTestAccess;
    for (const bool count_change : {false, true}) {
        SCOPED_TRACE(count_change);
        CycleSimulation simulation;
        GatewaySimulation initial({20, 0, 20, 0, 20, 0, 20, 0});
        GatewaySimulation rebooted(ethercat::DefaultPdoLayout().slots, true);
        auto handle = Access::Create();
        Access::Attach(*handle, simulation);
        Access::MapRequestedGateway(*handle, initial);
        Access::PrepareRediscovery(*handle, rebooted);
        Access::ConfirmProcessWkc(*handle);
        simulation.on_receive = [&](ecx_contextt& ctx) {
            if (simulation.exchanges == 56) {
                ctx.grouplist[0].docheckstate = TRUE;
                handle->SendSynchronized({{0, {42, 6, 8, {}}}});
                if (count_change) {
                    simulation.al_responders = 2;
                } else {
                    simulation.state = EC_STATE_SAFE_OP;
                }
            } else if (simulation.exchanges == 57) {
                EXPECT_FALSE(handle->Ok());
                EXPECT_EQ(rebooted.map_calls, 1U);
                EXPECT_FALSE(Access::TakeFrame(*handle));
                simulation.al_responders.reset();
                simulation.state = EC_STATE_OPERATIONAL;
            } else if (simulation.exchanges == 59) {
                EXPECT_FALSE(handle->Ok());
                EXPECT_EQ(simulation.output_ids.back(), 0U);
            } else if (simulation.exchanges == 60) {
                EXPECT_TRUE(handle->Ok());
                // 映射已恢复，新的诊断请求适用普通复查间隔，不应等待 500 ms 的重建重试。
                ctx.grouplist[0].docheckstate = TRUE;
            }
        };
        Access::RunCycles(*handle, simulation, 1ms, 140);
        ASSERT_EQ(simulation.reads.size(), 4U);
        EXPECT_EQ(simulation.reads[3] - simulation.reads[2] - simulation.state_latency, 50ms);
        EXPECT_EQ(rebooted.map_calls, 1U);
        EXPECT_FALSE(rebooted.uploads.empty());
        EXPECT_FALSE(rebooted.downloads.empty());
        EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 2, 4, 6}));
        EXPECT_EQ(std::count(simulation.output_ids.begin(), simulation.output_ids.end(), 42U), 0);
    }
}

TEST(EthercatScheduleTests, InvalidWkcAdvancesDiagnosisAndOnlyGatewaysDiscardQueuedCommands) {
    using Access = EthercatHandleTestAccess;
    for (const bool with_gateway : {false, true}) {
        SCOPED_TRACE(with_gateway);
        CycleSimulation simulation;
        GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
        auto handle = Access::Create();
        Access::Attach(*handle, simulation);
        if (with_gateway) {
            Access::MapGateway(*handle, gateway);
        }
        Access::ConfirmProcessWkc(*handle);
        simulation.on_receive = [&](ecx_contextt&) {
            if (simulation.exchanges == 2) {
                handle->SendSynchronized({{0, {27, 6, 8, {}}}});
                simulation.wkc = 0;
            } else if (simulation.exchanges == 3) {
                EXPECT_EQ(simulation.reads.size(), 2U);
                EXPECT_EQ(handle->Ok(), !with_gateway);
                EXPECT_EQ(simulation.output_ids.back(), with_gateway ? 0U : 27U);
                simulation.wkc = 3;
            }
        };
        Access::RunCycles(*handle, simulation, 1ms, 120);
        ASSERT_EQ(simulation.reads.size(), 2U);
        ASSERT_EQ(simulation.starts.size(), 120U);
        EXPECT_EQ(simulation.reads.back() - simulation.starts[1],
                  with_gateway ? simulation.exchange_time : 1ms);
        EXPECT_EQ(simulation.al_reads, with_gateway ? 2U : 0U);
        EXPECT_EQ(std::count(simulation.output_ids.begin(), simulation.output_ids.end(), 27U),
                  with_gateway ? 0 : 1);
    }
}

TEST(EthercatScheduleTests, ProlongedFailedReceiveRequiresDiagnosisAndNeutralExchange) {
    using Access = EthercatHandleTestAccess;
    CycleSimulation simulation;
    GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
    auto handle = Access::Create();
    Access::Attach(*handle, simulation);
    Access::MapGateway(*handle, gateway);
    simulation.on_receive = [&](ecx_contextt&) {
        simulation.wkc = 3;
        if (simulation.exchanges == 2) {
            handle->SendSynchronized({{0, {27, 6, 8, {}}}});
            simulation.now += 112800us;
            simulation.wkc = 0;
        } else if (simulation.exchanges == 3) {
            EXPECT_FALSE(handle->Ok());
            EXPECT_EQ(simulation.reads.size(), 2U);
            EXPECT_EQ(simulation.output_ids.back(), 0U);
        } else if (simulation.exchanges == 4) {
            EXPECT_TRUE(handle->Ok());
        }
    };
    Access::RunCycles(*handle, simulation, 1ms, 8);
    EXPECT_EQ(std::count(simulation.output_ids.begin(), simulation.output_ids.end(), 27U), 0);
    EXPECT_EQ(simulation.reads.size(), 2U);
    EXPECT_EQ(gateway.map_calls, 1U);
}

TEST(EthercatScheduleTests, StopOrDestructionClosesThePortOnceAfterCallbackExit) {
    using Access = EthercatHandleTestAccess;
    for (bool explicit_stop : {false, true}) {
        CycleSimulation simulation;
        GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
        auto handle = Access::Create();
        Access::Attach(*handle, simulation);
        Access::MapGateway(*handle, gateway);
        Access::AttachClock(*handle, simulation, 75);
        Access::ObserveClose(*handle);
        handle->SetReceiveCallback([&](const encos::MotorMessages&) {
            if (simulation.exchanges == 4) {
                handle->RequestStop();
            }
        });
        handle->Loop(1ms);
        EXPECT_EQ(simulation.exchanges, 4U);
        EXPECT_EQ(simulation.closes, 0U);
        if (explicit_stop) {
            handle->Stop();
        }
        handle.reset();
        EXPECT_EQ(simulation.closes, 1U);
        cycle = nullptr;
    }
}

TEST(EthercatScheduleTests, ConcurrentStopWaitsForPortOwnerDuringCallback) {
    using Access = EthercatHandleTestAccess;
    CycleSimulation simulation;
    GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
    auto handle = Access::Create();
    Access::Attach(*handle, simulation);
    Access::MapGateway(*handle, gateway);
    Access::ObserveClose(*handle);
    std::promise<void> entered;
    auto waiting = entered.get_future();
    std::promise<void> exit_callback;
    auto release = exit_callback.get_future();
    handle->SetReceiveCallback([&](const encos::MotorMessages&) {
        if (simulation.exchanges == 4) {
            entered.set_value();
            release.wait();
        }
    });
    auto worker = std::async(std::launch::async, [&] {
        Access::RunCycles(*handle, simulation, 1ms, 100);
    });
    EXPECT_EQ(waiting.wait_for(2s), std::future_status::ready);
    auto stopping = std::async(std::launch::async, [&] {
        handle->Stop();
    });
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (Access::Running(*handle) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    EXPECT_FALSE(Access::Running(*handle));
    EXPECT_EQ(stopping.wait_for(0ms), std::future_status::timeout);
    exit_callback.set_value();
    worker.get();
    stopping.get();
    EXPECT_EQ(simulation.closes, 1U);
}

TEST(EthercatScheduleTests, RepeatedBadWkcKeepsNeutralRecoveryPdosOnTheOriginalGrid) {
    CycleSimulation simulation;
    simulation.state_latency = 500us;
    GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::MapGateway(*handle, gateway);
    EthercatHandleTestAccess::ConfirmProcessWkc(*handle);
    simulation.on_receive = [&](ecx_contextt&) {
        simulation.wkc = simulation.exchanges >= 2 && simulation.exchanges <= 8 ? 0 : 3;
        if (simulation.exchanges >= 3 && simulation.exchanges <= 9) {
            EXPECT_FALSE(handle->Ok());
        }
    };
    EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, 16);
    ASSERT_EQ(simulation.starts.size(), 16U);
    const auto first = simulation.starts.front();
    for (unsigned i = 1; i < simulation.starts.size(); ++i) {
        const auto elapsed = simulation.starts[i] - first;
        const auto previous = simulation.starts[i - 1] - first;
        EXPECT_GT(elapsed / 1ms, previous / 1ms);
        EXPECT_LE(elapsed % 1ms, 100us);
    }
    EXPECT_EQ(gateway.map_calls, 1U);
    EXPECT_FALSE(simulation.reads.empty());
}

TEST(EthercatScheduleTests, BadProcessWkcRequiresStateReadBeforeNextExchangeUnlessStopped) {
    for (bool stop : {false, true}) {
        CycleSimulation simulation;
        GatewaySimulation gateway({20, 20, 20, 20, 20, 20, 20, 20});
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::Attach(*handle, simulation);
        EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
        simulation.wkc = EthercatHandleTestAccess::ExpectedWkc(*handle);
        simulation.on_receive = [&](ecx_contextt&) {
            if (simulation.exchanges == 5) {
                simulation.wkc = 0;
            } else if (simulation.exchanges == 6) {
                EXPECT_FALSE(handle->Ok());
                EXPECT_EQ(simulation.reads.size(), 2U);
                simulation.wkc = EthercatHandleTestAccess::ExpectedWkc(*handle);
            } else if (simulation.exchanges == 7) {
                EXPECT_TRUE(handle->Ok());
            }
        };
        EthercatHandleTestAccess::RunCycles(*handle, simulation, 1ms, stop ? 5 : 10);
        EXPECT_EQ(simulation.reads.size(), stop ? 1U : 2U);
        EXPECT_EQ(simulation.callbacks, stop ? 4U : 8U);
        handle->Stop();
        EXPECT_FALSE(handle->Ok());
    }
}

TEST(EthercatRecoveryTests, DegradationKeepsRecoveryAliveAndAcceptsNormalCommands) {
    auto handle = EthercatHandleTestAccess::Create();
    encos::MotorMessage command{};
    command.data.id = 1;
    command.data.len = 1;
    command.data.data[0] = 0xE0;
    handle->Send(command);
    EthercatHandleTestAccess::Degrade(*handle);
    EXPECT_TRUE(EthercatHandleTestAccess::Running(*handle));
    EXPECT_FALSE(EthercatHandleTestAccess::Operational(*handle));
    EXPECT_TRUE(EthercatHandleTestAccess::TakeFrame(*handle));
    handle->Send(command);
    EXPECT_TRUE(EthercatHandleTestAccess::TakeFrame(*handle));
}

TEST(EthercatRecoveryTests, LongOutageKeepsNormalPdoExchangeAndRecoversAutomatically) {
    SimulatedLink simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    encos::MotorMessage command{};
    command.data.id = 1;
    command.data.len = 1;
    command.data.data[0] = 0xE0;
    for (int i = 0; i < 20; ++i) {
        handle->Send(command);
    }
    simulation.wkc = 0;
    simulation.state = EC_STATE_NONE;
    EthercatHandleTestAccess::Check(*handle);
    EthercatHandleTestAccess::Exchange(*handle);
    ASSERT_FALSE(handle->Ok());
    for (int i = 0; i < 150; ++i) {
        handle->Send(command);
        EthercatHandleTestAccess::Check(*handle);
        EthercatHandleTestAccess::Exchange(*handle);
        EXPECT_FALSE(std::any_of(simulation.last_output.begin(), simulation.last_output.end(),
                                 [](uint8_t byte) {
                                     return byte != 0;
                                 }));
    }
    EXPECT_TRUE(EthercatHandleTestAccess::Running(*handle));
    EXPECT_EQ(simulation.exchanges, 151U);
    EXPECT_EQ(simulation.callbacks, 0U);
    EXPECT_GT(simulation.recoveries, 0U);

    simulation.state = EC_STATE_SAFE_OP;
    simulation.wkc = 3;
    EthercatHandleTestAccess::Check(*handle);
    EXPECT_EQ(simulation.requested, EC_STATE_OPERATIONAL);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_FALSE(handle->Ok());
    simulation.state = EC_STATE_OPERATIONAL;
    EthercatHandleTestAccess::Check(*handle);
    EthercatHandleTestAccess::Exchange(*handle);
    ASSERT_TRUE(handle->Ok());
    // 170 条单槽命令中，最后一次裁剪保留第 161 条及其后的命令，共两个 PDO。
    EXPECT_TRUE(EthercatHandleTestAccess::TakeFrame(*handle));
    EXPECT_TRUE(EthercatHandleTestAccess::TakeFrame(*handle));
    EXPECT_FALSE(EthercatHandleTestAccess::TakeFrame(*handle));
    EXPECT_EQ(simulation.callbacks, 1U);
    handle->Send(command);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_TRUE(
        std::any_of(simulation.last_output.begin(), simulation.last_output.end(), [](uint8_t byte) {
            return byte != 0;
        }));
    EXPECT_EQ(simulation.callbacks, 2U);
}

TEST(EthercatRecoveryTests, SafeOpErrorAndPreOpRequireConfirmedStateAndFreshWkc) {
    SimulatedLink simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    simulation.state = EC_STATE_SAFE_OP + EC_STATE_ERROR;
    EthercatHandleTestAccess::Check(*handle);
    EXPECT_FALSE(handle->Ok());
    EXPECT_EQ(simulation.requested, EC_STATE_SAFE_OP + EC_STATE_ACK);
    simulation.state = EC_STATE_PRE_OP;
    EthercatHandleTestAccess::Check(*handle);
    EXPECT_EQ(simulation.reconfigurations, 1U);
    EthercatHandleTestAccess::Check(*handle);
    EXPECT_EQ(simulation.requested, EC_STATE_OPERATIONAL);
    simulation.state = EC_STATE_OPERATIONAL;
    EthercatHandleTestAccess::Check(*handle);
    simulation.wkc = 0;
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_FALSE(handle->Ok());
    simulation.wkc = 3;
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_FALSE(handle->Ok());
    EthercatHandleTestAccess::Check(*handle);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_TRUE(handle->Ok());
    handle->RequestStop();
    EthercatHandleTestAccess::Check(*handle);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_FALSE(handle->Ok());
    EXPECT_FALSE(EthercatHandleTestAccess::Running(*handle));
}

TEST(EthercatRecoveryTests, FailedStateReadAndOtherNonOpSlaveCannotResumeTraffic) {
    SimulatedLink simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    EthercatHandleTestAccess::AddSecondSlave(*handle, EC_STATE_SAFE_OP);
    EthercatHandleTestAccess::Check(*handle);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_FALSE(handle->Ok());
    EthercatHandleTestAccess::FailStateReadWithCachedOp(*handle);
    EthercatHandleTestAccess::Check(*handle);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_FALSE(handle->Ok());
}

TEST(EthercatRecoveryTests, ActualLoopContinuesPastOldErrorLimitAndStopsOnRequest) {
    CycleSimulation simulation;
    simulation.exchange_time = 10us;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    simulation.state = EC_STATE_NONE;
    simulation.wkc = 0;
    auto loop = std::async(std::launch::async, [&] {
        EthercatHandleTestAccess::RunCycles(*handle, simulation, 100us, 60);
    });
    const auto result = loop.wait_for(std::chrono::seconds(2));
    EXPECT_EQ(result, std::future_status::ready);
    handle->RequestStop();
    loop.get();
    EXPECT_EQ(simulation.exchanges, 60U);
    EXPECT_FALSE(handle->Ok());
    EXPECT_EQ(simulation.callbacks, 0U);
}

TEST(EthercatRecoveryTests, StartupChecksSlaveStateBeforeCountingBadWkc) {
    CycleSimulation simulation;
    simulation.exchange_time = 10us;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    encos::MotorMessage command{};
    command.data.id = 1;
    command.data.len = 1;
    command.data.data[0] = 0xE0;
    handle->Send(command);
    simulation.state = EC_STATE_SAFE_OP + EC_STATE_ERROR;
    simulation.wkc = 0;

    auto loop = std::async(std::launch::async, [&] {
        EthercatHandleTestAccess::RunCycles(*handle, simulation, 100us, 60);
    });
    ASSERT_EQ(loop.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    loop.get();

    EXPECT_EQ(simulation.requested, EC_STATE_SAFE_OP + EC_STATE_ACK);
    EXPECT_EQ(EthercatHandleTestAccess::WkcErrorCount(*handle), 0);
    EXPECT_TRUE(EthercatHandleTestAccess::TakeFrame(*handle));
    EXPECT_FALSE(handle->Ok());
}

TEST(EthercatRecoveryTests, RecoveryUsesExistingBacklogPruningInsteadOfSpecialClearing) {
    SimulatedLink simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    simulation.wkc = 0;
    EthercatHandleTestAccess::Degrade(*handle);
    for (unsigned id = 1; id <= 5; ++id) {
        encos::MotorMessage command{};
        command.data.id = id;
        command.data.len = 1;
        handle->SendSynchronized({command});
    }
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_TRUE(EthercatHandleTestAccess::TakeFrame(*handle));
    EXPECT_FALSE(EthercatHandleTestAccess::TakeFrame(*handle));
}

TEST(EthercatRecoveryTests, AccumulatesWkcLossesAcrossSuccessfulExchanges) {
    SimulatedLink simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    for (int i = 0; i < 19; ++i) {
        simulation.wkc = 0;
        EthercatHandleTestAccess::Exchange(*handle);
        EXPECT_TRUE(handle->Ok());
        simulation.wkc = 3;
        EthercatHandleTestAccess::Exchange(*handle);
        EXPECT_TRUE(handle->Ok());
    }
    EXPECT_EQ(simulation.callbacks, 19U);
    simulation.wkc = 0;
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_FALSE(handle->Ok());
    EXPECT_TRUE(EthercatHandleTestAccess::Running(*handle));
    simulation.wkc = 3;
    EthercatHandleTestAccess::Check(*handle);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_TRUE(handle->Ok());
    EXPECT_EQ(simulation.callbacks, 20U);
}
TEST(EthercatRecoveryTests, ClassicCan2BusV2ExchangesExactly84BytesAndSkipsShortInput) {
    auto handle = EthercatHandleTestAccess::Create();
    SimulatedLink simulation;
    EthercatHandleTestAccess::Attach(*handle, simulation);
    std::array<uint8_t, 84> input{};
    input[70] = 0x52;
    input[75] = 8;
    input[83] = 0xA1;
    EthercatHandleTestAccess::SetInput(*handle, input.data(), input.size());
    simulation.output[84] = 0xCC;
    encos::MotorMessages received;
    handle->SetReceiveCallback([&received](const encos::MotorMessages& messages) {
        received.insert(received.end(), messages.begin(), messages.end());
    });
    encos::MotorMessage command{};
    command.data.id = 0x123;
    command.data.len = 1;
    command.data.data[0] = 0x42;
    handle->Send(command);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_EQ(simulation.last_output[0], 0x23);
    EXPECT_EQ(simulation.last_output[1], 1);
    EXPECT_EQ(simulation.last_output[6], 0x42);
    EXPECT_EQ(simulation.last_output[84], 0xCC);
    ASSERT_EQ(received.size(), 1U);
    EXPECT_EQ(received[0].bus_idx, 1);
    EXPECT_EQ(received[0].data.data[7], 0xA1);

    EthercatHandleTestAccess::SetInputSize(*handle, 83);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_EQ(received.size(), 1U);
    EXPECT_EQ(std::count(simulation.last_output.begin(), simulation.last_output.begin() + 84, 0),
              84);
    EXPECT_EQ(simulation.last_output[84], 0xCC);
}

TEST(EthercatRecoveryTests, BadWkcDiscardsAnIncompleteCanFdPdoFrame) {
    auto handle = EthercatHandleTestAccess::Create();
    SimulatedLink simulation;
    EthercatHandleTestAccess::Attach(*handle, simulation);
    std::array<uint8_t, sizeof(EthercatCanFdMsg3x10)> input{};
    EthercatHandleTestAccess::SetInput(*handle, input.data(), input.size());
    encos::MotorMessages received;
    handle->SetReceiveCallback([&received](const encos::MotorMessages& messages) {
        received.insert(received.end(), messages.begin(), messages.end());
    });

    input[0] = 1;
    input[4] = 0x16;
    input[5] = 9;
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_TRUE(received.empty());
    input[4] = 0x36;
    EthercatHandleTestAccess::Exchange(*handle);
    ASSERT_EQ(received.size(), 1U);

    input[4] = 0x16;
    EthercatHandleTestAccess::Exchange(*handle);
    simulation.wkc = 0;
    input[4] = 0x36;
    EthercatHandleTestAccess::Exchange(*handle);
    simulation.wkc = 3;
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_EQ(received.size(), 1U);
}

TEST(EthercatRecoveryTests, WkcWindowExpiresAfter100Exchanges) {
    SimulatedLink simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, simulation);
    for (int window = 0; window < 3; ++window) {
        for (int i = 0; i < 100; ++i) {
            simulation.wkc = i < 19 ? 0 : 3;
            EthercatHandleTestAccess::Exchange(*handle);
            EXPECT_TRUE(handle->Ok());
        }
    }
}

TEST(EthercatRecoveryTests, ConcurrentReconfigurationsKeepSeparateResults) {
    auto handle = EthercatHandleTestAccess::Create();
    auto first = std::async(std::launch::async, [&] {
        return handle->ReconfigureBuses(AdapterExtend::Parse(R"({"buses":{"0:0":{"bitrate":0}}})"));
    });
    ASSERT_TRUE(EthercatHandleTestAccess::WaitForRequests(*handle, 1));
    auto second = std::async(std::launch::async, [&] {
        return handle->ReconfigureBuses(AdapterExtend{});
    });
    ASSERT_TRUE(EthercatHandleTestAccess::WaitForRequests(*handle, 2));
    EthercatHandleTestAccess::ServiceRequest(*handle);
    EXPECT_THROW(first.get(), std::exception);
    EXPECT_EQ(second.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
    EthercatHandleTestAccess::ServiceRequest(*handle);
    EXPECT_TRUE(second.get());
}

TEST(EthercatRecoveryTests, StoppingFailsEveryQueuedReconfiguration) {
    auto handle = EthercatHandleTestAccess::Create();
    auto first = std::async(std::launch::async, [&] {
        return handle->ReconfigureBuses(AdapterExtend{});
    });
    auto second = std::async(std::launch::async, [&] {
        return handle->ReconfigureBuses(AdapterExtend{});
    });
    ASSERT_TRUE(EthercatHandleTestAccess::WaitForRequests(*handle, 2));
    handle->RequestStop();
    EXPECT_THROW(first.get(), std::runtime_error);
    EXPECT_THROW(second.get(), std::runtime_error);
}

TEST(EthercatLifecycleTests, StopRequestsSafeOpAndConfirmsEachSlaveBeforeClosingOnce) {
    LifecycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation);
    handle->RequestStop();
    EXPECT_TRUE(simulation.events.empty());
    handle->Stop();
    EXPECT_EQ(simulation.requested, EC_STATE_SAFE_OP);
    EXPECT_EQ(simulation.events,
              (std::vector<std::string>{"request", "check1", "check2", "close"}));
    EXPECT_GT(simulation.state_timeout, 0);
    EXPECT_LE(simulation.state_timeout, 500000);
    EXPECT_FALSE(handle->Ok());
    handle->Stop();
    handle.reset();
    EXPECT_EQ(simulation.events.size(), 4U);
}

TEST(EthercatLifecycleTests, DisconnectedShutdownStillClosesWithoutSendingPdos) {
    LifecycleSimulation simulation;
    simulation.disconnected = true;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation);
    handle->Stop();
    EXPECT_EQ(simulation.events.back(), "close");
    EXPECT_EQ(simulation.events.size(), 4U);
    EXPECT_LE(simulation.state_timeout, 500000);
}

TEST(EthercatLifecycleTests, FailedInitializationDoesNotPromoteSlavesToSafeOp) {
    LifecycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    handle->Stop();
    EXPECT_EQ(simulation.events, (std::vector<std::string>{"close"}));
}

TEST(EthercatLifecycleTests, DefaultWatchdogEnablesAllOutputSlavesAndPreservesDividerAndSmFlags) {
    LifecycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    ASSERT_TRUE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
    for (uint16 slave = 1; slave <= 2; ++slave) {
        EXPECT_EQ(simulation.Get(slave, 0x0400), 2498);
        EXPECT_EQ(simulation.Get(slave, 0x0420), 1000);
        EXPECT_EQ(simulation.Get(slave, 0x0814), 0x64);
        EXPECT_EQ(simulation.Get(slave, 0x0816), 1);
    }
    EXPECT_EQ(EthercatHandleTestAccess::SmFlags(*handle), 0x10064U);
}

TEST(EthercatLifecycleTests, InputOnlySlavesAreNotConfigured) {
    LifecycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    EthercatHandleTestAccess::SetInputOnly(*handle, 2);
    ASSERT_TRUE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
    EXPECT_EQ(simulation.Get(1, 0x0420), 1000);
    EXPECT_EQ(simulation.Get(2, 0x0420), 0);
    EXPECT_EQ(simulation.Get(2, 0x0814), 0x24);
}

TEST(EthercatLifecycleTests, WatchdogOptionIsRemovedFromTimingEnvelopeAndRoundsUp) {
    LifecycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    auto timing = EthercatHandleTestAccess::ParseOptions(
        *handle,
        R"({"watchdog_timeout_ms":123,"bitrate":500000,"buses":{"0:1":{"sample_point":0.8}}})");
    EXPECT_FALSE(timing.Common().contains("watchdog_timeout_ms"));
    EXPECT_EQ(timing.Scope(0, 1).at("bitrate"), 500000);
    EXPECT_EQ(timing.Scope(0, 1).at("sample_point"), 0.8);
    simulation.Set(1, 0x0400, 3000);
    ASSERT_TRUE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
    EXPECT_EQ(simulation.Get(1, 0x0420), 1025);
    EXPECT_EQ(simulation.Get(2, 0x0420), 1230);
}

TEST(EthercatLifecycleTests, OutputPeriodMustLeaveWatchdogHeadroom) {
    LifecycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    EthercatHandleTestAccess::ParseOptions(*handle, R"({"watchdog_timeout_ms":1})");
    EXPECT_FALSE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
    EthercatHandleTestAccess::SetInputOnly(*handle, 1);
    EthercatHandleTestAccess::SetInputOnly(*handle, 2);
    EXPECT_TRUE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
    EXPECT_EQ(simulation.operations, 0U);
}

TEST(EthercatLifecycleTests, InvalidWatchdogOptionsAreRejected) {
    for (const std::string value :
         {"0", "-1", "60001", "1.5", "true", "null", "\"100\"", "18446744073709551615"}) {
        auto handle = EthercatHandleTestAccess::Create();
        EXPECT_THROW(EthercatHandleTestAccess::ParseOptions(
                         *handle, "{\"watchdog_timeout_ms\":" + value + "}"),
                     std::runtime_error);
    }
    auto handle = EthercatHandleTestAccess::Create();
    EXPECT_THROW(EthercatHandleTestAccess::ParseOptions(
                     *handle, R"({"buses":{"0:1":{"watchdog_timeout_ms":100}}})"),
                 std::runtime_error);
}

TEST(EthercatLifecycleTests, WatchdogReadWriteFailuresAndReadbackMismatchAreRejected) {
    unsigned operations = 0;
    {
        LifecycleSimulation simulation;
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
        ASSERT_TRUE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
        operations = simulation.operations;
    }
    for (unsigned failure = 1; failure <= operations; ++failure) {
        LifecycleSimulation simulation;
        simulation.fail_operation = failure;
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
        EXPECT_FALSE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle)) << failure;
    }
    LifecycleSimulation simulation;
    simulation.discard_writes = true;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    EXPECT_FALSE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
}

TEST(EthercatLifecycleTests, MissingOutputSmAndUnrepresentableTimeoutAreRejected) {
    LifecycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    EthercatHandleTestAccess::RemoveOutputSm(*handle);
    EXPECT_FALSE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    simulation.Set(1, 0x0400, 0);
    EXPECT_FALSE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
}

TEST(EthercatLifecycleTests, ShutdownUsesOneDeadlineAcrossUnresponsiveSlaves) {
    LifecycleSimulation simulation;
    simulation.disconnected = true;
    simulation.stall_state_check = true;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation);
    handle->Stop();
    EXPECT_EQ(simulation.events, (std::vector<std::string>{"request", "check1", "close"}));
}

TEST(EthercatLifecycleTests,
     AlreadyEnabledWatchdogPreservesSmAndOnlyOptionDoesNotCreateTimingSdos) {
    LifecycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    simulation.registers[{1, 0x0814}] = {0x64};
    const auto timing =
        EthercatHandleTestAccess::ParseOptions(*handle, R"({"watchdog_timeout_ms":200})");
    EXPECT_TRUE(timing.Empty());
    ASSERT_TRUE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
    EXPECT_EQ(simulation.Get(1, 0x0420), 2000);
    EXPECT_EQ(simulation.Get(1, 0x0814), 0x64);
    EXPECT_EQ(simulation.Get(1, 0x0816), 1);
}

TEST(EthercatLifecycleTests, RecoveryRestoresWatchdogAfterSlaveResetAndStopsOnFailure) {
    LifecycleSimulation simulation;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::AttachLifecycle(*handle, simulation, false);
    EthercatHandleTestAccess::ParseOptions(*handle, R"({"watchdog_timeout_ms":200})");
    ASSERT_TRUE(EthercatHandleTestAccess::ConfigureWatchdogs(*handle));
    simulation.Set(1, 0x0400, 4998);
    simulation.Set(1, 0x0420, 0);
    simulation.registers[{1, 0x0814}] = {0x24};
    simulation.Set(2, 0x0420, 777);
    EXPECT_EQ(EthercatHandleTestAccess::RestoreWatchdog(*handle, 1), 1);
    EXPECT_EQ(simulation.Get(1, 0x0420), 1000);
    EXPECT_EQ(simulation.Get(1, 0x0814), 0x64);
    EXPECT_EQ(simulation.Get(2, 0x0420), 777);
    EXPECT_TRUE(EthercatHandleTestAccess::Running(*handle));
    simulation.fail_operation = simulation.operations + 1;
    EXPECT_EQ(EthercatHandleTestAccess::RestoreWatchdog(*handle, 1), 0);
    EXPECT_FALSE(EthercatHandleTestAccess::Running(*handle));
    EXPECT_FALSE(handle->Ok());
    EthercatHandleTestAccess::Check(*handle);
    EXPECT_TRUE(simulation.events.empty());
}

TEST(EthercatTimingTests, CommonTimingWritesOnlyActualChannelsOnMixedSlaves) {
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::ConfigureTimingSlaves(*handle, {2, 3, 8},
                                                    R"({"bitrate":500000,"sample_point":0.8})");
    ASSERT_TRUE(EthercatHandleTestAccess::ApplyTimings(*handle));
    std::vector<std::pair<uint16, uint16>> expected;
    const std::vector<unsigned> counts{2, 3, 8};
    for (unsigned slave = 0; slave < counts.size(); ++slave) {
        for (unsigned channel = 0; channel < counts[slave]; ++channel) {
            for (int field = 0; field < 5; ++field) {
                expected.emplace_back(slave + 1, 0x2300 + channel);
            }
        }
    }
    EXPECT_EQ(timing_writes, expected);
}

TEST(EthercatTimingTests, InvalidExplicitChannelIsRejectedBeforeAnyWrite) {
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::ConfigureTimingSlaves(
        *handle, {8, 2}, R"({"bitrate":500000,"buses":{"1:2":{"sample_point":0.8}}})");
    EXPECT_FALSE(EthercatHandleTestAccess::ApplyTimings(*handle));
    EXPECT_TRUE(timing_writes.empty());
}

TEST(EthercatTimingTests, UnconfiguredChannelsAreUntouched) {
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::ConfigureTimingSlaves(*handle, {2, 3}, "{}");
    EXPECT_TRUE(EthercatHandleTestAccess::ApplyTimings(*handle));
    EXPECT_TRUE(timing_writes.empty());
    EthercatHandleTestAccess::ConfigureTimingSlaves(*handle, {2, 3},
                                                    R"({"buses":{"1:2":{"sample_point":0.8}}})");
    EXPECT_TRUE(EthercatHandleTestAccess::ApplyTimings(*handle));
    EXPECT_EQ(timing_writes, (std::vector<std::pair<uint16, uint16>>(5, {2, 0x2302})));
}

TEST(EthercatTimingTests, RuntimeUpdateRejectsActualChannelBoundaryWithoutQueueing) {
    for (const unsigned count : {2U, 3U, 8U}) {
        auto handle = EthercatHandleTestAccess::Create();
        EthercatHandleTestAccess::ConfigureTimingSlaves(*handle, {count}, "{}");
        const auto extend = AdapterExtend::Parse("{\"buses\":{\"0:" + std::to_string(count) +
                                                 "\":{\"bitrate\":500000}}}");
        auto result = std::async(std::launch::async, [&] {
            return handle->ReconfigureBuses(extend);
        });
        EXPECT_EQ(result.wait_for(std::chrono::milliseconds(250)), std::future_status::ready);
        handle->RequestStop();
        EXPECT_THROW(result.get(), std::runtime_error);
        EXPECT_TRUE(timing_writes.empty());
    }
}

TEST(EthercatTimingTests, UnknownSlaveWithTimingFailsBeforeConfiguringEarlierSlaves) {
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::ConfigureTimingSlaves(*handle, {8, 0}, R"({"bitrate":500000})");
    EXPECT_THROW(EthercatHandleTestAccess::ApplyTimings(*handle), std::runtime_error);
    EXPECT_TRUE(timing_writes.empty());
    EthercatHandleTestAccess::ConfigureTimingSlaves(*handle, {8, 0}, "{}");
    EXPECT_TRUE(EthercatHandleTestAccess::ApplyTimings(*handle));
    EXPECT_TRUE(timing_writes.empty());
}

TEST(EthercatTimingTests, SharedPlanUsesActualCountAndPreservesPerBusOverrides) {
    const auto extend = AdapterExtend::Parse(
        R"({"bitrate":500000,"sample_point":0.8,"buses":{"1:1":{"bitrate":250000}}})");
    for (const unsigned count : {2U, 3U, 8U}) {
        const auto plan = encos::ethercat::BuildChannelTimingPlan(extend, 1, count);
        ASSERT_EQ(plan.size(), count);
        for (unsigned bus = 0; bus < count; ++bus) {
            ASSERT_TRUE(plan[bus].has_value());
            EXPECT_EQ(plan[bus]->nominal_bps, bus == 1 ? 250000U : 500000U);
            EXPECT_DOUBLE_EQ(plan[bus]->nominal_sample_point, 0.8);
        }
    }
    EXPECT_THROW(encos::ethercat::BuildChannelTimingPlan(extend, 1, 0), std::runtime_error);
    EXPECT_THROW(encos::ethercat::BuildChannelTimingPlan(extend, 1, 9), std::runtime_error);
    EXPECT_THROW(encos::ethercat::BuildChannelTimingPlan(
                     AdapterExtend::Parse(R"({"buses":{"0:2":{"bitrate":500000}}})"), 0, 2),
                 std::runtime_error);
}

TEST(EthercatGatewayMappingTests, TenSlotsSharePhysicalOffsetsAcrossAssignmentAndSmTypes) {
    const auto defaults = ethercat::DefaultPdoLayout();
    const auto custom = ethercat::MakePdoLayout(defaults.slots);
    struct Scenario {
        bool legacy;
        bool blocks;
        const ethercat::PdoLayout* request;
    };
    const Scenario cases[] = {{false, true, nullptr}, {false, false, nullptr},
                              {false, true, &custom}, {false, false, &custom},
                              {true, true, nullptr},  {true, true, &defaults},
                              {true, true, &custom}};
    std::vector<uint8> expected;
    for (const auto& [legacy, blocks, request] : cases) {
        GatewaySimulation gateway(defaults.slots, blocks);
        if (legacy) {
            gateway.input_start = 0x1e20;
        }
        auto handle = EthercatHandleTestAccess::Create();
        if (request) {
            EthercatHandleTestAccess::RequestLayout(*handle, *request);
        }
        const auto& context = EthercatHandleTestAccess::MapGateway(*handle, gateway);
        EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
        EXPECT_EQ(gateway.map_calls, 1U);
        EXPECT_EQ(gateway.uploads.count(blocks ? 0x1610 : 0x1600), 0U);
        EXPECT_EQ(gateway.uploads.count(blocks ? 0x1a10 : 0x1a00), 0U);
        EXPECT_TRUE(gateway.downloads.empty());
        const auto& info = context.slavelist[1];
        ASSERT_EQ(info.Obytes, 1120U);
        ASSERT_EQ(info.Ibytes, 1120U);
        const encos::MotorMessage frame{7, {64, 6, 8, {0, 0, 0, 0x7f, 0xff, 0x7f, 0xf7, 0xff}}};
        handle->Send(encos::MotorMessages(10, frame));
        ASSERT_TRUE(EthercatHandleTestAccess::WriteQueuedOutput(*handle));
        const std::vector<uint8> bytes(info.outputs, info.outputs + info.Obytes);
        EXPECT_EQ(bytes[79 * 14], 64);
        if (expected.empty()) {
            expected = bytes;
        }
        EXPECT_EQ(bytes, expected);
        std::copy(bytes.begin(), bytes.end(), info.inputs);
        const auto received = EthercatHandleTestAccess::ReadGatewayInput(*handle);
        ASSERT_EQ(received.size(), 10U);
        for (const auto& msg : received) {
            EXPECT_EQ(msg.bus_idx, 7);
            EXPECT_EQ(msg.data, frame.data);
        }
    }
}

TEST(EthercatGatewayMappingTests, RejectsChangedSmAddressOnReconnect) {
    GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::MapGateway(*handle, gateway);
    gateway.input_start = 0x1e20;
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, gateway), std::runtime_error);
    EXPECT_EQ(gateway.map_calls, 1U);
}

TEST(EthercatGatewayMappingTests, LegacyEightSlotsUseThreeBlocksWithoutProbingUnusedObjects) {
    const ethercat::PdoSlots slots{8, 8, 8, 8, 8, 8, 8, 8};
    GatewaySimulation gateway(slots, true);
    gateway.input_start = 0x1b80;
    gateway.mapped_bytes = 896;
    gateway.objects.erase(0x1610);
    gateway.objects.erase(0x1a10);
    auto handle = EthercatHandleTestAccess::Create();
    const auto& context = EthercatHandleTestAccess::MapGateway(*handle, gateway);
    EXPECT_EQ(gateway.map_calls, 1U);
    EthercatHandleTestAccess::RequestLayout(*handle, ethercat::MakePdoLayout(slots));
    EthercatHandleTestAccess::MapGateway(*handle, gateway);
    EXPECT_EQ(gateway.map_calls, 2U);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
    EXPECT_EQ(etohs(context.slavelist[1].SM[3].StartAddr), 0x1b80);
    EXPECT_EQ(etohs(context.slavelist[1].SM[3].SMlength), 896);
    EXPECT_EQ(gateway.uploads.count(0x1610), 0U);
    EXPECT_EQ(gateway.uploads.count(0x1a10), 0U);
    EXPECT_TRUE(gateway.downloads.empty());
}

TEST(EthercatGatewayMappingTests, EightSlotsPerChannelUseNativeMappingAtNewSmAddress) {
    const ethercat::PdoSlots slots{8, 8, 8, 8, 8, 8, 8, 8};
    GatewaySimulation gateway(slots);
    auto handle = EthercatHandleTestAccess::Create();
    const auto& context = EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
    EXPECT_EQ(gateway.map_calls, 1U);
    EXPECT_EQ(etohs(context.slavelist[1].SM[3].StartAddr), 0x2b40);
    EXPECT_EQ(context.slavelist[1].Ibytes, 896U);
    EXPECT_TRUE(gateway.downloads.empty());
}

TEST(EthercatGatewayMappingTests, SmAddressMustAgreeWithOriginalBlockMapping) {
    struct Scenario {
        uint16 input_start;
        uint8 slots;
        bool blocks;
    };
    const Scenario cases[] = {{0x1b80, 10, true}, {0x1e20, 8, true},   {0x2b40, 8, true},
                              {0x1b80, 8, false}, {0x1e20, 10, false}, {0x2000, 10, true}};
    for (const auto& [address, count, blocks] : cases) {
        ethercat::PdoSlots slots{};
        slots.fill(count);
        GatewaySimulation gateway(slots, blocks);
        gateway.input_start = address;
        auto handle = EthercatHandleTestAccess::Create();
        EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, gateway), std::runtime_error);
        EXPECT_EQ(gateway.map_calls, 0U);
        EXPECT_TRUE(gateway.registers.empty());
        EXPECT_TRUE(gateway.downloads.empty());
    }
}

TEST(EthercatGatewayMappingTests, LegacySmRejectsMissingActiveObjectsAndSlotChanges) {
    GatewaySimulation legacy(ethercat::DefaultPdoLayout().slots, true);
    legacy.input_start = 0x1e20;
    auto handle = EthercatHandleTestAccess::Create();
    legacy.timeout = 0x1a03;
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, legacy), std::runtime_error);
    legacy.timeout = 0;
    EthercatHandleTestAccess::RequestLayout(*handle,
                                            ethercat::MakePdoLayout({20, 0, 20, 0, 20, 0, 20, 0}));
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, legacy), std::invalid_argument);
    EXPECT_EQ(legacy.map_calls, 0U);
    EXPECT_TRUE(legacy.downloads.empty());
    legacy.mapped_bytes = 896;
    EthercatHandleTestAccess::RequestLayout(*handle, ethercat::DefaultPdoLayout());
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, legacy), std::runtime_error);
    EXPECT_EQ(legacy.map_calls, 1U);
    EXPECT_TRUE(legacy.downloads.empty());
}

TEST(EthercatGatewayMappingTests, RequestedSparseMappingReappliedAfterGatewayRestart) {
    const auto desired = ethercat::MakePdoLayout({0, 1, 20, 0, 3, 15, 19, 0});
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::RequestLayout(*handle, desired);
    for (int start = 0; start < 2; ++start) {
        GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
        const auto& context = EthercatHandleTestAccess::MapGateway(*handle, gateway);
        for (const int bus : {1, 2, 4, 5, 6}) {
            EXPECT_EQ(gateway.objects.at(0x1610 + bus)[0], 11U * desired.slots[bus]);
            EXPECT_EQ(gateway.objects.at(0x1a10 + bus)[0], 11U * desired.slots[bus]);
        }
        EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{1, 2, 4, 5, 6}));
        EXPECT_EQ(context.slavelist[1].Obytes, 812U);
        EXPECT_EQ(context.slavelist[1].Ibytes, 812U);
        EXPECT_FALSE(gateway.downloads.empty());
        EXPECT_EQ(gateway.objects.at(0x1c12)[0], 5U);
        EXPECT_EQ(gateway.objects.at(0x1c13)[1], 0x1a11U);
    }
}

TEST(EthercatGatewayMappingTests, RejectsZeroTargetBeforeChangingAnyStation) {
    GatewaySimulation first({0, 0, 10, 0, 0, 20});
    GatewaySimulation second(ethercat::DefaultPdoLayout().slots, true);
    first.second_gateway = &second;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::RequestLayout(*handle, ethercat::MakePdoLayout({}), 1);
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, first), std::invalid_argument);
    EXPECT_TRUE(first.downloads.empty());
    EXPECT_TRUE(second.downloads.empty());
    EXPECT_EQ(first.map_calls, 0U);
}

TEST(EthercatGatewayMappingTests, FixedAndDynamicStationsUseOneMapAndIndependentTargets) {
    GatewaySimulation first(ethercat::DefaultPdoLayout().slots, true);
    first.input_start = 0x1e20;
    GatewaySimulation second({});
    first.second_gateway = &second;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::RequestLayout(*handle,
                                            ethercat::MakePdoLayout({0, 0, 0, 0, 0, 0, 0, 1}), 1);
    const auto& ctx = EthercatHandleTestAccess::MapGateway(*handle, first);
    EXPECT_EQ(first.map_calls, 1U);
    EXPECT_TRUE(first.downloads.empty());
    EXPECT_FALSE(second.downloads.empty());
    EXPECT_EQ(ctx.slavelist[1].Obytes, 1120U);
    EXPECT_EQ(ctx.slavelist[2].Obytes, 14U);
    EXPECT_EQ(ctx.slavelist[2].outputs, ctx.slavelist[1].outputs + 1120);
    EXPECT_EQ(ctx.slavelist[2].inputs, ctx.slavelist[1].inputs + 1120);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 0x10007}));
}

TEST(EthercatGatewayMappingTests, MixedNetworkValidatesTimingBeforeChangingGateway) {
    GatewaySimulation gateway({0, 0, 1});
    gateway.other_bytes = 420;
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::ParseOptions(*handle, R"({"buses":{"1:0":{"bitrate":-1}}})");
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, gateway), std::runtime_error);
    EXPECT_TRUE(gateway.downloads.empty());
    EXPECT_EQ(gateway.map_calls, 0U);
}

TEST(EthercatGatewayMappingTests, UnknownRequestedSlavePreventsChangesToOtherSlaves) {
    GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
    auto handle = EthercatHandleTestAccess::Create();
    const auto desired = ethercat::MakePdoLayout({20, 0, 20, 0, 20, 0, 20, 0});
    EthercatHandleTestAccess::RequestLayout(*handle, desired);
    EthercatHandleTestAccess::RequestLayout(*handle, desired, 1);
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, gateway), std::invalid_argument);
    EXPECT_TRUE(gateway.registers.empty());
    EXPECT_TRUE(gateway.downloads.empty());
}

TEST(EthercatGatewayMappingTests, SharesOneMapWithEqualSizeTwoCanWithoutConfusingChannels) {
    const ethercat::PdoSlots slots{0, 0, 1, 0, 0, 5, 0, 0};
    GatewaySimulation gateway(slots);
    gateway.other_bytes = 84;
    auto handle = EthercatHandleTestAccess::Create();
    const auto& context = EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
    const auto& dynamic = context.slavelist[1];
    const auto& classic = context.slavelist[2];
    EXPECT_EQ(dynamic.Obytes, 84U);
    EXPECT_EQ(classic.Obytes, 84U);
    EXPECT_EQ(dynamic.group, classic.group);
    EXPECT_EQ(classic.outputs, dynamic.outputs + 84);
    EXPECT_EQ(classic.inputs, dynamic.inputs + 84);
    EXPECT_EQ(gateway.map_calls, 1U);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{2, 5, 0x10000, 0x10001}));
    EXPECT_EQ(EthercatHandleTestAccess::ExpectedWkc(*handle), 6);
}

TEST(EthercatGatewayMappingTests, OnlyIdentifiedGatewayExposesBusesFor896BytePdos) {
    const ethercat::PdoSlots slots{8, 8, 8, 8, 8, 8, 8, 8};
    GatewaySimulation gateway(slots);
    gateway.other_bytes = 896;
    auto handle = EthercatHandleTestAccess::Create();
    const auto& context = EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
    ASSERT_EQ(context.slavelist[1].Obytes, 896U);
    ASSERT_EQ(context.slavelist[2].Obytes, 896U);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));

    handle->Send(encos::MotorMessage{0x10000, {1, 6, 8, {1}}});
    EXPECT_FALSE(EthercatHandleTestAccess::WriteQueuedOutput(*handle));
    handle->Send(encos::MotorMessage{7, {57, 6, 8, {1}}});
    ASSERT_TRUE(EthercatHandleTestAccess::WriteQueuedOutput(*handle));
    EXPECT_EQ(context.slavelist[1].outputs[7 * 8 * 14], 57);
    EXPECT_EQ(context.slavelist[2].outputs[0], 0);
}

TEST(EthercatGatewayMappingTests, RejectsTwoCanWithRoundedUpBitCountsInEitherDirection) {
    for (uint16 bytes : {84, 86}) {
        for (bool output : {false, true}) {
            GatewaySimulation gateway({0, 0, 1, 0, 0, 5, 0, 0});
            gateway.other_bytes = bytes;
            gateway.short_output = output;
            gateway.short_input = !output;
            auto handle = EthercatHandleTestAccess::Create();
            EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
            EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{2, 5}));
        }
    }
}

TEST(EthercatGatewayMappingTests, RejectsSameSizeAssignmentChangeDuringNativeMapping) {
    for (bool change_counts : {false, true}) {
        GatewaySimulation gateway({10, 0, 20, 0, 20, 0, 20, 10});
        auto handle = EthercatHandleTestAccess::Create();
        gateway.after_mapping = [&](ec_slavet&) {
            if (change_counts) {
                std::swap(gateway.objects.at(0x1a10)[0], gateway.objects.at(0x1a12)[0]);
            } else {
                gateway.objects.at(0x1c12) = {4, 0x1600, 0x1601, 0x1602, 0x1603};
            }
        };
        EXPECT_THROW(EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway),
                     std::runtime_error);
        EXPECT_EQ(gateway.map_calls, 1U);
        EXPECT_TRUE(gateway.downloads.empty());
    }
}

TEST(EthercatGatewayMappingTests, RejectsReversedSyncManagersEvenWhenLengthsMatch) {
    GatewaySimulation gateway(ethercat::DefaultPdoLayout().slots, true);
    auto handle = EthercatHandleTestAccess::Create();
    gateway.after_mapping = [](ec_slavet& info) {
        std::swap(info.SMtype[2], info.SMtype[3]);
    };
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, gateway), std::runtime_error);
    EXPECT_EQ(gateway.map_calls, 1U);
}

TEST(EthercatGatewayMappingTests, RejectsWrongNativeSizeBeforeUsingDynamicLayout) {
    GatewaySimulation gateway({20, 20, 20, 20, 20, 20, 20, 20});
    gateway.mapped_bytes = 1120;
    auto handle = EthercatHandleTestAccess::Create();
    EXPECT_THROW(EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway),
                 std::runtime_error);
    EXPECT_EQ(gateway.map_calls, 1U);
    EXPECT_TRUE(gateway.registers.empty());
}

TEST(EthercatGatewayMappingTests, MaximumLayoutReservesSpaceBeforeMappingAndUsesTheLastSlot) {
    GatewaySimulation gateway({20, 20, 20, 20, 20, 20, 20, 20});
    auto handle = EthercatHandleTestAccess::Create();
    const auto& context = EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
    EXPECT_EQ(gateway.map_calls, 1U);
    EXPECT_TRUE(gateway.registers.empty());
    EXPECT_TRUE(gateway.downloads.empty());
    const auto& info = context.slavelist[1];
    EXPECT_GE(EthercatHandleTestAccess::BufferCapacity(*handle), 4483U);
    ASSERT_EQ(info.Obytes, 2240U);
    ASSERT_EQ(info.Ibytes, 2240U);
    const encos::MotorMessage command{7, {64, 0x06, 8, {0, 0, 0, 0x7f, 0xff, 0x7f, 0xf7, 0xff}}};
    handle->Send(encos::MotorMessages(20, command));
    ASSERT_TRUE(EthercatHandleTestAccess::WriteQueuedOutput(*handle));
    EXPECT_EQ(info.outputs[2240 - 14], 64);
    EXPECT_EQ(info.outputs[2239], 0xff);
    EXPECT_EQ(info.inputs[0], 0);
}

TEST(EthercatGatewayMappingTests, SameLengthRemappingReplacesPhysicalBusesAndDropsOldOutput) {
    GatewaySimulation initial(ethercat::DefaultPdoLayout().slots, true);
    GatewaySimulation changed({20, 0, 20, 0, 20, 0, 20, 0});
    auto handle = EthercatHandleTestAccess::Create();
    const auto& first = EthercatHandleTestAccess::MapGateway(*handle, initial);
    EXPECT_EQ(first.slavelist[1].Obytes, 1120U);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
    const encos::MotorMessage old{1, {9, 0x06, 8, {0, 0, 0, 0x7f, 0xff, 0x7f, 0xf7, 0xff}}};
    handle->SendSynchronized({old});
    handle->SendSynchronized({old});
    ASSERT_TRUE(EthercatHandleTestAccess::WriteQueuedOutput(*handle));
    EXPECT_EQ(first.slavelist[1].outputs[140], 9);
    const auto& second = EthercatHandleTestAccess::MapRequestedGateway(*handle, changed);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 2, 4, 6}));
    EXPECT_EQ(second.slavelist[1].Obytes, 1120U);
    EXPECT_EQ(EthercatHandleTestAccess::ExpectedWkc(*handle), 3);
    EXPECT_FALSE(EthercatHandleTestAccess::WriteQueuedOutput(*handle));
    handle->Send(old);
    EXPECT_FALSE(EthercatHandleTestAccess::WriteQueuedOutput(*handle));
    const encos::MotorMessage current{2, {17, 0x06, 8, {0, 0, 0, 0x7f, 0xff, 0x7f, 0xf7, 0xff}}};
    handle->Send(current);
    ASSERT_TRUE(EthercatHandleTestAccess::WriteQueuedOutput(*handle));
    EXPECT_EQ(second.slavelist[1].outputs[140], 0);
    EXPECT_EQ(second.slavelist[1].outputs[280], 17);
    EXPECT_TRUE(changed.downloads.empty());
}

TEST(EthercatGatewayMappingTests, UnconfiguredGatewayRestoresDefaultAtStartupAndAfterLostLink) {
    SimulatedLink link;
    GatewaySimulation initial({20, 0, 20, 0, 20, 0, 20, 0});
    GatewaySimulation rebooted({});
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::Attach(*handle, link);
    const auto& ctx = EthercatHandleTestAccess::MapGateway(*handle, initial);
    EXPECT_FALSE(initial.downloads.empty());
    EXPECT_EQ(ctx.slavelist[1].Obytes, 1120U);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
    EthercatHandleTestAccess::PrepareRediscovery(*handle, rebooted);
    const encos::MotorMessage command{2, {17, 0x06, 8, {0, 0, 0, 0x7f, 0xff, 0x7f, 0xf7, 0xff}}};
    handle->Send(command);
    link.state = EC_STATE_NONE;
    EthercatHandleTestAccess::Check(*handle);
    EXPECT_FALSE(handle->Ok());
    EXPECT_FALSE(EthercatHandleTestAccess::TakeFrame(*handle));
    rebooted.timeout = 0x1c12;
    EthercatHandleTestAccess::Check(*handle);
    handle->Send(command);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_FALSE(EthercatHandleTestAccess::TakeFrame(*handle));
    EXPECT_EQ(link.exchanges, 0U);
    EXPECT_TRUE(rebooted.registers.empty());

    rebooted.timeout = 0;
    link.state = EC_STATE_OPERATIONAL;
    link.wkc = 3;
    EthercatHandleTestAccess::Check(*handle);
    EXPECT_FALSE(handle->Ok());
    EXPECT_EQ(ctx.slavelist[1].Obytes, 1120U);
    EXPECT_EQ(ctx.slavelist[1].Ibytes, 1120U);
    EXPECT_EQ(handle->GetBusIndices(), (std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}));
    EXPECT_EQ(EthercatHandleTestAccess::ExpectedWkc(*handle), 3);
    EthercatHandleTestAccess::Exchange(*handle);
    EXPECT_TRUE(handle->Ok());
    EXPECT_EQ(link.callbacks, 1U);
    EXPECT_FALSE(rebooted.downloads.empty());
    for (const auto* gateway : {&initial, &rebooted}) {
        const auto& rx = gateway->objects.at(0x1c12);
        const auto& tx = gateway->objects.at(0x1c13);
        ASSERT_EQ(rx[0], 4U);
        ASSERT_EQ(tx[0], 4U);
        for (unsigned i = 0; i < 4; ++i) {
            EXPECT_EQ(rx[1 + i], 0x1600U + i);
            EXPECT_EQ(tx[1 + i], 0x1a00U + i);
        }
    }
}

TEST(EthercatGatewayMappingTests, MissingIdentityCannotFallBackToFixedSizeDetection) {
    GatewaySimulation gateway({20, 0, 20, 0, 20, 0, 20, 0});
    gateway.vendor = 0;
    auto handle = EthercatHandleTestAccess::Create();
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, gateway), std::runtime_error);
    EXPECT_TRUE(gateway.registers.empty());
    EXPECT_TRUE(gateway.downloads.empty());
}

TEST(EthercatGatewayMappingTests, TimeoutAndShortUploadsAbortBeforeRegisterWrites) {
    GatewaySimulation gateway({20, 0, 20, 0, 20, 0, 20, 0});
    auto handle = EthercatHandleTestAccess::Create();
    gateway.timeout = 0x1c13;
    EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, gateway), std::runtime_error);
    gateway.timeout = 0;
    for (const auto& address : {std::pair<uint16, uint8>{0x1c12, 1}, {0x1612, 0}, {0x1a16, 220}}) {
        gateway.short_read = address;
        EXPECT_THROW(EthercatHandleTestAccess::MapGateway(*handle, gateway), std::runtime_error);
    }
    EXPECT_TRUE(gateway.registers.empty());
    EXPECT_TRUE(gateway.downloads.empty());
}

TEST(EthercatGatewayMappingTests, CommonTimingSkipsDisabledChannelsAndExplicitUpdatesAreRefused) {
    GatewaySimulation gateway({0, 0, 10, 0, 0, 20});
    auto handle = EthercatHandleTestAccess::Create();
    EthercatHandleTestAccess::ParseOptions(*handle, R"({"bitrate":500000})");
    EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway);
    ASSERT_TRUE(EthercatHandleTestAccess::ApplyTimings(*handle));
    std::vector<uint16> expected(5, 0x2302);
    expected.insert(expected.end(), 5, 0x2305);
    EXPECT_EQ(gateway.downloads, expected);
    gateway.downloads.clear();
    gateway.registers.clear();
    const auto disabled =
        EthercatHandleTestAccess::ParseOptions(*handle, R"({"buses":{"0:1":{"bitrate":500000}}})");
    EXPECT_THROW(handle->ReconfigureBuses(disabled), std::runtime_error);
    EXPECT_FALSE(EthercatHandleTestAccess::ApplyTimings(*handle));
    EXPECT_THROW(EthercatHandleTestAccess::MapRequestedGateway(*handle, gateway),
                 std::invalid_argument);
    EXPECT_TRUE(gateway.downloads.empty());
    EXPECT_TRUE(gateway.registers.empty());
}
