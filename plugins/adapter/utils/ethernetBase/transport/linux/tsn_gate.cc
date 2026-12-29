// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "tsn_gate.h"

#include <array>
#include <cerrno>
#include <cstring>
#include <set>
#include <stdexcept>
#include <sys/socket.h>

#include "external/json.hpp"

namespace encos::ethernet {
namespace {
void Require(bool success, const char* operation) {
    if (!success)
        throw std::runtime_error(std::string(operation) + ": " + std::strerror(errno));
}
nlohmann::json ReceiveStatus(int fd) {
    std::array<char, 16384> buf{};
    ssize_t bytes;
    do {
        bytes = recv(fd, buf.data(), buf.size(), MSG_TRUNC);
    } while (bytes < 0 && errno == EINTR);
    Require(bytes >= 0, "Receive TSN gate status");
    if (!bytes || static_cast<size_t>(bytes) > buf.size())
        throw std::runtime_error("Incomplete TSN gate status");
    const auto status = nlohmann::json::parse(buf.begin(), buf.begin() + bytes);
    if (status.at("state") == "error")
        throw std::runtime_error("Ethernet broker: " + status.at("error").get<std::string>());
    return status;
}

uint32_t ActivePhase(const nlohmann::json& status, const std::string& interface_name,
                     unsigned index, const TsnSubscription& tsn,
                     const std::vector<std::string>& gateways, uint16_t port) {
    if (status.at("state") != "active" || status.at("interface") != interface_name ||
        status.at("ifindex") != index || status.at("period_us") != tsn.period_us ||
        status.at("motor_window_bp") != tsn.window_bp || status.at("guard_us") != tsn.guard_us ||
        !status.at("phase_us").is_number_unsigned() || status.at("phase_us") >= tsn.period_us ||
        (tsn.phase_us != UINT32_MAX && status.at("phase_us") != tsn.phase_us) ||
        status.at("port") != port ||
        status.at("gateways").get<std::set<std::string>>() !=
            std::set<std::string>(gateways.begin(), gateways.end()))
        throw std::runtime_error("Active TSN gate differs from requested interface profile");
    return status.at("phase_us").get<uint32_t>();
}
}  // namespace

nlohmann::json MakeGateRequest(const std::string& interface_name, const TsnSubscription& tsn,
                               const std::vector<std::string>& gateways, uint16_t port) {
    nlohmann::json request = {{"op", tsn.host_gate ? "on" : "off"}, {"interface", interface_name}};
    if (tsn.host_gate) {
        request.update(nlohmann::json{
            {"gateways", gateways},
            {"port", port},
            {"period_us", tsn.period_us},
            {"motor_window_bp", tsn.window_bp},
            {"guard_us", tsn.guard_us},
            {"phase_us",
             tsn.phase_us == UINT32_MAX ? nlohmann::json(nullptr) : nlohmann::json(tsn.phase_us)}});
    }
    return request;
}

uint32_t RequestTsnGate(int fd, const std::string& interface_name, unsigned ifindex,
                        const TsnSubscription& tsn, const std::vector<std::string>& gateways,
                        uint16_t port, std::string* mode) {
    const auto request = MakeGateRequest(interface_name, tsn, gateways, port);
    const auto packet = request.dump();
    ssize_t size;
    do {
        size = send(fd, packet.data(), packet.size(), MSG_NOSIGNAL);
    } while (size < 0 && errno == EINTR);
    Require(size >= 0, "Send TSN gate request");
    if (static_cast<size_t>(size) != packet.size())
        throw std::runtime_error("Incomplete TSN gate request");
    const auto status = ReceiveStatus(fd);
    if (mode)
        *mode = status.value("gate_mode", "multi-tx");
    if (tsn.host_gate)
        return ActivePhase(status, interface_name, ifindex, tsn, gateways, port);
    if (status.at("state") != "off" || status.at("interface") != interface_name ||
        status.at("ifindex") != ifindex)
        throw std::runtime_error("TSN gate off was not confirmed for the requested interface");
    return UINT32_MAX;
}

}  // namespace encos::ethernet
