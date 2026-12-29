// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "external/json.hpp"

namespace encos::ethernet::tsn {
/** @brief 通过绝对路径运行固定的管理工具，返回标准输出。超时或非零退出码时抛出异常。 */
std::string RunCommand(const std::vector<std::string>& argv);

/** @brief 检查网口上是否存在其他进程持有的 TAPRIO 门表。 */
void CheckInactive(const std::string& interface);

/** @brief Linux 网口状态和命令接口；生产环境使用 sysfs、ip 和 tc。 */
class GateKernel {
public:
    virtual ~GateKernel() = default;
    virtual std::string Run(const std::vector<std::string>& args) const;
    virtual bool SingleQueue(const std::string& device) const;
};

/** @brief broker 启用门控时接收的配置，自动相位在解析后为零。 */
struct GateProfile {
    std::string interface;
    std::set<std::string> gateways;
    uint32_t port = 0, period_us = 0, motor_window_bp = 0, guard_us = 0, phase_us = 0;
};

void from_json(const nlohmann::json& request, GateProfile& profile);
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_ONLY_SERIALIZE(GateProfile, interface, gateways, port, period_us,
                                                  motor_window_bp, guard_us, phase_us)

/** @brief 管理一个网口的 TAPRIO 门表以及流分类规则。调用者负责持有网口锁。 */
class Gate {
public:
    explicit Gate(const nlohmann::json& request);
    Gate(const nlohmann::json& request, const GateKernel& kernel);
    ~Gate();
    Gate(const Gate&) = delete;
    Gate& operator=(const Gate&) = delete;

    void Install();
    void Verify() const;
    void Close();
    nlohmann::json Spec() const;

private:
    using Entries = std::vector<std::pair<unsigned, uint32_t>>;
    struct InstalledRule {
        unsigned pref, ifindex;
        std::vector<std::string> selector;
        nlohmann::json signature;
    };

    std::string Tc(std::vector<std::string> args) const;
    nlohmann::json Qdiscs(const std::string& device) const;
    nlohmann::json DeviceFilters(const std::string& device, const std::string& direction) const;
    void InstallResources();
    nlohmann::json Filters(const std::string& direction) const;
    void InstallRoot();
    bool MatchesRoot() const;
    void AddFilter(const std::string& dev, const std::string& direction, unsigned pref,
                   const std::string& protocol, const std::string& kind,
                   const std::vector<std::string>& fields);
    void AddRule(unsigned pref, const std::string& protocol, const std::string& kind,
                 const std::vector<std::string>& fields, unsigned queue);

    const GateKernel& kernel_;
    GateProfile profile_;
    unsigned ifindex_;
    int link_mbps_;
    std::string schedule_device_;
    bool single_queue_ = false;
    int mtu_ = 0;
    unsigned helper_index_ = 0, return_index_ = 0;
    std::string return_device_;
    nlohmann::json initial_root_, return_filters_;
    Entries schedule_;
    bool owns_root_ = false;
    std::string cookie_;
    bool owns_clsact_ = false, owns_return_clsact_ = false;
    std::vector<InstalledRule> rules_;
    nlohmann::json filter_signature_;
};
}  // namespace encos::ethernet::tsn
