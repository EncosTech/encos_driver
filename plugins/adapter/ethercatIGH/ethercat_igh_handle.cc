// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "ethercat_igh_handle.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "platform/delay.h"
#include "utils/tracy.h"

namespace {
constexpr std::size_t kClassicCan2BusMotorSlots = 6;
constexpr std::size_t kClassicCan8BusMotorSlots = 24;
constexpr std::size_t kMaxPdoEntriesPerMapping = 255;
constexpr auto kSlaveStateLogPeriod = std::chrono::milliseconds(50);
constexpr std::size_t kClassicCan8BusMappedBytes =
    2 + (kClassicCan8BusMotorSlots * sizeof(EthercatCanSlot));  // without reserved[2]

std::string HexValue(std::uint32_t value, int width) {
    char text[11];
    std::snprintf(text, sizeof(text), "0x%0*x", width, static_cast<unsigned>(value));
    return text;
}

const char* al_state_to_string(unsigned int al_state) {
    switch (al_state) {
        case EC_AL_STATE_INIT:
            return "INIT";
        case EC_AL_STATE_PREOP:
            return "PREOP";
        case EC_AL_STATE_SAFEOP:
            return "SAFEOP";
        case EC_AL_STATE_OP:
            return "OP";
        default:
            return "UNKNOWN";
    }
}

const char* wc_state_to_string(ec_wc_state_t wc_state) {
    switch (wc_state) {
        case EC_WC_ZERO:
            return "ZERO";
        case EC_WC_INCOMPLETE:
            return "INCOMPLETE";
        case EC_WC_COMPLETE:
            return "COMPLETE";
        default:
            return "UNKNOWN";
    }
}

// 仅用于未匹配 8CAN 网关身份的固定格式设备。
std::size_t detect_output_bytes(ec_master_t* master, uint16_t slave_pos, uint8_t sync_count) {
    std::size_t output_bits = 0;
    for (uint8_t sync = 0; sync < sync_count; ++sync) {
        ec_sync_info_t sync_info{};
        if (ecrt_master_get_sync_manager(master, slave_pos, sync, &sync_info) != 0) {
            continue;
        }

        if (sync_info.dir != EC_DIR_OUTPUT || sync_info.n_pdos == 0) {
            continue;
        }

        for (uint16_t pdo_pos = 0; pdo_pos < sync_info.n_pdos; ++pdo_pos) {
            ec_pdo_info_t pdo_info{};
            if (ecrt_master_get_pdo(master, slave_pos, sync, pdo_pos, &pdo_info) != 0) {
                continue;
            }
            for (uint16_t entry_pos = 0; entry_pos < pdo_info.n_entries; ++entry_pos) {
                ec_pdo_entry_info_t entry{};
                if (ecrt_master_get_pdo_entry(master, slave_pos, sync, pdo_pos, entry_pos,
                                              &entry) == 0) {
                    output_bits += entry.bit_length;
                }
            }
        }
    }

    return (output_bits + 7U) / 8U;
}

struct MatchingPdoSyncs {
    uint8_t output;
    uint8_t input;
};

std::optional<MatchingPdoSyncs> FindMatchingPdoSyncs(ec_master_t* master, uint16_t slave,
                                                     uint8_t sync_count,
                                                     std::size_t expected_bytes) {
    std::optional<uint8_t> output;
    std::optional<uint8_t> input;
    for (uint8_t sync = 0; sync < sync_count; ++sync) {
        ec_sync_info_t info{};
        if (ecrt_master_get_sync_manager(master, slave, sync, &info) != 0) {
            return std::nullopt;
        }
        if (info.n_pdos == 0) {
            continue;
        }
        if (info.dir != EC_DIR_OUTPUT && info.dir != EC_DIR_INPUT) {
            return std::nullopt;
        }
        auto& selected = info.dir == EC_DIR_OUTPUT ? output : input;
        if (selected) {
            return std::nullopt;
        }

        std::size_t bits = 0;
        for (uint16_t pdo = 0; pdo < info.n_pdos; ++pdo) {
            ec_pdo_info_t mapping{};
            if (ecrt_master_get_pdo(master, slave, sync, pdo, &mapping) != 0 ||
                mapping.n_entries == 0) {
                return std::nullopt;
            }
            for (uint16_t i = 0; i < mapping.n_entries; ++i) {
                ec_pdo_entry_info_t entry{};
                if (ecrt_master_get_pdo_entry(master, slave, sync, pdo, i, &entry) != 0 ||
                    entry.bit_length == 0) {
                    return std::nullopt;
                }
                bits += entry.bit_length;
            }
        }
        if (bits != 8 * expected_bytes) {
            return std::nullopt;
        }
        selected = sync;
    }
    if (!output || !input) {
        return std::nullopt;
    }
    return MatchingPdoSyncs{*output, *input};
}

// AX58100 的 0x7010/0x6000 PDO 模式是：
// [motor_num, can_ide] + N 组电机字段，每组 11 个 subindex：
// [id(32), frame_flags(8), dlc(8), data0..7(8*8)]。普通 CAN 可以是 6 槽位或 24 槽位。
std::vector<ec_pdo_entry_info_t> make_pdo_entries(uint16_t index, std::size_t motor_slots) {
    const std::size_t entry_count = 2 + (motor_slots * 11);
    std::vector<ec_pdo_entry_info_t> entries(entry_count);
    for (std::size_t i = 0; i < entry_count; ++i) {
        const uint8_t subindex = static_cast<uint8_t>(i + 1);
        const uint8_t bit_length = ((i >= 2) && ((i - 2) % 11 == 0)) ? 32 : 8;
        entries[i] = ec_pdo_entry_info_t{index, subindex, bit_length};
    }
    return entries;
}

std::vector<ec_pdo_entry_info_t> make_can_fd_pdo_entries(uint16_t index,
                                                         std::size_t motors_per_bus) {
    const std::size_t entry_count = motors_per_bus * 11;
    std::vector<ec_pdo_entry_info_t> entries(entry_count);
    for (std::size_t i = 0; i < entry_count; ++i) {
        const uint8_t subindex = static_cast<uint8_t>(i + 1);
        const uint8_t bit_length = (i % 11 == 0) ? 32 : 8;
        entries[i] = ec_pdo_entry_info_t{index, subindex, bit_length};
    }
    return entries;
}

// AX58100 的固定 PDO 以最多 255 个 entry 连续切分，不按 CAN 总线边界切分。
std::vector<std::vector<ec_pdo_entry_info_t>> split_pdo_entries(
    const std::vector<ec_pdo_entry_info_t>& entries) {
    std::vector<std::vector<ec_pdo_entry_info_t>> groups;
    groups.reserve((entries.size() + kMaxPdoEntriesPerMapping - 1) / kMaxPdoEntriesPerMapping);
    for (std::size_t offset = 0; offset < entries.size(); offset += kMaxPdoEntriesPerMapping) {
        const std::size_t count = std::min(kMaxPdoEntriesPerMapping, entries.size() - offset);
        groups.emplace_back(entries.begin() + static_cast<std::ptrdiff_t>(offset),
                            entries.begin() + static_cast<std::ptrdiff_t>(offset + count));
    }
    return groups;
}

std::vector<ec_pdo_info_t> make_pdo_infos(
    uint16_t first_pdo_index, std::vector<std::vector<ec_pdo_entry_info_t>>& entry_groups) {
    std::vector<ec_pdo_info_t> pdo_infos;
    pdo_infos.reserve(entry_groups.size());
    for (std::size_t pdo_pos = 0; pdo_pos < entry_groups.size(); ++pdo_pos) {
        auto& entries = entry_groups[pdo_pos];
        pdo_infos.push_back({static_cast<uint16_t>(first_pdo_index + pdo_pos),
                             static_cast<unsigned int>(entries.size()), entries.data()});
    }
    return pdo_infos;
}

// IgH 会复制扫描时的映射。复用只读块之前先排除分配已变但总长度相同的旧缓存。
void CheckBlockAssignment(ec_master_t* master, std::uint16_t slave, std::uint8_t sync,
                          const std::vector<ethercat::igh::Mapping>& mappings) {
    const auto mismatch = [slave, sync] {
        return std::runtime_error(
            "EthercatIGH cached PDOs differ from active SDO mapping at slave " +
            std::to_string(slave) + " SM" + std::to_string(sync));
    };
    ec_sync_info_t cached{};
    if (ecrt_master_get_sync_manager(master, slave, sync, &cached) != 0 ||
        cached.n_pdos != mappings.size()) {
        throw mismatch();
    }
    for (std::uint16_t i = 0; i < mappings.size(); ++i) {
        ec_pdo_info_t block{};
        if (ecrt_master_get_pdo(master, slave, sync, i, &block) != 0 ||
            block.index != mappings[i].index || block.n_entries != mappings[i].entries.size()) {
            throw mismatch();
        }
        for (std::uint16_t j = 0; j < block.n_entries; ++j) {
            ec_pdo_entry_info_t entry{};
            const auto& expected = mappings[i].entries[j];
            if (ecrt_master_get_pdo_entry(master, slave, sync, i, j, &entry) != 0 ||
                entry.index != expected.index || entry.subindex != expected.subindex ||
                entry.bit_length != expected.bit_length) {
                throw mismatch();
            }
        }
    }
}

}  // namespace

EthercatIGHHandle::EthercatIGHHandle(std::string interface_name, LoggerPtr logger,
                                     AdapterExtend extend)
    : EthercatBaseHandle(std::move(logger)),
      interface_name_(std::move(interface_name)),
      extend_(std::move(extend)) {
    cycle_period_ = encos::ethercat::ExtractCyclePeriod(extend_);
    pdo_requests_ = ethercat::ExtractPdoRequests(extend_);
    if (interface_name_.empty() ||
        !std::all_of(interface_name_.begin(), interface_name_.end(), [](unsigned char character) {
            return std::isdigit(character) != 0;
        })) {
        throw std::invalid_argument("EthercatIGH requires a decimal master ID, got '" +
                                    interface_name_ + "'.");
    }
    try {
        master_index_ = static_cast<unsigned int>(std::stoul(interface_name_));
    } catch (const std::exception&) {
        throw std::invalid_argument("EthercatIGH master ID is out of range: '" + interface_name_ +
                                    "'.");
    }

    running_.store(true);
    try {
        if (!Initialize()) {
            throw std::runtime_error("Failed to Initialize IGH EtherCAT master");
        }
    } catch (...) {
        Stop();
        Release();
        throw;
    }
}

EthercatIGHHandle::~EthercatIGHHandle() {
    Stop();
    Release();
}

bool EthercatIGHHandle::Initialize() {
    const std::filesystem::path master_device =
        std::filesystem::path("/dev") / ("EtherCAT" + std::to_string(master_index_));
    if (!std::filesystem::exists(master_device)) {
        logger_->error(
            "IGH master device '{}' not found. Please start IGH master first (for example: "
            "/etc/init.d/ethercat start).",
            master_device.string());
        return false;
    }

    // 1) 申请 master
    master_ = ecrt_request_master(master_index_);
    if (!master_) {
        logger_->error(
            "ecrt_request_master({}) failed. Please ensure IGH master is running and you have "
            "permissions for '{}'.",
            master_index_, master_device.string());
        return false;
    }

    if (access(master_device.c_str(), R_OK | W_OK) != 0) {
        logger_->warn("Device '{}' exists but current user may not have Read/write permission.",
                      master_device.string());
    }

    // 读取主站实时扫描到的 slave 数量，直接作为本 handle 的从站数量来源。
    // 不再使用环境变量手动覆盖。
    ec_master_info_t master_info{};
    if (ecrt_master(master_, &master_info) != 0) {
        logger_->error("Failed to query IGH master info.");
        return false;
    }
    if (master_info.slave_count == 0) {
        logger_->error("No slaves found on IGH master {}.", master_index_);
        return false;
    }
    if (master_info.slave_count > 0x8000) {
        throw std::runtime_error("EthercatIGH slave count exceeds bus index range");
    }
    if (!slave_vendor_ids_.empty() && master_info.slave_count != slave_vendor_ids_.size()) {
        logger_->error("IGH topology changed during recovery. Refusing to reuse slave indices.");
        return false;
    }
    slave_count_ = static_cast<std::size_t>(master_info.slave_count);
    for (const auto& [position, overrides] : pdo_requests_) {
        if (static_cast<std::size_t>(position) >= slave_count_) {
            throw std::invalid_argument("EthercatIGH 'slots' refers to an absent slave");
        }
    }

    // 逐站识别实际 PDO 分配，检查该主站可支持的配置。
    ethercat::PdoConfiguration plan(pdo_requests_);
    ConfigureSlaveConfigs(plan);

    // 2) 创建 process data domain
    domain_ = ecrt_master_create_domain(master_);
    if (!domain_) {
        logger_->error("ecrt_master_create_domain failed.");
        return false;
    }

    // 3) 建立 slave PDO 配置 + domain entry 注册
    if (!ConfigureDomainEntries(plan)) {
        return false;
    }

    // 3b) 注册逐通道 CAN 位时序 SDO；IGH 在进入 SAFE_OP 时下载
    if (!ApplyCanTimingSdos()) {
        return false;
    }

    if (ecrt_master_set_send_interval(master_, static_cast<std::size_t>(cycle_period_.count()))) {
        logger_->error("ecrt_master_set_send_interval failed.");
        return false;
    }

    // 所有从站的域和时序都通过预检后，才允许在 PRE-OP 修改实际对象字典。
    // 未显式指定的动态网关也可能需要恢复默认映射。
    for (std::uint16_t slave = 0; slave < slave_count_; ++slave) {
        if (!plan.HasChanges(slave)) {
            continue;
        }
        ec_slave_info_t info{};
        if (ecrt_master_get_slave(master_, slave, &info) != 0 ||
            info.al_state != EC_AL_STATE_PREOP) {
            throw std::runtime_error("EthercatIGH gateway left PRE-OP before PDO configuration");
        }
    }
    plan.Apply();

    // 4) 激活 master 并获取 process data 内存基址
    if (ecrt_master_activate(master_)) {
        logger_->error("ecrt_master_activate failed.");
        return false;
    }

    const auto domain_size = ecrt_domain_size(domain_);
    domain_pd_ = ecrt_domain_data(domain_);
    if (!domain_pd_ || domain_size == 0 || domain_size > kEthercatMaxIoMapSize) {
        logger_->error("IGH invalid process data domain ({} bytes).", domain_size);
        return false;
    }
    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        const auto& offsets = slave_offsets_[slave];
        const auto& config = slave_configs_[slave];
        const auto bytes = config.message_size;
        if (UsesMappedRegion(config) &&
            (domain_size < bytes || offsets.mapped_input > domain_size - bytes ||
             offsets.mapped_output > domain_size - bytes)) {
            logger_->error("IGH slave {} has a {}-byte PDO outside the process data domain.", slave,
                           bytes);
            return false;
        }
    }

    outputs_cleared_ = false;
    master_state_ = {};
    domain_state_ = {};
    if (has_gateway_ && !WaitForGateway()) {
        return false;
    }
    ResetTraffic();
    in_operational_.store(running_.load());
    return true;
}

void EthercatIGHHandle::RegisterGatewaySync(std::uint16_t slave, ec_direction_t direction,
                                            bool changing_layout) {
    auto* sc = slave_config_handles_[slave];
    const auto& config = slave_configs_[slave];
    const auto& layout = *config.layout;
    const auto mappings = ethercat::igh::BuildMappings(layout, direction);
    const bool output = direction == EC_DIR_OUTPUT;
    const std::uint8_t sync = output ? 2 : 3;
    const auto watchdog = output ? EC_WD_ENABLE : EC_WD_DISABLE;
    if (ecrt_slave_config_sync_manager(sc, sync, direction, watchdog) != 0) {
        throw std::runtime_error("EthercatIGH failed to configure gateway SyncManager");
    }
    // 原有块可能为只读。主动恢复四块布局时仍需替换 IgH 中的旧通道映射。
    if (layout.uses_blocks && !changing_layout) {
        CheckBlockAssignment(master_, slave, sync, mappings);
    } else {
        if (ecrt_slave_config_pdo_assign_clear(sc, sync) != 0) {
            throw std::runtime_error("EthercatIGH failed to clear gateway PDO assignment");
        }
        for (const auto& mapping : mappings) {
            if (ecrt_slave_config_pdo_assign_add(sc, sync, mapping.index) != 0 ||
                ecrt_slave_config_pdo_mapping_clear(sc, mapping.index) != 0) {
                throw std::runtime_error("EthercatIGH failed to assign gateway PDO");
            }
            for (const auto& entry : mapping.entries) {
                if (ecrt_slave_config_pdo_mapping_add(sc, mapping.index, entry.index,
                                                      entry.subindex, entry.bit_length) != 0) {
                    throw std::runtime_error("EthercatIGH failed to register gateway PDO entry");
                }
            }
        }
    }
    for (const auto& expected : ethercat::igh::ExpectedAssignments(mappings, direction)) {
        auto* request = ecrt_slave_config_create_sdo_request(sc, expected.index, expected.subindex,
                                                             expected.size);
        if (!request) {
            throw std::runtime_error("EthercatIGH failed to allocate gateway SDO readback");
        }
        gateway_checks_.push_back({request, slave, expected});
    }
    // 最后一项固定为 8 位数据，注册首尾两个位置即可在激活前核对整段跨度。
    const int offset = ecrt_slave_config_reg_pdo_entry_pos(sc, sync, 0, 0, domain_, nullptr);
    const int last = ecrt_slave_config_reg_pdo_entry_pos(
        sc, sync, static_cast<unsigned>(mappings.size() - 1),
        static_cast<unsigned>(mappings.back().entries.size() - 1), domain_, nullptr);
    if (offset < 0 || last < offset ||
        static_cast<std::size_t>(last - offset) + 1 != layout.total_bytes) {
        throw std::runtime_error("EthercatIGH gateway FMMU length differs from SDO layout");
    }
    auto& offsets = slave_offsets_[slave];
    auto& position = output ? offsets.mapped_output : offsets.mapped_input;
    position = static_cast<unsigned int>(offset);
}

bool EthercatIGHHandle::ConfigureDomainEntries(const ethercat::PdoConfiguration& plan) {
    gateway_checks_.clear();
    slave_config_handles_.assign(slave_count_, nullptr);
    slave_states_.assign(slave_count_, {});
    slave_reached_operational_.assign(slave_count_, false);

    std::vector<ec_pdo_entry_reg_t> regs;
    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        if (slave >= slave_configs_.size()) {
            logger_->error("Missing slave config for slave {}.", slave);
            return false;
        }

        const auto& config = slave_configs_[slave];
        if (!HasSupportedPdo(config)) {
            continue;
        }

        const auto vendor_id =
            slave < slave_vendor_ids_.size() ? slave_vendor_ids_[slave] : kSlaveVendorId;
        const auto product_code =
            slave < slave_product_codes_.size() ? slave_product_codes_[slave] : kSlaveProductCode;

        // 对每个期望 slave 建立配置（alias=0，position=slave）。
        auto* sc = ecrt_master_slave_config(master_, 0, static_cast<uint16_t>(slave), vendor_id,
                                            product_code);
        if (!sc) {
            logger_->error("ecrt_master_slave_config failed at slave {}.", slave);
            return false;
        }
        slave_config_handles_[slave] = sc;

        if (config.layout) {
            const auto position = static_cast<std::uint16_t>(slave);
            const bool changing_layout = plan.HasChanges(position);
            RegisterGatewaySync(position, EC_DIR_OUTPUT, changing_layout);
            RegisterGatewaySync(position, EC_DIR_INPUT, changing_layout);
            continue;
        }

        if (UsesMappedRegion(config)) {
            auto& off = slave_offsets_[slave];
            // 从站的默认 PDO 映射已规定数据区布局，按同步管理器位置注册完整数据区。
            const int output = ecrt_slave_config_reg_pdo_entry_pos(sc, off.mapped_output_sync, 0, 0,
                                                                   domain_, nullptr);
            const int input = ecrt_slave_config_reg_pdo_entry_pos(sc, off.mapped_input_sync, 0, 0,
                                                                  domain_, nullptr);
            if (output < 0 || input < 0) {
                logger_->error("IGH slave {} failed to register {}-byte PDOs.", slave,
                               config.message_size);
                return false;
            }
            off.mapped_output = static_cast<unsigned int>(output);
            off.mapped_input = static_cast<unsigned int>(input);
            continue;
        }

        const bool is_can_fd = UsesCanFdSlots(config.format) || config.format == SlaveFormat::Glove;
        const bool is_can_fd3_bus = config.format == SlaveFormat::CanFd3Bus;
        const bool is_classic_can2_bus = config.format == SlaveFormat::ClassicCan2Bus;
        const bool is_classic_can8_bus = config.format == SlaveFormat::ClassicCan8Bus;
        const std::size_t can_fd_bus_count = is_can_fd ? config.bus_count : 0;
        const std::size_t motor_slots =
            is_can_fd
                ? (can_fd_bus_count * config.motors_per_bus)
                : (is_classic_can8_bus ? kClassicCan8BusMotorSlots : kClassicCan2BusMotorSlots);

        // 输出/输入 PDO 条目与参考工程保持一致：0x7010 / 0x6000。
        // 旧格式按当前 slave 的格式动态选择 6 槽位或 24 槽位。
        auto pdo_entries_out =
            is_can_fd ? std::vector<ec_pdo_entry_info_t>{} : make_pdo_entries(0x7010, motor_slots);
        auto pdo_entries_in =
            is_can_fd ? std::vector<ec_pdo_entry_info_t>{} : make_pdo_entries(0x6000, motor_slots);
        std::vector<std::vector<ec_pdo_entry_info_t>> mapped_pdo_entries_out;
        std::vector<std::vector<ec_pdo_entry_info_t>> mapped_pdo_entries_in;
        std::vector<ec_pdo_info_t> mapped_pdos_out;
        std::vector<ec_pdo_info_t> mapped_pdos_in;
        if (is_can_fd) {
            std::vector<ec_pdo_entry_info_t> all_pdo_entries_out;
            std::vector<ec_pdo_entry_info_t> all_pdo_entries_in;
            const std::size_t total_entry_count = can_fd_bus_count * config.motors_per_bus * 11;
            all_pdo_entries_out.reserve(total_entry_count);
            all_pdo_entries_in.reserve(total_entry_count);
            for (std::size_t bus = 0; bus < can_fd_bus_count; ++bus) {
                const auto out_index =
                    static_cast<uint16_t>((is_can_fd3_bus ? 0x7000 : 0x7010) + bus);
                const auto in_index = static_cast<uint16_t>(0x6000 + bus);
                auto out_entries = make_can_fd_pdo_entries(out_index, config.motors_per_bus);
                auto in_entries = make_can_fd_pdo_entries(in_index, config.motors_per_bus);
                all_pdo_entries_out.insert(all_pdo_entries_out.end(), out_entries.begin(),
                                           out_entries.end());
                all_pdo_entries_in.insert(all_pdo_entries_in.end(), in_entries.begin(),
                                          in_entries.end());
            }
            mapped_pdo_entries_out = split_pdo_entries(all_pdo_entries_out);
            mapped_pdo_entries_in = split_pdo_entries(all_pdo_entries_in);
            mapped_pdos_out = make_pdo_infos(0x1600, mapped_pdo_entries_out);
            mapped_pdos_in = make_pdo_infos(0x1a00, mapped_pdo_entries_in);
        } else {
            mapped_pdo_entries_out = split_pdo_entries(pdo_entries_out);
            mapped_pdo_entries_in = split_pdo_entries(pdo_entries_in);
            mapped_pdos_out =
                make_pdo_infos(is_classic_can2_bus ? 0x1600 : 0x1601, mapped_pdo_entries_out);
            mapped_pdos_in = make_pdo_infos(0x1a00, mapped_pdo_entries_in);
        }
        ec_pdo_entry_info_t pdo_entries_in_meta[] = {
            {0x6020, 0x01, 1}, {0x6020, 0x02, 1},  {0x6020, 0x03, 2},
            {0x6020, 0x05, 2}, {0x0000, 0x00, 8},  {0x1802, 0x07, 1},
            {0x1802, 0x09, 1}, {0x6020, 0x0b, 16}, {0x6020, 0x0c, 16},
        };

        if (!is_can_fd && !is_classic_can2_bus) {
            mapped_pdos_in.push_back({0x1a02,
                                      static_cast<unsigned int>(sizeof(pdo_entries_in_meta) /
                                                                sizeof(pdo_entries_in_meta[0])),
                                      pdo_entries_in_meta});
        }

        ec_sync_info_t slave_syncs[] = {
            {0, EC_DIR_OUTPUT, 0, nullptr, EC_WD_DISABLE},
            {1, EC_DIR_INPUT, 0, nullptr, EC_WD_DISABLE},
            {2, EC_DIR_OUTPUT, static_cast<unsigned int>(mapped_pdos_out.size()),
             mapped_pdos_out.data(), EC_WD_ENABLE},
            {3, EC_DIR_INPUT, static_cast<unsigned int>(mapped_pdos_in.size()),
             mapped_pdos_in.data(), EC_WD_DISABLE},
            {0xff, EC_DIR_INVALID, 0, nullptr, EC_WD_DEFAULT},
        };

        if (ecrt_slave_config_pdos(sc, EC_END, slave_syncs)) {
            logger_->error("ecrt_slave_config_pdos failed at slave {}.", slave);
            return false;
        }

        auto& off = slave_offsets_[slave];
        off.out_motor.resize(motor_slots);
        off.in_motor.resize(motor_slots);

        if (is_can_fd) {
            for (std::size_t bus = 0; bus < can_fd_bus_count; ++bus) {
                const auto out_index =
                    static_cast<uint16_t>((is_can_fd3_bus ? 0x7000 : 0x7010) + bus);
                const auto in_index = static_cast<uint16_t>(0x6000 + bus);
                for (std::size_t motor = 0; motor < config.motors_per_bus; ++motor) {
                    const auto slot = (bus * config.motors_per_bus) + motor;
                    const uint8_t base = static_cast<uint8_t>(1 + (motor * 11));

                    auto& out = off.out_motor[slot];
                    regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code,
                                    out_index, base, &out.id, nullptr});
                    regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code,
                                    out_index, static_cast<uint8_t>(base + 1), &out.frame_flags,
                                    nullptr});
                    regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code,
                                    out_index, static_cast<uint8_t>(base + 2), &out.dlc, nullptr});
                    for (std::size_t j = 0; j < out.data.size(); ++j) {
                        regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code,
                                        out_index, static_cast<uint8_t>(base + 3 + j), &out.data[j],
                                        nullptr});
                    }

                    auto& in = off.in_motor[slot];
                    regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code,
                                    in_index, base, &in.id, nullptr});
                    regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code,
                                    in_index, static_cast<uint8_t>(base + 1), &in.frame_flags,
                                    nullptr});
                    regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code,
                                    in_index, static_cast<uint8_t>(base + 2), &in.dlc, nullptr});
                    for (std::size_t j = 0; j < in.data.size(); ++j) {
                        regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code,
                                        in_index, static_cast<uint8_t>(base + 3 + j), &in.data[j],
                                        nullptr});
                    }
                }
            }
            continue;
        }

        // 注册 OUT 头字段：motor_num / can_ide
        regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x7010, 1,
                        &off.out_motor_num, nullptr});
        regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x7010, 2,
                        &off.out_can_ide, nullptr});

        for (std::size_t motor = 0; motor < motor_slots; ++motor) {
            // 每个电机槽位占 11 个 subindex，base=3+11*m
            const uint8_t base = static_cast<uint8_t>(3 + (motor * 11));
            auto& mo = off.out_motor[motor];
            regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x7010, base,
                            &mo.id, nullptr});
            regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x7010,
                            static_cast<uint8_t>(base + 1), &mo.frame_flags, nullptr});
            regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x7010,
                            static_cast<uint8_t>(base + 2), &mo.dlc, nullptr});
            for (std::size_t j = 0; j < mo.data.size(); ++j) {
                regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x7010,
                                static_cast<uint8_t>(base + 3 + j), &mo.data[j], nullptr});
            }
        }

        // 注册 IN 头字段：motor_num / can_ide
        regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x6000, 1,
                        &off.in_motor_num, nullptr});
        regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x6000, 2,
                        &off.in_can_ide, nullptr});

        for (std::size_t motor = 0; motor < motor_slots; ++motor) {
            const uint8_t base = static_cast<uint8_t>(3 + (motor * 11));
            auto& mo = off.in_motor[motor];
            regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x6000, base,
                            &mo.id, nullptr});
            regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x6000,
                            static_cast<uint8_t>(base + 1), &mo.frame_flags, nullptr});
            regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x6000,
                            static_cast<uint8_t>(base + 2), &mo.dlc, nullptr});
            for (std::size_t j = 0; j < mo.data.size(); ++j) {
                regs.push_back({0, static_cast<uint16_t>(slave), vendor_id, product_code, 0x6000,
                                static_cast<uint8_t>(base + 3 + j), &mo.data[j], nullptr});
            }
        }
    }

    regs.push_back(ec_pdo_entry_reg_t{});
    // 一次性把所有条目注册进 domain，后续循环只按 offset 读写内存。
    if (ecrt_domain_reg_pdo_entry_list(domain_, regs.data())) {
        logger_->error("ecrt_domain_reg_pdo_entry_list failed.");
        return false;
    }

    return true;
}

ethercat::PdoSdo EthercatIGHHandle::GatewaySdo(std::uint16_t slave) {
    ethercat::PdoSdo sdo;
    sdo.read = [this, slave](std::uint16_t index, std::uint8_t subindex, std::uint8_t size) {
        std::uint8_t data[4]{};
        std::size_t actual = 0;
        std::uint32_t abort_code = 0;
        const int result = ecrt_master_sdo_upload(master_, slave, index, subindex, data,
                                                  sizeof(data), &actual, &abort_code);
        if (result != 0 || abort_code != 0 || actual != size) {
            logger_->error(
                "IGH slave {} PDO upload {}:{} failed (size {} expected {}, "
                "result {}, abort {}).",
                slave, HexValue(index, 4), static_cast<unsigned>(subindex), actual,
                static_cast<unsigned>(size), result, HexValue(abort_code, 8));
            throw std::runtime_error("EthercatIGH invalid PDO SDO response");
        }
        return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8U) |
               (static_cast<std::uint32_t>(data[2]) << 16U) |
               (static_cast<std::uint32_t>(data[3]) << 24U);
    };
    sdo.write = [this, slave](std::uint16_t index, std::uint8_t subindex, std::uint32_t value,
                              std::uint8_t size) {
        if (!DownloadSdo(slave, index, subindex, value, size)) {
            throw std::runtime_error("EthercatIGH PDO download failed");
        }
    };
    return sdo;
}

EthercatIGHHandle::SlaveConfig EthercatIGHHandle::ReadGatewayConfig(
    std::uint16_t slave, ec_slave_info_t info, ethercat::PdoConfiguration& plan) {
    ec_sync_info_t output{};
    ec_sync_info_t input{};
    if (info.sync_count < 4 || ecrt_master_get_sync_manager(master_, slave, 2, &output) != 0 ||
        ecrt_master_get_sync_manager(master_, slave, 3, &input) != 0 ||
        output.dir != EC_DIR_OUTPUT || input.dir != EC_DIR_INPUT) {
        throw std::runtime_error(
            "EthercatIGH 8CAN requires SM2/SM3. Check SII truncation "
            "(gateway uses 9244 words, set EC_MAX_SII_SIZE >= 16384).");
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (info.al_state != EC_AL_STATE_PREOP) {
        if (!running_.load() || std::chrono::steady_clock::now() >= deadline ||
            ecrt_master_get_slave(master_, slave, &info) != 0) {
            throw std::runtime_error("EthercatIGH gateway did not reach PRE-OP");
        }
        platform::SleepFor(std::chrono::milliseconds(5));
    }

    const auto layout = plan.Discover(slave, GatewaySdo(slave));
    ethercat::igh::CheckFmmuSize(layout);
    logger_->info("IGH slave {} 8CAN domain requires {} bytes per direction.", slave,
                  layout.total_bytes);
    return GatewayConfig(layout);
}

void EthercatIGHHandle::ConfigureSlaveConfigs(ethercat::PdoConfiguration& plan) {
    std::vector<SlaveConfig> configs(slave_count_);
    slave_offsets_.assign(slave_count_, {});
    const bool reconnecting = !slave_vendor_ids_.empty();
    std::vector<ec_slave_info_t> identities(slave_count_);
    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        auto& info = identities[slave];
        if (ecrt_master_get_slave(master_, static_cast<uint16_t>(slave), &info) != 0) {
            throw std::runtime_error("EthercatIGH failed to read slave identity");
        }
        if (reconnecting && (slave_vendor_ids_[slave] != info.vendor_id ||
                             slave_product_codes_[slave] != info.product_code)) {
            throw std::runtime_error("EthercatIGH slave identity changed during recovery");
        }
        if (pdo_requests_.count(static_cast<int>(slave)) != 0 &&
            !ethercat::Is8CanGateway(info.vendor_id, info.product_code)) {
            throw std::invalid_argument("EthercatIGH 'slots' requires an 8CAN gateway");
        }
    }
    slave_vendor_ids_.resize(slave_count_);
    slave_product_codes_.resize(slave_count_);
    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        auto& cfg = configs[slave];
        const auto& slave_info = identities[slave];
        slave_vendor_ids_[slave] = slave_info.vendor_id;
        slave_product_codes_[slave] = slave_info.product_code;
        if (ethercat::Is8CanGateway(slave_info.vendor_id, slave_info.product_code)) {
            cfg = ReadGatewayConfig(static_cast<std::uint16_t>(slave), slave_info, plan);
            continue;
        }

        const auto output_bytes =
            detect_output_bytes(master_, static_cast<uint16_t>(slave), slave_info.sync_count);
        const auto layout_bytes = output_bytes == kClassicCan8BusMappedBytes
                                      ? sizeof(EthercatClassicCanMsg8)
                                      : output_bytes;
        std::size_t input_bytes = 0;
        if (layout_bytes == sizeof(EthercatClassicCanMsg2V2) ||
            layout_bytes == sizeof(EthercatClassicCanMsg2) ||
            layout_bytes == sizeof(EthercatCanFdMsg3x10)) {
            const auto syncs = FindMatchingPdoSyncs(master_, static_cast<uint16_t>(slave),
                                                    slave_info.sync_count, layout_bytes);
            if (syncs) {
                input_bytes = layout_bytes;
                slave_offsets_[slave].mapped_output_sync = syncs->output;
                slave_offsets_[slave].mapped_input_sync = syncs->input;
            }
        }
        cfg = ClassifyOutputPdoSize(layout_bytes, input_bytes);
        if (HasSupportedPdo(cfg)) {
            logger_->info("IGH slave {} configured with {} Buses from {} output bytes.", slave,
                          cfg.bus_count, output_bytes);
        } else {
            logger_->warn(
                "IGH slave {} has unsupported output PDO bytes {}; no Bus will be "
                "configured.",
                slave, output_bytes);
        }
    }
    has_gateway_ = std::any_of(identities.begin(), identities.end(), [](const auto& info) {
        return ethercat::Is8CanGateway(info.vendor_id, info.product_code);
    });
    ReplaceSlaveConfigs(std::move(configs));
}

bool EthercatIGHHandle::ApplyCanTimingSdos() {
    for (const auto& bus : extend_.DeclaredBuses()) {
        if (bus.first < 0 || static_cast<std::size_t>(bus.first) >= slave_count_) {
            logger_->error("EthercatIGH adapter has no slave '{}' ({} present)", bus.first,
                           slave_count_);
            return false;
        }
        if (!HasBus(bus.first, bus.second)) {
            logger_->error("EthercatIGH slave {} has no CAN channel '{}'", bus.first, bus.second);
            return false;
        }
    }
    std::vector<encos::ethercat::ChannelTimingPlan> plans;
    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        const auto count = slave < slave_configs_.size() ? slave_configs_[slave].bus_count : 0;
        plans.push_back(
            encos::ethercat::BuildChannelTimingPlan(extend_, static_cast<int>(slave), count));
    }
    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        const auto& plan = plans[slave];
        const bool any = std::any_of(plan.begin(), plan.end(), [](const auto& entry) {
            return entry.has_value();
        });
        if (!any) {
            continue;
        }
        if (slave >= slave_config_handles_.size() || slave_config_handles_[slave] == nullptr) {
            logger_->error("Slave {} has no IGH slave config; cannot configure CAN timing.", slave);
            return false;
        }
        ec_slave_config_t* sc = slave_config_handles_[slave];
        for (unsigned channel = 0; channel < plan.size(); ++channel) {
            if (!plan[channel].has_value() || slave_configs_[slave].Slots(channel) == 0) {
                continue;
            }
            const auto& timing = *plan[channel];
            const std::uint16_t index =
                static_cast<std::uint16_t>(encos::ethercat::kCanTimingSdoBase + channel);
            const std::uint32_t nominal_sp =
                encos::ethercat::ToPerMille(timing.nominal_sample_point);
            const std::uint32_t data_sp = encos::ethercat::ToPerMille(timing.data_sample_point);
            if (ecrt_slave_config_sdo32(sc, index, encos::ethercat::kCanTimingSubNominalBps,
                                        timing.nominal_bps) != 0 ||
                ecrt_slave_config_sdo32(sc, index, encos::ethercat::kCanTimingSubDataBps,
                                        timing.data_bps) != 0 ||
                ecrt_slave_config_sdo32(sc, index, encos::ethercat::kCanTimingSubNominalSamplePoint,
                                        nominal_sp) != 0 ||
                ecrt_slave_config_sdo32(sc, index, encos::ethercat::kCanTimingSubDataSamplePoint,
                                        data_sp) != 0 ||
                ecrt_slave_config_sdo8(sc, index, encos::ethercat::kCanTimingSubApply, 1) != 0) {
                logger_->error("Failed to register CAN timing SDOs for slave {} CAN{}.", slave,
                               channel);
                return false;
            }
            logger_->info("Slave {} CAN{} timing SDOs registered: {}/{} bps, {}/{} per-mille",
                          slave, channel, timing.nominal_bps, timing.data_bps, nominal_sp, data_sp);
        }
    }
    return true;
}

bool EthercatIGHHandle::DownloadSdo(std::size_t slave, std::uint16_t index, std::uint8_t subindex,
                                    std::uint32_t value, std::size_t size) {
    const std::uint8_t data[4] = {static_cast<std::uint8_t>(value & 0xffU),
                                  static_cast<std::uint8_t>((value >> 8U) & 0xffU),
                                  static_cast<std::uint8_t>((value >> 16U) & 0xffU),
                                  static_cast<std::uint8_t>((value >> 24U) & 0xffU)};
    std::uint32_t abort_code = 0;
    const int result = ecrt_master_sdo_download(master_, static_cast<std::uint16_t>(slave), index,
                                                subindex, data, size, &abort_code);
    if (result == 0 && abort_code == 0) {
        return true;
    }
    logger_->error(
        "IGH SDO download rejected: slave {} index {} subindex {} "
        "(result={}, abort={})",
        slave, HexValue(index, 4), static_cast<unsigned>(subindex), result,
        HexValue(abort_code, 8));
    return false;
}

bool EthercatIGHHandle::UploadSdoU32(std::size_t slave, std::uint16_t index, std::uint8_t subindex,
                                     std::uint32_t* out) {
    std::uint8_t data[4] = {};
    std::size_t result_size = 0;
    std::uint32_t abort_code = 0;
    const int result =
        ecrt_master_sdo_upload(master_, static_cast<std::uint16_t>(slave), index, subindex, data,
                               sizeof(data), &result_size, &abort_code);
    if (result != 0 || abort_code != 0 || result_size != sizeof(data)) {
        return false;
    }
    *out = static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8U) |
           (static_cast<std::uint32_t>(data[2]) << 16U) |
           (static_cast<std::uint32_t>(data[3]) << 24U);
    return true;
}

bool EthercatIGHHandle::DownloadBusTiming(std::size_t slave, unsigned channel,
                                          const nlohmann::json& override_json) {
    // 纯字段校验：未知字段、类型或取值非法在这里就抛，不产生任何邮箱流量。
    {
        encos::ethercat::CanTiming probe;
        encos::ethercat::ApplyGatewayCanTiming(override_json, &probe);
    }

    const std::uint16_t index =
        static_cast<std::uint16_t>(encos::ethercat::kCanTimingSdoBase + channel);
    encos::ethercat::CanTiming timing;
    std::uint32_t per_mille = 0;
    if (!UploadSdoU32(slave, index, encos::ethercat::kCanTimingSubNominalBps,
                      &timing.nominal_bps) ||
        !UploadSdoU32(slave, index, encos::ethercat::kCanTimingSubDataBps, &timing.data_bps) ||
        !UploadSdoU32(slave, index, encos::ethercat::kCanTimingSubNominalSamplePoint, &per_mille)) {
        logger_->error("Slave {} CAN{}: reading the staged timing back failed", slave, channel);
        return false;
    }
    timing.nominal_sample_point = static_cast<double>(per_mille) / 1000.0;
    if (!UploadSdoU32(slave, index, encos::ethercat::kCanTimingSubDataSamplePoint, &per_mille)) {
        logger_->error("Slave {} CAN{}: reading the staged timing back failed", slave, channel);
        return false;
    }
    timing.data_sample_point = static_cast<double>(per_mille) / 1000.0;
    encos::ethercat::ApplyGatewayCanTiming(override_json, &timing);

    const std::uint32_t nominal_sp = encos::ethercat::ToPerMille(timing.nominal_sample_point);
    const std::uint32_t data_sp = encos::ethercat::ToPerMille(timing.data_sample_point);
    if (!DownloadSdo(slave, index, encos::ethercat::kCanTimingSubNominalBps, timing.nominal_bps,
                     4) ||
        !DownloadSdo(slave, index, encos::ethercat::kCanTimingSubDataBps, timing.data_bps, 4) ||
        !DownloadSdo(slave, index, encos::ethercat::kCanTimingSubNominalSamplePoint, nominal_sp,
                     4) ||
        !DownloadSdo(slave, index, encos::ethercat::kCanTimingSubDataSamplePoint, data_sp, 4) ||
        !DownloadSdo(slave, index, encos::ethercat::kCanTimingSubApply, 1, 1)) {
        std::uint32_t status = 0;
        if (UploadSdoU32(slave, index, encos::ethercat::kCanTimingSubStatus, &status)) {
            logger_->error("Slave {} CAN{} timing was not applied (status {})", slave, channel,
                           status);
        }
        return false;
    }
    logger_->info("Slave {} CAN{} timing updated: {}/{} bps, {}/{} per-mille", slave, channel,
                  timing.nominal_bps, timing.data_bps, nominal_sp, data_sp);
    return true;
}

bool EthercatIGHHandle::ApplyCanTimingUpdates(const AdapterExtend& extend) {
    std::unique_lock<std::mutex> lock(release_mutex_, std::try_to_lock);
    if (!lock || !Ok()) {
        return false;
    }
    for (const auto& bus : extend.DeclaredBuses()) {
        if (bus.first < 0 || static_cast<std::size_t>(bus.first) >= slave_count_) {
            logger_->error("EthercatIGH adapter has no slave '{}' ({} present)", bus.first,
                           slave_count_);
            return false;
        }
        if (!HasBus(bus.first, bus.second)) {
            logger_->error("EthercatIGH slave {} has no CAN channel '{}'", bus.first, bus.second);
            return false;
        }
    }
    for (const auto& bus : extend.DeclaredBuses()) {
        const auto* override_json = extend.BusOverride(bus.first, bus.second);
        if (override_json == nullptr) {
            continue;
        }
        if (!DownloadBusTiming(static_cast<std::size_t>(bus.first),
                               static_cast<unsigned>(bus.second), *override_json)) {
            return false;
        }
    }
    return true;
}

void EthercatIGHHandle::CheckMasterState() {
    // 仅在状态变化时打日志，避免高频循环刷屏。
    ec_master_state_t state{};
    if (ecrt_master_state(master_, &state) != 0) {
        master_state_ = {};
        return;
    }
    if (state.slaves_responding != master_state_.slaves_responding) {
        logger_->info("IGH slaves responding changed: {} -> {}", master_state_.slaves_responding,
                      state.slaves_responding);
    }
    if (state.al_states != master_state_.al_states) {
        logger_->info("IGH AL state changed: {} -> {}", HexValue(master_state_.al_states, 2),
                      HexValue(state.al_states, 2));
    }
    if (state.link_up != master_state_.link_up) {
        logger_->info("IGH link state changed: {} -> {}",
                      static_cast<unsigned int>(master_state_.link_up),
                      static_cast<unsigned int>(state.link_up));
    }
    master_state_ = state;
}

void EthercatIGHHandle::CheckDomainState() {
    // WC 变化通常可用于定位链路抖动或 PDO 映射问题。
    ec_domain_state_t state{};
    if (ecrt_domain_state(domain_, &state) != 0) {
        domain_state_ = {};
        return;
    }
    if (state.working_counter != domain_state_.working_counter) {
        ENCOS_LOG_DEBUG(logger_, "IGH domain WC changed: {} -> {}", domain_state_.working_counter,
                        state.working_counter);
    }
    if (state.wc_state != domain_state_.wc_state) {
        if (state.wc_state == EC_WC_COMPLETE) {
            logger_->info("IGH domain WKC recovered: {} ({})", state.working_counter,
                          wc_state_to_string(state.wc_state));
        } else {
            logger_->error("Dropped packet (Bad WKC: {}, state: {})", state.working_counter,
                           wc_state_to_string(state.wc_state));
        }
    }
    domain_state_ = state;
}

void EthercatIGHHandle::CheckSlaveStates() {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_slave_state_check_ < kSlaveStateLogPeriod) {
        return;
    }
    last_slave_state_check_ = now;

    for (std::size_t slave = 0; slave < slave_config_handles_.size(); ++slave) {
        const auto* sc = slave_config_handles_[slave];
        if (!sc) {
            continue;
        }

        ec_slave_config_state_t state{};
        if (ecrt_slave_config_state(sc, &state) != 0) {
            logger_->warn("Failed to query IGH slave {} state.", slave);
            continue;
        }

        const auto& previous = slave_states_[slave];
        if (state.online == previous.online && state.operational == previous.operational &&
            state.al_state == previous.al_state) {
            continue;
        }

        const unsigned int online = state.online;
        const unsigned int operational = state.operational;
        const unsigned int al_state = state.al_state;
        if (!state.online) {
            logger_->error("IGH slave {} lost.", slave);
        } else if (!state.operational) {
            if (slave_reached_operational_[slave]) {
                logger_->error("IGH slave {} State={} ({}) Online={} Operational={}", slave,
                               HexValue(al_state, 2), al_state_to_string(al_state), online,
                               operational);
            } else {
                logger_->info(
                    "IGH slave {} initializing: State={} ({}) Online={} "
                    "Operational={}",
                    slave, HexValue(al_state, 2), al_state_to_string(al_state), online,
                    operational);
            }
        } else {
            logger_->info("IGH slave {} reached OPERATIONAL.", slave);
            slave_reached_operational_[slave] = true;
        }
        slave_states_[slave] = state;
    }
}

bool EthercatIGHHandle::GatewaysOperational() const {
    if (!master_state_.link_up || master_state_.slaves_responding != slave_count_) {
        return false;
    }
    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        if (!ethercat::Is8CanGateway(slave_vendor_ids_[slave], slave_product_codes_[slave])) {
            continue;
        }
        ec_slave_config_state_t state{};
        if (ecrt_slave_config_state(slave_config_handles_[slave], &state) != 0 || !state.online ||
            !state.operational || state.al_state != EC_AL_STATE_OP) {
            return false;
        }
    }
    return true;
}

bool EthercatIGHHandle::WaitForGateway() {
    // IgH 会在 PRE-OP 逐条重放映射。根据主站周期为每个从站预留足够的邮箱往返时间。
    auto wake = std::chrono::steady_clock::now();
    const auto deadline =
        wake + std::chrono::seconds(10) + cycle_period_ * (20000 * static_cast<int>(slave_count_));
    ClearOutputs();
    bool checking = false;
    std::size_t checked = 0;
    while (running_.load() && std::chrono::steady_clock::now() < deadline) {
        if (ecrt_master_receive(master_) != 0 || ecrt_domain_process(domain_) != 0) {
            return false;
        }
        CheckMasterState();
        CheckDomainState();
        CheckSlaveStates();
        const bool operational = GatewaysOperational();
        if (operational && domain_state_.wc_state == EC_WC_COMPLETE) {
            if (!checking) {
                for (const auto& check : gateway_checks_) {
                    if (ecrt_sdo_request_read(check.request) != 0) {
                        logger_->error("IGH failed to request gateway PDO readback.");
                        return false;
                    }
                }
                checking = true;
            }
            while (checked < gateway_checks_.size()) {
                const auto& check = gateway_checks_[checked];
                const auto state = ecrt_sdo_request_state(check.request);
                if (state == EC_REQUEST_BUSY) {
                    break;
                }
                const auto& expected = check.expected;
                const auto* data = ecrt_sdo_request_data(check.request);
                if (state != EC_REQUEST_SUCCESS || !data ||
                    ecrt_sdo_request_data_size(check.request) != expected.size ||
                    (data[0] | (expected.size == 2 ? data[1] << 8 : 0)) != expected.value) {
                    logger_->error("IGH slave {} PDO changed after activation at {}:{}.",
                                   check.slave, HexValue(expected.index, 4),
                                   static_cast<unsigned>(expected.subindex));
                    return false;
                }
                ++checked;
            }
        } else if (checking && !operational) {
            logger_->error("IGH gateway left OP during PDO readback.");
            return false;
        }
        if (ecrt_domain_queue(domain_) != 0 || ecrt_master_send(master_) != 0) {
            return false;
        }
        if (checking && checked == gateway_checks_.size()) {
            return true;
        }
        wake = std::max(wake + cycle_period_, std::chrono::steady_clock::now());
        platform::SleepUntil(wake);
    }
    logger_->error("IGH gateway failed to confirm OP, WKC and active PDO assignment.");
    return false;
}

bool EthercatIGHHandle::RecoverGateway() {
    // 正在执行的在线时序下载仍需主循环交换空帧才能结束，不能阻塞等锁。
    std::unique_lock<std::mutex> lock(release_mutex_, std::try_to_lock);
    if (!lock) {
        return false;
    }
    CloseMaster();
    while (running_.load()) {
        try {
            if (Initialize()) {
                return true;
            }
        } catch (const std::exception& error) {
            logger_->error("IGH gateway rediscovery failed: {}", error.what());
        }
        CloseMaster();
        for (int i = 0; i < 10 && running_.load(); ++i) {
            platform::SleepFor(std::chrono::milliseconds(100));
        }
    }
    return false;
}

void EthercatIGHHandle::Stop() {
    running_.store(false);
    in_operational_.store(false);
}

void EthercatIGHHandle::Release() {
    std::lock_guard<std::mutex> lock(release_mutex_);
    CloseMaster();
}

void EthercatIGHHandle::CloseMaster() {
    if (master_) {
        ecrt_release_master(master_);
        master_ = nullptr;
    }
    domain_ = nullptr;
    domain_pd_ = nullptr;
}

void EthercatIGHHandle::WriteOutputs(const OutputFrame& packets) {
    // 把 base 层打包帧写入 domain process data。
    // 每个 slave 按各自配置选择普通 CAN 或 CAN FD 布局。
    outputs_cleared_ = false;
    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        if (slave >= slave_offsets_.size() || slave >= slave_configs_.size()) {
            continue;
        }

        const auto& config = slave_configs_[slave];
        if (!HasSupportedPdo(config)) {
            continue;
        }

        if (slave >= packets.size() || packets[slave].empty()) {
            ClearOutput(slave);
            continue;
        }

        const auto& packet_buf = packets[slave];
        const auto& off = slave_offsets_[slave];
        if (UsesMappedRegion(config)) {
            if (packet_buf.size() == config.message_size) {
                std::memcpy(domain_pd_ + off.mapped_output, packet_buf.data(), config.message_size);
            } else {
                ClearOutput(slave);
            }
            continue;
        }
        const std::size_t motor_slots = off.out_motor.size();
        const bool can_fd = UsesCanFdSlots(config.format);
        if (can_fd || config.format == SlaveFormat::Glove) {
            if (packet_buf.size() < config.message_size) {
                ClearOutput(slave);
                continue;
            }
            const auto* motors = reinterpret_cast<const EthercatCanSlot*>(packet_buf.data());
            for (std::size_t i = 0; i < motor_slots; ++i) {
                const auto& src = motors[i];
                const auto& dst = off.out_motor[i];
                if (can_fd) {
                    std::memcpy(domain_pd_ + dst.id, &src, sizeof(src.id));
                } else {
                    EC_WRITE_U32(domain_pd_ + dst.id, src.id);
                }
                EC_WRITE_U8(domain_pd_ + dst.frame_flags, src.frame_flags);
                EC_WRITE_U8(domain_pd_ + dst.dlc, src.len);
                for (std::size_t j = 0; j < sizeof(src.data); ++j) {
                    EC_WRITE_U8(domain_pd_ + dst.data[j], src.data[j]);
                }
            }
        } else if (config.format == SlaveFormat::ClassicCan8Bus) {
            if (packet_buf.size() < sizeof(EthercatClassicCanMsg8)) {
                ClearOutput(slave);
                continue;
            }
            const auto* packet = reinterpret_cast<const EthercatClassicCanMsg8*>(packet_buf.data());
            EC_WRITE_U8(domain_pd_ + off.out_can_ide, packet->can_ide);
            EC_WRITE_U8(domain_pd_ + off.out_motor_num, packet->motor_num);
            for (std::size_t i = 0; i < motor_slots; ++i) {
                const auto& src = packet->motor[i];
                const auto& dst = off.out_motor[i];
                EC_WRITE_U32(domain_pd_ + dst.id, src.id);
                EC_WRITE_U8(domain_pd_ + dst.frame_flags, src.frame_flags);
                EC_WRITE_U8(domain_pd_ + dst.dlc, src.len);
                for (std::size_t j = 0; j < sizeof(src.data); ++j) {
                    EC_WRITE_U8(domain_pd_ + dst.data[j], src.data[j]);
                }
            }
        } else if (config.format == SlaveFormat::ClassicCan2Bus) {
            if (packet_buf.size() < sizeof(EthercatClassicCanMsg2)) {
                ClearOutput(slave);
                continue;
            }
            const auto* packet = reinterpret_cast<const EthercatClassicCanMsg2*>(packet_buf.data());
            EC_WRITE_U8(domain_pd_ + off.out_can_ide, packet->can_ide);
            EC_WRITE_U8(domain_pd_ + off.out_motor_num, packet->motor_num);
            for (std::size_t i = 0; i < motor_slots; ++i) {
                const auto& src = packet->motor[i];
                const auto& dst = off.out_motor[i];
                EC_WRITE_U32(domain_pd_ + dst.id, src.id);
                EC_WRITE_U8(domain_pd_ + dst.frame_flags, src.frame_flags);
                EC_WRITE_U8(domain_pd_ + dst.dlc, src.len);
                for (std::size_t j = 0; j < sizeof(src.data); ++j) {
                    EC_WRITE_U8(domain_pd_ + dst.data[j], src.data[j]);
                }
            }
        } else {
            ClearOutput(slave);
        }
    }
}

void EthercatIGHHandle::ClearOutput(std::size_t slave) {
    if (slave >= slave_count_ || slave >= slave_offsets_.size() || slave >= slave_configs_.size() ||
        !HasSupportedPdo(slave_configs_[slave])) {
        return;
    }

    const auto& off = slave_offsets_[slave];
    const auto& config = slave_configs_[slave];
    const auto format = config.format;
    if (UsesMappedRegion(config)) {
        std::memset(domain_pd_ + off.mapped_output, 0, config.message_size);
        return;
    }
    if (!UsesCanFdSlots(format) && format != SlaveFormat::Glove) {
        EC_WRITE_U8(domain_pd_ + off.out_can_ide, 0);
        EC_WRITE_U8(domain_pd_ + off.out_motor_num, 0);
    }

    for (std::size_t i = 0; i < off.out_motor.size(); ++i) {
        const auto& dst = off.out_motor[i];
        EC_WRITE_U32(domain_pd_ + dst.id, 0);
        EC_WRITE_U8(domain_pd_ + dst.frame_flags, 0);
        EC_WRITE_U8(domain_pd_ + dst.dlc, 0);
        for (std::size_t j = 0; j < dst.data.size(); ++j) {
            EC_WRITE_U8(domain_pd_ + dst.data[j], 0);
        }
    }
}

void EthercatIGHHandle::ClearOutputs() {
    if (outputs_cleared_) {
        return;
    }

    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        ClearOutput(slave);
    }

    outputs_cleared_ = true;
}

MotorMessages EthercatIGHHandle::ReadInputs(std::chrono::microseconds period) {
    // 先从 domain 读出每个 slave 的原始帧，再交给 base 层统一解码为业务消息。
    // 普通 CAN / CAN FD 结构体大小不同，这里按当前 format 分配帧缓存。
    std::vector<std::vector<uint8_t>> raw_frames(slave_count_);
    std::vector<const uint8_t*> inputs(slave_count_, nullptr);

    for (std::size_t slave = 0; slave < slave_count_; ++slave) {
        const auto& off = slave_offsets_[slave];
        if (slave >= slave_configs_.size()) {
            continue;
        }

        const auto& config = slave_configs_[slave];
        const bool can_fd = UsesCanFdSlots(config.format);
        if (can_fd) {
            if (domain_state_.wc_state != EC_WC_COMPLETE || !master_state_.link_up) {
                continue;
            }
            if (master_state_.al_states != EC_AL_STATE_OP) {
                ec_slave_config_state_t state{};
                if (ecrt_slave_config_state(slave_config_handles_[slave], &state) != 0 ||
                    !state.online || !state.operational) {
                    continue;
                }
            }
        }
        if (UsesMappedRegion(config)) {
            inputs[slave] = domain_pd_ + off.mapped_input;
            continue;
        }
        const std::size_t motor_slots = off.in_motor.size();
        if (can_fd || config.format == SlaveFormat::Glove) {
            raw_frames[slave].assign(config.message_size, 0);
            auto* motors = reinterpret_cast<EthercatCanSlot*>(raw_frames[slave].data());
            for (std::size_t i = 0; i < motor_slots; ++i) {
                auto& dst = motors[i];
                const auto& src = off.in_motor[i];
                if (can_fd) {
                    std::memcpy(&dst.id, domain_pd_ + src.id, sizeof(dst.id));
                } else {
                    dst.id = EC_READ_U32(domain_pd_ + src.id);
                }
                dst.frame_flags = EC_READ_U8(domain_pd_ + src.frame_flags);
                dst.len = EC_READ_U8(domain_pd_ + src.dlc);
                for (std::size_t j = 0; j < sizeof(dst.data); ++j) {
                    dst.data[j] = EC_READ_U8(domain_pd_ + src.data[j]);
                }
            }
            inputs[slave] = raw_frames[slave].data();
        } else if (config.format == SlaveFormat::ClassicCan8Bus) {
            raw_frames[slave].assign(sizeof(EthercatClassicCanMsg8), 0);
            auto* packet = reinterpret_cast<EthercatClassicCanMsg8*>(raw_frames[slave].data());
            packet->can_ide = EC_READ_U8(domain_pd_ + off.in_can_ide);
            packet->motor_num = EC_READ_U8(domain_pd_ + off.in_motor_num);
            for (std::size_t i = 0; i < motor_slots; ++i) {
                auto& dst = packet->motor[i];
                const auto& src = off.in_motor[i];
                dst.id = EC_READ_U32(domain_pd_ + src.id);
                dst.frame_flags = EC_READ_U8(domain_pd_ + src.frame_flags);
                dst.len = EC_READ_U8(domain_pd_ + src.dlc);
                for (std::size_t j = 0; j < sizeof(dst.data); ++j) {
                    dst.data[j] = EC_READ_U8(domain_pd_ + src.data[j]);
                }
            }
            inputs[slave] = raw_frames[slave].data();
        } else if (config.format == SlaveFormat::ClassicCan2Bus) {
            raw_frames[slave].assign(sizeof(EthercatClassicCanMsg2), 0);
            auto* packet = reinterpret_cast<EthercatClassicCanMsg2*>(raw_frames[slave].data());
            packet->can_ide = EC_READ_U8(domain_pd_ + off.in_can_ide);
            packet->motor_num = EC_READ_U8(domain_pd_ + off.in_motor_num);
            for (std::size_t i = 0; i < motor_slots; ++i) {
                auto& dst = packet->motor[i];
                const auto& src = off.in_motor[i];
                dst.id = EC_READ_U32(domain_pd_ + src.id);
                dst.frame_flags = EC_READ_U8(domain_pd_ + src.frame_flags);
                dst.len = EC_READ_U8(domain_pd_ + src.dlc);
                for (std::size_t j = 0; j < sizeof(dst.data); ++j) {
                    dst.data[j] = EC_READ_U8(domain_pd_ + src.data[j]);
                }
            }
            inputs[slave] = raw_frames[slave].data();
        }
    }

    return DecodeInputs(inputs, slave_count_, period);
}

void EthercatIGHHandle::Send(const MotorMessage& message) {
    const auto generation = TrafficGeneration();
    if (!Ok()) {
        logger_->error("IGH EtherCAT not operational; dropping Send.");
        return;
    }

    QueueMessage(message, generation);
}

void EthercatIGHHandle::Send(const MotorMessages& messages) {
    const auto generation = TrafficGeneration();
    if (!Ok()) {
        logger_->error("IGH EtherCAT not operational; dropping Send.");
        return;
    }

    // 利用 base 层完成消息分组与帧打包（格式由 ConfigureSlaveConfigs 决定）。
    QueueMessages(messages, generation);
}

void EthercatIGHHandle::SendSynchronized(const MotorMessages& messages) {
    const auto generation = TrafficGeneration();
    if (!Ok()) {
        logger_->error("IGH EtherCAT not operational; dropping synchronized Send.");
        return;
    }

    QueueSynchronizedMessages(messages, generation);
}

void EthercatIGHHandle::Loop(std::chrono::microseconds period) {
    if (period.count() <= 0) {
        throw std::invalid_argument("EtherCAT loop period must be positive");
    }
    ResetInputFragments();
    // 主循环顺序：
    // receive -> process -> (可选写输出) -> queue -> Send -> decode回调
    auto next_wake = std::chrono::steady_clock::now();
    bool rediscover = false;
    unsigned incomplete_cycles = 0;
    while (running_.load()) {
        ENCOS_TRACY_ZONE("EtherCAT::Cycle");
        next_wake += period;

        {
            ENCOS_TRACY_ZONE("EtherCAT::ReadProcessData");
            const auto received = ecrt_master_receive(master_);
            const auto processed = ecrt_domain_process(domain_);
            CheckDomainState();
            CheckMasterState();
            CheckSlaveStates();
            if (has_gateway_) {
                const bool wc_ok = domain_state_.wc_state == EC_WC_COMPLETE;
                incomplete_cycles = wc_ok ? 0 : incomplete_cycles + 1;
                rediscover = rediscover || received != 0 || processed != 0 ||
                             !GatewaysOperational() || incomplete_cycles >= 3;
                if (rediscover || !wc_ok) {
                    if (in_operational_.exchange(false)) {
                        ResetTraffic();
                    }
                } else if (!in_operational_.load()) {
                    ResetTraffic();
                    in_operational_.store(running_.load());
                }
            }
        }

        {
            ENCOS_TRACY_ZONE("EtherCAT::BuildFrame");
            OutputFrame frame;
            if (Ok() && PrepareNextFrame(frame)) {
                WriteOutputs(frame);
            } else {
                ClearOutputs();
            }
        }

        {
            ENCOS_TRACY_ZONE("EtherCAT::WriteProcessData");
            const auto queued = ecrt_domain_queue(domain_);
            const auto sent = ecrt_master_send(master_);
            if (has_gateway_ && (queued != 0 || sent != 0)) {
                in_operational_.store(false);
                ResetTraffic();
                rediscover = true;
            }
        }

        if (rediscover && RecoverGateway()) {
            rediscover = false;
            incomplete_cycles = 0;
            next_wake = std::chrono::steady_clock::now();
            continue;
        }
        if (Ok()) {
            ENCOS_TRACY_ZONE("EtherCAT::MessageCallback");
            auto cb = CopyReceiveCallback();
            if (cb) {
                cb(ReadInputs(period));
            } else {
                ResetInputFragments();
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (now < next_wake) {
            platform::SleepUntil(next_wake);
        }
        ENCOS_TRACY_FRAME("EtherCAT");
    }
}
