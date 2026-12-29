// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <cerrno>
#include <fstream>
#include <gtest/gtest.h>
#include <net/if.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>

#include "utils/ethernetBase/transport/linux/tsn_gate_kernel.h"

namespace encos::ethernet::tsn {
namespace {
using Args = std::vector<std::string>;
using Json = nlohmann::json;
enum class Fault { None, FilterInstall, FilterReadback, RootReadback, ReplaceFilter };

TEST(TsnGateProfile, NormalizesOptionalPhaseAndRejectsInvalidRequests) {
    Json request = {{"interface", "eth0"},
                    {"gateways", {"192.168.100.250", "192.168.100.250"}},
                    {"port", 5000},
                    {"period_us", 1000},
                    {"motor_window_bp", 5500},
                    {"guard_us", 50}};
    const auto profile = request.get<GateProfile>();
    auto normalized = request;
    normalized["phase_us"] = 0;
    normalized["gateways"] = {"192.168.100.250"};
    EXPECT_EQ(Json(profile), normalized);
    request["phase_us"] = nullptr;
    EXPECT_EQ(request.get<GateProfile>().phase_us, 0U);
    request["phase_us"] = 125;
    EXPECT_EQ(request.get<GateProfile>().phase_us, 125U);
    for (const auto& patch :
         {Json{{"phase_us", 1000}}, Json{{"extra", 1}}, Json{{"port", -1}}, Json{{"port", 5000.5}},
          Json{{"gateways", {"192.168.100.999"}}}, Json{{"guard_us", 450}}}) {
        auto invalid = request;
        invalid.update(patch);
        EXPECT_THROW((void) invalid.get<GateProfile>(), std::runtime_error) << invalid;
    }
}

// 除指定的单次故障外，所有操作均交给隔离网络命名空间中的真实 ip 和 tc。
class TrialKernel final : public GateKernel {
public:
    mutable Fault fault = Fault::None;
    mutable bool filter_added = false;
    mutable unsigned roots = 0;
    bool SingleQueue(const std::string&) const override {
        return true;
    }
    std::string Run(const Args& args) const override {
        if (args[0] == "/usr/sbin/tc") {
            if (args[1] == "qdisc" && args[2] == "change")
                ADD_FAILURE() << "Temporary TAPRIO schedule";
            if (std::find(args.begin(), args.end(), "taprio") != args.end())
                ++roots;
            if (args[1] == "filter" && args[2] == "add" && args[4] == "prcan0") {
                if (fault == Fault::FilterInstall && filter_added)
                    Fail();
                auto out = GateKernel::Run(args);
                filter_added = true;
                return out;
            }
            if (filter_added && args.size() == 8 && args[3] == "filter" && args[6] == "prcan0") {
                if (fault == Fault::ReplaceFilter) {
                    fault = Fault::None;
                    GateKernel::Run(
                        {"/usr/sbin/tc", "filter", "del", "dev", "prcan0", "egress", "pref", "1"});
                    GateKernel::Run({"/usr/sbin/tc", "filter", "add", "dev", "prcan0", "egress",
                                     "protocol", "all", "pref", "1", "handle", "0xe801", "flower",
                                     "skip_hw", "indev", "prcan1", "action", "drop"});
                    Fail();
                }
                if (fault == Fault::FilterReadback)
                    Fail();
            }
            if (fault == Fault::RootReadback && args[1] == "-d" && args[2] == "qdisc")
                Fail();
        }
        return GateKernel::Run(args);
    }

private:
    void Fail() const {
        fault = Fault::None;
        throw std::runtime_error("injected tc failure");
    }
};

void ExerciseRollback() {
    RunCommand({"/usr/sbin/ip", "link", "add", "prcan0", "type", "veth", "peer", "name", "prcan1"});
    for (const auto* dev : {"prcan0", "prcan1"})
        RunCommand({"/usr/sbin/ip", "link", "set", dev, "up"});
    const auto idx = std::to_string(if_nametoindex("prcan0"));
    const auto absent = [&] {
        EXPECT_EQ(if_nametoindex(("encbg" + idx).c_str()), 0U);
        EXPECT_EQ(if_nametoindex(("encbr" + idx).c_str()), 0U);
    };
    const auto qdiscs = [] {
        return RunCommand({"/usr/sbin/tc", "-j", "qdisc", "show", "dev", "prcan0"});
    };
    const auto before = qdiscs();
    const Json spec = {{"interface", "prcan0"}, {"gateways", {"192.168.100.250"}}, {"port", 5000},
                       {"period_us", 1000},     {"motor_window_bp", 5500},         {"guard_us", 50},
                       {"phase_us", 0}};
    TrialKernel kernel;
    Gate gate(spec, kernel);
    for (auto failure : {Fault::FilterInstall, Fault::FilterReadback, Fault::RootReadback}) {
        kernel.filter_added = false;
        kernel.fault = failure;
        auto starts = kernel.roots;
        EXPECT_THROW(gate.Install(), std::runtime_error);
        EXPECT_EQ(kernel.roots, starts + 1);
        EXPECT_EQ(qdiscs(), before);
        absent();
        ASSERT_NO_THROW(gate.Install());
        EXPECT_EQ(kernel.roots, starts + 2);
        ASSERT_NO_THROW(gate.Close());
        EXPECT_EQ(qdiscs(), before);
        absent();
    }
    RunCommand({"/usr/sbin/tc", "qdisc", "add", "dev", "prcan0", "clsact"});
    RunCommand({"/usr/sbin/tc", "filter", "add", "dev", "prcan0", "ingress", "pref", "77",
                "matchall", "action", "pass"});
    kernel.filter_added = false;
    kernel.fault = Fault::ReplaceFilter;
    EXPECT_THROW(gate.Install(), std::runtime_error);
    auto foreign = RunCommand({"/usr/sbin/tc", "-j", "filter", "show", "dev", "prcan0", "egress"});
    EXPECT_NE(foreign.find("drop"), std::string::npos);
    EXPECT_NE(
        RunCommand({"/usr/sbin/tc", "-j", "filter", "show", "dev", "prcan0", "ingress"}).find("77"),
        std::string::npos);
    absent();
}

TEST(TsnGateRollback, RealTcCleansPartialInstallsAndPreservesForeignState) {
    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (!pid) {
        const auto uid = getuid(), gid = getgid();
        if (unshare(CLONE_NEWUSER | CLONE_NEWNET | CLONE_NEWNS) != 0)
            _exit(errno == EPERM || errno == EINVAL ? 77 : 1);
        if (!(std::ofstream("/proc/self/setgroups") << "deny") ||
            !(std::ofstream("/proc/self/uid_map") << "0 " << uid << " 1") ||
            !(std::ofstream("/proc/self/gid_map") << "0 " << gid << " 1"))
            _exit(1);
        if (mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0 ||
            mount("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NOEXEC | MS_NODEV, nullptr) != 0)
            _exit(errno == EPERM ? 77 : 1);
        try {
            ExerciseRollback();
        } catch (const std::exception& e) {
            ADD_FAILURE() << e.what();
        }
        std::fflush(nullptr);
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }
    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    if (WEXITSTATUS(status) == 77)
        GTEST_SKIP() << "User/network namespaces unavailable";
    EXPECT_EQ(WEXITSTATUS(status), 0);
}
}  // namespace
}  // namespace encos::ethernet::tsn
