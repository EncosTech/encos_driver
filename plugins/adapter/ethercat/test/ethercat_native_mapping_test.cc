// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <numeric>
#include <soem/soem.h>
#include <vector>

#include "ethercat_handle.h"

namespace {
using Slots = std::array<unsigned, 8>;

Slots Uniform(unsigned count) {
    Slots slots{};
    slots.fill(count);
    return slots;
}

struct Gateway {
    explicit Gateway(const Slots& slots, bool fixed = false)
        : bytes(14 * std::accumulate(slots.begin(), slots.end(), 0u)) {
        eeprom[ECT_SII_MANUF] = 0xffea;
        eeprom[ECT_SII_ID] = eeprom[ECT_SII_REV] = 2;
        eeprom[ECT_SII_RXMBXADR] = 0x1000;
        eeprom[ECT_SII_TXMBXADR] = 0x1080;
        eeprom[ECT_SII_RXMBXADR + 1] = eeprom[ECT_SII_TXMBXADR + 1] = 128;
        eeprom[ECT_SII_MBXPROTO] = ECT_MBXPROT_COE;
        sm3 = !fixed ? 0x2b40 : bytes == 896 ? 0x1b80 : 0x1e20;
        const uint16_t sm[] = {
            ECT_SII_SM, 16,   0x1000, 128, 0x26, 1,  // 主站发送邮箱
            0x1080,     128,  0x22,   1,             // 主站接收邮箱
            0x1100,     1120, 0x64,   1,             // SM2
            sm3,        1120, 0x20,   1,             // SM3
            0xffff,
        };
        std::copy(std::begin(sm), std::end(sm), eeprom.begin() + ECT_SII_START);
        dictionary[{0x1c00, 0}] = 4;
        dictionary[{0x1c00, 3}] = 3;
        dictionary[{0x1c00, 4}] = 4;
        // 固定网关每 255 个条目切块，动态网关按物理总线分配。
        for (unsigned direction : {0u, 1u}) {
            const unsigned assign = 0x1c12 + direction;
            const unsigned base = direction ? 0x1a00 : 0x1600;
            unsigned entry = 0;
            for (unsigned bus = 0; bus < slots.size(); ++bus) {
                for (unsigned field = 0; field < slots[bus] * 11; ++field, ++entry) {
                    const auto index = base + (fixed ? entry / 255 : 0x10 + bus);
                    auto& count = dictionary[{index, 0}];
                    if (!count) {
                        dictionary[{assign, ++dictionary[{assign, 0}]}] = index;
                    }
                    const auto object = direction ? 0x6000 : 0x7010;
                    dictionary[{index, ++count}] =
                        ((object + bus) << 16) | ((field + 1) << 8) | (field % 11 ? 8 : 32);
                }
            }
        }
    }

    void BlockLrw() {
        // SII 通用类别的 Flags 置位禁止 LRW，保留实际 SM 类别。
        const uint16_t general[] = {ECT_SII_GENERAL, 8, 0, 0, 0, 0, 0, 0x0200, 0, 0, 0xffff};
        std::copy(std::begin(general), std::end(general), eeprom.begin() + ECT_SII_START + 18);
    }

    // 仅模拟 CoE 单个子索引的加急上传响应。
    void Upload(const uint8_t* data) {
        std::memcpy(reply.data(), data, reply.size());
        const unsigned index = data[9] + (data[10] << 8);
        const unsigned sub = data[11];
        const unsigned width = !sub || index == 0x1c00 ? 1 : index >= 0x1c12 ? 2 : 4;
        reply[7] = ECT_COES_SDORES << 4;
        reply[8] = 0x43 | ((4 - width) << 2);
        const uint32_t value = htoel(dictionary.at({index, sub}));
        std::memcpy(reply.data() + 12, &value, sizeof(value));
    }

    unsigned bytes;
    uint16_t sm3;
    uint8_t state = EC_STATE_INIT;
    unsigned address = 0;
    std::array<uint16_t, 128> eeprom{};
    std::map<std::pair<unsigned, unsigned>, unsigned> dictionary;
    std::array<uint8_t, 16> reply{};
    std::vector<ec_fmmut> mappings;
};

struct Network {
    Network() {
        ctx.port.sockhandle = -1;
        ctx.userdata = this;
        pthread_mutex_init(&ctx.port.getindex_mutex, nullptr);
        ecx_initmbxpool(&ctx);
    }
    ~Network() {
        for (auto& group : ctx.grouplist) {
            if (group.mbxtxqueue.mbxmutex)
                osal_mutex_destroy(group.mbxtxqueue.mbxmutex);
        }
        ecx_close(&ctx);
        pthread_mutex_destroy(&ctx.port.getindex_mutex);
    }

    void RoundTrip(const std::vector<unsigned>& segments, int expected_wkc, int wire_wkc) {
        ASSERT_EQ(ecx_config_init(&ctx), slaves.size());
        for (int i = 1; i <= ctx.slavecount; ++i) {
            const auto& info = ctx.slavelist[i];
            ASSERT_EQ(info.eep_rev, 2u);
            // 同身份从站在 ecx_config_init 中复用首站 SII。
            EXPECT_EQ(etohs(info.SM[3].StartAddr), slaves.front().sm3);
            encos::ethercat::CheckRepeatedGatewaySii(ctx, i);
            EXPECT_EQ(etohs(info.SM[3].StartAddr), slaves[i - 1].sm3);
        }
        auto& group = ctx.grouplist[0];
        unsigned total = 0;
        for (const auto& slave : slaves)
            total += slave.bytes;
        const auto mapped = 2 * total + slaves.size();
        std::vector<uint8_t> image(mapped + 1, 0);
        image.back() = 0x5a;
        ASSERT_EQ(ecx_config_map_group(&ctx, image.data(), 0), mapped);
        group.hasdc = true;
        group.DCnext = 1;
        ASSERT_NO_THROW(encos::ethercat::ValidateProcessDataGroup(group));
        ASSERT_EQ(group.Obytes, total);
        ASSERT_EQ(group.Ibytes, total);
        unsigned offset = 0;
        for (int i = 1; i <= ctx.slavecount; ++i) {
            const auto& slave = slaves[i - 1];
            ASSERT_EQ(slave.mappings.size(), 3u);
            EXPECT_EQ(etohs(slave.mappings[1].PhysStart), slave.sm3);
            const auto& info = ctx.slavelist[i];
            const auto bytes = slave.bytes;
            ASSERT_EQ(info.Obytes, bytes);
            ASSERT_EQ(info.Ibytes, bytes);
            ASSERT_EQ(info.outputs, image.data() + offset);
            ASSERT_EQ(info.inputs, image.data() + total + offset);
            ASSERT_EQ(etohs(info.SM[2].SMlength), bytes);
            ASSERT_EQ(etohs(info.SM[3].SMlength), bytes);
            offset += bytes;
        }
        // 逐字节变化，验证跨包槽和末槽的完整数据。
        std::iota(image.begin(), image.begin() + total, 0);
        ASSERT_GT(ecx_send_processdata(&ctx), 0);
        const int actual = ecx_receive_processdata(&ctx, EC_TIMEOUTRET);
        const int expected = 2 * group.outputsWKC + group.inputsWKC;
        EXPECT_EQ(expected, expected_wkc);
        EXPECT_EQ(actual, wire_wkc);
        EXPECT_EQ(lengths, segments);
        EXPECT_EQ(transferred, mapped);
        for (unsigned i = 0; i < total; ++i) {
            ASSERT_EQ(image[i], static_cast<uint8_t>(i));
            ASSERT_EQ(image[total + i], static_cast<uint8_t>(~(total + i)));
        }
        EXPECT_EQ(image.back(), 0x5a);
    }

    ecx_contextt ctx{};
    std::vector<Gateway> slaves;
    std::vector<unsigned> lengths;
    unsigned transferred = 0;
};

Network& Link(ecx_portt* port) {
    static_assert(offsetof(ecx_contextt, port) == 0);
    return *static_cast<Network*>(reinterpret_cast<ecx_contextt*>(port)->userdata);
}

ec_comt Header(ecx_portt* port, uint8_t index) {
    ec_comt header{};
    std::memcpy(&header, port->txbuf[index] + ETH_HEADERSIZE, sizeof(header));
    return header;
}
}  // namespace

// 仅在独立测试目标替换网卡。CoE 上传、SM/FMMU 映射和 PDO 收发均走仓库中的 SOEM。
extern "C" int __wrap_ecx_srconfirm(ecx_portt* port, uint8_t idx, int) {
    const auto header = Header(port, idx);
    const auto reg = etohs(header.ADO);
    auto& net = Link(port);
    const auto* tx = port->txbuf[idx] + ETH_HEADERSIZE + EC_HEADERSIZE;
    auto* rx = port->rxbuf[idx] + EC_HEADERSIZE;
    std::memset(rx, 0, etohs(header.dlength) & 0x7ff);
    if (header.command == EC_CMD_BWR || header.command == EC_CMD_BRD)
        return net.slaves.size();
    if (header.command == EC_CMD_APWR || header.command == EC_CMD_APRD) {
        if (reg == ECT_REG_STADR) {
            const uint16_t adr = htoes(EC_NODEOFFSET + 1 - etohs(header.ADP));
            std::memcpy(rx, &adr, sizeof(adr));
        }
        return 1;
    }
    auto& slave = net.slaves.at(etohs(header.ADP) - EC_NODEOFFSET - 1);
    if (header.command == EC_CMD_FPWR) {
        if (reg == ECT_REG_ALCTL)
            slave.state = tx[0];
        if (reg == ECT_REG_EEPCTL)
            slave.address = tx[2];
        if (reg == 0x1000)
            slave.Upload(tx);
        if (reg >= ECT_REG_FMMU0 && reg < ECT_REG_SM0) {
            std::memcpy(&slave.mappings.emplace_back(), tx, sizeof(ec_fmmut));
        }
    } else {
        EXPECT_EQ(header.command, EC_CMD_FPRD);
        if (reg == ECT_REG_ALSTAT)
            rx[0] = slave.state;
        if (reg == ECT_REG_EEPDAT) {
            const auto value =
                htoel(slave.eeprom.at(slave.address) |
                      (static_cast<uint32_t>(slave.eeprom.at(slave.address + 1)) << 16));
            std::memcpy(rx, &value, sizeof(value));
        }
        if (reg == ECT_REG_SM1STAT)
            rx[0] = slave.reply[0] ? 8 : 0;
        if (reg == 0x1080) {
            std::memcpy(rx, slave.reply.data(), slave.reply.size());
            slave.reply.fill(0);
        }
    }
    return 1;
}

extern "C" int __wrap_ecx_outframe_red(ecx_portt* port, uint8_t idx) {
    const auto header = Header(port, idx);
    auto& net = Link(port);
    auto* frame = port->rxbuf[idx];
    const unsigned start = etohs(header.ADP) | (static_cast<unsigned>(etohs(header.ADO)) << 16);
    const unsigned length = etohs(header.dlength) & 0x7ff;
    const auto& group = net.ctx.grouplist[0];
    if (group.blockLRW) {
        EXPECT_EQ(header.command, net.lengths.empty() ? EC_CMD_LRD : EC_CMD_LWR);
        EXPECT_EQ(start, net.lengths.empty() ? group.Obytes : 0u);
    } else {
        EXPECT_EQ(header.command, EC_CMD_LRW);
        EXPECT_EQ(start, net.transferred);
    }
    EXPECT_LE(port->txbuflength[idx], EC_MAXECATFRAME - 4);
    net.lengths.push_back(length);
    net.transferred += length;
    std::memcpy(frame, port->txbuf[idx] + ETH_HEADERSIZE, port->txbuflength[idx] - ETH_HEADERSIZE);
    uint8_t wkc = 0;
    for (const auto& slave : net.slaves) {
        uint8_t contribution = 0;
        for (const auto& m : slave.mappings) {
            const unsigned base = etohl(m.LogStart);
            const unsigned end = base + etohs(m.LogLength);
            if (base >= start + length || end <= start)
                continue;
            // 每条 LRW 在同一从站读、写成功分别只计一次，邮箱可能与输入同包。
            contribution |= header.command == EC_CMD_LRW ? m.FMMUtype : 1;
            for (unsigned i = std::max(base, start); i < std::min(end, start + length); ++i) {
                auto& byte = frame[EC_HEADERSIZE + i - start];
                if (m.FMMUtype == 1) {
                    byte = static_cast<uint8_t>(~i);
                } else {
                    EXPECT_EQ(byte, static_cast<uint8_t>(i));
                }
            }
        }
        wkc += contribution;
    }
    frame[EC_HEADERSIZE + length] = wkc;
    if (net.lengths.size() == 1) {
        EXPECT_EQ(frame[EC_HEADERSIZE + length + EC_WKCSIZE], EC_CMD_FRMW);
        frame[port->txbuflength[idx] - ETH_HEADERSIZE - EC_WKCSIZE] = 1;
    }
    return port->txbuflength[idx];
}

extern "C" int __wrap_ecx_waitinframe(ecx_portt* port, uint8_t idx, int) {
    return port->rxbuf[idx][port->txbuflength[idx] - ETH_HEADERSIZE - EC_WKCSIZE];
}

namespace {
TEST(EthercatNativeMapping, DynamicLrwAndSplitSlots) {
    auto check = [](const Slots& slots, const std::vector<unsigned>& segments, int wkc) {
        auto network = std::make_unique<Network>();
        network->slaves.emplace_back(slots);
        network->RoundTrip(segments, wkc, wkc);
    };
    check(Uniform(4), {897}, 3);
    check(Uniform(6), {1345}, 3);
    check(Uniform(10), {1120, 1121}, 3);
    check(Uniform(20), {1466, 1486, 1486, 43}, 7);
    check({0, 1, 20, 0, 3, 15, 19, 0}, {812, 813}, 3);
    check({0, 0, 0, 0, 0, 0, 0, 1}, {29}, 3);
}

TEST(EthercatNativeMapping, SeparateMailboxDatagram) {
    auto network = std::make_unique<Network>();
    network->slaves.emplace_back(Slots{20, 20, 20, 20, 20, 5, 0, 0});
    network->RoundTrip({1466, 1474, 1}, 5, 6);
}

TEST(EthercatNativeMapping, SlaveBlocksLrw) {
    auto network = std::make_unique<Network>();
    network->slaves.emplace_back(Uniform(6)).BlockLrw();
    network->RoundTrip({673, 672}, 3, 3);
}

TEST(EthercatNativeMapping, UsesAllNativeBuffersAndCountsSplitLrdLwrSeparately) {
    ec_groupt group{};
    group.nsegments = EC_MAXBUF;
    EXPECT_NO_THROW(encos::ethercat::ValidateProcessDataGroup(group));
    group.Obytes = group.Ibytes = group.Ioffset = 1;
    group.blockLRW = true;
    EXPECT_THROW(encos::ethercat::ValidateProcessDataGroup(group), std::runtime_error);
    group.blockLRW = false;
    group.nsegments = EC_MAXBUF + 1;
    EXPECT_THROW(encos::ethercat::ValidateProcessDataGroup(group), std::runtime_error);
}

TEST(EthercatNativeMapping, SameRevisionLaterSlaveBlocksLrw) {
    auto network = std::make_unique<Network>();
    network->slaves.emplace_back(Uniform(2));
    network->slaves.emplace_back(Uniform(2)).BlockLrw();
    network->RoundTrip({450, 448}, 6, 6);
    EXPECT_TRUE(network->ctx.grouplist[0].blockLRW);
}

TEST(EthercatNativeMapping, RejectOversizedFirstLrdWithDc) {
    auto network = std::make_unique<Network>();
    network->slaves.emplace_back(Slots{20, 20, 20, 20, 20, 5, 0, 0}).BlockLrw();
    auto& ctx = network->ctx;
    ASSERT_EQ(ecx_config_init(&ctx), 1);
    std::array<uint8_t, 2941> image{};
    ASSERT_EQ(ecx_config_map_group(&ctx, image.data(), 0), image.size());
    auto& group = ctx.grouplist[0];
    ASSERT_TRUE(group.blockLRW);
    ASSERT_EQ(group.IOsegment[group.Isegment] - group.Ioffset, 1470u);
    ASSERT_NO_THROW(encos::ethercat::ValidateProcessDataGroup(group));
    group.hasdc = true;
    EXPECT_THROW(encos::ethercat::ValidateProcessDataGroup(group), std::runtime_error);
}

TEST(EthercatNativeMapping, SameRevisionIndependentSiiAndCoE) {
    // 首站邮箱状态独占另一个 LRW 的读取贡献。SOEM 在首站有输入时不额外计入。
    auto network = std::make_unique<Network>();
    network->slaves.emplace_back(Uniform(10), true);
    network->slaves.emplace_back(Uniform(4));
    network->RoundTrip({1120, 448, 1120, 450}, 6, 7);
    network = std::make_unique<Network>();
    network->slaves.emplace_back(Uniform(6));
    network->slaves.emplace_back(Uniform(8), true);
    network->RoundTrip({672, 896, 672, 898}, 6, 7);
}
}  // namespace
