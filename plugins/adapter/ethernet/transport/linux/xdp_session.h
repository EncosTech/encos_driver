// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#pragma once
#include <cstddef>
#include <memory>
#include <string>

#include "xdp_bootstrap.h"

namespace encos::ethernet {
/** @brief 静态模式检查当前进程权限；缺失时直接报错，不触发提权。 */
void RequireXdpProcessCapabilities();
/** @brief 拥有 AF_XDP、UMEM 和 BPF 资源；析构时卸载本会话的过滤器。 */
class XdpSession {
public:
    XdpSession();
    ~XdpSession();
    XdpSession(const XdpSession&) = delete;
    XdpSession& operator=(const XdpSession&) = delete;
    /** @brief 从外部 BPF 对象初始化会话，供动态模式 broker 使用；仅可初始化一次。 */
    void OpenFile(const encos_xdp_request& request, const std::string& path);
    /** @brief 从嵌入的 BPF 对象初始化会话，供静态模式使用；仅可初始化一次。 */
    void OpenMemory(const encos_xdp_request& request, const unsigned char* data, std::size_t size);
    /** @brief 返回准备好的 RX 队列编号，按真实编号升序排列。 */
    const RxQueues& QueueIds() const;
    /** @brief 所有队列映射并预填 FILL 后，复核拓扑并挂载唯一的程序。 */
    void Activate();
    /** @brief 返回会话持有的 socket，调用者使用副本或借用，不能关闭原描述符。 */
    int SocketFd(unsigned id = 0) const;
    /** @brief 返回会话持有的 UMEM 文件描述符，调用者不能关闭原描述符。 */
    int MemoryFd(unsigned id = 0) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}  // namespace encos::ethernet
