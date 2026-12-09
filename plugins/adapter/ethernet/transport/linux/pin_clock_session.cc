// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <poll.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>

#include "external/json.hpp"
#include "tsn_clock.h"
#include "utils/fdBroker/file_capabilities.h"

extern char** environ;
namespace encos::ethernet {
namespace {
constexpr uint64_t kAnchorGap = 250000000;  // ns
uint64_t Now() {
    timespec t{};
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        throw std::system_error(errno, std::generic_category(), "Read monotonic time");
    return static_cast<uint64_t>(t.tv_sec) * 1000000000 + t.tv_nsec;
}

bool TrustedHelper(const std::filesystem::path& path) {
    if (!path.is_absolute() || path.lexically_normal() != path)
        return false;
    for (auto part = path; part != part.root_path(); part = part.parent_path()) {
        struct stat st {};
        if (lstat(part.c_str(), &st) != 0 || st.st_uid != 0 || (st.st_mode & 0022) ||
            (part == path ? !S_ISREG(st.st_mode) : !S_ISDIR(st.st_mode)))
            return false;
    }
    return true;
}

void EnsurePinPermissions(const std::string& helper, int phc) {
    const std::string device = "/dev/ptp" + std::to_string(phc);
    const bool readable = access(device.c_str(), R_OK) == 0;
    if (!readable && errno != EACCES)
        throw std::system_error(errno, std::generic_category(), "Access " + device);
    const std::vector<cap_value_t> required{CAP_NET_ADMIN, CAP_NET_RAW};
    if (readable && fd_broker::HasFileCapabilities(helper, required))
        return;
    const std::string index = std::to_string(phc);
    const char* args[]{"/usr/bin/pkexec", helper.c_str(), "--authorize-ptp", index.c_str(),
                       nullptr};
    pid_t child;
    const int error =
        posix_spawn(&child, args[0], nullptr, nullptr, const_cast<char* const*>(args), environ);
    if (error)
        throw std::system_error(error, std::generic_category(), "Authorize Ethernet PIN clock");
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("Ethernet PIN clock capability or PHC authorization failed");
    if (!fd_broker::HasFileCapabilities(helper, required) || access(device.c_str(), R_OK) != 0)
        throw std::runtime_error("Ethernet PIN clock permissions are missing after authorization");
}

nlohmann::json ReadClock(int fd, int flags) {
    std::array<char, 1024> buf{};
    ssize_t n;
    do {
        n = recv(fd, buf.data(), buf.size(), flags | MSG_TRUNC);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return nullptr;
    if (n <= 0 || static_cast<size_t>(n) > buf.size())
        throw std::runtime_error("Ethernet PIN clock session disconnected");
    return nlohmann::json::parse(buf.data(), buf.data() + n);
}
}  // namespace

std::string PinClockSession::InstalledHelper(const std::string& bundled) {
    if (TrustedHelper(bundled))
        return bundled;
    for (const auto* dir : {"/usr/libexec/encos", "/usr/local/libexec/encos"}) {
        const auto path = std::filesystem::path(dir) / "EthernetPinClockExecutable";
        if (TrustedHelper(path))
            return path.string();
    }
    throw std::runtime_error(
        "Install a trusted Ethernet PIN clock helper (ENCOS_ETHERNET_PIN_CAPABILITY_HELPER_V1)");
}

PinClockSession::PinClockSession(const std::string& helper, const std::string& interface, int phc,
                                 int udp) {
    const bool root = geteuid() == 0;
    const auto path = root && !helper.empty() ? helper : InstalledHelper(helper);
    if (!root)
        EnsurePinPermissions(path, phc);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair))
        throw std::system_error(errno, std::generic_category(), "Open PIN clock channel");
    fd_ = pair[0];
    try {
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attrs;
        int err = posix_spawn_file_actions_init(&actions);
        if (!err) {
            err = posix_spawn_file_actions_adddup2(&actions, pair[1], STDIN_FILENO);
            if (!err) {
                err = posix_spawnattr_init(&attrs);
                if (!err) {
                    err = posix_spawnattr_setflags(&attrs, POSIX_SPAWN_SETPGROUP);
                    if (!err) {
                        const char* args[]{path.c_str(), "--session-stdio", nullptr};
                        err = posix_spawn(&child_, path.c_str(), &actions, &attrs,
                                          const_cast<char* const*>(args), environ);
                    }
                    posix_spawnattr_destroy(&attrs);
                }
            }
            posix_spawn_file_actions_destroy(&actions);
        }
        close(pair[1]);
        if (err) {
            child_ = -1;
            throw std::system_error(err, std::generic_category(), "Start Ethernet PIN clock");
        }
        char marker = 'P';
        iovec io{&marker, 1};
        const int descriptor = udp;
        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(descriptor))> ancillary{};
        msghdr message{};
        message.msg_iov = &io;
        message.msg_iovlen = 1;
        message.msg_control = ancillary.data();
        message.msg_controllen = ancillary.size();
        auto* c = CMSG_FIRSTHDR(&message);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(descriptor));
        std::memcpy(CMSG_DATA(c), &descriptor, sizeof(descriptor));
        if (sendmsg(fd_, &message, MSG_NOSIGNAL) != 1)
            throw std::system_error(errno, std::generic_category(),
                                    "Send clock session descriptors");
        pollfd poller{fd_, POLLIN, 0};
        if (poll(&poller, 1, 60000) <= 0)
            throw std::runtime_error("Timed out starting Ethernet PIN clock");
        const auto ready = ReadClock(fd_, 0);
        if (ready.value("state", "") != "ready")
            throw std::runtime_error(ready.value("error", "PIN clock startup failed"));
        if (ready.at("interface") != interface ||
            ready.at("phc") != "/dev/ptp" + std::to_string(phc))
            throw std::runtime_error("PIN clock returned a different interface or PHC");
        const auto gm = ready.at("gm").get<std::string>();
        if (gm.size() != 16 || gm == "0000000000000000" ||
            gm.find_first_not_of("0123456789abcdef") != std::string::npos)
            throw std::runtime_error("Invalid PIN grandmaster identity");
        for (size_t i = 0; i < gm_.size(); ++i)
            gm_[i] = static_cast<uint8_t>(std::stoul(gm.substr(2 * i, 2), nullptr, 16));
    } catch (...) {
        Close();
        throw;
    }
}

PinClockSession::~PinClockSession() {
    Close();
}
void PinClockSession::Close() {
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
    if (child_ > 0) {
        while (waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {}
        child_ = -1;
    }
}

void PinClockSession::Flush(const Deliver& deliver) {
    for (const auto& s : pending_)
        deliver(s);
    pending_.clear();
    anchors_.clear();
}
void PinClockSession::Submit(const PinSample& sample, const Deliver& deliver) {
    if (anchors_.empty() || sample.gm_id != gm_ || anchors_.front().mono > sample.raw_ns.front()) {
        deliver(sample);
        return;
    }
    if (pending_.size() == 4096) {
        deliver(pending_.front());
        pending_.pop_front();
    }
    pending_.push_back(sample);
}
void PinClockSession::Settle(const Deliver& deliver, uint64_t now) {
    while (!pending_.empty()) {
        auto& s = pending_.front();
        const auto right = std::lower_bound(anchors_.begin(), anchors_.end(), s.raw_ns.back(),
                                            [](const Anchor& a, uint64_t time) {
                                                return a.mono < time;
                                            });
        if (right == anchors_.end() && now - s.raw_ns.back() < kAnchorGap)
            break;
        auto left = std::upper_bound(anchors_.begin(), anchors_.end(), s.raw_ns.front(),
                                     [](uint64_t time, const Anchor& a) {
                                         return time < a.mono;
                                     });
        if (right != anchors_.end() && left != anchors_.begin() && (--left)->mono < right->mono) {
            for (const size_t i : {0, 1, 6, 7}) {
                const auto delta = s.raw_ns[i] - left->mono;
                s.gm_ns[i] = left->phc + static_cast<uint64_t>(static_cast<__uint128_t>(delta) *
                                                               (right->phc - left->phc) /
                                                               (right->mono - left->mono));
                s.gm_valid |= 1U << i;
            }
        }
        deliver(s);
        pending_.pop_front();
    }
}
void PinClockSession::Poll(const Deliver& deliver) {
    if (fd_ < 0)
        return;
    try {
        while (true) {
            const auto row = ReadClock(fd_, MSG_DONTWAIT);
            if (row.is_null())
                break;
            if (row.at("state") != "anchor") {
                Flush(deliver);
                continue;
            }
            Anchor a{std::stoull(row.at("mono_ns").get<std::string>()),
                     std::stoull(row.at("phc_ns").get<std::string>()),
                     row.at("span_ns").get<uint64_t>()};
            if (!anchors_.empty()) {
                const auto& prior = anchors_.back();
                const auto elapsed = a.mono - prior.mono, ticks = a.phc - prior.phc;
                const auto tolerance = elapsed / 1000 + (a.span + prior.span + 1) / 2;
                if (a.mono <= prior.mono || a.phc <= prior.phc || elapsed > kAnchorGap ||
                    (ticks > elapsed ? ticks - elapsed : elapsed - ticks) > tolerance)
                    Flush(deliver);
            }
            if (a.span > 100000 || !a.phc) {
                Flush(deliver);
                continue;
            }
            anchors_.push_back(a);
            if (anchors_.size() > 128)
                anchors_.pop_front();
        }
    } catch (const std::exception& error) {
        fprintf(stderr, "PIN calibration unavailable: %s\n", error.what());
        close(fd_);
        fd_ = -1;
        Flush(deliver);
        return;
    }
    const auto now = Now();
    if (!anchors_.empty() && now - anchors_.back().mono > kAnchorGap)
        Flush(deliver);
    else
        Settle(deliver, now);
}
}  // namespace encos::ethernet
