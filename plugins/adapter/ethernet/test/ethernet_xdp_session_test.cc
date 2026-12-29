// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <bpf/libbpf.h>
#include <cstring>
#include <filesystem>
#include <gtest/gtest.h>
#include <linux/if_link.h>
#include <xdp/xsk.h>

#include "../transport/linux/xdp_session.h"

namespace {
enum class Failure { None, Load, Umem, Bind, Map, Changed, Occupied };
struct Kernel {
    Failure failure = Failure::None;
    int umems = 0, sockets = 0, attached = 0, detached = 0;
    int current_program = -1;
    std::vector<unsigned> keys;
} kernel;
constexpr int kProgram = 42;
std::ptrdiff_t OpenFiles() {
    return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                         std::filesystem::directory_iterator{});
}
}  // namespace

// 独立测试进程中用稀疏编号替代 sysfs，测试不打开任何真实网卡。
namespace encos::ethernet {
RxQueues ReadRxQueues(const std::string& name, unsigned index) {
    EXPECT_EQ(name, "mock");
    EXPECT_EQ(index, 7u);
    return {0, 3};
}
void CheckRxQueues(const std::string& name, unsigned index, const RxQueues& ids) {
    EXPECT_EQ(ids, ReadRxQueues(name, index));
    if (kernel.failure == Failure::Changed)
        throw std::runtime_error("changed");
}
}  // namespace encos::ethernet
extern "C" {
int __wrap_bpf_object__load(bpf_object*) {
    return kernel.failure == Failure::Load ? -1 : 0;
}
int __wrap_bpf_object__find_map_fd_by_name(const bpf_object*, const char* name) {
    return std::strcmp(name, "sockets") == 0 ? 1 : 2;
}
int __wrap_bpf_program__fd(const bpf_program*) {
    return kProgram;
}
int __wrap_bpf_map_update_elem(int fd, const void* key, const void* value, __u64) {
    if (fd == 1) {
        auto id = *static_cast<const unsigned*>(key);
        EXPECT_EQ(*static_cast<const int*>(value), 10 + static_cast<int>(id));
        if (id == 3 && kernel.failure == Failure::Map)
            return -1;
        kernel.keys.push_back(id);
    }
    return 0;
}
int __wrap_xsk_umem__create(xsk_umem** out, void* memory, __u64 size, xsk_ring_prod*,
                            xsk_ring_cons*, const xsk_umem_config*) {
    EXPECT_EQ(size, ENCOS_XDP_UMEM_SIZE);
    if (kernel.umems && kernel.failure == Failure::Umem)
        return -ENOMEM;
    ++kernel.umems;
    *out = static_cast<xsk_umem*>(memory);
    return 0;
}
int __wrap_xsk_umem__delete(xsk_umem*) {
    --kernel.umems;
    return 0;
}
int __wrap_xsk_socket__create(xsk_socket** out, const char*, __u32 id, xsk_umem* umem,
                              xsk_ring_cons* rx, xsk_ring_prod* tx, const xsk_socket_config*) {
    EXPECT_NE(rx, nullptr);
    EXPECT_EQ(tx != nullptr, id == 0);
    if (id == 3 && kernel.failure == Failure::Bind)
        return -EBUSY;
    ++kernel.sockets;
    *out = reinterpret_cast<xsk_socket*>(umem);
    *reinterpret_cast<int*>(*out) = 10 + static_cast<int>(id);
    return 0;
}
int __wrap_xsk_socket__fd(const xsk_socket* socket) {
    return *reinterpret_cast<const int*>(socket);
}
void __wrap_xsk_socket__delete(xsk_socket*) {
    --kernel.sockets;
}
int __wrap_bpf_xdp_attach(int index, int program, __u32 flags, const bpf_xdp_attach_opts*) {
    EXPECT_EQ(index, 7);
    EXPECT_EQ(flags, static_cast<unsigned>(XDP_FLAGS_SKB_MODE | XDP_FLAGS_UPDATE_IF_NOEXIST));
    EXPECT_EQ(kernel.keys, (std::vector<unsigned>{0, 3}));
    if (kernel.failure == Failure::Occupied)
        return -EEXIST;
    ++kernel.attached;
    kernel.current_program = program;
    return 0;
}
int __wrap_bpf_xdp_detach(int index, __u32 flags, const bpf_xdp_attach_opts* options) {
    EXPECT_EQ(index, 7);
    EXPECT_EQ(flags, static_cast<unsigned>(XDP_FLAGS_SKB_MODE));
    EXPECT_EQ(options->old_prog_fd, kProgram);
    if (kernel.current_program != options->old_prog_fd)
        return -EEXIST;
    ++kernel.detached;
    kernel.current_program = -1;
    return 0;
}
}

namespace encos::ethernet {
TEST(EthernetXdpResources, RollbackAfterPartialPreparationOrActivationFailure) {
    encos_xdp_request request{7, "mock", {}};
    for (auto failure : {Failure::Load, Failure::Umem, Failure::Bind, Failure::Map,
                         Failure::Changed, Failure::Occupied}) {
        SCOPED_TRACE(static_cast<int>(failure));
        kernel = Kernel{};
        kernel.failure = failure;
        const auto files = OpenFiles();
        {
            XdpSession session;
            if (failure == Failure::Changed || failure == Failure::Occupied) {
                session.OpenFile(request, ENCOS_TEST_BPF_OBJECT);
                EXPECT_THROW(session.Activate(), std::runtime_error);
            } else {
                EXPECT_THROW(session.OpenFile(request, ENCOS_TEST_BPF_OBJECT), std::runtime_error);
                EXPECT_TRUE(session.QueueIds().empty());
                EXPECT_EQ(kernel.umems, 0);
            }
        }
        EXPECT_EQ(kernel.attached, 0);
        EXPECT_EQ(kernel.detached, 0);
        EXPECT_EQ(kernel.umems, 0);
        EXPECT_EQ(kernel.sockets, 0);
        EXPECT_EQ(OpenFiles(), files);
    }
}
TEST(EthernetXdpResources, AttachesOnceAndDetachesOnlyOwnedProgram) {
    for (bool replaced : {false, true}) {
        kernel = Kernel{};
        {
            XdpSession session;
            session.OpenFile({7, "mock", {}}, ENCOS_TEST_BPF_OBJECT);
            EXPECT_EQ(kernel.attached, 0);
            EXPECT_EQ(session.SocketFd(3), 13);
            EXPECT_NE(session.MemoryFd(0), session.MemoryFd(3));
            session.Activate();
            EXPECT_THROW(session.Activate(), std::logic_error);
            EXPECT_EQ(kernel.attached, 1);
            if (replaced)
                kernel.current_program = 88;
        }
        EXPECT_EQ(kernel.detached, replaced ? 0 : 1);
        EXPECT_EQ(kernel.current_program, replaced ? 88 : -1);
        EXPECT_EQ(kernel.umems, 0);
        EXPECT_EQ(kernel.sockets, 0);
    }
}
}  // namespace encos::ethernet
