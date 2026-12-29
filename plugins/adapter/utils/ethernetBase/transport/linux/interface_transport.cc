// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "utils/ethernetBase/transport/interface_transport.h"

#include <arpa/inet.h>
#include <cstring>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pin_clock_index.h"
#include "platform/os.h"
#include "tsn_gate.h"
#include "utils/fdBroker/file_capabilities.h"
namespace encos::ethernet {
#ifndef ENCOS_STATIC_MODE
static std::string NetworkHelperPath() {
    const auto path = (platform::PluginDir() / "EthernetNetworkHelperExecutable").string();
    fd_broker::EnsureFileCapabilities(path, {CAP_NET_ADMIN}, "cap_net_admin+ep");
    return path;
}
#endif
void ConfigureDedicatedInterface(const std::string& interface_name, unsigned index) {
    if (interface_name.empty() || interface_name.size() >= IFNAMSIZ ||
        interface_name.find(':') != std::string::npos)
        throw std::invalid_argument("Invalid Ethernet interface name");
#ifdef ENCOS_STATIC_MODE
    ConfigureInterfaceDirect(interface_name.c_str(), index);
#else
    const auto broker_path = NetworkHelperPath();
    const auto expected_index = std::to_string(index);
    std::array<char*, 5> args{const_cast<char*>(broker_path.c_str()),
                              const_cast<char*>("--configure-interface"),
                              const_cast<char*>(interface_name.c_str()),
                              const_cast<char*>(expected_index.c_str()), nullptr};
    pid_t child = -1;
    const int result =
        posix_spawn(&child, broker_path.c_str(), nullptr, nullptr, args.data(), environ);
    if (result != 0)
        throw std::runtime_error("Start Ethernet network configuration: " +
                                 std::string(std::strerror(result)));
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error(
            "Ethernet network configuration failed; check broker CAP_NET_ADMIN");
#endif
}

InterfaceTransport::InterfaceTransport(const std::vector<Endpoint>& endpoints)
    : endpoint_(endpoints.empty() ? throw std::invalid_argument("No Ethernet peers")
                                  : endpoints.front()),
      index_(if_nametoindex(endpoint_.interface_name.c_str())) {
    if (!index_)
        throw std::invalid_argument("Unknown Ethernet interface");
    for (const auto& ep : endpoints) {
        if (ep.interface_name != endpoint_.interface_name || ep.port != endpoint_.port)
            throw std::invalid_argument("Ethernet peers must share an interface and port");
        addresses_.push_back(ep.address);
    }
}
std::string InterfaceTransport::ConfigureGate(TsnSubscription& tsn) {
    std::lock_guard<std::mutex> guard(gate_mutex_);
    const auto& name = endpoint_.interface_name;
    if (if_nametoindex(name.c_str()) != index_)
        throw std::runtime_error("Ethernet interface changed");
#ifdef ENCOS_STATIC_MODE
    if (!gate_)
        gate_ = std::make_unique<GateSession>(index_);
    auto result = gate_->ConfigureGate(MakeGateRequest(name, tsn, addresses_, endpoint_.port));
    if (tsn.host_gate)
        tsn.phase_us = result.at("phase_us").get<uint32_t>();
    return result.value("gate_mode", "");
#else
    if (!helper_) {
        auto helper = std::make_unique<HelperProcess>(NetworkHelperPath());
        if (send(helper->Control(), &index_, sizeof(index_), MSG_NOSIGNAL) != sizeof(index_))
            throw std::runtime_error("Cannot identify Ethernet gate interface");
        helper_ = std::move(helper);
    }
    std::string mode;
    tsn.phase_us =
        RequestTsnGate(helper_->Control(), name, index_, tsn, addresses_, endpoint_.port, &mode);
    return mode;
#endif
}
std::unique_ptr<PinClockSession> InterfaceTransport::OpenPinClock() {
    const auto& name = endpoint_.interface_name;
    std::string path;
#ifndef ENCOS_STATIC_MODE
    const auto bundled = platform::PluginDir() / "EthernetPinClockExecutable";
    if (std::filesystem::exists(bundled))
        path = bundled.string();
#endif
    struct ControlSocket {
        int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        ~ControlSocket() {
            if (fd >= 0)
                close(fd);
        }
    } control;
    const auto index = htonl(index_);
    if (if_nametoindex(name.c_str()) != index_ || control.fd < 0 ||
        setsockopt(control.fd, IPPROTO_IP, IP_UNICAST_IF, &index, sizeof(index)))
        throw std::runtime_error("Cannot select PIN clock interface " + name);
    return std::make_unique<PinClockSession>(path, name, PinClockIndex(control.fd, name),
                                             control.fd);
}
}  // namespace encos::ethernet
