// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "xdp_session.h"

#include <arpa/inet.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <cerrno>
#include <cstring>
#include <linux/if_link.h>
#include <map>
#include <net/if.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <xdp/xsk.h>

#include "utils/fdBroker/file_capabilities.h"

namespace encos::ethernet {
namespace {
void Require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(std::string(message) + ": " + std::strerror(errno));
}
}  // namespace
void RequireXdpProcessCapabilities() {
    cap_t caps = cap_get_proc();
    const bool present = fd_broker::HasCapabilities(caps, {CAP_NET_RAW, CAP_NET_ADMIN, CAP_BPF});
    if (caps)
        cap_free(caps);
    if (!present)
        throw std::runtime_error(
            "Static Ethernet requires effective cap_net_raw,cap_net_admin,cap_bpf on the "
            "final executable; authorize it with sudo setcap "
            "cap_net_raw,cap_net_admin,cap_bpf+ep <Executable>");
}
namespace {
struct QueueResource {
    int memory_fd = -1;
    void* memory = MAP_FAILED;
    xsk_umem* umem = nullptr;
    xsk_socket* socket = nullptr;
    xsk_ring_prod fill{};
    xsk_ring_cons completion{};
    xsk_ring_cons rx{};
    xsk_ring_prod tx{};
    ~QueueResource() {
        if (socket)
            xsk_socket__delete(socket);
        if (umem)
            xsk_umem__delete(umem);
        if (memory != MAP_FAILED)
            munmap(memory, ENCOS_XDP_UMEM_SIZE);
        if (memory_fd >= 0)
            close(memory_fd);
    }
    void Open(const encos_xdp_request& request, unsigned id, int map_fd) {
        memory_fd = memfd_create("encos-xdp-umem", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        Require(memory_fd >= 0, "memfd_create");
        Require(ftruncate(memory_fd, ENCOS_XDP_UMEM_SIZE) == 0, "ftruncate UMEM");
        memory =
            mmap(nullptr, ENCOS_XDP_UMEM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, memory_fd, 0);
        Require(memory != MAP_FAILED, "mmap UMEM");
        xsk_umem_config umem_config{};
        umem_config.fill_size = ENCOS_XDP_RX_SIZE;
        umem_config.comp_size = ENCOS_XDP_TX_SIZE;
        umem_config.frame_size = ENCOS_XDP_FRAME_SIZE;
        int result =
            xsk_umem__create(&umem, memory, ENCOS_XDP_UMEM_SIZE, &fill, &completion, &umem_config);
        if (result) {
            errno = -result;
            Require(false, "AF_XDP UMEM (check cap_net_raw and memlock limit)");
        }
        xsk_socket_config socket_config{};
        socket_config.rx_size = ENCOS_XDP_RX_SIZE;
        socket_config.tx_size = ENCOS_XDP_TX_SIZE;
        socket_config.libbpf_flags = XSK_LIBBPF_FLAGS__INHIBIT_PROG_LOAD;
        socket_config.xdp_flags = XDP_FLAGS_SKB_MODE;
        socket_config.bind_flags = XDP_COPY | XDP_USE_NEED_WAKEUP;
        result = xsk_socket__create(&socket, request.interface_name, id, umem, &rx,
                                    id == 0 ? &tx : nullptr, &socket_config);
        if (result) {
            errno = -result;
            if (errno == EBUSY || errno == EADDRINUSE)
                throw std::runtime_error(std::string(request.interface_name) +
                                         ": Ethernet interface already in use");
            Require(false, "AF_XDP socket bind in generic/copy mode");
        }

        const int xsk_fd = xsk_socket__fd(socket);
        Require(bpf_map_update_elem(map_fd, &id, &xsk_fd, BPF_ANY) == 0, "Configure XSK map");
    }
};
}  // namespace
struct XdpSession::Impl {
    std::string name;
    RxQueues ids;
    std::map<unsigned, std::unique_ptr<QueueResource>> queues;
    bpf_object* object = nullptr;
    unsigned interface_index = 0;
    int program_fd = -1;
    bool attached = false;

    ~Impl() {
        if (attached) {
            bpf_xdp_attach_opts options{};
            options.sz = sizeof(options);
            options.old_prog_fd = program_fd;
            bpf_xdp_detach(static_cast<int>(interface_index), XDP_FLAGS_SKB_MODE, &options);
        }
        if (object)
            bpf_object__close(object);
    }
    void Open(const encos_xdp_request& request, const std::string& path, const unsigned char* data,
              std::size_t size) {
        if (!std::memchr(request.interface_name, 0, sizeof(request.interface_name)))
            throw std::runtime_error("Invalid AF_XDP interface name");
        name = request.interface_name;
        interface_index = request.ifindex;
        ids = ReadRxQueues(name, interface_index);
        const auto budget = ids.size() * ENCOS_XDP_UMEM_SIZE;
        object = data ? bpf_object__open_mem(data, size, nullptr)
                      : bpf_object__open_file(path.c_str(), nullptr);
        const auto error = libbpf_get_error(object);
        if (error) {
            object = nullptr;
            errno = static_cast<int>(-error);
            Require(false, "Open XDP filter object");
        }

        auto* filters = bpf_object__find_map_by_name(object, "filters");
        auto* sockets = bpf_object__find_map_by_name(object, "sockets");
        if (!filters || !sockets || bpf_map__type(sockets) != BPF_MAP_TYPE_XSKMAP ||
            bpf_map__max_entries(sockets) != ENCOS_XDP_MAX_QUEUES ||
            bpf_map__value_size(filters) != sizeof(encos_xdp_filter))
            throw std::runtime_error(
                "Incompatible Ethernet XDP filter layout; update plugin, broker and BPF object "
                "together");
        Require(bpf_object__load(object) == 0,
                "Load XDP filter (requires cap_bpf and cap_net_admin)");
        const int map_fd = bpf_object__find_map_fd_by_name(object, "sockets");
        const int config_fd = bpf_object__find_map_fd_by_name(object, "filters");
        const uint32_t zero = 0;
        Require(map_fd >= 0 && config_fd >= 0, "Find XDP maps");
        Require(bpf_map_update_elem(config_fd, &zero, &request.filter, BPF_ANY) == 0,
                "Configure XDP tuple filter");
        auto* program = bpf_object__find_program_by_name(object, "ethernet_redirect");
        Require(program != nullptr, "Find XDP program");
        program_fd = bpf_program__fd(program);

        for (auto id : ids) {
            try {
                auto queue = std::make_unique<QueueResource>();
                queue->Open(request, id, map_fd);
                queues.emplace(id, std::move(queue));
            } catch (const std::exception& e) {
                throw std::runtime_error(name + " ifindex=" + std::to_string(interface_index) +
                                         " rx-" + std::to_string(id) +
                                         " UMEM=" + std::to_string(budget) + " bytes: " + e.what());
            }
        }
    }
    void Activate() {
        if (attached || queues.empty())
            throw std::logic_error("AF_XDP session is not ready to activate");
        CheckRxQueues(name, interface_index, ids);
        const int result =
            bpf_xdp_attach(static_cast<int>(interface_index), program_fd,
                           XDP_FLAGS_SKB_MODE | XDP_FLAGS_UPDATE_IF_NOEXIST, nullptr);
        if (result == -EEXIST || result == -EBUSY)
            throw std::runtime_error(name + ": Ethernet interface already in use");
        if (result)
            errno = -result;
        Require(result == 0, "Attach XDP filter (existing XDP program is not replaced)");
        attached = true;
    }
};

XdpSession::XdpSession() : impl_(std::make_unique<Impl>()) {}
XdpSession::~XdpSession() = default;
void XdpSession::OpenFile(const encos_xdp_request& request, const std::string& path) {
    if (impl_->interface_index)
        throw std::logic_error("XDP session already initialized");
    auto prepared = std::make_unique<Impl>();
    prepared->Open(request, path, nullptr, 0);
    impl_ = std::move(prepared);
}
void XdpSession::OpenMemory(const encos_xdp_request& request, const unsigned char* data,
                            std::size_t size) {
    if (!data || !size)
        throw std::invalid_argument("Empty XDP filter object");
    if (impl_->interface_index)
        throw std::logic_error("XDP session already initialized");
    auto prepared = std::make_unique<Impl>();
    prepared->Open(request, {}, data, size);
    impl_ = std::move(prepared);
}

const RxQueues& XdpSession::QueueIds() const {
    return impl_->ids;
}
void XdpSession::Activate() {
    impl_->Activate();
}
int XdpSession::SocketFd(unsigned id) const {
    auto it = impl_->queues.find(id);
    return it == impl_->queues.end() ? -1 : xsk_socket__fd(it->second->socket);
}
int XdpSession::MemoryFd(unsigned id) const {
    auto it = impl_->queues.find(id);
    return it == impl_->queues.end() ? -1 : it->second->memory_fd;
}
}  // namespace encos::ethernet
