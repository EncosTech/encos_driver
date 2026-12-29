// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include <string>
#include <sys/types.h>
namespace encos::ethernet {
/** @brief 通过私有套接字持有独立进程组中的辅助程序；关闭控制端后等待其清理。 */
class HelperProcess {
public:
    explicit HelperProcess(const std::string& path);
    ~HelperProcess();
    HelperProcess(const HelperProcess&) = delete;
    HelperProcess& operator=(const HelperProcess&) = delete;
    int Control() const {
        return control_;
    }

private:
    int control_ = -1;
    pid_t child_ = -1;
};
}  // namespace encos::ethernet
