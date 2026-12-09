// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <linux/ethtool.h>
#include <linux/net_tstamp.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <sstream>
#include <stdexcept>
#include <sys/capability.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>

#include "pin_clock_index.h"
#include "pin_rx_coalescing.h"
#include "tsn_gate_kernel.h"
#include "utils/fdBroker/file_capabilities.h"

namespace encos::ethernet::tsn {
namespace {
using Json = nlohmann::json;
using Wall = std::chrono::steady_clock;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
volatile sig_atomic_t cancelled = 0;

void Stop(int) {
    cancelled = 1;
}

int Check(int value, const std::string& operation) {
    if (value == -1)
        throw std::system_error(errno, std::generic_category(), operation);
    return value;
}

struct Fd {
    int fd;
    explicit Fd(int descriptor) : fd(descriptor) {}
    ~Fd() {
        close(fd);
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

bool EnablePtpChildCapabilities() {
    constexpr unsigned mask = (1U << CAP_NET_ADMIN) | (1U << CAP_NET_RAW);
    __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
    __user_cap_data_struct data[2]{};
    if (syscall(SYS_capget, &header, data) != 0 || (data[0].permitted & mask) != mask)
        return false;
    data[0].inheritable = mask;
    data[1].inheritable = 0;
    return syscall(SYS_capset, &header, data) == 0 &&
           prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) == 0 &&
           prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_NET_ADMIN, 0, 0) == 0 &&
           prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_NET_RAW, 0, 0) == 0;
}

void AuthorizePinClock(const char* index) {
    if (geteuid() != 0)
        throw std::runtime_error("Configuring PIN clock permissions requires root");
    int phc = -1;
    const char* end = index + std::strlen(index);
    const auto parsed = std::from_chars(index, end, phc);
    if (parsed.ec != std::errc{} || parsed.ptr != end || phc < 0)
        throw std::invalid_argument("Invalid PTP hardware clock index");

    const std::string path = "/dev/ptp" + std::to_string(phc);
    const Fd device(Check(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW), "Open " + path));
    struct stat info {};
    Check(fstat(device.fd, &info), "Identify PTP device");
    if (!S_ISCHR(info.st_mode))
        throw std::runtime_error("Expected a PTP character device");

    const Fd executable(Check(open("/proc/self/exe", O_RDONLY | O_CLOEXEC), "Open PIN executable"));
    auto caps = cap_from_text("cap_net_admin,cap_net_raw+ep");
    if (!caps)
        throw std::runtime_error("Build PIN clock capabilities");
    const int result = cap_set_fd(executable.fd, caps);
    const int error = errno;
    cap_free(caps);
    if (result != 0)
        throw std::system_error(error, std::generic_category(), "Set PIN clock capabilities");
    Check(fchmod(device.fd, (info.st_mode & 07777) | S_IRUSR | S_IRGRP | S_IROTH),
          "Allow reading " + path);
}

std::string Token(const fs::path& p) {
    std::ifstream file(p);
    std::string value;
    file >> value;
    return value;
}

void Send(int fd, const Json& object) {
    auto data = object.dump();
    const auto rc = send(fd, data.data(), data.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return;
    Check(rc, "Send clock data");
}

std::string Property(const std::string& response, const char* key) {
    std::istringstream lines(response);
    for (std::string line; std::getline(lines, line);) {
        std::istringstream fields(line);
        std::string name, value;
        if (fields >> name >> value && name == key)
            return value;
    }
    throw std::runtime_error(std::string("Missing linuxptp field ") + key);
}

// A management query may return one PORT_PROPERTIES_NP response per physical port.
std::string MasterPort(const std::string& reply, const std::string& dev) {
    const std::string marker = "RESPONSE MANAGEMENT PORT_PROPERTIES_NP";
    for (auto pos = reply.find(marker); pos != std::string::npos;) {
        const auto next = reply.find(marker, pos + marker.size());
        const auto port = reply.substr(pos, next - pos);
        if (Property(port, "interface") == dev && Property(port, "portState") == "MASTER" &&
            Property(port, "timestamping") == "HARDWARE")
            return Property(port, "portIdentity");
        pos = next;
    }
    throw std::runtime_error("No hardware-timestamped gPTP master on " + dev);
}

std::string GmIdentity(std::string value) {
    value.erase(std::remove(value.begin(), value.end(), '.'), value.end());
    if (value.size() != 16 ||
        value.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        throw std::runtime_error("Invalid linuxptp clock identity");
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    return value;
}

bool Finishing(int fd, int ms) {
    pollfd item{fd, POLLIN, 0};
    int rc;
    do {
        rc = poll(&item, 1, ms);
    } while (rc < 0 && errno == EINTR && !cancelled);
    if (cancelled)
        throw std::runtime_error("Clock service stopped");
    Check(rc, "Wait for measurement owner");
    return item.revents != 0;
}

class Device {
public:
    Device(std::string name, unsigned index, int udp)
        : name_(std::move(name)),
          index_(index),
          sock_(udp),
          phc_(PinClockIndex(sock_.fd, name_)),
          path_("/dev/ptp" + std::to_string(phc_)),
          clock_(Check(open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW), "Open " + path_)) {
        struct stat info {};
        Check(fstat(clock_.fd, &info), "Identify PTP device");
        if (!S_ISCHR(info.st_mode) || if_nametoindex(name_.c_str()) != index_)
            throw std::runtime_error("Invalid measurement device");
    }

    bool Same() const {
        return if_nametoindex(name_.c_str()) == index_ && PinClockIndex(sock_.fd, name_) == phc_;
    }
    bool IsRtl8125B() const {
        const auto device = fs::path("/sys/class/net") / name_ / "device";
        std::error_code ec;
        return Token(device / "vendor") == "0x10ec" && Token(device / "device") == "0x8125" &&
               Token(device / "revision") == "0x05" &&
               fs::read_symlink(device / "driver", ec).filename() == "r8125" &&
               Token("/sys/module/r8125/version") == "9.018.00-NAPI-DASH-PTP";
    }

    bool IsIgcAt100Mbps() const {
        ethtool_cmd link{};
        link.cmd = ETHTOOL_GSET;
        return IsIgc() && Ioctl(SIOCETHTOOL, &link) == 0 && ethtool_cmd_speed(&link) == SPEED_100;
    }

    bool Coalescing(ethtool_coalesce& config) const {
        return if_nametoindex(name_.c_str()) == index_ && IsIgc() &&
               Ioctl(SIOCETHTOOL, &config) == 0;
    }

    int Ioctl(unsigned long command, void* data) const {
        ifreq req{};
        if (name_.size() >= sizeof(req.ifr_name))
            throw std::runtime_error("Interface name too long");
        std::memcpy(req.ifr_name, name_.c_str(), name_.size() + 1);
        req.ifr_data = static_cast<char*>(data);
        return ioctl(sock_.fd, command, &req);
    }

    uint32_t PtpControl(std::optional<uint32_t> value = {}) const {
        // The only vendor command allowed is a 16-bit access to this revision's PTP_CTL.
        uint32_t request[]{value ? 19u : 18u, 0xe400, 2, value.value_or(0)};
        Check(Ioctl(SIOCDEVPRIVATE + 1, request), "Access RTL8125B PTP_CTL");
        return request[3];
    }

    Json Sample() const {
        const auto phc_clock = static_cast<clockid_t>((~static_cast<unsigned>(clock_.fd) << 3) | 3);
        int64_t span = std::numeric_limits<int64_t>::max(), mid = 0, phc = 0;
        for (int i = 0; i < 5; ++i) {
            const auto before = Ns(CLOCK_MONOTONIC);
            const auto device = Ns(phc_clock);
            const auto after = Ns(CLOCK_MONOTONIC);
            if (after - before < span) {
                span = after - before;
                mid = before + span / 2;
                phc = device;
            }
        }
        return {{"state", "anchor"},
                {"mono_ns", std::to_string(mid)},
                {"phc_ns", std::to_string(phc)},
                {"span_ns", span}};
    }

    const std::string& Name() const {
        return name_;
    }
    const std::string& Path() const {
        return path_;
    }

private:
    std::string name_;
    unsigned index_;
    Fd sock_;
    int phc_;
    std::string path_;
    Fd clock_;

    bool IsIgc() const {
        ethtool_drvinfo info{};
        info.cmd = ETHTOOL_GDRVINFO;
        return Ioctl(SIOCETHTOOL, &info) == 0 &&
               std::memcmp(info.driver, "igc", sizeof("igc")) == 0;
    }

    static int64_t Ns(clockid_t id) {
        timespec ts{};
        Check(clock_gettime(id, &ts), "Read clock for PIN measurement");
        return ts.tv_sec * INT64_C(1000000000) + ts.tv_nsec;
    }
};

struct Directory {
    char path[64] = "/tmp/encos-pin-XXXXXX";
    Directory() {
        if (!mkdtemp(path))
            Check(-1, "Create private linuxptp directory");
    }
    ~Directory() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

bool RootProcess(const fs::path& proc) {
    // 普通用户无法读取其他用户的 exe 链接，但可以从 status 校验进程 UID。
    std::ifstream status(proc / "status");
    for (std::string line; std::getline(status, line);) {
        if (line.rfind("Uid:", 0) == 0) {
            std::istringstream ids(line.substr(4));
            uid_t real, effective;
            return (ids >> real >> effective) && real == 0 && effective == 0;
        }
    }
    return false;
}

std::string ExistingPtp4l(const std::string& interface) {
    for (const auto& entry : fs::directory_iterator("/proc")) {
        const auto name = entry.path().filename().string();
        if (name.find_first_not_of("0123456789") != std::string::npos ||
            Token(entry.path() / "comm") != "ptp4l" || !RootProcess(entry.path()))
            continue;
        std::ifstream file(entry.path() / "cmdline", std::ios::binary);
        bool matched = false;
        std::string address = "/run/ptp4l";
        for (std::string arg; std::getline(file, arg, '\0');) {
            if (arg == "-i" && std::getline(file, arg, '\0'))
                matched |= arg == interface;
            else if (arg == "--uds_address")
                std::getline(file, address, '\0');
            else if (arg.rfind("--uds_address=", 0) == 0)
                address = arg.substr(14);
        }
        if (matched)
            return address;
    }
    // 常规系统服务也可以仅通过配置文件指定接口。
    std::error_code ec;
    return fs::is_socket("/run/ptp4l", ec) ? "/run/ptp4l" : "";
}

class Sync {
public:
    explicit Sync(Device& device) : dev_(device), client_(std::string(dir_.path) + "/pmc") {}

    void Start(int fd) {
        server_ = ExistingPtp4l(dev_.Name());
        if (!server_.empty()) {
            const fs::path path(server_);
            if (!path.is_absolute() || path.lexically_normal() != path)
                throw std::runtime_error("Invalid ptp4l socket path");
            for (auto dir = path.parent_path(); dir != dir.root_path(); dir = dir.parent_path()) {
                struct stat st {};
                Check(lstat(dir.c_str(), &st), "Inspect ptp4l socket directory");
                if (!S_ISDIR(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0022))
                    throw std::runtime_error("Untrusted ptp4l socket directory");
            }
            struct stat endpoint {};
            Check(lstat(server_.c_str(), &endpoint), "Find existing ptp4l management socket");
            if (!S_ISSOCK(endpoint.st_mode) || endpoint.st_uid != 0)
                throw std::runtime_error(
                    "Existing ptp4l management socket is not a trusted system socket");
            Check(access(server_.c_str(), W_OK),
                  "Access existing ptp4l management socket " + server_);
        } else {
            server_ = std::string(dir_.path) + "/ptp";
            hwtstamp_config config{};
            if (dev_.Ioctl(SIOCGHWTSTAMP, &config) == 0)
                original_hw_ = config;
            else
                std::cerr << dev_.Name()
                          << ": driver does not expose previous timestamp filter settings\n";
            const auto ro = server_ + "-ro";
            const bool rtl = dev_.IsRtl8125B();
            const auto parent = getpid();
            pid_ = Check(fork(), "Start ptp4l");
            if (!pid_) {
                if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0 || getppid() != parent ||
                    (geteuid() != 0 && !EnablePtpChildCapabilities()))
                    _exit(126);
                execl("/usr/sbin/ptp4l", "ptp4l", "-H", "-2", "-P", "-i", dev_.Name().c_str(),
                      "--serverOnly", "1", "--free_running", "1", "--transportSpecific", "1",
                      "--ptp_dst_mac", "01:80:C2:00:00:0E", "--gmCapable", "1",
                      "--logAnnounceInterval", "0", "--logSyncInterval", "-3",
                      "--syncReceiptTimeout", "3", "--neighborPropDelayThresh",
                      rtl ? "5000" : "800", "--min_neighbor_prop_delay", "-20000000",
                      "--assume_two_step", "1", "--path_trace_enabled", "1", "--follow_up_info",
                      "1", "--uds_address", server_.c_str(), "--uds_ro_address", ro.c_str(), "-q",
                      nullptr);
                _exit(127);
            }
        }
        const auto deadline = Wall::now() + 30s;
        for (;;) {
            if (Finishing(fd, 0))
                throw std::runtime_error("Clock client disconnected during synchronization");
            if (pid_ > 0 && waitpid(pid_, nullptr, WNOHANG) == pid_) {
                pid_ = -1;
                throw std::runtime_error("ptp4l exited during Ethernet clock startup");
            }
            try {
                port_ = MasterPort(Query("GET PORT_PROPERTIES_NP"), dev_.Name());
                break;
            } catch (const std::exception& error) {
                if (Wall::now() >= deadline)
                    throw std::runtime_error("Waiting for hardware gPTP MASTER: " +
                                             std::string(error.what()));
            }
            if (Finishing(fd, 200))
                throw std::runtime_error("Clock client disconnected during synchronization");
        }
        gm_ = GmIdentity(port_.substr(0, port_.find('-')));
        {
            if (Property(Query("GET PORT_DATA_SET", port_), "delayMechanism") != "2" ||
                GmIdentity(Property(Query("GET PARENT_DATA_SET"), "grandmasterIdentity")) != gm_)
                throw std::runtime_error("Existing ptp4l must be the local P2P grandmaster");
        }
        if (dev_.IsRtl8125B()) {
            const auto prior = dev_.PtpControl();
            if (prior != 0x10ff && prior != 0x107f)
                throw std::runtime_error(
                    "Unexpected RTL8125B PTP_CTL; clock configuration unchanged");
            const int limit = std::stoi(
                Property(Query("GET PORT_DATA_SET_NP", port_), "neighborPropDelayThresh"));
            if (limit < 5000) {
                original_limit_ = limit;
                Threshold(5000);
            }
            if (prior != 0x107f) {
                original_ctl_ = prior;
                dev_.PtpControl(0x107f);
            }
            if (dev_.PtpControl() != 0x107f)
                throw std::runtime_error("RTL8125B PTP_CTL readback failed");
        }
        if (dev_.IsIgcAt100Mbps()) {
            const auto result = rx_coalescing_.Enable([this](ethtool_coalesce& config) {
                return dev_.Coalescing(config);
            });
            if (result == PinRxCoalescing::Result::Applied)
                std::cerr << dev_.Name() << ": PIN session set igc rx-usecs to 20\n";
            if (result == PinRxCoalescing::Result::Unverified)
                std::cerr << dev_.Name() << ": cannot verify PIN RX interrupt moderation\n";
        }
    }

    bool Synchronized() {
        if (!dev_.Same() || MasterPort(Query("GET PORT_PROPERTIES_NP"), dev_.Name()) != port_ ||
            GmIdentity(Property(Query("GET PARENT_DATA_SET"), "grandmasterIdentity")) != gm_)
            return false;
        if (dev_.IsRtl8125B()) {
            const auto ctl = dev_.PtpControl();
            if (ctl == 0x10ff) {
                if (!original_ctl_)
                    original_ctl_ = ctl;
                dev_.PtpControl(0x107f);
            }
            if (dev_.PtpControl() != 0x107f)
                return false;
            const auto limit = std::stoi(
                Property(Query("GET PORT_DATA_SET_NP", port_), "neighborPropDelayThresh"));
            if (limit < 5000) {
                if (!original_limit_)
                    original_limit_ = limit;
                Threshold(5000);
            }
        }
        return Capable();
    }

    const std::string& Gm() const {
        return gm_;
    }

    void Close() {
        std::string errors;
        auto restore = [&](auto operation) {
            try {
                operation();
            } catch (const std::exception& error) {
                errors += std::string(" / ") + error.what();
            }
        };
        if (original_ctl_)
            restore([&] {
                if (!dev_.Same() || !dev_.IsRtl8125B())
                    throw std::runtime_error("Cannot restore PTP_CTL on changed device");
                const auto current = dev_.PtpControl();
                if (current != 0x107f && current != *original_ctl_)
                    throw std::runtime_error("PTP_CTL changed outside the measurement session");
                dev_.PtpControl(*original_ctl_);
                if (dev_.PtpControl() != *original_ctl_)
                    throw std::runtime_error("Cannot restore original PTP_CTL");
            });
        if (original_limit_ && pid_ != -1)
            restore([&] {
                const auto now = std::stoi(
                    Property(Query("GET PORT_DATA_SET_NP", port_), "neighborPropDelayThresh"));
                if (now == *original_limit_)
                    return;
                if (now != 5000)
                    throw std::runtime_error(
                        "Pdelay threshold changed outside the measurement session");
                Threshold(*original_limit_);
            });
        if (pid_ > 0) {
            kill(pid_, SIGTERM);
            const auto deadline = Wall::now() + 3s;
            while (waitpid(pid_, nullptr, WNOHANG) == 0) {
                if (Wall::now() >= deadline) {
                    kill(pid_, SIGKILL);
                    while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
                    break;
                }
                std::this_thread::sleep_for(20ms);
            }
        }
        if (original_hw_)
            restore([&] {
                if (!dev_.Same())
                    throw std::runtime_error("Cannot restore timestamp filter on changed device");
                Check(dev_.Ioctl(SIOCSHWTSTAMP, &*original_hw_), "Restore timestamp filters");
            });
        if (!rx_coalescing_.Restore([this](ethtool_coalesce& config) {
                return dev_.Coalescing(config);
            }))
            errors += " / Cannot restore PIN RX interrupt moderation";
        if (!errors.empty())
            throw std::runtime_error("Clock cleanup failed" + errors);
    }

private:
    Device& dev_;
    Directory dir_;
    std::string client_;
    std::string server_, port_, gm_;
    pid_t pid_ = 0;  // 0 = reused, positive = owned, -1 = owned and reaped
    std::optional<int> original_limit_;
    std::optional<uint32_t> original_ctl_;
    std::optional<hwtstamp_config> original_hw_;
    PinRxCoalescing rx_coalescing_;

    std::string Query(const std::string& request, const std::string& target = {}) const {
        std::vector<std::string> args{"/usr/sbin/pmc", "-u", "-b",   "0", "-t", "1", "-s",
                                      server_,         "-i", client_};
        if (!target.empty())
            args.push_back("TARGET " + target);
        args.push_back(request);
        const auto reply = RunCommand(args);
        if (reply.find("RESPONSE MANAGEMENT ") == std::string::npos)
            throw std::runtime_error("No linuxptp management response to " + request);
        return reply;
    }
    bool Capable() const {
        return Property(Query("GET PORT_DATA_SET_NP", port_), "asCapable") == "1";
    }
    void Threshold(int ns) const {
        const auto reply = Query(
            "SET PORT_DATA_SET_NP neighborPropDelayThresh " + std::to_string(ns) + " asCapable 0",
            port_);
        if (std::stoi(Property(reply, "neighborPropDelayThresh")) != ns)
            throw std::runtime_error("Cannot verify Pdelay threshold");
    }
};

void Hold(int fd) {
    // 从当前 adapter 获取内核套接字。接口名称、索引与硬件时钟均由内核确定。
    char marker = 0;
    iovec io{&marker, 1};
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int))> ancillary{};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = ancillary.data();
    message.msg_controllen = ancillary.size();
    if (recvmsg(fd, &message, MSG_CMSG_CLOEXEC) != 1 || marker != 'P' ||
        (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)))
        throw std::runtime_error("Missing Ethernet session descriptors");
    auto* c = CMSG_FIRSTHDR(&message);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
        c->cmsg_len != CMSG_LEN(sizeof(int)))
        throw std::runtime_error("Invalid Ethernet session descriptors");
    int udp;
    std::memcpy(&udp, CMSG_DATA(c), sizeof(udp));
    char interface[IF_NAMESIZE]{};
    uint32_t udp_index = 0;
    int type = 0;
    socklen_t size = sizeof(type);
    if (getsockopt(udp, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_DGRAM ||
        getsockopt(udp, IPPROTO_IP, IP_UNICAST_IF, &udp_index, &size) ||
        !if_indextoname(ntohl(udp_index), interface))
        throw std::runtime_error("Invalid Ethernet interface control socket");
    Device dev(interface, ntohl(udp_index), udp);
    Sync sync(dev);
    try {
        sync.Start(fd);
        Send(
            fd,
            {{"state", "ready"}, {"gm", sync.Gm()}, {"interface", interface}, {"phc", dev.Path()}});
        bool valid = false;
        auto next_check = Wall::now();
        std::future<bool> check;
        do {
            if (check.valid() && check.wait_for(0ms) == std::future_status::ready) {
                valid = check.get();
                next_check = Wall::now() + 500ms;
            }
            if (!check.valid() && Wall::now() >= next_check)
                check = std::async(std::launch::async, [&sync] {
                    try {
                        return sync.Synchronized();
                    } catch (const std::exception&) {
                        return false;
                    }
                });
            if (valid)
                Send(fd, dev.Sample());
            else
                Send(fd, {{"state", "unlocked"}});
        } while (!Finishing(fd, 50));
    } catch (...) {
        sync.Close();
        throw;
    }
    sync.Close();
}
}  // namespace
}  // namespace encos::ethernet::tsn

int main(int argc, char** argv) {
    using namespace encos::ethernet::tsn;
    if (argc == 3 && std::string(argv[1]) == "--authorize-ptp") {
        try {
            AuthorizePinClock(argv[2]);
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "Ethernet PIN clock: " << error.what() << std::endl;
            return 1;
        }
    }
    if (argc != 2 || std::string(argv[1]) != "--session-stdio")
        return 2;
    try {
        auto caps = cap_get_proc();
        const bool authorized =
            encos::fd_broker::HasCapabilities(caps, {CAP_NET_ADMIN, CAP_NET_RAW});
        if (caps)
            cap_free(caps);
        if (!authorized)
            throw std::runtime_error("Ethernet PIN clock requires CAP_NET_ADMIN and CAP_NET_RAW");
        int type = 0;
        socklen_t size = sizeof(type);
        if (getsockopt(STDIN_FILENO, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_SEQPACKET)
            throw std::runtime_error("Expected the adapter's private control channel");
        Check(fcntl(STDIN_FILENO, F_SETFD, FD_CLOEXEC), "Protect clock session descriptor");
        struct sigaction action {};
        action.sa_handler = Stop;
        sigemptyset(&action.sa_mask);
        Check(sigaction(SIGTERM, &action, nullptr), "Install clock shutdown handler");
        Check(sigaction(SIGINT, &action, nullptr), "Install clock interrupt handler");
        Hold(STDIN_FILENO);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Ethernet PIN clock: " << error.what() << std::endl;
        try {
            Send(STDIN_FILENO, {{"state", "error"}, {"error", error.what()}});
        } catch (...) {}
        return 1;
    }
}
