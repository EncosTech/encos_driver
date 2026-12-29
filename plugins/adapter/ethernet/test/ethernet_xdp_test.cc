// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <arpa/inet.h>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ethernet/transport/linux/xdp.h"
#include "ethernet/transport/linux/xdp_bootstrap.h"
#include "ethernet/transport/linux/xdp_rings.h"
#include "ethernet/transport/linux/xdp_session.h"
#include "utils/fdBroker/file_capabilities.h"
namespace encos::ethernet {
namespace {
struct LocalSocket {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ~LocalSocket() {
        if (fd >= 0)
            close(fd);
    }
};

}  // namespace

TEST(EthernetXdp, BoundsWorkAndResumesAtNextQueue) {
    size_t next = 0;
    std::vector<size_t> visited;
    auto busy = [&](size_t n, unsigned quota) {
        visited.push_back(n);
        EXPECT_EQ(quota, 16u);
        return quota;
    };
    PollRxQueues(6, next, busy);
    EXPECT_EQ(visited, (std::vector<size_t>{0, 1, 2, 3}));
    visited.clear();
    PollRxQueues(6, next, busy);
    EXPECT_EQ(visited, (std::vector<size_t>{4, 5, 0, 1}));
    next = 0;
    PollRxQueues(1, next, [](size_t n, unsigned quota) {
        EXPECT_EQ(n, 0u);
        EXPECT_EQ(quota, 64u);
        return 1u;
    });
}
TEST(EthernetXdp, ReturnsFramesToOwnRingAndOffsetsSamplesAcrossSlaves) {
    XdpReceiver receiver;
    receiver.multi = true;
    receiver.collect_stats = true;
    MotorMessages messages;
    std::vector<ReceivedPinSample> samples;
    XdpRings rings[2];
    std::array<uint64_t, 4> returned[2]{};
    unsigned rx_cons[2]{}, fill_prod[2]{};
    XdpRxStats total;
    for (unsigned i = 0; i < 2; i++) {
        const unsigned slave = i + 1;
        Route host;
        host.local_ip = htonl(0xc0a864fe);
        host.remote_ip = htonl(0xc0a86400 + slave);
        host.local_port = 40000;
        receiver.sources.emplace(host.remote_ip, slave);
        receiver.routes.emplace(slave, host);
        Route board = host;
        std::swap(board.local_ip, board.remote_ip);
        std::swap(board.local_port, board.remote_port);
        MotorMessage message{};
        message.bus_idx = 2;
        message.data.id = 52;
        message.data.len = 1;
        RelayPinSampleReply stamp{0, 2, 0, 52};
        stamp.raw_ns = {1, 2, 3, 4, 5, 6};
        RelayWireOptions options{RelayProtocol::Emr2, 512, 42};
        auto payload =
            EncodeRelayPackets(RelayFrameType::HelperToRelay,
                               std::vector<RelayRecord>{{message, {EncodePinSampleReply(stamp)}}},
                               {}, options)
                .front();
        auto packet = EncodePacket(board, payload);
        std::vector<uint8_t> memory(4 * ENCOS_XDP_FRAME_SIZE);
        unsigned offset = i * 2 * ENCOS_XDP_FRAME_SIZE + 256;
        std::copy(packet.begin(), packet.end(), memory.begin() + offset);
        xdp_desc desc[2]{{offset, static_cast<unsigned>(packet.size()), 0},
                         {offset + ENCOS_XDP_FRAME_SIZE, 12, 0}};
        unsigned prod = 2, cons = 0, flags = 0;
        auto& q = rings[i];
        q.rx.producer = &prod;
        q.rx.consumer = &rx_cons[i];
        q.rx.mask = 1;
        q.rx.size = 2;
        q.rx.ring = desc;
        q.fill.producer = &fill_prod[i];
        q.fill.consumer = &cons;
        q.fill.mask = 3;
        q.fill.size = 4;
        q.fill.ring = returned[i].data();
        q.fill.flags = &flags;
        EXPECT_EQ(receiver.Drain(q, memory.data(), 16, messages, &samples), 2u);
        total += q.stats;
    }
    EXPECT_EQ(total.packets, 4u);
    EXPECT_EQ(total.records, 2u);
    EXPECT_EQ(total.invalid, 2u);
    ASSERT_EQ(samples.size(), 2u);
    ASSERT_EQ(messages.size(), 2u);
    for (unsigned i = 0; i < 2; i++) {
        EXPECT_EQ(rx_cons[i], 2u);
        EXPECT_EQ(fill_prod[i], 2u);
        EXPECT_EQ(returned[i][0], (i * 2 + 1) * ENCOS_XDP_FRAME_SIZE);
        EXPECT_EQ(returned[i][1], i * 2 * ENCOS_XDP_FRAME_SIZE);
        EXPECT_EQ(samples[i].index, i);
        EXPECT_GT(samples[i].received_ns, 0);
        EXPECT_EQ(messages[i].bus_idx, static_cast<int>(((i + 1) << 16) | 2));
    }
    EXPECT_GE(samples[1].received_ns, samples[0].received_ns);
}
TEST(EthernetXdp, ReapsQueueZeroCompletionsOnce) {
    XdpRings q;
    uint64_t addresses[]{4096, 8192};
    unsigned prod = 2, cons = 0;
    q.completion.producer = &prod;
    q.completion.consumer = &cons;
    q.completion.ring = addresses;
    q.completion.size = 2;
    q.completion.mask = 1;
    q.Reap();
    q.Reap();
    EXPECT_EQ(cons, 2u);
    EXPECT_EQ(q.free_tx, (std::vector<uint64_t>{4096, 8192}));
}
TEST(EthernetXdp, ValidatesActualQueueIdsAndTopology) {
    EXPECT_EQ(ValidateRxQueues({0}), RxQueues{0});
    EXPECT_EQ(ValidateRxQueues({3, 0, 63}), (RxQueues{0, 3, 63}));
    EXPECT_EQ(ValidateRxQueues({3, 2, 1, 0}), (RxQueues{0, 1, 2, 3}));
    for (const auto& bad : {RxQueues{}, RxQueues{3}, RxQueues{0, 0}, RxQueues{0, 64}})
        EXPECT_THROW(ValidateRxQueues(bad), std::runtime_error);
    const auto index = if_nametoindex("lo");
    EXPECT_EQ(ReadRxQueues("lo", index), RxQueues{0});
    EXPECT_THROW(ReadRxQueues("lo", index + 1), std::runtime_error);
    EXPECT_THROW(CheckRxQueues("lo", index, {0, 1}), std::runtime_error);
}
struct EthernetXdpControl : ::testing::Test {
    int pair[2]{-1, -1};
    void SetUp() override {
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    }
    void TearDown() override {
        for (int fd : pair)
            if (fd >= 0)
                close(fd);
    }
};
TEST_F(EthernetXdpControl, TransfersSparseQueuesAndConfirmsActivation) {
    const RxQueues ids{0, 3, 63};
    SendXdpMessage(pair[0], QueueList(9, ids));
    ReceiveQueueList(pair[1], 9, ids);
    for (unsigned id : ids) {
        SendXdpMessage(pair[0], XdpMessage{XdpOp::Queue, 9, id}, pair, 2);
        auto fds = ReceiveQueue(pair[1], 9, id);
        for (int fd : fds.values)
            EXPECT_EQ(fcntl(fd, F_GETFD), FD_CLOEXEC);
    }
    SendXdpMessage(pair[1], XdpMessage{XdpOp::Ready, 9});
    ReceiveXdpMessage(pair[0], XdpOp::Ready, 9);
    SendXdpMessage(pair[0], XdpMessage{XdpOp::Active, 9});
    ReceiveXdpMessage(pair[1], XdpOp::Active, 9);
}
TEST_F(EthernetXdpControl, RejectsWrongVersionInterfaceManifestAndRepeatedId) {
    auto version = QueueList(1, {0, 3});
    version.version--;
    for (auto bad : {version, QueueList(2, {0, 3}), QueueList(1, {0, 0}), QueueList(1, {0})}) {
        SendXdpMessage(pair[0], bad);
        EXPECT_THROW(ReceiveQueueList(pair[1], 1, {0, 3}), std::runtime_error);
    }
    SendXdpMessage(pair[0], XdpMessage{XdpOp::Queue, 1, 0}, pair, 2);
    EXPECT_THROW(ReceiveQueue(pair[1], 1, 3), std::runtime_error);
}
TEST_F(EthernetXdpControl, ClosesDescriptorsOnMalformedOrTruncatedPackets) {
    int pipe_fds[2];
    ASSERT_EQ(pipe2(pipe_fds, O_NONBLOCK | O_CLOEXEC), 0);
    int rights[]{pipe_fds[1], pipe_fds[1], pipe_fds[1]};
    for (unsigned count : {0, 1, 3}) {
        SendXdpMessage(pair[0], XdpMessage{XdpOp::Queue, 1, 0}, rights, count);
        EXPECT_THROW(ReceiveQueue(pair[1], 1, 0), std::runtime_error);
    }
    SendXdpMessage(pair[0], XdpMessage{XdpOp::Queue, 1, 0}, rights, 2);
    EXPECT_THROW(ReceiveQueue(pair[1], 1, 0), std::runtime_error);
    close(pipe_fds[1]);
    char value{};
    EXPECT_EQ(read(pipe_fds[0], &value, 1), 0);
    close(pipe_fds[0]);
    char packet[sizeof(XdpMessage) + 1]{};
    for (auto size : {sizeof(packet), sizeof(packet) - 2}) {
        ASSERT_GT(send(pair[0], packet, size, 0), 0);
        EXPECT_THROW(ReceiveQueue(pair[1], 1, 0), std::runtime_error);
    }
}
TEST_F(EthernetXdpControl, RejectsTimeoutAndClosedPeer) {
    EXPECT_THROW(ReceiveXdpMessage(pair[0], XdpOp::Ready, 1, 1), std::runtime_error);
    shutdown(pair[1], SHUT_RDWR);
    EXPECT_THROW(ReceiveXdpMessage(pair[0], XdpOp::Ready, 1), std::runtime_error);
    EXPECT_THROW(SendXdpMessage(pair[0], XdpMessage{XdpOp::Active, 1}), std::runtime_error);
}
#ifndef ENCOS_STATIC_MODE
TEST(EthernetXdp, FailedSessionDoesNotSendGatewayHeartbeat) {
    LocalSocket peer;
    ASSERT_GE(peer.fd, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(bind(peer.fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    socklen_t len = sizeof(address);
    ASSERT_EQ(getsockname(peer.fd, reinterpret_cast<sockaddr*>(&address), &len), 0);
    try {
        XdpTransport transport({"lo", "127.0.0.1", ntohs(address.sin_port)},
                               "/dev/null/missing-xdp-broker");
        FAIL() << "Unexpected XDP session";
    } catch (const std::exception& error) {
        const std::string message = error.what();
        EXPECT_TRUE(message.find("broker") != std::string::npos ||
                    message.find("EthernetXdpBrokerExecutable") != std::string::npos)
            << message;
    }
    char data[64];
    EXPECT_EQ(recv(peer.fd, data, sizeof(data), MSG_DONTWAIT), -1);
    EXPECT_EQ(errno, EAGAIN);
}
#endif

TEST(EthernetXdpSession, RejectsInvalidRequestsWithoutCreatingResources) {
    XdpSession session;
    EXPECT_EQ(session.SocketFd(), -1);
    EXPECT_EQ(session.MemoryFd(), -1);
    encos_xdp_request request{};
    std::fill(std::begin(request.interface_name), std::end(request.interface_name), 'x');
    EXPECT_THROW(session.OpenFile(request, "/nonexistent/filter.bpf.o"), std::runtime_error);
    EXPECT_THROW(session.OpenMemory(request, nullptr, 0), std::invalid_argument);
    EXPECT_EQ(session.SocketFd(), -1);
    EXPECT_EQ(session.MemoryFd(), -1);
}

}  // namespace encos::ethernet

TEST(EthernetCapabilities, RequiresBpfAndEffectiveNetworkCapabilities) {
    const std::vector<cap_value_t> required{CAP_NET_RAW, CAP_NET_ADMIN, CAP_BPF};
    for (const auto* incomplete :
         {"=", "cap_net_raw,cap_net_admin=ep", "cap_net_raw,cap_net_admin,cap_bpf=p"}) {
        cap_t caps = cap_from_text(incomplete);
        ASSERT_NE(caps, nullptr);
        EXPECT_FALSE(encos::fd_broker::HasCapabilities(caps, required));
        cap_free(caps);
    }
    cap_t caps = cap_from_text("cap_net_raw,cap_net_admin,cap_bpf=ep");
    ASSERT_NE(caps, nullptr);
    EXPECT_TRUE(encos::fd_broker::HasCapabilities(caps, required));
    cap_free(caps);
    EXPECT_FALSE(encos::fd_broker::HasCapabilities(nullptr, required));
    EXPECT_FALSE(encos::fd_broker::HasFileCapabilities("/nonexistent/encos-helper", required));
}
