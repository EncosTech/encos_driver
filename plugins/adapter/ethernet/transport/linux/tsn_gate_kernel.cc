// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "tsn_gate_kernel.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <linux/capability.h>
#include <net/if.h>
#include <poll.h>
#include <set>
#include <signal.h>
#include <sstream>
#include <stdexcept>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace encos::ethernet::tsn {
namespace {
using Args = std::vector<std::string>;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr char kRoot[] = "e8c0:";
constexpr char kMap[] = "tc 2 map 0 1 0 0 0 0 0 0 0 0 0 0 0 0 0 0";

struct Pipe {
    int fd[2]{-1, -1};
    Pipe() {
        if (pipe2(fd, O_CLOEXEC) < 0)
            throw std::system_error(errno, std::generic_category(), "Create command pipe");
    }
    ~Pipe() {
        for (int f : fd)
            if (f >= 0)
                close(f);
    }
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
};

// 只能继承标准输入输出。监听、网口锁和客户端套接字均须具有 CLOEXEC。
void ChildExec(const std::vector<char*>& args, const Pipe& out, const Pipe& err) {
    if (dup2(out.fd[1], STDOUT_FILENO) < 0 || dup2(err.fd[1], STDERR_FILENO) < 0)
        _exit(126);
    char locale[] = "LC_ALL=C", path[] = "PATH=/usr/sbin:/usr/bin";
    char* const env[]{locale, path, nullptr};
    // tc/ip 在 exec 后只继承本次网络配置所需的权限，且使用固定环境。
    if (geteuid() != 0 &&
        (strcmp(args[0], "/usr/sbin/tc") == 0 || strcmp(args[0], "/usr/sbin/ip") == 0)) {
        __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
        __user_cap_data_struct data[2]{};
        if (syscall(SYS_capget, &header, data) != 0)
            _exit(126);
        constexpr unsigned bit = 1U << CAP_NET_ADMIN;
        if (data[0].permitted & bit) {
            data[0].inheritable = bit;
            data[1].inheritable = 0;
            if (syscall(SYS_capset, &header, data) != 0 ||
                prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) != 0 ||
                prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, CAP_NET_ADMIN, 0, 0) != 0)
                _exit(126);
        }
    }
    execve(args[0], args.data(), env);
    _exit(127);
}

void Collect(pollfd& event, std::string& output) {
    if (!event.revents)
        return;
    char buf[8192];
    const ssize_t size = read(event.fd, buf, sizeof(buf));
    if (size < 0 && errno == EINTR)
        return;
    if (size < 0)
        throw std::system_error(errno, std::generic_category(), "Read command output");
    if (size == 0) {
        event.fd = -1;
    } else {
        if (output.size() + static_cast<size_t>(size) > 2 * 1024 * 1024)
            throw std::runtime_error("Command output exceeds limit");
        output.append(buf, static_cast<size_t>(size));
    }
}

const GateKernel linux_kernel;

Json Rows(const std::string& output) {
    auto rows = Json::parse(output);
    if (!rows.is_array())
        throw std::runtime_error("Expected tc to return an array");
    return rows;
}

int SysValue(const std::string& interface, const char* name) {
    auto path = std::filesystem::path("/sys/class/net") / interface / name;
    int value;
    if (!(std::ifstream(path) >> value))
        throw std::runtime_error("Cannot read " + path.string());
    return value;
}

auto Schedule(const GateProfile& profile) {
    const int64_t period = profile.period_us, bp = profile.motor_window_bp;
    const int64_t guard = profile.guard_us, phase = profile.phase_us;
    const auto cycle = period * 1000;
    const auto width = cycle * bp / 10000;
    const auto closed = guard * 1000 + width;
    const auto start = ((phase - guard) * 1000 + cycle) % cycle;
    const std::set<int64_t> edges{0, start, (start + closed) % cycle, cycle};
    std::vector<std::pair<unsigned, uint32_t>> slots;
    for (auto a = edges.begin(), b = std::next(a); b != edges.end(); ++a, ++b) {
        slots.emplace_back((*a - start + cycle) % cycle < closed ? 2u : 3u,
                           static_cast<uint32_t>(*b - *a));
    }
    return slots;
}

void StripCounters(Json& value) {
    static const std::set<std::string> volatile_fields{
        "installed", "lastuse", "used",   "firstused", "expires", "lastused",
        "firstuse",  "stats",   "stats2", "ref",       "bind",    "refcnt"};
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end();) {
            if (volatile_fields.count(it.key()))
                it = value.erase(it);
            else
                StripCounters((it++).value());
        }
    } else if (value.is_array()) {
        for (auto& item : value)
            StripCounters(item);
    }
}

Json RootTree(Json qdiscs) {
    qdiscs.erase(std::remove_if(qdiscs.begin(), qdiscs.end(),
                                [](const Json& q) {
                                    return q.value("kind", std::string{}) == "clsact";
                                }),
                 qdiscs.end());
    StripCounters(qdiscs);
    return qdiscs;
}

Json InstalledFilter(const Json& rows, unsigned priority) {
    auto selected = Json::array();
    for (const auto& r : rows)
        if (r.value("pref", 0u) == priority && r.value("chain", 0u) == 0 && r.contains("options") &&
            r.at("options").value("handle", 0u) == 0xe800 + priority)
            selected.push_back(r);
    return selected;
}
// 读回签名失败时，仍可通过本会话写在 action 上的 cookie 识别过滤器。
bool HasCookie(const Json& rows, const std::string& cookie) {
    for (const auto& row : rows) {
        if (!row.contains("options"))
            continue;  // tc 同时列出不含规则的协议表头。
        bool owned = false;
        for (const auto& action : row.at("options").value("actions", Json::array()))
            owned |= action.value("cookie", std::string{}) == cookie;
        if (!owned)
            return false;
    }
    return std::any_of(rows.begin(), rows.end(), [](const Json& row) {
        return row.contains("options");
    });
}
}  // namespace

std::string RunCommand(const std::vector<std::string>& argv) {
    if (argv.empty() || argv.front().empty() || argv.front()[0] != '/')
        throw std::invalid_argument("Expected an absolute command path");
    std::vector<char*> args;
    for (const auto& arg : argv)
        args.push_back(const_cast<char*>(arg.c_str()));
    args.push_back(nullptr);
    Pipe out, err;
    const pid_t pid = fork();
    if (pid < 0)
        throw std::system_error(errno, std::generic_category(), "Start command");
    if (pid == 0)
        ChildExec(args, out, err);
    close(out.fd[1]);
    close(err.fd[1]);
    out.fd[1] = err.fd[1] = -1;
    std::array<pollfd, 2> io{{{out.fd[0], POLLIN, 0}, {err.fd[0], POLLIN, 0}}};
    std::string output, diagnostic;
    int status = 0;
    bool exited = false;
    try {
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (io[0].fd >= 0 || io[1].fd >= 0 || !exited) {
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                    .count();
            if (ms < 0)
                throw std::runtime_error(argv.front() + " timed out");
            if (io[0].fd >= 0 || io[1].fd >= 0) {
                if (poll(io.data(), io.size(), static_cast<int>(ms + 1)) < 0) {
                    if (errno == EINTR)
                        continue;
                    throw std::system_error(errno, std::generic_category(), "Poll command");
                }
                Collect(io[0], output);
                Collect(io[1], diagnostic);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!exited) {
                const auto reaped = waitpid(pid, &status, WNOHANG);
                if (reaped < 0 && errno != EINTR)
                    throw std::system_error(errno, std::generic_category(), "Wait for command");
                exited = reaped == pid;
            }
        }
    } catch (...) {
        if (!exited) {
            kill(pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
        throw;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        std::string command;
        for (const auto& arg : argv)
            command += (command.empty() ? "" : " ") + arg;
        throw std::runtime_error(command + ": " +
                                 (diagnostic.empty() ? "command failed" : diagnostic));
    }
    return output;
}

static std::string CompatibilityDevice(unsigned index) {
    return "encbg" + std::to_string(index);
}

void CheckInactive(const std::string& interface) {
    if (if_nametoindex(CompatibilityDevice(if_nametoindex(interface.c_str())).c_str()))
        throw std::runtime_error("An existing compatibility gate device needs inspection");
    for (const auto& q :
         Rows(RunCommand({"/usr/sbin/tc", "-j", "qdisc", "show", "dev", interface})))
        if (q.at("kind") == "taprio")
            throw std::runtime_error(
                "TAPRIO exists outside this adapter; its owner must release it");
}

std::string GateKernel::Run(const Args& args) const {
    return RunCommand(args);
}
bool GateKernel::SingleQueue(const std::string& dev) const {
    const auto sys = std::filesystem::path("/sys/class/net") / dev;
    if (!std::filesystem::exists(sys / "device"))
        throw std::invalid_argument("This profile requires a physical Ethernet link");
    std::set<std::string> queues;
    for (const auto& entry : std::filesystem::directory_iterator(sys / "queues")) {
        auto name = entry.path().filename().string();
        if (name.rfind("tx-", 0) == 0)
            queues.insert(std::move(name));
    }
    if (queues == std::set<std::string>{"tx-0"})
        return true;
    if (!queues.count("tx-0") || !queues.count("tx-1"))
        throw std::invalid_argument("Cannot identify usable Ethernet TX queues");
    return false;
}

void from_json(const Json& request, GateProfile& profile) {
    const auto phase = request.find("phase_us");
    if (!request.is_object() || request.size() != (phase == request.end() ? 6U : 7U))
        throw std::runtime_error("Invalid TSN on request fields");
    const auto number = [&](const char* key, uint32_t maximum) {
        const auto& value = request.at(key);
        if (!value.is_number_integer() || value.get<uint64_t>() > maximum)
            throw std::runtime_error(std::string("Invalid TSN integer: ") + key);
        return value.get<uint32_t>();
    };
    GateProfile parsed;
    request.at("interface").get_to(parsed.interface);
    parsed.port = number("port", 65535);
    parsed.period_us = number("period_us", 1000000);
    parsed.motor_window_bp = number("motor_window_bp", 9999);
    parsed.guard_us = number("guard_us", parsed.period_us);
    if (phase != request.end() && !phase->is_null())
        parsed.phase_us = number("phase_us", parsed.period_us);
    const uint64_t cycle_ns = uint64_t(parsed.period_us) * 1000;
    const uint64_t width_ns = cycle_ns * parsed.motor_window_bp / 10000;
    if (!parsed.port || parsed.phase_us >= parsed.period_us || !width_ns ||
        width_ns + parsed.guard_us * 1000 >= cycle_ns)
        throw std::runtime_error("Invalid port, period, motor window, guard or phase");
    const auto& gateways = request.at("gateways");
    if (!gateways.is_array() || gateways.empty() || gateways.size() > 254)
        throw std::runtime_error("Invalid TSN gateways");
    for (const auto& gateway : gateways) {
        const auto& addr = gateway.get_ref<const std::string&>();
        in_addr address{};
        if (addr.find('\0') != std::string::npos || inet_pton(AF_INET, addr.c_str(), &address) != 1)
            throw std::runtime_error("Invalid gateway IPv4 address");
        parsed.gateways.insert(addr);
    }
    profile = std::move(parsed);
}

Gate::Gate(const Json& request) : Gate(request, linux_kernel) {}
Gate::Gate(const Json& request, const GateKernel& kernel)
    : kernel_(kernel),
      profile_(request.get<GateProfile>()),
      ifindex_(if_nametoindex(profile_.interface.c_str())) {
    if (!ifindex_)
        throw std::runtime_error("Cannot find TSN interface " + profile_.interface);
    link_mbps_ = SysValue(profile_.interface, "speed");
    single_queue_ = kernel_.SingleQueue(profile_.interface);
    std::ostringstream cookie;
    cookie << std::hex << std::setfill('0') << std::setw(8) << getpid() << std::setw(16)
           << static_cast<uint64_t>(Clock::now().time_since_epoch().count());
    cookie_ = cookie.str();
    schedule_device_ = single_queue_ ? CompatibilityDevice(ifindex_) : profile_.interface;
    if (single_queue_)
        return_device_ = "encbr" + std::to_string(ifindex_);
    if (link_mbps_ <= 0)
        throw std::invalid_argument(
            "This profile requires a physical Ethernet link with an active line rate");
    schedule_ = Schedule(profile_);
}

Json Gate::Spec() const {
    Json result = profile_;
    result["gate_mode"] = single_queue_ ? "single-tx-software" : "multi-tx";
    result["ifindex"] = ifindex_;
    result["link_mbps"] = link_mbps_;
    return result;
}

Gate::~Gate() {
    try {
        Close();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "TSN interface %s cleanup: %s\n", profile_.interface.c_str(),
                     error.what());
    }
}

std::string Gate::Tc(Args args) const {
    args.insert(args.begin(), "/usr/sbin/tc");
    return kernel_.Run(args);
}
Json Gate::Qdiscs(const std::string& dev) const {
    return Rows(Tc({"-j", "qdisc", "show", "dev", dev}));
}
Json Gate::Filters(const std::string& direction) const {
    return DeviceFilters(profile_.interface, direction);
}

Json Gate::DeviceFilters(const std::string& device, const std::string& direction) const {
    auto rows = Rows(Tc({"-j", "-d", "filter", "show", "dev", device, direction}));
    StripCounters(rows);
    return rows;
}

void Gate::InstallRoot() {
    Args args{"qdisc",  "add", "dev",    schedule_device_, "root",
              "handle", kRoot, "taprio", "num_tc",         "2",
              "map",    "0",   "1"};
    args.insert(args.end(), 14, "0");
    args.insert(args.end(), {"queues", "1@0", "1@1", "base-time", "0"});
    for (auto [mask, ns] : schedule_)
        args.insert(args.end(), {"sched-entry", "S", std::to_string(mask), std::to_string(ns)});
    args.insert(args.end(), {"flags", "0x0", "clockid", "CLOCK_TAI"});
    Tc(std::move(args));
    owns_root_ = true;
}

void Gate::AddFilter(const std::string& dev, const std::string& direction, unsigned pref,
                     const std::string& protocol, const std::string& kind, const Args& fields) {
    std::ostringstream handle;
    handle << "0x" << std::hex << (0xe800 + pref);
    Args selector{
        "dev",    dev,          direction, "protocol", protocol, "pref", std::to_string(pref),
        "handle", handle.str(), kind};
    Args args{"filter", "add"};
    args.insert(args.end(), selector.begin(), selector.end());
    args.push_back("skip_hw");
    args.insert(args.end(), fields.begin(), fields.end());
    args.insert(args.end(), {"cookie", cookie_});
    const unsigned index = if_nametoindex(dev.c_str());
    Tc(std::move(args));
    rules_.push_back({pref, index, std::move(selector), nullptr});
    auto fingerprint = InstalledFilter(DeviceFilters(dev, direction), pref);
    if (!HasCookie(fingerprint, cookie_))
        throw std::runtime_error("Could not read back filter preference " + std::to_string(pref));
    rules_.back().signature = std::move(fingerprint);
}

void Gate::AddRule(unsigned pref, const std::string& protocol, const std::string& kind,
                   const Args& fields, unsigned queue) {
    Args args = fields;
    if (!single_queue_) {
        args.insert(args.end(), {"action", "skbedit", "queue_mapping", std::to_string(queue),
                                 "priority", "0:" + std::to_string(queue), "pass"});
    } else if (queue == 1) {
        args.insert(args.end(), {"action", "pass"});
    } else {
        args.insert(args.end(), {"action", "skbedit", "priority", "0:0", "pipe", "action", "mirred",
                                 "egress", "redirect", "dev", schedule_device_});
    }
    AddFilter(profile_.interface, "egress", pref, protocol, kind, args);
}

void Gate::Install() {
    try {
        InstallResources();
    } catch (...) {
        try {
            Close();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "TSN interface %s rollback: %s\n", profile_.interface.c_str(),
                         error.what());
        }
        throw;
    }
}
void Gate::InstallResources() {
    return_filters_ = nullptr;
    const auto qdiscs = Qdiscs(profile_.interface);
    initial_root_ = RootTree(qdiscs);
    const std::set<std::string> defaults{"mq", "fq_codel", "pfifo_fast", "fq"};
    bool root_mq = false, clsact = false;
    for (const auto& q : qdiscs) {
        const auto kind = q.at("kind").get<std::string>();
        root_mq |= q.value("root", false) && kind == "mq";
        clsact |= kind == "clsact";
        if (kind != "clsact" && (q.at("handle") != "0:" ||
                                 (!defaults.count(kind) && !(single_queue_ && kind == "noqueue"))))
            throw std::runtime_error(
                "Interface has a non-default qdisc; its owner must release it first");
    }
    if (!root_mq && !single_queue_)
        throw std::runtime_error(
            "Interface has a non-default qdisc; its owner must release it first");
    if (clsact && !Filters("egress").empty())
        throw std::runtime_error(
            "Interface already has egress filters; its owner must release them first");
    if (single_queue_ &&
        (if_nametoindex(schedule_device_.c_str()) || if_nametoindex(return_device_.c_str())))
        throw std::runtime_error("Compatibility gate devices already exist");
    if (!clsact) {
        Tc({"qdisc", "add", "dev", profile_.interface, "clsact"});
        owns_clsact_ = true;
    }
    if (single_queue_) {
        mtu_ = SysValue(profile_.interface, "mtu");
        const int length = SysValue(profile_.interface, "tx_queue_len");
        kernel_.Run({"/usr/sbin/ip", "link", "add", "name", schedule_device_, "mtu",
                     std::to_string(mtu_), "txqueuelen", std::to_string(std::max(32, length)),
                     "numtxqueues", "2", "type", "veth", "peer", "name", return_device_, "mtu",
                     std::to_string(mtu_)});
        helper_index_ = if_nametoindex(schedule_device_.c_str());
        return_index_ = if_nametoindex(return_device_.c_str());
        if (!helper_index_ || !return_index_)
            throw std::runtime_error("Compatibility gate devices disappeared");
        Tc({"qdisc", "add", "dev", return_device_, "clsact"});
        owns_return_clsact_ = true;
        AddFilter(return_device_, "ingress", 1, "all", "matchall",
                  {"action", "mirred", "egress", "redirect", "dev", profile_.interface});
        return_filters_ = DeviceFilters(return_device_, "ingress");
        for (const auto& dev : {return_device_, schedule_device_})
            kernel_.Run({"/usr/sbin/ip", "link", "set", "dev", dev, "addrgenmode", "none", "up"});
    }
    InstallRoot();
    unsigned pref = 1;
    if (single_queue_)
        AddRule(pref++, "all", "flower", {"indev", return_device_}, 1);
    AddRule(pref++, "0x88f7", "flower", {}, 1);
    for (const auto& address : profile_.gateways)
        AddRule(pref++, "ip", "flower",
                {"ip_proto", "udp", "dst_ip", address, "dst_port", std::to_string(profile_.port)},
                1);
    AddRule(pref++, "all", "matchall", {}, 0);
    filter_signature_ = Filters("egress");
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    while (!MatchesRoot() && Clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    Verify();
}

bool Gate::MatchesRoot() const {
    if (single_queue_ && if_nametoindex(schedule_device_.c_str()) != helper_index_)
        return false;
    auto state = Tc({"-d", "qdisc", "show", "dev", schedule_device_});
    const auto pending = state.find("admin config:");
    if (pending != std::string::npos)
        return false;  // 不能删除已有外部待生效配置的门表。
    bool root = false, queues = false, clock = false;
    std::istringstream lines(state);
    Entries entries;
    const auto cycle = profile_.period_us * 1000;
    for (std::string line; std::getline(lines, line);) {
        std::istringstream fields(line);
        std::string first;
        fields >> first;
        if (line.rfind("qdisc taprio e8c0: root ", 0) == 0) {
            const std::string mapping(kMap);
            const auto end = line.find_last_not_of(" \t\r");
            root = end + 1 >= mapping.size() &&
                   line.compare(end + 1 - mapping.size(), mapping.size(), mapping) == 0;
        } else if (first == "queues") {
            queues = line.find("queues offset 0 count 1 offset 1 count 1") != std::string::npos;
        } else if (first == "clockid") {
            std::string domain, base_key, cycle_key;
            uint64_t base = 1, ns = 0;
            clock = (fields >> domain >> base_key >> base >> cycle_key >> ns) && domain == "TAI" &&
                    base_key == "base-time" && base == 0 && cycle_key == "cycle-time" &&
                    ns == cycle;
        } else if (first == "index") {
            unsigned index, mask;
            std::string cmd, op, mask_key, interval;
            uint32_t ns;
            if (!(fields >> index >> cmd >> op >> mask_key >> std::hex >> mask >> std::dec >>
                  interval >> ns) ||
                cmd != "cmd" || op != "S" || mask_key != "gatemask" || interval != "interval")
                return false;
            entries.emplace_back(mask, ns);
        }
    }
    return root && queues && clock && entries == schedule_;
}

void Gate::Verify() const {
    if (if_nametoindex(profile_.interface.c_str()) != ifindex_ ||
        SysValue(profile_.interface, "carrier") != 1 ||
        SysValue(profile_.interface, "speed") != link_mbps_ ||
        (single_queue_ && (if_nametoindex(return_device_.c_str()) != return_index_ ||
                           SysValue(profile_.interface, "mtu") != mtu_ ||
                           SysValue(schedule_device_, "carrier") != 1 ||
                           DeviceFilters(return_device_, "ingress") != return_filters_)) ||
        !MatchesRoot() || Filters("egress") != filter_signature_)
        throw std::runtime_error("Active link, TAPRIO schedule or traffic classification changed");
}

void Gate::Close() {
    if (rules_.empty() && !owns_clsact_ && !owns_return_clsact_ && !owns_root_ && !helper_index_)
        return;
    if (if_nametoindex(profile_.interface.c_str()) != ifindex_)
        throw std::runtime_error("Interface changed; declining cleanup on a different device");
    std::string failures;
    for (size_t i = rules_.size(); i > 0; --i) {
        const auto& rule = rules_[i - 1];
        try {
            const auto& dev = rule.selector[1];
            if (if_nametoindex(dev.c_str()) != rule.ifindex) {
                rules_.erase(rules_.begin() + static_cast<std::ptrdiff_t>(i - 1));
                continue;
            }
            auto found = InstalledFilter(DeviceFilters(dev, rule.selector[2]), rule.pref);
            if (!found.empty() &&
                (rule.signature.is_null() ? !HasCookie(found, cookie_) : found != rule.signature))
                throw std::runtime_error("Preserving modified filter at pref " +
                                         std::to_string(rule.pref));
            if (!found.empty()) {
                Args args{"filter", "del"};
                args.insert(args.end(), rule.selector.begin(), rule.selector.end());
                Tc(std::move(args));
            }
            rules_.erase(rules_.begin() + static_cast<std::ptrdiff_t>(i - 1));
        } catch (const std::exception& e) {
            failures += std::string(" / ") + e.what();
        }
    }
    if (owns_root_) {
        try {
            if (MatchesRoot()) {
                for (const auto& q : Qdiscs(schedule_device_))
                    if (q.value("parent", std::string{}).rfind(kRoot, 0) == 0 &&
                        q.value("handle", std::string{}) != "0:")
                        throw std::runtime_error("Preserving external TAPRIO child qdisc");
                Tc({"qdisc", "del", "dev", schedule_device_, "root", "handle", kRoot});
                if (!single_queue_ && RootTree(Qdiscs(profile_.interface)) != initial_root_)
                    throw std::runtime_error(
                        "Default interface qdisc tree differs after TAPRIO removal");
            } else {
                for (const auto& q : Qdiscs(schedule_device_))
                    if (q.value("root", false) &&
                        (single_queue_ || q.value("handle", std::string()) == kRoot))
                        throw std::runtime_error("Preserving modified TAPRIO root");
            }
            owns_root_ = false;
        } catch (const std::exception& e) {
            failures += std::string(" / ") + e.what();
        }
    }
    const auto release_clsact = [&](const std::string& dev, unsigned index, bool& owned) {
        if (!owned)
            return;
        try {
            if (if_nametoindex(dev.c_str()) == index) {
                const auto qdiscs = Qdiscs(dev);
                const bool present = std::any_of(qdiscs.begin(), qdiscs.end(), [](const Json& q) {
                    return q.value("kind", std::string{}) == "clsact";
                });
                if (present && DeviceFilters(dev, "ingress").empty() &&
                    DeviceFilters(dev, "egress").empty())
                    Tc({"qdisc", "del", "dev", dev, "clsact"});
            }
            owned = false;
        } catch (const std::exception& e) {
            failures += std::string(" / ") + e.what();
        }
    };
    release_clsact(return_device_, return_index_, owns_return_clsact_);
    if (helper_index_ && !owns_root_) {
        try {
            const auto current = if_nametoindex(schedule_device_.c_str());
            if (current) {
                if (current != helper_index_ ||
                    if_nametoindex(return_device_.c_str()) != return_index_)
                    throw std::runtime_error("Preserving replacement compatibility device");
                for (const auto& dev : {schedule_device_, return_device_}) {
                    auto link =
                        Rows(kernel_.Run({"/usr/sbin/ip", "-j", "addr", "show", "dev", dev})).at(0);
                    if (!link.at("addr_info").empty() || link.contains("master") ||
                        !link.value("ifalias", std::string{}).empty() || link.at("mtu") != mtu_)
                        throw std::runtime_error("Preserving modified compatibility link");
                    for (const auto& q : Qdiscs(dev)) {
                        if (q.value("handle", std::string{}) != "0:")
                            throw std::runtime_error("Preserving modified compatibility qdisc");
                    }
                    if (!DeviceFilters(dev, "egress").empty() ||
                        !DeviceFilters(dev, "ingress").empty())
                        throw std::runtime_error("Preserving external compatibility filters");
                }
                for (const auto& filter : Filters("egress")) {
                    const auto fields = filter.flatten();
                    if (std::any_of(fields.begin(), fields.end(), [&](const Json& value) {
                            return value == schedule_device_ || value == return_device_;
                        }))
                        throw std::runtime_error(
                            "Preserving compatibility device used by external filter");
                }
                kernel_.Run({"/usr/sbin/ip", "link", "del", "dev", schedule_device_});
            }
            helper_index_ = 0;
        } catch (const std::exception& e) {
            failures += std::string(" / ") + e.what();
        }
    }
    release_clsact(profile_.interface, ifindex_, owns_clsact_);
    if (!failures.empty())
        throw std::runtime_error("Cleanup needs inspection:" + failures);
}
}  // namespace encos::ethernet::tsn
