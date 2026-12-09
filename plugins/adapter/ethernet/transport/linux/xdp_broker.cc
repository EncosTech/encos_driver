// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

#include "xdp_session.h"

namespace {
void Require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(std::string(message) + ": " + std::strerror(errno));
}
void Reply(int control, const encos_xdp_reply& reply, const std::array<int, 2>* fds) {
    iovec io{const_cast<encos_xdp_reply*>(&reply), sizeof(reply)};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * 2)> ancillary{};
    if (fds) {
        message.msg_control = ancillary.data();
        message.msg_controllen = ancillary.size();
        auto* c = CMSG_FIRSTHDR(&message);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * 2);
        std::memcpy(CMSG_DATA(c), fds->data(), sizeof(int) * 2);
    }
    Require(sendmsg(control, &message, MSG_NOSIGNAL) == sizeof(reply), "Send bootstrap reply");
}
}  // namespace
int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--configure-interface") {
        try {
            encos::ethernet::ConfigureXdpInterfaceDirect(argv[2]);
            return 0;
        } catch (const std::exception& error) {
            std::fprintf(stderr, "%s\n", error.what());
            return 1;
        }
    }
    if (argc != 3 || std::string(argv[1]) != "--control-fd" || std::string(argv[2]) != "3")
        return 2;
    constexpr int control = 3;
    try {
        Require(fcntl(control, F_SETFD, FD_CLOEXEC) == 0, "Protect broker control descriptor");
        int type = 0;
        socklen_t type_size = sizeof(type);
        Require(getsockopt(control, SOL_SOCKET, SO_TYPE, &type, &type_size) == 0 &&
                    type == SOCK_SEQPACKET,
                "Expected private socketpair");
        encos_xdp_request request{};
        Require(recv(control, &request, sizeof(request), MSG_TRUNC) == sizeof(request),
                "Receive XDP configuration");
        encos::ethernet::XdpSession session;
        const auto path =
            std::filesystem::canonical("/proc/self/exe").parent_path() / "ethernet_xdp.bpf.o";
        session.OpenFile(request, path.string());
        const std::array<int, 2> fds{session.SocketFd(), session.MemoryFd()};
        Reply(control, encos_xdp_reply{}, &fds);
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
    } catch (const std::exception& error) {
        encos_xdp_reply reply{};
        reply.error = errno ? errno : EIO;
        std::snprintf(reply.message, sizeof(reply.message), "%s", error.what());
        try {
            Reply(control, reply, nullptr);
        } catch (...) {}
        return 1;
    }
}
