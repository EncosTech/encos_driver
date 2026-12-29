// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "host_network.h"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ifaddrs.h>
#include <linux/rtnetlink.h>
#include <memory>
#include <net/if.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

#include "interface_checks.h"
#include "network_control.h"
#include "network_manager.h"
#include "utils/ethernetBase/transport/transport.h"

namespace encos::ethernet {
HostNetworkAction SelectHostNetworkAction(const HostNetworkState& state) {
    if (state.configured && (!state.managed || state.static_profile))
        return HostNetworkAction::Reuse;
    if (state.occupied)
        throw std::runtime_error("Interface already carries another connection");
    if (state.managed) {
        if (!state.available_for_activation)
            throw std::runtime_error(
                "NetworkManager device cannot activate a temporary static connection in its "
                "current state");
        return HostNetworkAction::ActivateNetworkManager;
    }
    if (state.exclusive)
        return HostNetworkAction::ConfigureDirect;
    throw std::runtime_error(
        "Configure 192.168.100.254/24 with the system network service, or set "
        "host_network_exclusive for a dedicated unmanaged interface");
}

namespace {
using namespace network;
struct RouteState {
    unsigned interface_index = 0;
    uint32_t source = 0;
    bool attached = false;
    bool gateway = false;
};

class LinuxHostInterface final : public HostInterface {
public:
    LinuxHostInterface(std::string name, unsigned index, bool exclusive)
        : name_(std::move(name)), index_(index), manager_(name_) {
        const auto state = InspectInterface(name_);
        const bool managed = manager_.Managed();
        try {
            const auto method = managed ? manager_.Ipv4Method() : NetworkIpv4Method::Unavailable;
            const auto action = SelectHostNetworkAction(
                {managed, method == NetworkIpv4Method::Manual, state.configured,
                 managed && manager_.AvailableForActivation(method), state.occupied, exclusive});
            if (action == HostNetworkAction::ActivateNetworkManager)
                manager_.Activate(name_, [this] {
                    network::CheckTakeover(name_, index_);
                });
            else if (action == HostNetworkAction::ConfigureDirect) {
                network::CheckTakeover(name_, index_);
                ConfigureDedicatedInterface(name_, index_);
            }
            const auto activated = InspectInterface(name_);
            if (!activated.configured)
                throw std::runtime_error("Expected address 192.168.100.254/24 on the interface");
            if (activated.other_ipv4)
                throw std::runtime_error(
                    "The dedicated interface must use only 192.168.100.254/24");
            if (!activated.link_ready)
                throw std::runtime_error("Ethernet link is down");
        } catch (const std::runtime_error& error) {
            throw std::runtime_error("Ethernet " + name_ + ": " + error.what());
        }
    }

    void ValidateRoute(const std::string& destination) const override {
        in_addr address{};
        if (inet_pton(AF_INET, destination.c_str(), &address) != 1)
            throw std::invalid_argument("Invalid Ethernet IPv4 destination " + destination);
        CheckRoute(address.s_addr, destination);
    }

private:
    void CheckRoute(uint32_t address, const std::string& destination) const {
        RouteState route;
        route.source = htonl(kMotorHost);
        const bool broadcast = address == htonl(INADDR_BROADCAST);
        try {
            RouteSocket().Query(
                address, route.source, index_, false, [&](const rtmsg* entry, int remaining) {
                    // 指定出口时，内核可以在无匹配路由的情况下合成链路路由。
                    route.attached = broadcast ? entry->rtm_type == RTN_BROADCAST
                                               : entry->rtm_type == RTN_UNICAST &&
                                                     entry->rtm_table != RT_TABLE_UNSPEC;
                    for (auto* attribute = RTM_RTA(entry); RTA_OK(attribute, remaining);
                         attribute = RTA_NEXT(attribute, remaining)) {
                        if (attribute->rta_type == RTA_OIF)
                            route.interface_index = RouteValue<unsigned>(attribute);
                        else if (attribute->rta_type == RTA_PREFSRC)
                            route.source = RouteValue<uint32_t>(attribute);
                        else if (attribute->rta_type == RTA_GATEWAY ||
                                 attribute->rta_type == RTA_VIA)
                            route.gateway = true;
                    }
                    return true;
                });
        } catch (const std::runtime_error& error) {
            throw std::runtime_error("Ethernet route to " + destination + " on " + name_ + ": " +
                                     error.what());
        }
        if (!route.attached || route.interface_index != index_ ||
            ntohl(route.source) != kMotorHost || route.gateway) {
            char actual[IFNAMSIZ]{};
            const auto* actual_name = if_indextoname(route.interface_index, actual);
            throw std::runtime_error("Ethernet route to " + destination +
                                     " must be directly attached to " + name_ +
                                     " with source 192.168.100.254; actual interface " +
                                     (actual_name ? actual_name : "(unknown)"));
        }
    }

    std::string name_;
    unsigned index_;
    NetworkManager manager_;
};
}  // namespace

std::unique_ptr<HostInterface> ConfigureHostInterface(const std::string& name, bool exclusive) {
    if (name.empty() || name.size() >= IFNAMSIZ || name.find(':') != std::string::npos)
        throw std::invalid_argument("Invalid Ethernet interface name");
    const auto index = if_nametoindex(name.c_str());
    if (!index)
        throw std::invalid_argument("Ethernet interface not found: " + name);
    if (name == "lo")
        throw std::invalid_argument("Cannot configure Ethernet on loopback " + name);
    return std::make_unique<LinuxHostInterface>(name, index, exclusive);
}
}  // namespace encos::ethernet
