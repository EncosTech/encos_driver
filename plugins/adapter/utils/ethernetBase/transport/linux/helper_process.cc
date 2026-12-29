// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "helper_process.h"

#include <array>
#include <cerrno>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
namespace encos::ethernet {
HelperProcess::HelperProcess(const std::string& path) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair))
        throw std::system_error(errno, std::generic_category(), "socketpair");
    control_ = pair[0];
    posix_spawn_file_actions_t actions;
    int result = posix_spawn_file_actions_init(&actions);
    if (!result) {
        result = posix_spawn_file_actions_addclose(&actions, pair[0]);
        if (!result)
            result = posix_spawn_file_actions_adddup2(&actions, pair[1], 3);
        if (!result && pair[1] != 3)
            result = posix_spawn_file_actions_addclose(&actions, pair[1]);
        std::array<char*, 4> argv{const_cast<char*>(path.c_str()),
                                  const_cast<char*>("--control-fd"), const_cast<char*>("3"),
                                  nullptr};
        // 辅助进程必须在 Ctrl+C 后继续收尾，直到父进程关闭控制连接。
        // 独立进程组避免终端 SIGINT 绕过 Session 析构和 XDP 卸载。
        posix_spawnattr_t attributes;
        if (!result)
            result = posix_spawnattr_init(&attributes);
        if (result == 0) {
            result = posix_spawnattr_setpgroup(&attributes, 0);
            if (result == 0)
                result = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
            if (result == 0)
                result =
                    posix_spawn(&child_, path.c_str(), &actions, &attributes, argv.data(), environ);
            posix_spawnattr_destroy(&attributes);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    close(pair[1]);
    if (result) {
        close(control_);
        errno = result;
        throw std::system_error(result, std::generic_category(), "Start " + path);
    }
}
HelperProcess::~HelperProcess() {
    close(control_);
    while (waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {}
}
}  // namespace encos::ethernet
