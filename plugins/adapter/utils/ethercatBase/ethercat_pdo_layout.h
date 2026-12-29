// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>

namespace encos {
class AdapterExtend;

namespace ethercat {

inline constexpr std::size_t kPdoChannels = 8;
inline constexpr std::uint8_t kPdoDefaultSlots = 10;
inline constexpr std::size_t kPdoMaxSlots = 20;
inline constexpr std::size_t kPdoSlotBytes = 14;
inline constexpr std::size_t kPdoEntriesPerSlot = 11;

using PdoSlots = std::array<std::uint8_t, kPdoChannels>;

/** @brief 8CAN 网关双向共用的紧排布局，数组下标为物理 CAN 通道号。 */
struct PdoLayout {
    PdoSlots slots{};
    std::array<std::size_t, kPdoChannels> offsets{}; /**< 各通道前面所有槽位的字节数 */
    std::size_t total_bytes{};                       /**< 单方向过程数据长度 */
    bool uses_blocks{}; /**< 按 255 项连续切块，区别于槽数相同的逐通道分配 */
};

bool operator==(const PdoLayout& lhs, const PdoLayout& rhs);
bool operator!=(const PdoLayout& lhs, const PdoLayout& rhs);

/** @brief 校验各通道容量并计算字节偏移，连续分块只允许全 8 槽或全 10 槽。 */
PdoLayout MakePdoLayout(const PdoSlots& slots, bool uses_blocks = false);

/** @brief 每路 10 槽的默认四块映射，动态固件和旧版十槽固件共用。 */
PdoLayout DefaultPdoLayout();

/** @brief 识别网关产品，具体通道布局由生效的映射条目确定。 */
bool Is8CanGateway(std::uint32_t vendor, std::uint32_t product);

/** @brief 仅保存各站显式给出的槽数，未指定的通道在动态网关取 10，固定网关沿用原值。 */
using PdoSlotOverrides = std::array<std::optional<std::uint8_t>, kPdoChannels>;
using PdoRequests = std::map<int, PdoSlotOverrides>;

/** @brief 提取 buses 中的 slots，保留公共和逐通道 CAN 位时序参数。 */
PdoRequests ExtractPdoRequests(AdapterExtend& extend);

/** @brief 运行时总线更新不允许修改启动时确定的 slots。 */
void RejectPdoUpdate(const AdapterExtend& extend);

/**
 * @brief 单个从站的 SDO 操作。主站负责小端转换、检查实际传输长度并在失败时抛出异常。
 *
 * read 的参数为索引、子索引、字节数，write 在字节数前增加待写的数值。
 */
struct PdoSdo {
    std::function<std::uint32_t(std::uint16_t, std::uint8_t, std::uint8_t)> read;
    std::function<void(std::uint16_t, std::uint8_t, std::uint32_t, std::uint8_t)> write;
};

/** @brief 读取实际分配表并严格校验双向生效的映射，任何缺项或不一致均抛出异常。 */
PdoLayout ReadPdoLayout(const PdoSdo& sdo);

/** @brief 主站建立映射后复核分配表和生效对象的计数，防止等长布局被替换。 */
void VerifyPdoAssignments(const PdoSdo& sdo, const PdoLayout& layout);

/** @brief 一次 PRE-OP 初始化的配置计划。预检各站后统一写入，失败时逆序恢复。 */
class PdoConfiguration {
public:
    explicit PdoConfiguration(const PdoRequests& requests);

    /** @brief 只读校验当前映射并规划启动布局，未指定的旧版固定网关沿用原映射。 */
    PdoLayout Discover(int slave, const PdoSdo& sdo, bool allow_changes = true);

    /** @brief 获取该从站在本次初始化开始时的实际布局。 */
    const PdoLayout& Original(int slave) const;

    /** @brief 判断该从站是否需要修改分配表。 */
    bool HasChanges(int slave) const;

    /** @brief 检查所有变更所需的映射对象，写入并回读验证。 */
    void Apply();

private:
    struct Pending {
        PdoSdo sdo;
        PdoLayout target;
    };

    PdoRequests requests_;
    std::map<int, PdoLayout> originals_;
    std::map<int, Pending> pending_;
};

}  // namespace ethercat
}  // namespace encos
