// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "ethernet/transport/linux/xdp.h"

#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <xdp/xsk.h>

#include "utils/ethernetBase/ethernet_slave.h"
#include "utils/ethernetBase/protocol/gateway_payload.h"
#include "utils/ethernetBase/transport/linux/helper_process.h"
#include "utils/fdBroker/file_capabilities.h"
#include "utils/tracy.h"
#include "xdp_bootstrap.h"
#include "xdp_rings.h"
#ifdef ENCOS_STATIC_MODE
#include "ethernet_xdp_embedded.generated.h"
#include "xdp_session.h"
#endif

namespace encos::ethernet {
namespace {
void Require(bool ok, const char* what) {
    if (!ok)
        throw std::runtime_error(std::string(what) + ": " + std::strerror(errno));
}
long long MonotonicNs() {
    timespec now{};
    return clock_gettime(CLOCK_MONOTONIC, &now) == 0 ? now.tv_sec * 1000000000LL + now.tv_nsec : 0;
}
struct Mapping {
    void* data = MAP_FAILED;
    std::size_t size = 0;
    ~Mapping() {
        if (data != MAP_FAILED)
            munmap(data, size);
    }
    void Open(int fd, std::size_t length, off_t offset) {
        size = length;
        data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
        Require(data != MAP_FAILED, "mmap AF_XDP ring");
    }
};

struct Queue : XdpRings {
    unsigned id;
    XdpFds fds;
    int socket;
    Mapping memory, rx_map, tx_map, fill_map, completion_map;
    Queue(unsigned number, XdpFds descriptors)
        : id(number), fds(std::move(descriptors)), socket(fds.values[0]) {}
    template <class Ring>
    void MapRing(Mapping& mapping, Ring& ring, const xdp_ring_offset& offset, uint32_t count,
                 std::size_t element_size, off_t page) {
        mapping.Open(socket, offset.desc + count * element_size, page);
        auto* base = static_cast<uint8_t*>(mapping.data);
        ring.producer = reinterpret_cast<uint32_t*>(base + offset.producer);
        ring.consumer = reinterpret_cast<uint32_t*>(base + offset.consumer);
        ring.flags = reinterpret_cast<uint32_t*>(base + offset.flags);
        ring.ring = base + offset.desc;
        ring.size = count;
        ring.mask = count - 1;
    }
    void Map() {
        xdp_mmap_offsets offsets{};
        socklen_t length = sizeof(offsets);
        Require(getsockopt(socket, SOL_XDP, XDP_MMAP_OFFSETS, &offsets, &length) == 0,
                "Read XDP ring offsets");
        memory.Open(fds.values[1], ENCOS_XDP_UMEM_SIZE, 0);
        MapRing(rx_map, rx, offsets.rx, ENCOS_XDP_RX_SIZE, sizeof(xdp_desc), XDP_PGOFF_RX_RING);
        if (id == 0)
            MapRing(tx_map, tx, offsets.tx, ENCOS_XDP_TX_SIZE, sizeof(xdp_desc), XDP_PGOFF_TX_RING);
        MapRing(fill_map, fill, offsets.fr, ENCOS_XDP_RX_SIZE, sizeof(uint64_t),
                XDP_UMEM_PGOFF_FILL_RING);
        MapRing(completion_map, completion, offsets.cr, ENCOS_XDP_TX_SIZE, sizeof(uint64_t),
                XDP_UMEM_PGOFF_COMPLETION_RING);
        tx.cached_cons = ENCOS_XDP_TX_SIZE;
        fill.cached_cons = ENCOS_XDP_RX_SIZE;
        uint32_t index = 0;
        Require(xsk_ring_prod__reserve(&fill, ENCOS_XDP_RX_SIZE, &index) == ENCOS_XDP_RX_SIZE,
                "Prime XDP fill ring");
        for (uint32_t i = 0; i < ENCOS_XDP_RX_SIZE; i++)
            *xsk_ring_prod__fill_addr(&fill, index + i) = i * ENCOS_XDP_FRAME_SIZE;
        xsk_ring_prod__submit(&fill, ENCOS_XDP_RX_SIZE);
        pending_fill.reserve(ENCOS_XDP_RX_SIZE);
        if (id == 0)
            for (uint64_t i = ENCOS_XDP_RX_SIZE; i < ENCOS_XDP_FRAME_COUNT; i++)
                free_tx.push_back(i * ENCOS_XDP_FRAME_SIZE);
        WakeRx();
    }
    void Kick() {
        if (xsk_ring_prod__needs_wakeup(&tx)) {
            if (sendto(socket, nullptr, 0, MSG_DONTWAIT, nullptr, 0) < 0 && errno != EAGAIN &&
                errno != EBUSY && errno != ENOBUFS)
                Require(false, "Wake AF_XDP TX");
        }
    }

    void WakeRx() {
        if (!xsk_ring_prod__needs_wakeup(&fill))
            return;
        pollfd fd{socket, POLLIN, 0};
        if (poll(&fd, 1, 0) < 0 && errno != EINTR)
            Require(false, "Wake AF_XDP RX");
    }
};
}  // namespace
void XdpRings::Reap() {
    uint32_t index = 0;
    const auto count = xsk_ring_cons__peek(&completion, ENCOS_XDP_TX_SIZE, &index);
    for (uint32_t i = 0; i < count; i++)
        free_tx.push_back(*xsk_ring_cons__comp_addr(&completion, index + i));
    if (count)
        xsk_ring_cons__release(&completion, count);
}
struct XdpTransport::Impl : XdpReceiver {
    Route route;
    int udp = -1, wake = -1;
    std::vector<std::unique_ptr<Queue>> queues;
    std::vector<pollfd> descriptors;
    std::size_t next = 0;
    std::unique_ptr<HelperProcess> broker;
#ifdef ENCOS_STATIC_MODE
    std::unique_ptr<XdpSession> session;
#endif
    uint64_t tx_packets = 0, tx_records = 0;
    std::array<uint64_t, 8> tx_controls{};
    Impl() {
        collect_stats = std::getenv("ENCOS_ETHERNET_STATS") != nullptr;
    }
    ~Impl() {
        if (collect_stats && !queues.empty()) {
            XdpRxStats total;
            xdp_statistics stats{};
            int stats_errno = 0;
            for (const auto& q : queues) {
                total += q->stats;
                xdp_statistics local{};
                socklen_t size = sizeof(local);
                const int rc = getsockopt(q->socket, SOL_XDP, XDP_STATISTICS, &local, &size);
                if (rc != 0)
                    stats_errno = errno;
                stats.rx_dropped += local.rx_dropped;
                stats.rx_ring_full += local.rx_ring_full;
                stats.rx_fill_ring_empty_descs += local.rx_fill_ring_empty_descs;
                stats.rx_invalid_descs += local.rx_invalid_descs;
                stats.tx_invalid_descs += local.tx_invalid_descs;
                std::fprintf(stderr,
                             "AF_XDP rx-%u: rx_packets=%llu rx_records=%llu invalid_packets=%llu "
                             "rx_dropped=%llu rx_ring_full=%llu rx_fill_empty=%llu "
                             "rx_invalid_desc=%llu stats_errno=%d\n",
                             q->id, static_cast<unsigned long long>(q->stats.packets),
                             static_cast<unsigned long long>(q->stats.records),
                             static_cast<unsigned long long>(q->stats.invalid),
                             static_cast<unsigned long long>(local.rx_dropped),
                             static_cast<unsigned long long>(local.rx_ring_full),
                             static_cast<unsigned long long>(local.rx_fill_ring_empty_descs),
                             static_cast<unsigned long long>(local.rx_invalid_descs),
                             rc == 0 ? 0 : stats_errno);
            }
            std::fprintf(stderr,
                         "%s statistics: tx_packets=%llu tx_records=%llu rx_packets=%llu "
                         "rx_records=%llu invalid_packets=%llu stats_errno=%d "
                         "rx_dropped=%llu rx_ring_full=%llu rx_fill_empty=%llu "
                         "rx_invalid_desc=%llu tx_invalid_desc=%llu\n",
                         "AF_XDP", static_cast<unsigned long long>(tx_packets),
                         static_cast<unsigned long long>(tx_records),
                         static_cast<unsigned long long>(total.packets),
                         static_cast<unsigned long long>(total.records),
                         static_cast<unsigned long long>(total.invalid), stats_errno,
                         static_cast<unsigned long long>(stats.rx_dropped),
                         static_cast<unsigned long long>(stats.rx_ring_full),
                         static_cast<unsigned long long>(stats.rx_fill_ring_empty_descs),
                         static_cast<unsigned long long>(stats.rx_invalid_descs),
                         static_cast<unsigned long long>(stats.tx_invalid_descs));
            for (unsigned bus = 0; bus < 8; bus++)
                std::fprintf(stderr, "%s CAN%u: control_requests=%llu status_replies=%llu\n",
                             "AF_XDP", bus, static_cast<unsigned long long>(tx_controls[bus]),
                             static_cast<unsigned long long>(rx_statuses[bus]));
        }

        broker.reset();
#ifdef ENCOS_STATIC_MODE
        session.reset();
#endif
        if (udp >= 0)
            close(udp);
        if (wake >= 0)
            close(wake);
    }
    unsigned interface_index = 0;
    void ConfigureRoute(const Endpoint& endpoint) {
        interface_index = if_nametoindex(endpoint.interface_name.c_str());
        Require(interface_index != 0, "Resolve AF_XDP interface");
        udp = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        Require(udp >= 0, "UDP discovery socket");
        ifreq interface{};
        std::strncpy(interface.ifr_name, endpoint.interface_name.c_str(), IFNAMSIZ - 1);
        Require(ioctl(udp, SIOCGIFHWADDR, &interface) == 0, "Read interface MAC");
        std::memcpy(route.local_mac.data(), interface.ifr_hwaddr.sa_data, 6);
        Require(ioctl(udp, SIOCGIFADDR, &interface) == 0,
                "Configure a static IPv4 address on the interface first");
        auto local = *reinterpret_cast<sockaddr_in*>(&interface.ifr_addr);
        route.local_ip = local.sin_addr.s_addr;
        local.sin_port = 0;
        Require(bind(udp, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0,
                "Bind local UDP address");
        const auto iface_index = htonl(interface_index);
        Require(setsockopt(udp, IPPROTO_IP, IP_UNICAST_IF, &iface_index, sizeof iface_index) == 0,
                "Select UDP interface");
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(endpoint.port);
        inet_pton(AF_INET, endpoint.address.c_str(), &remote.sin_addr);
        route.remote_ip = remote.sin_addr.s_addr;
        route.remote_port = endpoint.port;
        Require(connect(udp, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) == 0,
                "UDP route lookup");
        socklen_t length = sizeof(local);
        Require(getsockname(udp, reinterpret_cast<sockaddr*>(&local), &length) == 0,
                "Read local UDP port");
        route.local_port = ntohs(local.sin_port);
    }
    void AddRoute(const Endpoint& endpoint) {
        Route next = route;
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(endpoint.port);
        inet_pton(AF_INET, endpoint.address.c_str(), &remote.sin_addr);
        next.remote_ip = remote.sin_addr.s_addr;
        next.remote_port = endpoint.port;
        const auto heartbeat = EncodePayload({});
        Require(
            sendto(udp, heartbeat.data(), heartbeat.size(), 0, reinterpret_cast<sockaddr*>(&remote),
                   sizeof remote) == static_cast<ssize_t>(heartbeat.size()),
            routes.empty() ? "Trigger neighbor discovery" : "Resolve slave neighbor");
        arpreq arp{};
        std::memcpy(&arp.arp_pa, &remote, sizeof remote);
        std::strncpy(arp.arp_dev, endpoint.interface_name.c_str(), sizeof arp.arp_dev - 1);
        for (unsigned attempt = 0; attempt < 200; ++attempt) {
            if (ioctl(udp, SIOCGARP, &arp) == 0 && (arp.arp_flags & ATF_COM)) {
                std::memcpy(next.remote_mac.data(), arp.arp_ha.sa_data, 6);
                const auto slave = multi ? SlaveId(endpoint.address) : 0U;
                if (!routes.emplace(slave, next).second)
                    throw std::invalid_argument("Duplicate slave ID");
                sources.emplace(next.remote_ip, slave);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (routes.empty())
            throw std::runtime_error(
                "No directly connected neighbor for Ethernet gateway; check interface, subnet and "
                "board link");
        throw std::runtime_error("No neighbor for discovered slave " + endpoint.address);
    }

    void Bootstrap(const Endpoint& endpoint, const std::string& path) {
        const auto& name = endpoint.interface_name;
        const auto ids = ReadRxQueues(name, interface_index);
        encos_xdp_request request{};
        request.ifindex = interface_index;
        std::memcpy(request.interface_name, name.c_str(), name.size() + 1);
        request.filter = {route.local_ip, multi ? 0U : route.remote_ip, htons(route.local_port),
                          htons(route.remote_port)};
        wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        Require(wake >= 0, "eventfd");
        descriptors.push_back({wake, POLLIN, 0});
#ifdef ENCOS_STATIC_MODE
        (void) path;
        RequireXdpProcessCapabilities();
        session = std::make_unique<XdpSession>();
        session->OpenMemory(request, kEmbeddedXdpFilter, sizeof(kEmbeddedXdpFilter));
        if (ids != session->QueueIds())
            throw std::runtime_error(name + ": RX queues changed during startup");
#else
        fd_broker::EnsureFileCapabilities(path, {CAP_NET_RAW, CAP_NET_ADMIN, CAP_BPF},
                                          "cap_net_raw,cap_net_admin,cap_bpf+ep");
        broker = std::make_unique<HelperProcess>(path);
        const int control = broker->Control();
        XdpMessage prepare{XdpOp::Prepare, 0};
        prepare.request = request;
        SendXdpMessage(control, prepare);
        ReceiveQueueList(control, interface_index, ids);
        descriptors.push_back({control, 0, 0});
#endif
        std::set<std::pair<dev_t, ino_t>> seen;
        for (auto id : ids) {
            try {
#ifdef ENCOS_STATIC_MODE
                XdpFds fds;
                fds.values[0] = fcntl(session->SocketFd(id), F_DUPFD_CLOEXEC, 0);
                Require(fds.values[0] >= 0, "Duplicate AF_XDP socket");
                fds.values[1] = fcntl(session->MemoryFd(id), F_DUPFD_CLOEXEC, 0);
                Require(fds.values[1] >= 0, "Duplicate AF_XDP UMEM");
#else
                auto fds = ReceiveQueue(control, interface_index, id);
#endif
                struct stat info {};
                for (int fd : fds.values) {
                    Require(fstat(fd, &info) == 0, "Inspect AF_XDP descriptors");
                    if (!seen.emplace(info.st_dev, info.st_ino).second)
                        throw std::runtime_error("Duplicate AF_XDP queue descriptor");
                }
                if (info.st_size != ENCOS_XDP_UMEM_SIZE)
                    throw std::runtime_error("Unexpected AF_XDP UMEM size");
                auto queue = std::make_unique<Queue>(id, std::move(fds));
                queue->Map();
                descriptors.push_back({queue->socket, POLLIN, 0});
                queues.push_back(std::move(queue));
            } catch (const std::exception& e) {
                throw std::runtime_error(name + " rx-" + std::to_string(id) +
                                         " mapping: " + e.what());
            }
        }
#ifdef ENCOS_STATIC_MODE
        session->Activate();
#else
        SendXdpMessage(control, XdpMessage{XdpOp::Ready, interface_index});
        ReceiveXdpMessage(control, XdpOp::Active, interface_index);
#endif
    }
};
XdpTransport::XdpTransport(const Endpoint& endpoint, const std::string& broker_path)
    : InterfaceTransport({endpoint}), impl_(std::make_unique<Impl>()) {
    impl_->ConfigureRoute(endpoint);
    impl_->Bootstrap(endpoint, broker_path);
    impl_->AddRoute(endpoint);
}
XdpTransport::XdpTransport(const std::vector<Endpoint>& endpoints, const std::string& broker_path)
    : InterfaceTransport(endpoints), impl_(std::make_unique<Impl>()) {
    if (endpoints.empty())
        throw std::runtime_error("No Ethernet slaves discovered");
    for (const auto& ep : endpoints) {
        if (ep.interface_name != endpoints.front().interface_name || ep.port != 5000)
            throw std::invalid_argument("Slaves must share one interface and UDP 5000");
        (void) SlaveId(ep.address);
    }
    impl_->multi = true;
    impl_->ConfigureRoute(endpoints.front());
    if ((ntohl(impl_->route.local_ip) & 0xffffff00U) != 0xc0a86400U)
        throw std::invalid_argument("Host interface must use 192.168.100.0/24");
    ifreq netmask{};
    std::strncpy(netmask.ifr_name, endpoints.front().interface_name.c_str(), IFNAMSIZ - 1);
    Require(ioctl(impl_->udp, SIOCGIFNETMASK, &netmask) == 0, "Read interface netmask");
    if (ntohl(reinterpret_cast<sockaddr_in*>(&netmask.ifr_netmask)->sin_addr.s_addr) != 0xffffff00U)
        throw std::invalid_argument("Host interface requires netmask 255.255.255.0");
    impl_->Bootstrap(endpoints.front(), broker_path);
    for (const auto& ep : endpoints)
        impl_->AddRoute(ep);
}
XdpTransport::~XdpTransport() = default;
bool XdpTransport::Send(const MotorMessages& messages) {
    return Send(0, messages);
}
bool XdpTransport::Send(unsigned slave, const MotorMessages& messages) {
    return SendPayload(slave, EncodePayload(messages));
}

bool XdpTransport::SendPayload(unsigned slave, const std::vector<uint8_t>& payload) {
    ENCOS_TRACY_ZONE("Ethernet::SendPayload");
    auto& p = *impl_;
    const auto& route = p.routes.at(slave);
    auto& q = *p.queues.front();
    q.Reap();
    const auto bytes = EncodePacket(route, payload);
    if (bytes.size() > ENCOS_XDP_FRAME_SIZE)
        throw std::length_error("AF_XDP TX packet exceeds one frame");
    uint32_t index = 0;
    if (q.free_tx.empty() || xsk_ring_prod__reserve(&q.tx, 1, &index) != 1) {
        q.Kick();
        return false;
    }
    const auto address = q.free_tx.back();
    q.free_tx.pop_back();
    std::memcpy(static_cast<uint8_t*>(q.memory.data) + address, bytes.data(), bytes.size());
    auto* descriptor = xsk_ring_prod__tx_desc(&q.tx, index);
    descriptor->addr = address;
    descriptor->len = static_cast<uint32_t>(bytes.size());
    descriptor->options = 0;
    xsk_ring_prod__submit(&q.tx, 1);
    q.Kick();
    if (!p.collect_stats)
        return true;
    p.tx_packets++;
    const auto frames = DecodeRelayPackets(payload);
    if (frames) {
        for (const auto& frame : *frames) {
            p.tx_records += frame.records.size();
            for (const auto& record : frame.records) {
                const auto& message = record.message;
                if (message.bus_idx >= 0 && message.bus_idx < 8 && message.data.len == 8 &&
                    (message.data.data[0] & 0xe0) == 0) {
                    if (p.tx_controls[message.bus_idx] == 0 ||
                        p.tx_controls[message.bus_idx] == 1000) {
                        std::fprintf(
                            stderr, "%s control #%llu CAN%d id=%u flags=%u data=", "AF_XDP",
                            static_cast<unsigned long long>(p.tx_controls[message.bus_idx]),
                            message.bus_idx, message.data.id, message.data.frame_flags);
                        for (const auto byte : message.data.data)
                            std::fprintf(stderr, "%02x", byte);
                        std::fprintf(stderr, "\n");
                    }
                    p.tx_controls[message.bus_idx]++;
                }
            }
        }
    }
    return true;
}

unsigned XdpReceiver::Drain(XdpRings& q, const void* memory, unsigned quota, MotorMessages& result,
                            std::vector<ReceivedPinSample>* samples) {
    uint32_t index = 0;
    const auto count = xsk_ring_cons__peek(&q.rx, quota, &index);
    for (uint32_t i = 0; i < count; i++) {
        const auto* desc = xsk_ring_cons__rx_desc(&q.rx, index + i);
        const auto t7 = samples ? MonotonicNs() : 0;
        if (desc->addr >= ENCOS_XDP_RX_SIZE * ENCOS_XDP_FRAME_SIZE ||
            desc->len > ENCOS_XDP_FRAME_SIZE - (desc->addr % ENCOS_XDP_FRAME_SIZE))
            throw std::runtime_error("Invalid AF_XDP RX descriptor");
        const auto* data = static_cast<const uint8_t*>(memory) + desc->addr;
        uint32_t source = 0;
        if (desc->len >= 30)
            std::memcpy(&source, data + 26, 4);
        const auto peer = sources.find(source);
        std::vector<ReceivedPinSample> packet_samples;
        auto messages = peer == sources.end()
                            ? std::optional<MotorMessages>{}
                            : DecodePacket(routes.at(peer->second), data, desc->len, nullptr,
                                           samples ? &packet_samples : nullptr);
        if (collect_stats)
            ++q.stats.packets;
        if (messages) {
            for (auto& sample : packet_samples) {
                sample.index += result.size();
                sample.received_ns = t7;
                samples->push_back(sample);
            }
            if (collect_stats) {
                q.stats.records += messages->size();
                for (const auto& message : *messages)
                    if (message.bus_idx >= 0 && message.bus_idx < 8 && message.data.len == 8 &&
                        (message.data.data[0] & 0xe0) == 0x20)
                        rx_statuses[message.bus_idx]++;
            }
            if (multi)
                for (auto& message : *messages)
                    message.bus_idx |= static_cast<int>(peer->second << 16);
            result.insert(result.end(), messages->begin(), messages->end());
        } else if (collect_stats) {
            q.stats.invalid++;
            if (q.stats.invalid <= 3) {
                std::fprintf(stderr, "AF_XDP invalid packet (%u bytes): ", desc->len);
                const auto* bytes = static_cast<const uint8_t*>(memory) + desc->addr;
                for (uint32_t n = 0; n < desc->len; n++)
                    std::fprintf(stderr, "%02x", bytes[n]);
                std::fprintf(stderr, "\n");
            }
        }
        q.pending_fill.push_back(desc->addr & ~static_cast<uint64_t>(ENCOS_XDP_FRAME_SIZE - 1));
    }
    if (count)
        xsk_ring_cons__release(&q.rx, count);
    while (!q.pending_fill.empty() && xsk_ring_prod__reserve(&q.fill, 1, &index) == 1) {
        *xsk_ring_prod__fill_addr(&q.fill, index) = q.pending_fill.back();
        q.pending_fill.pop_back();
        xsk_ring_prod__submit(&q.fill, 1);
    }

    return count;
}
MotorMessages XdpTransport::Receive(std::vector<ReceivedPinSample>* samples) {
    ENCOS_TRACY_ZONE("Ethernet::Receive");
    auto& p = *impl_;
    p.queues.front()->Reap();
    p.queues.front()->Kick();
    MotorMessages result;
    PollRxQueues(p.queues.size(), p.next, [&](size_t index, unsigned quota) {
        auto& q = *p.queues[index];
        const auto count = p.Drain(q, q.memory.data, quota, result, samples);
        q.WakeRx();
        return count;
    });
    return result;
}
void XdpTransport::Wait(int milliseconds) {
    ENCOS_TRACY_ZONE("Ethernet::Wait");
    auto& p = *impl_;
    const int result = poll(p.descriptors.data(), p.descriptors.size(), milliseconds);
    if (result < 0 && errno != EINTR)
        Require(false, "Poll AF_XDP");
    if (result <= 0)
        return;
    for (const auto& descriptor : p.descriptors)
        if (descriptor.revents & (POLLHUP | POLLERR | POLLNVAL))
            throw std::runtime_error(
                "AF_XDP socket or broker disconnected; check RX queues and recreate adapter");
    if (p.descriptors.front().revents & POLLIN) {
        eventfd_t value;
        while (eventfd_read(p.wake, &value) < 0 && errno == EINTR) {}
    }
}
void XdpTransport::Notify() {
    while (eventfd_write(impl_->wake, 1) < 0 && errno == EINTR) {}
}
}  // namespace encos::ethernet
