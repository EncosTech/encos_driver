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
}  // namespace
int main(int argc, char** argv) {
    if (argc != 3 || std::string(argv[1]) != "--control-fd" || std::string(argv[2]) != "3")
        return 2;
    using namespace encos::ethernet;
    constexpr int control = 3;
    try {
        Require(fcntl(control, F_SETFD, FD_CLOEXEC) == 0, "Protect broker control descriptor");
        int type = 0;
        socklen_t type_size = sizeof(type);
        Require(getsockopt(control, SOL_SOCKET, SO_TYPE, &type, &type_size) == 0 &&
                    type == SOCK_SEQPACKET,
                "Expected private socketpair");

        const auto request = ReceiveXdpMessage(control, XdpOp::Prepare, 0).request;
        const auto index = request.ifindex;
        encos::ethernet::XdpSession session;
        const auto path =
            std::filesystem::canonical("/proc/self/exe").parent_path() / "ethernet_xdp.bpf.o";
        session.OpenFile(request, path.string());

        SendXdpMessage(control, QueueList(index, session.QueueIds()));
        for (auto id : session.QueueIds()) {
            const int fds[]{session.SocketFd(id), session.MemoryFd(id)};
            SendXdpMessage(control, XdpMessage{XdpOp::Queue, index, id}, fds, 2);
        }
        ReceiveXdpMessage(control, XdpOp::Ready, index);
        session.Activate();
        SendXdpMessage(control, XdpMessage{XdpOp::Active, index});
        char end;
        while (recv(control, &end, 1, 0) < 0 && errno == EINTR) {}
        return 0;
    } catch (const std::exception& error) {
        XdpMessage reply{XdpOp::Error, 0};
        std::snprintf(reply.error, sizeof(reply.error), "%s", error.what());
        try {
            SendXdpMessage(control, reply);
        } catch (...) {}
        return 1;
    }
}
