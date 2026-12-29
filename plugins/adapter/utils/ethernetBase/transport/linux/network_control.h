// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include <memory>

#include "tsn_gate_kernel.h"
namespace encos::ethernet {
void ConfigureInterfaceDirect(const char* name, unsigned index);
void ConfigureDedicatedInterface(const std::string& name, unsigned index);
/** @brief 单网卡门控会话，校验接口身份和请求后管理门表。 */
class GateSession {
public:
    explicit GateSession(unsigned index) : index_(index) {}
    ~GateSession();
    nlohmann::json ConfigureGate(nlohmann::json request);

private:
    unsigned index_;
    int lock_ = -1;
    std::unique_ptr<tsn::Gate> gate_;
};
}  // namespace encos::ethernet
