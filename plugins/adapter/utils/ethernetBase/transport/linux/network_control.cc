// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "network_control.h"

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <net/if.h>
#include <net/route.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

#include "interface_checks.h"
namespace encos::ethernet {
namespace {
void Require(bool ok, const char* what) {
    if (!ok)
        throw std::runtime_error(std::string(what) + ": " + std::strerror(errno));
}
}  // namespace
void ConfigureInterfaceDirect(const char* name, unsigned index) {
    Require(
        std::strlen(name) > 0 && std::strlen(name) < IFNAMSIZ && std::strchr(name, ':') == nullptr,
        "Invalid network interface name");
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    Require(fd >= 0, "Open network configuration socket");
    try {
        ifreq request{};
        std::strncpy(request.ifr_name, name, IFNAMSIZ - 1);
        Require(ioctl(fd, SIOCGIFFLAGS, &request) == 0, "Read interface flags");
        Require(!(request.ifr_flags & IFF_LOOPBACK), "Cannot configure loopback");
        network::CheckTakeover(name, index);
        const auto flags = request.ifr_flags;
        auto* address = reinterpret_cast<sockaddr_in*>(&request.ifr_addr);
        address->sin_family = AF_INET;
        inet_pton(AF_INET, "192.168.100.254", &address->sin_addr);
        Require(ioctl(fd, SIOCSIFADDR, &request) == 0, "Set host IP (requires CAP_NET_ADMIN)");
        address->sin_family = AF_INET;
        inet_pton(AF_INET, "255.255.255.0", &address->sin_addr);
        Require(ioctl(fd, SIOCSIFNETMASK, &request) == 0, "Set host netmask");
        address->sin_family = AF_INET;
        inet_pton(AF_INET, "192.168.100.255", &address->sin_addr);
        Require(ioctl(fd, SIOCSIFBRDADDR, &request) == 0, "Set broadcast address");
        request.ifr_flags = static_cast<short>(flags | IFF_UP);
        Require(ioctl(fd, SIOCSIFFLAGS, &request) == 0, "Enable network interface");
        rtentry route{};
        auto* destination = reinterpret_cast<sockaddr_in*>(&route.rt_dst);
        auto* mask = reinterpret_cast<sockaddr_in*>(&route.rt_genmask);
        auto* gateway = reinterpret_cast<sockaddr_in*>(&route.rt_gateway);
        destination->sin_family = mask->sin_family = gateway->sin_family = AF_INET;
        inet_pton(AF_INET, "192.168.100.0", &destination->sin_addr);
        inet_pton(AF_INET, "255.255.255.0", &mask->sin_addr);
        route.rt_flags = RTF_UP;
        route.rt_dev = const_cast<char*>(name);
        Require(ioctl(fd, SIOCADDRT, &route) == 0 || errno == EEXIST, "Add motor subnet route");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (;;) {
            Require(ioctl(fd, SIOCGIFFLAGS, &request) == 0, "Read link state");
            if (request.ifr_flags & IFF_RUNNING)
                break;
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("Ethernet link did not become ready within 10 seconds");
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    } catch (...) {
        close(fd);
        throw;
    }
    close(fd);
}

GateSession::~GateSession() {
    gate_.reset();
    if (lock_ >= 0)
        close(lock_);
}
nlohmann::json GateSession::ConfigureGate(nlohmann::json request) try {
    const auto index = index_;
    char name[IF_NAMESIZE]{};
    if (!if_indextoname(index, name) || request.at("interface") != name)
        throw std::runtime_error("Gate request must match the attached Ethernet interface");
    const auto state = network::InspectInterface(name);
    if (!state.configured || state.other_ipv4 || !state.link_ready || state.occupied ||
        state.ssh_subnet || network::CarriesDefaultRoute(index))
        throw std::runtime_error("TSN requires a dedicated active Ethernet interface");
    if (lock_ < 0) {
        // 使用网络命名空间内的抽象地址，在两个传输后端间互斥安装门表。
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        const auto key = "encos-tsn-" + std::to_string(index);
        std::memcpy(addr.sun_path + 1, key.data(), key.size());
        lock_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (lock_ < 0 || bind(lock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            if (lock_ >= 0)
                close(lock_);
            lock_ = -1;
            throw std::runtime_error("Cannot acquire TSN interface lock");
        }
    }
    if (request.at("op") == "off" && request.size() == 2) {
        if (gate_)
            throw std::runtime_error("An active gate is held by this adapter");
        tsn::CheckInactive(name);
        close(lock_);
        lock_ = -1;
        return {{"state", "off"}, {"interface", name}, {"ifindex", index}};
    }
    if (request.at("op") != "on" || gate_)
        throw std::runtime_error("Invalid or repeated gate request");
    request.erase("op");
    auto gate = std::make_unique<tsn::Gate>(request);
    auto result = gate->Spec();
    if (result.at("ifindex") != index)
        throw std::runtime_error("Ethernet interface changed while configuring the gate");
    gate->Install();
    result["state"] = "active";
    gate_ = std::move(gate);
    return result;
} catch (...) {
    if (!gate_ && lock_ >= 0) {
        close(lock_);
        lock_ = -1;
    }
    throw;
}
}  // namespace encos::ethernet
