// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "ethercat_handle.h"

namespace encos::ethercat {

void CheckRepeatedGatewaySii(ecx_contextt& context, uint16 slave) {
    auto& info = context.slavelist[slave];
    for (uint16 earlier = 1; earlier < slave; ++earlier) {
        const auto& previous = context.slavelist[earlier];
        if (info.eep_man != previous.eep_man || info.eep_id != previous.eep_id ||
            info.eep_rev != previous.eep_rev) {
            continue;
        }
        ec_eepromSMt sii{};
        if (ecx_siiSM(&context, slave, &sii) < 4 || !ecx_siiSMnext(&context, slave, &sii, 2) ||
            sii.PhStart != etohs(info.SM[2].StartAddr) ||
            !ecx_siiSMnext(&context, slave, &sii, 3)) {
            throw std::runtime_error("Cannot verify 8CAN SyncManagers in SII");
        }
        info.SM[3].StartAddr = htoes(sii.PhStart);
        // SOEM 同时复用 General 类别中的 Flags，不能漏掉后续站的禁止 LRW 标记。
        const auto general = ecx_siifind(&context, slave, ECT_SII_GENERAL);
        if (general > 0 && (ecx_siigetbyte(&context, slave, general + 0x0d) & 0x02)) {
            info.blockLRW = 1;
        }
        return;
    }
}

void ValidateProcessDataGroup(const ec_groupt& group) {
    // 硬件禁止 LRW 时，共用段的输入和输出会占两个收发缓冲区。
    const bool split = group.blockLRW && group.Obytes && group.Ibytes && group.Ioffset;
    if (group.nsegments + static_cast<int>(split) > EC_MAXBUF) {
        throw std::runtime_error("SOEM process data exceeds datagram capacity");
    }
    // SOEM 2.0 在第一条 LRD 后附加 DC 数据报，但映射时只为第一段预留空间。
    if (group.blockLRW && group.hasdc && group.Ibytes &&
        (group.Isegment >= group.nsegments ||
         group.IOsegment[group.Isegment] - group.Ioffset > EC_MAXLRWDATA - EC_FIRSTDCDATAGRAM)) {
        throw std::runtime_error("SOEM first LRD with distributed clocks exceeds frame capacity");
    }
}

}  // namespace encos::ethercat

namespace {
constexpr uint16 kOutputStart = 0x1100;
constexpr uint16 kInputStart = 0x2b40;
constexpr uint16 kLegacy8InputStart = 0x1b80;
constexpr uint16 kLegacy10InputStart = 0x1e20;

uint32 SdoAbort(ecx_contextt& context, uint16 slave, uint16 index, uint8 sub) {
    ec_errort error{};
    uint32 code = 0;
    while (ecx_poperror(&context, &error)) {
        if (error.Slave == slave && error.Index == index && error.SubIdx == sub &&
            error.Etype == EC_ERR_TYPE_SDO_ERROR) {
            code = static_cast<uint32>(error.AbortCode);
        }
    }
    return code;
}

std::runtime_error SdoFailure(ecx_contextt& context, uint16 slave, uint16 index, uint8 sub) {
    std::ostringstream message;
    message << "EtherCAT slave " << slave - 1 << " PDO SDO 0x" << std::hex << index << ':'
            << static_cast<unsigned>(sub) << " failed or returned invalid length";
    if (const auto code = SdoAbort(context, slave, index, sub)) {
        message << ", abort 0x" << code;
    }
    return std::runtime_error(message.str());
}

}  // namespace

ethercat::PdoSdo EthercatHandle::GatewaySdo(uint16 slave) {
    ethercat::PdoSdo sdo;
    // 单项传输始终在 4 字节内，避免断线后 SOEM 的分段 Complete Access 循环无法退出。
    sdo.read = [this, slave](uint16 index, uint8 sub, uint8 width) {
        uint32 value = 0;
        int bytes = sizeof(value);
        if (io_.sdo_read(&ctx_, slave, index, sub, FALSE, &bytes, &value, EC_TIMEOUTRXM) <= 0 ||
            bytes != width) {
            throw SdoFailure(ctx_, slave, index, sub);
        }
        return etohl(value);
    };
    sdo.write = [this, slave](uint16 index, uint8 sub, uint32 value, uint8 width) {
        const uint32 encoded = htoel(value);
        if (io_.sdo_write(&ctx_, slave, index, sub, FALSE, width, &encoded, EC_TIMEOUTRXM) <= 0) {
            throw SdoFailure(ctx_, slave, index, sub);
        }
    };
    return sdo;
}

bool EthercatHandle::UsesLegacySm(uint16 slave) {
    const auto& info = ctx_.slavelist[slave];
    if (io_.state_check(&ctx_, slave, EC_STATE_PRE_OP, EC_TIMEOUTSTATE) != EC_STATE_PRE_OP ||
        info.state != EC_STATE_PRE_OP || !info.mbx_l || !info.mbx_rl ||
        !(info.mbx_proto & ECT_MBXPROT_COE) || etohs(info.SM[2].StartAddr) != kOutputStart) {
        throw std::runtime_error("8CAN requires PRE-OP, CoE mailboxes and SM2 at 0x1100");
    }
    if (info.SMtype[2] != 3 || info.SMtype[3] != 4) {
        throw std::runtime_error("8CAN requires SM2 for outputs and SM3 for inputs");
    }
    const auto input_start = etohs(info.SM[3].StartAddr);
    if (input_start == kInputStart) {
        return false;
    }
    const auto position = static_cast<std::size_t>(slave - 1);
    if (input_start != kLegacy8InputStart && input_start != kLegacy10InputStart) {
        throw std::runtime_error("Unexpected 8CAN SM3 address at slave " +
                                 std::to_string(position));
    }
    return true;
}

void EthercatHandle::DiscoverGateways(std::vector<SlaveConfig>& configs) {
    ethercat::PdoConfiguration plan(pdo_requests_);
    for (const auto& [idx, bus] : extend_.DeclaredBuses()) {
        if (idx < 0 || idx >= ctx_.slavecount || bus < 0 ||
            bus >= static_cast<int>(ethercat::kPdoChannels)) {
            throw std::invalid_argument("EtherCAT timing targets an unknown slave or channel");
        }
    }
    decltype(identities_) detected;
    std::size_t process_bytes = 0;
    for (uint16 slave = 1; slave <= ctx_.slavecount; ++slave) {
        auto& info = ctx_.slavelist[slave];
        // 保持单项 SDO 读取，避免断线时阻塞在分段 Complete Access 中。
        info.CoEdetails &= ~ECT_COEDET_SDOCA;
        const bool gateway = ethercat::Is8CanGateway(info.eep_man, info.eep_id);
        if (gateway) {
            ethercat::CheckRepeatedGatewaySii(ctx_, slave);
        }
        detected.push_back({info.eep_man, info.eep_id, info.eep_rev, info.eep_ser,
                            gateway ? etohs(info.SM[3].StartAddr) : 0U});
        ethercat::BuildChannelTimingPlan(extend_, slave - 1, ethercat::kPdoChannels);
        if (!gateway) {
            if ((!info.eep_man || !info.eep_id) && etohs(info.SM[2].StartAddr) == kOutputStart &&
                etohs(info.SM[3].StartAddr) == kInputStart) {
                throw std::runtime_error("Missing EtherCAT identity for potential 8CAN gateway");
            }
            for (unsigned sm = 0; sm < EC_MAXSM; ++sm) {
                if (info.SMtype[sm] == 3 || info.SMtype[sm] == 4) {
                    process_bytes += etohs(info.SM[sm].SMlength);
                }
            }
            continue;
        }
        const int position = slave - 1;
        const bool legacy_sm = UsesLegacySm(slave);
        const auto layout = plan.Discover(position, GatewaySdo(slave), !legacy_sm);
        const auto& actual = plan.Original(position);
        // 旧 SM3 地址仅支持对应的固定块，新 SM3 可使用四块或逐通道分配。
        const auto block_slots =
            etohs(info.SM[3].StartAddr) == kLegacy8InputStart ? 8U : ethercat::kPdoDefaultSlots;
        if (actual.uses_blocks && actual.slots.front() != block_slots) {
            throw std::runtime_error("8CAN SM3 address does not match PDO layout at slave " +
                                     std::to_string(position));
        }
        configs[position] = GatewayConfig(layout);
        process_bytes += 2 * layout.total_bytes;
        for (const auto& [idx, bus] : extend_.DeclaredBuses()) {
            if (idx == position && configs[position].Slots(bus) == 0) {
                throw std::invalid_argument("EtherCAT timing targets a disabled 8CAN channel");
            }
        }
    }
    if (process_bytes > EC_MAXBUF * EC_MAXLRWDATA) {
        throw std::runtime_error("EtherCAT process data exceeds SOEM datagram capacity");
    }
    if (identities_.empty()) {
        identities_ = std::move(detected);
        has_gateways_ = std::any_of(configs.begin(), configs.end(), [](const SlaveConfig& config) {
            return config.layout.has_value();
        });
    } else if (identities_ != detected) {
        throw std::runtime_error("EtherCAT topology changed, recreate the adapter");
    }
    plan.Apply();
}

void EthercatHandle::MapProcessData() {
    std::vector<SlaveConfig> configs(ctx_.slavecount);
    const auto capacity = ComputeEthercatIoMapUpperBound(ctx_, logger_);
    if (!capacity) {
        throw std::runtime_error("Invalid SOEM I/O map size");
    }
    DiscoverGateways(configs);
    io_map_.assign(*capacity, 0);
    const int mapped = io_.map_group(&ctx_, io_map_.data(), 0);
    const auto& group = ctx_.grouplist[0];
    if (!IsEthercatMappedSizeValid(mapped, io_map_.size())) {
        throw std::runtime_error("Invalid size returned by SOEM process data mapping");
    }
    for (int slave = 1; slave <= ctx_.slavecount; ++slave) {
        const auto& info = ctx_.slavelist[slave];
        auto& config = configs[slave - 1];
        const auto obytes = static_cast<std::size_t>(info.Obytes);
        const auto ibytes = static_cast<std::size_t>(info.Ibytes);
        const bool whole_bytes = info.Obits == obytes * 8 && info.Ibits == ibytes * 8;
        if (config.layout) {
            if (info.SMtype[2] != 3 || info.SMtype[3] != 4 || !whole_bytes ||
                obytes != config.message_size || ibytes != config.message_size || !info.outputs ||
                !info.inputs || info.Ostartbit || info.Istartbit ||
                etohs(info.SM[2].SMlength) != obytes || etohs(info.SM[3].SMlength) != ibytes) {
                throw std::runtime_error("SOEM mapping does not match 8CAN layout at slave " +
                                         std::to_string(slave - 1));
            }
            ethercat::VerifyPdoAssignments(GatewaySdo(slave), *config.layout);
            logger_->info("8CAN slave {} mapped {} bytes per direction", slave - 1, obytes);
            continue;
        }
        config = ClassifyOutputPdoSize(obytes, ibytes);
        // SOEM 会把不足一字节的映射向上取整。
        if ((config.format == SlaveFormat::ClassicCan2BusV2 ||
             config.format == SlaveFormat::ClassicCan2Bus) &&
            !whole_bytes) {
            config = {};
        }
        if (HasSupportedPdo(config)) {
            ENCOS_LOG_DEBUG(logger_, "Slave {} configured with {} Buses from {} output bytes.",
                            slave, config.bus_count, obytes);
        } else {
            logger_->warn("Slave {} has unsupported PDO sizes: {} output, {} input bytes", slave,
                          obytes, ibytes);
        }
    }
    if (has_gateways_ && (!group.outputsWKC || !group.inputsWKC)) {
        throw std::runtime_error("Missing SOEM input or output WKC for 8CAN");
    }
    expected_wkc_.store(2 * group.outputsWKC + group.inputsWKC);
    confirmed_wkc_ = 0;
    DiscardPreparedOutput();
    tx_fragments_.Configure(configs, UsesCanFdSlots);
    ReplaceSlaveConfigs(std::move(configs));
}
