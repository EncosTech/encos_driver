// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "xdp_bootstrap.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <net/if.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
namespace encos::ethernet {
RxQueues ValidateRxQueues(RxQueues ids) {
    std::sort(ids.begin(), ids.end());
    if (ids.empty() || ids.front() != 0)
        throw std::runtime_error("Missing AF_XDP RX queue 0");
    if (ids.back() >= ENCOS_XDP_MAX_QUEUES)
        throw std::runtime_error("Unsupported RX queue " + std::to_string(ids.back()) +
                                 " (expected 0-63)");
    if (std::adjacent_find(ids.begin(), ids.end()) != ids.end())
        throw std::runtime_error("Duplicate AF_XDP RX queue");
    return ids;
}
RxQueues ReadRxQueues(const std::string& name, unsigned index) {
    if (!index || name.size() >= IF_NAMESIZE || name.find('/') != std::string::npos ||
        name.find(char{}) != std::string::npos || if_nametoindex(name.c_str()) != index)
        throw std::runtime_error(name + ": missing or changed AF_XDP interface");
    RxQueues ids;
    const auto path = std::filesystem::path("/sys/class/net") / name / "queues";
    for (const auto& entry : std::filesystem::directory_iterator(path)) {
        const auto file = entry.path().filename().string();
        if (file.rfind("rx-", 0) != 0)
            continue;
        unsigned id = 0;
        const auto end = file.data() + file.size();
        const auto parsed = std::from_chars(file.data() + 3, end, id);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            throw std::runtime_error(name + ": invalid queue " + file);
        ids.push_back(id);
    }
    try {
        return ValidateRxQueues(std::move(ids));
    } catch (const std::exception& e) {
        throw std::runtime_error(name + ": " + e.what());
    }
}
void CheckRxQueues(const std::string& name, unsigned index, const RxQueues& expected) {
    if (ReadRxQueues(name, index) != expected)
        throw std::runtime_error(name + ": RX queues changed; recreate Ethernet adapter");
}
XdpFds::~XdpFds() {
    for (int fd : values)
        if (fd >= 0)
            close(fd);
}
XdpFds::XdpFds(XdpFds&& other) noexcept
    : values(std::exchange(other.values, std::array<int, 2>{-1, -1})) {}
XdpMessage QueueList(unsigned index, const RxQueues& ids) {
    XdpMessage packet{XdpOp::Manifest, index};
    if (ids.size() > packet.ids.size())
        throw std::runtime_error("Too many XDP queues");
    packet.count = static_cast<unsigned>(ids.size());
    std::copy(ids.begin(), ids.end(), packet.ids.begin());
    return packet;
}
namespace {
void WaitFor(int fd, short events, int timeout) {
    pollfd pending{fd, events, 0};
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(timeout);
    int result;
    do {
        result = poll(&pending, 1, timeout);
        timeout =
            static_cast<int>(duration_cast<milliseconds>(deadline - steady_clock::now()).count());
    } while (result < 0 && errno == EINTR && timeout > 0);
    if (result <= 0 || !(pending.revents & events))
        throw std::runtime_error("XDP broker timeout or control socket closed");
}
XdpMessage Receive(int control, XdpOp op, unsigned index, int timeout, XdpFds* out) {
    WaitFor(control, POLLIN, timeout);
    XdpMessage packet{XdpOp::Error, 0};
    iovec io{&packet, sizeof(packet)};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * 2)> ancillary{};
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = ancillary.data();
    msg.msg_controllen = ancillary.size();
    const auto bytes = recvmsg(control, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (bytes < 0)
        throw std::runtime_error("Receive XDP broker packet failed");
    // 截断的消息也可能已安装部分描述符，校验前先接管。
    XdpFds received;
    unsigned count = 0;
    for (auto* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
            continue;
        const auto n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < n; ++i) {
            int fd;
            std::memcpy(&fd, CMSG_DATA(c) + i * sizeof(fd), sizeof(fd));
            if (count < received.values.size())
                received.values[count] = fd;
            else
                close(fd);
            ++count;
        }
    }
    if (bytes != sizeof(packet) || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
        packet.version != XdpMessage::kVersion)
        throw std::runtime_error("Invalid XDP broker packet size or version");
    if (packet.op == XdpOp::Error)
        throw std::runtime_error(
            std::string(packet.error, strnlen(packet.error, sizeof(packet.error))));
    if (packet.op != op || packet.ifindex != index || count != (out ? 2U : 0U))
        throw std::runtime_error("Invalid XDP broker phase, interface or descriptors");
    if (out)
        std::swap(out->values, received.values);
    return packet;
}
}  // namespace
void SendXdpMessage(int control, const XdpMessage& packet, const int* fds, unsigned count) {
    WaitFor(control, POLLOUT, 5000);
    iovec io{const_cast<XdpMessage*>(&packet), sizeof(packet)};
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * 3)> ancillary{};
    if (count) {
        if (count > 3 || !fds)
            throw std::invalid_argument("Invalid descriptor list");
        msg.msg_control = ancillary.data();
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * count);
        auto* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * count);
        std::memcpy(CMSG_DATA(c), fds, sizeof(int) * count);
    }
    if (sendmsg(control, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) != sizeof(packet))
        throw std::runtime_error("Send XDP broker packet failed");
}
XdpMessage ReceiveXdpMessage(int control, XdpOp op, unsigned index, int timeout_ms) {
    return Receive(control, op, index, timeout_ms, nullptr);
}
void ReceiveQueueList(int control, unsigned index, const RxQueues& expected) {
    const auto packet = ReceiveXdpMessage(control, XdpOp::Manifest, index);
    if (packet.count > packet.ids.size() || packet.count != expected.size() ||
        !std::equal(expected.begin(), expected.end(), packet.ids.begin()))
        throw std::runtime_error("AF_XDP queue manifest mismatch");
}
XdpFds ReceiveQueue(int control, unsigned index, unsigned id) {
    XdpFds fds;
    const auto packet = Receive(control, XdpOp::Queue, index, 5000, &fds);
    if (packet.id != id)
        throw std::runtime_error("Unexpected AF_XDP queue ID");
    struct stat a {
    }, b{};
    if (fstat(fds.values[0], &a) || fstat(fds.values[1], &b) ||
        (a.st_dev == b.st_dev && a.st_ino == b.st_ino))
        throw std::runtime_error("Invalid or repeated AF_XDP descriptors");
    return fds;
}
}  // namespace encos::ethernet
