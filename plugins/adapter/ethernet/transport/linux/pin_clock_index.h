// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT
#pragma once

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <linux/ethtool.h>
#include <linux/net_tstamp.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>

namespace encos::ethernet {
/** @brief 复用控制套接字查询 PIN 时钟，失败时说明接口、驱动及缺少的能力。 */
inline int PinClockIndex(int socket, const std::string& name) {
    ifreq req{};
    if (name.empty() || name.size() >= sizeof(req.ifr_name))
        throw std::invalid_argument("Invalid Ethernet interface name: " + name);
    std::memcpy(req.ifr_name, name.c_str(), name.size() + 1);
    ethtool_ts_info info{};
    info.cmd = ETHTOOL_GET_TS_INFO;
    req.ifr_data = reinterpret_cast<char*>(&info);
    std::string reason;
    if (ioctl(socket, SIOCETHTOOL, &req) < 0) {
        const int error = errno;
        reason = std::string("could not query timestamp capabilities: ") + std::strerror(error);
    } else {
        std::string missing;
        const auto add = [&](const char* capability) {
            if (!missing.empty())
                missing += ", ";
            missing += capability;
        };
        if (!(info.so_timestamping & SOF_TIMESTAMPING_TX_HARDWARE))
            add("hardware-transmit (TX)");
        if (!(info.so_timestamping & SOF_TIMESTAMPING_RX_HARDWARE))
            add("hardware-receive (RX)");
        if (!(info.so_timestamping & SOF_TIMESTAMPING_RAW_HARDWARE))
            add("hardware-raw-clock");
        if (info.phc_index < 0)
            add("PTP hardware clock (PHC)");
        if (missing.empty())
            return info.phc_index;
        reason = "missing: " + missing;
    }

    ethtool_drvinfo driver{};
    driver.cmd = ETHTOOL_GDRVINFO;
    req.ifr_data = reinterpret_cast<char*>(&driver);
    std::string driver_name;
    if (ioctl(socket, SIOCETHTOOL, &req) == 0)
        driver_name.assign(driver.driver, strnlen(driver.driver, sizeof(driver.driver)));
    if (driver_name.empty()) {
        std::error_code ec;
        driver_name = std::filesystem::read_symlink(
                          std::filesystem::path("/sys/class/net") / name / "device/driver", ec)
                          .filename()
                          .string();
    }
    throw std::runtime_error("PIN sampling unavailable on " + name + " (driver: " +
                             (driver_name.empty() ? "unknown" : driver_name) + "): " + reason);
}
}  // namespace encos::ethernet
