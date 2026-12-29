// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <array>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

#include "network_control.h"
int main(int argc, char** argv) {
    try {
        if (argc == 4 && std::string(argv[1]) == "--configure-interface") {
            const unsigned expected = if_nametoindex(argv[2]);
            if (!expected || std::to_string(expected) != argv[3])
                return 2;
            encos::ethernet::ConfigureInterfaceDirect(argv[2], expected);
            return 0;
        }
        if (argc != 3 || std::string(argv[1]) != "--control-fd" || std::string(argv[2]) != "3")
            return 2;
        constexpr int control = 3;
        int type = 0;
        socklen_t size = sizeof(type);
        if (fcntl(control, F_SETFD, FD_CLOEXEC) < 0 ||
            getsockopt(control, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_SEQPACKET)
            return 2;
        unsigned index = 0;
        if (recv(control, &index, sizeof(index), MSG_TRUNC) != sizeof(index) || !index)
            return 2;
        encos::ethernet::GateSession session(index);
        std::array<char, 16384> packet{};
        for (;;) {
            const auto count = recv(control, packet.data(), packet.size(), MSG_TRUNC);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                break;
            nlohmann::json result;
            try {
                if (static_cast<size_t>(count) > packet.size())
                    throw std::invalid_argument("Oversized gate request");
                auto request = nlohmann::json::parse(
                    packet.data(), packet.data() + count,
                    [](int depth, nlohmann::json::parse_event_t, nlohmann::json&) {
                        if (depth > 8)
                            throw std::invalid_argument("Invalid gate request depth");
                        return true;
                    });
                result = session.ConfigureGate(std::move(request));
            } catch (const std::exception& error) {
                result = {{"state", "error"}, {"error", error.what()}};
            }
            const auto reply = result.dump();
            if (send(control, reply.data(), reply.size(), MSG_NOSIGNAL) !=
                static_cast<ssize_t>(reply.size()))
                break;
        }

        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
