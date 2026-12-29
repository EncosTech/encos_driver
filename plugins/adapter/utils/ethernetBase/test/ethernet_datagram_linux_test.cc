// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include "utils/fdBroker/file_capabilities.h"
#ifdef __linux__
#include <arpa/inet.h>
#include <cstdlib>
#include <cstring>
#include <future>
#include <gtest/gtest.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "external/json.hpp"
#include "utils/ethernetBase/ethernet_tx_queue.h"
#include "utils/ethernetBase/protocol/gateway_payload.h"
#include "utils/ethernetBase/transport/datagram.h"
#include "utils/ethernetBase/transport/linux/network_control.h"
#include "utils/ethernetBase/transport/linux/pin_rx_coalescing.h"
#include "utils/ethernetBase/transport/linux/tsn_clock.h"
#include "utils/ethernetBase/transport/transport.h"
namespace encos::ethernet {
namespace {
struct LocalSocket {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ~LocalSocket() {
        if (fd >= 0)
            close(fd);
    }
};

struct FakeCoalescing {
    uint32_t rx = 3, tx = 3;
    bool paired = false, can_set = true;
    unsigned reads = 0, writes = 0;
    unsigned first_failed_read = 0, failed_read_count = 0;

    bool operator()(ethtool_coalesce& config) {
        if (config.cmd == ETHTOOL_GCOALESCE) {
            ++reads;
            if (reads >= first_failed_read && reads - first_failed_read < failed_read_count)
                return false;
            config.rx_coalesce_usecs = rx;
            config.tx_coalesce_usecs = tx;
            return true;
        }
        ++writes;
        if (config.cmd != ETHTOOL_SCOALESCE || !can_set || config.tx_coalesce_usecs != tx)
            return false;
        rx = config.rx_coalesce_usecs;
        if (paired)
            tx = rx;
        return true;
    }
};
}  // namespace
TEST(EthernetPinCoalescing, TunesDefaultAndRestoresPairedQueues) {
    FakeCoalescing iface;
    iface.paired = true;
    const auto ioctl = [&](ethtool_coalesce& config) {
        return iface(config);
    };
    tsn::PinRxCoalescing session;
    ASSERT_EQ(session.Enable(ioctl), tsn::PinRxCoalescing::Result::Applied);
    EXPECT_EQ(iface.rx, 20U);
    EXPECT_EQ(iface.tx, 20U);
    EXPECT_EQ(iface.reads, 2U);
    EXPECT_TRUE(session.Restore(ioctl));
    EXPECT_EQ(iface.rx, 3U);
    EXPECT_EQ(iface.tx, 3U);
    EXPECT_EQ(iface.reads, 4U);
    EXPECT_EQ(iface.writes, 2U);
}

TEST(EthernetPinCoalescing, PreservesFixedAndUnsupportedSettings) {
    for (auto iface :
         {FakeCoalescing{50, 100}, FakeCoalescing{3, 70}, FakeCoalescing{3, 3, false, false}}) {
        const auto original = iface;
        const auto ioctl = [&](ethtool_coalesce& config) {
            return iface(config);
        };
        tsn::PinRxCoalescing session;
        EXPECT_EQ(session.Enable(ioctl), tsn::PinRxCoalescing::Result::Skipped);
        EXPECT_TRUE(session.Restore(ioctl));
        EXPECT_EQ(iface.rx, original.rx);
        EXPECT_EQ(iface.tx, original.tx);
        EXPECT_EQ(iface.writes, original.can_set ? 0U : 1U);
    }
}

TEST(EthernetPinCoalescing, PreservesExternalChangesWhileRestoringSessionSetting) {
    for (const auto new_rx : {20U, 50U}) {
        FakeCoalescing iface;
        const auto ioctl = [&](ethtool_coalesce& config) {
            return iface(config);
        };
        tsn::PinRxCoalescing session;
        ASSERT_EQ(session.Enable(ioctl), tsn::PinRxCoalescing::Result::Applied);
        iface.rx = new_rx;
        iface.tx = 100;
        EXPECT_TRUE(session.Restore(ioctl));
        EXPECT_EQ(iface.rx, new_rx == 20 ? 3U : new_rx);
        EXPECT_EQ(iface.tx, 100U);
    }
}

TEST(EthernetPinCoalescing, RollsBackFailedReadbackAndRetriesAtClose) {
    for (const auto failed_reads : {1U, 2U}) {
        FakeCoalescing iface;
        iface.first_failed_read = 2;
        iface.failed_read_count = failed_reads;
        const auto ioctl = [&](ethtool_coalesce& config) {
            return iface(config);
        };
        tsn::PinRxCoalescing session;
        EXPECT_EQ(session.Enable(ioctl), tsn::PinRxCoalescing::Result::Unverified);
        EXPECT_EQ(iface.rx, failed_reads == 1 ? 3U : 20U);
        EXPECT_TRUE(session.Restore(ioctl));
        EXPECT_EQ(iface.rx, 3U);
        EXPECT_EQ(iface.writes, 2U);
    }
}

class PinClockSessionTestAccess {
public:
    static std::string InstalledHelper(const std::string& bundled) {
        return PinClockSession::InstalledHelper(bundled);
    }
    static std::unique_ptr<PinClockSession> Adopt(int fd, const std::array<uint8_t, 8>& gm) {
        auto session = std::unique_ptr<PinClockSession>(new PinClockSession());
        session->fd_ = fd;
        session->gm_ = gm;
        return session;
    }
};

TEST(EthernetPinClock, PrefersTrustedBundledHelper) {
    const std::string executable = "/usr/bin/true";
    struct stat st {};
    if (lstat(executable.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
        (st.st_mode & 0022))
        GTEST_SKIP() << "No trusted system test executable";
    EXPECT_EQ(PinClockSessionTestAccess::InstalledHelper(executable), executable);
}

TEST(EthernetPinClock, UntrustedBundleUsesTheSameFallbackAsAnAbsentBundle) {
    std::string expected;
    try {
        expected = PinClockSessionTestAccess::InstalledHelper("");
    } catch (const std::runtime_error&) {}
    for (const auto* candidate : {"EthernetPinClockExecutable", "/tmp/../usr/bin/true",
                                  "/tmp/EthernetPinClockExecutable"}) {
        if (expected.empty()) {
            EXPECT_THROW(PinClockSessionTestAccess::InstalledHelper(candidate), std::runtime_error);
        } else {
            EXPECT_EQ(PinClockSessionTestAccess::InstalledHelper(candidate), expected);
        }
    }
}

TEST(EthernetPinClock, MapsBracketedHostPointsAndPreservesRawSamplesOnDiscontinuity) {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), 0);
    LocalSocket helper{pair[0]};
    PinSample sample;
    sample.gm_id[0] = 7;
    sample.gm_valid = 0x3c;
    auto clock = PinClockSessionTestAccess::Adopt(pair[1], sample.gm_id);
    const auto base = MonotonicTimeNs() - 10000000;
    sample.raw_ns = {base + 100, base + 200, 3, 4, 5, 6, base + 700, base + 800};
    sample.gm_ns = {0, 0, 13, 14, 15, 16, 0, 0};
    std::vector<PinSample> replies;
    auto deliver = [&](const PinSample& s) {
        replies.push_back(s);
    };
    auto anchor = [&](uint64_t mono, uint64_t phc) {
        const auto data = nlohmann::json{
            {"state", "anchor"},
            {"mono_ns", std::to_string(mono)},
            {"phc_ns", std::to_string(phc)},
            {"span_ns", 10}}.dump();
        ASSERT_EQ(send(helper.fd, data.data(), data.size(), MSG_NOSIGNAL),
                  static_cast<ssize_t>(data.size()));
        clock->Poll(deliver);
    };
    anchor(base, 10000);
    clock->Submit(sample, deliver);
    EXPECT_TRUE(replies.empty());
    anchor(base + 1000, 11000);
    ASSERT_EQ(replies.size(), 1u);
    EXPECT_EQ(replies.back().gm_valid, 0xff);
    EXPECT_EQ(replies.back().raw_ns, sample.raw_ns);
    EXPECT_EQ(replies.back().gm_ns,
              (std::array<uint64_t, 8>{10100, 10200, 13, 14, 15, 16, 10700, 10800}));
    sample.gm_id[0]++;
    clock->Submit(sample, deliver);
    ASSERT_EQ(replies.size(), 2u);
    EXPECT_EQ(replies.back().gm_ns, sample.gm_ns);
    sample.gm_id[0]--;
    for (auto i : {0, 1, 6, 7})
        sample.raw_ns[i] += 1000;
    clock->Submit(sample, deliver);
    anchor(base + 2000, 10000000);
    ASSERT_EQ(replies.size(), 3u);
    EXPECT_EQ(replies.back().gm_valid, 0x3c);
    EXPECT_EQ(replies.back().gm_ns, sample.gm_ns);
}
TEST(EthernetNetwork, RefusesLoopbackBeforeChangingInterface) {
    EXPECT_THROW(ConfigureInterfaceDirect("lo", if_nametoindex("lo")), std::runtime_error);
}

static Endpoint LocalEndpoint(sockaddr_in& local) {
    ifaddrs* addresses = nullptr;
    if (getifaddrs(&addresses) != 0)
        throw std::runtime_error("getifaddrs");
    std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> owner(addresses, freeifaddrs);
    Endpoint endpoint;
    for (auto* item = addresses; item; item = item->ifa_next) {
        if (!item->ifa_addr || item->ifa_addr->sa_family != AF_INET ||
            !(item->ifa_flags & IFF_UP) || !(item->ifa_flags & IFF_BROADCAST) ||
            (item->ifa_flags & IFF_LOOPBACK))
            continue;
        local = *reinterpret_cast<sockaddr_in*>(item->ifa_addr);
        char address[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &local.sin_addr, address, sizeof address);
        endpoint = {item->ifa_name, address, 0};
        break;
    }
    return endpoint;
}
TEST(EthernetUdp, FiltersPeersPreservesSamplesAndWakes) {
    sockaddr_in local{};
    auto endpoint = LocalEndpoint(local);
    if (endpoint.interface_name.empty())
        GTEST_SKIP() << "No local IPv4 interface";
    LocalSocket server, foreign;
    ASSERT_EQ(bind(server.fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)), 0);
    socklen_t len = sizeof(local);
    ASSERT_EQ(getsockname(server.fd, reinterpret_cast<sockaddr*>(&local), &len), 0);
    endpoint.port = ntohs(local.sin_port);
    auto transport = CreateUdpTransport({endpoint}, false);
    MotorMessage message{};
    message.bus_idx = 2;
    message.data.id = 52;
    message.data.len = 1;
    auto request = EncodePayload({message});
    ASSERT_TRUE(transport->SendPayload(0, request));
    sockaddr_in client{};
    timeval timeout{1, 0};
    ASSERT_EQ(setsockopt(server.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);
    std::vector<uint8_t> packet(1600);
    auto bytes = recvfrom(server.fd, packet.data(), packet.size(), 0,
                          reinterpret_cast<sockaddr*>(&client), &len);
    ASSERT_EQ(bytes, static_cast<ssize_t>(request.size()));
    packet.resize(bytes);
    EXPECT_EQ(packet, request);
    auto reply = [&](int fd, const std::vector<uint8_t>& data) {
        ASSERT_EQ(
            sendto(fd, data.data(), data.size(), 0, reinterpret_cast<sockaddr*>(&client), len),
            static_cast<ssize_t>(data.size()));
    };
    packet[4] = 2;
    reply(foreign.fd, packet);
    reply(server.fd, std::vector<uint8_t>(1600, 1));
    reply(server.fd, packet);
    RelayPinSampleReply stamp{0, 2, 0, 52};
    stamp.raw_ns = {1, 2, 3, 4, 5, 6};
    RelayWireOptions options{RelayProtocol::Emr2, 512, 42};
    const auto sample =
        EncodeRelayPackets(RelayFrameType::HelperToRelay,
                           std::vector<RelayRecord>{{message, {EncodePinSampleReply(stamp)}}}, {},
                           options)
            .front();
    reply(server.fd, sample);
    reply(server.fd, sample);
    transport->Wait(500);
    EXPECT_TRUE(transport->Receive().empty());
    std::vector<ReceivedPinSample> samples;
    auto messages = transport->Receive(&samples);
    ASSERT_EQ(messages.size(), 3u);
    EXPECT_EQ(messages.front().bus_idx, 2);
    ASSERT_EQ(samples.size(), 2u);
    EXPECT_EQ(samples[0].index, 1u);
    EXPECT_EQ(samples[1].index, 2u);
    EXPECT_EQ(samples[1].session, 42u);
    EXPECT_GT(samples[0].received_ns, 0u);
    EXPECT_GE(samples[1].received_ns, samples[0].received_ns);
    auto waiting = std::async(std::launch::async, [&] {
        transport->Wait(2000);
    });
    EXPECT_EQ(waiting.wait_for(std::chrono::milliseconds(25)), std::future_status::timeout);
    transport->Notify();
    EXPECT_EQ(waiting.wait_for(std::chrono::milliseconds(500)), std::future_status::ready);
    waiting.get();
}
TEST(EthernetDatagram, RecoversAfterPeerPortClosesAndReopens) {
    sockaddr_in local{};
    auto endpoint = LocalEndpoint(local);
    if (endpoint.interface_name.empty())
        GTEST_SKIP() << "No active IPv4 broadcast interface";
    LocalSocket reservation;
    ASSERT_GE(reservation.fd, 0);
    ASSERT_EQ(bind(reservation.fd, reinterpret_cast<sockaddr*>(&local), sizeof local), 0);
    socklen_t length = sizeof local;
    ASSERT_EQ(getsockname(reservation.fd, reinterpret_cast<sockaddr*>(&local), &length), 0);
    endpoint.port = ntohs(local.sin_port);
    auto channel = ConnectDatagram(endpoint);
    close(reservation.fd);
    reservation.fd = -1;
    const uint8_t query[] = {1, 2, 3};
    ASSERT_TRUE(channel->Send(query, sizeof query));
    ASSERT_TRUE(channel->Wait(1000));
    uint8_t reply[16]{};
    EXPECT_NO_THROW(EXPECT_EQ(channel->Receive(reply, sizeof reply), 0U));
    LocalSocket recovered;
    ASSERT_GE(recovered.fd, 0);
    ASSERT_EQ(bind(recovered.fd, reinterpret_cast<sockaddr*>(&local), sizeof local), 0);
    ASSERT_TRUE(channel->Send(query, sizeof query));
    sockaddr_in client{};
    length = sizeof client;
    timeval timeout{1, 0};
    ASSERT_EQ(setsockopt(recovered.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout), 0);
    ASSERT_EQ(recvfrom(recovered.fd, reply, sizeof reply, 0, reinterpret_cast<sockaddr*>(&client),
                       &length),
              3);
    ASSERT_EQ(sendto(recovered.fd, reply, 3, 0, reinterpret_cast<sockaddr*>(&client), length), 3);
    ASSERT_TRUE(channel->Wait(1000));
    EXPECT_EQ(channel->Receive(reply, sizeof reply), 3U);
}
}  // namespace encos::ethernet
#endif
