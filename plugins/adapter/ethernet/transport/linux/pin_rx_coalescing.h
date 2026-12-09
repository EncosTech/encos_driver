// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once

#include <linux/ethtool.h>

namespace encos::ethernet::tsn {

/** @brief PIN 会话临时使用固定的 igc 中断合并时间，并按当前配置恢复。 */
class PinRxCoalescing {
public:
    enum class Result { Skipped, Applied, Unverified };

    template <class Ioctl>
    Result Enable(const Ioctl& ioctl) {
        ethtool_coalesce config{};
        config.cmd = ETHTOOL_GCOALESCE;
        // igc 的成对队列共用 RX 设置；仅在 RX、TX 均未被定制时修改。
        if (!ioctl(config) || config.rx_coalesce_usecs != kDynamic ||
            config.tx_coalesce_usecs != kDynamic)
            return Result::Skipped;
        config.cmd = ETHTOOL_SCOALESCE;
        config.rx_coalesce_usecs = kFixedUs;
        if (!ioctl(config))
            return Result::Skipped;
        applied_ = true;
        config.cmd = ETHTOOL_GCOALESCE;
        if (ioctl(config) && config.rx_coalesce_usecs == kFixedUs)
            return Result::Applied;
        Restore(ioctl);
        return Result::Unverified;
    }

    template <class Ioctl>
    bool Restore(const Ioctl& ioctl) {
        if (!applied_)
            return true;
        ethtool_coalesce config{};
        config.cmd = ETHTOOL_GCOALESCE;
        if (!ioctl(config))
            return false;
        if (config.rx_coalesce_usecs == kFixedUs) {
            config.cmd = ETHTOOL_SCOALESCE;
            config.rx_coalesce_usecs = kDynamic;
            if (!ioctl(config))
                return false;
            config.cmd = ETHTOOL_GCOALESCE;
            if (!ioctl(config) || config.rx_coalesce_usecs != kDynamic)
                return false;
        }
        applied_ = false;
        return true;
    }

private:
    static constexpr unsigned kDynamic = 3;
    static constexpr unsigned kFixedUs = 20;
    bool applied_ = false;
};

}  // namespace encos::ethernet::tsn
