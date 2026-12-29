// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#ifdef _WIN32
#include "windows/socket.h"
#else
#include <cerrno>
#include <poll.h>
#include <sys/eventfd.h>
#include <system_error>
#include <unistd.h>
#endif
#include <map>

#include "datagram.h"
#include "interface_transport.h"
#include "utils/ethernetBase/ethernet_slave.h"
#include "utils/ethernetBase/ethernet_tx_queue.h"
#include "utils/ethernetBase/protocol/gateway_payload.h"
namespace encos::ethernet {
namespace {
#ifdef _WIN32
struct SocketEvent {
    WSAEVENT handle = WSACreateEvent();
    SocketEvent() {
        if (handle == WSA_INVALID_EVENT)
            SocketError("WSACreateEvent");
    }
    ~SocketEvent() {
        WSACloseEvent(handle);
    }
    SocketEvent(const SocketEvent&) = delete;
    SocketEvent& operator=(const SocketEvent&) = delete;
};
#else
struct WakeEvent {
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    WakeEvent() {
        if (fd < 0)
            throw std::system_error(errno, std::generic_category(), "UDP eventfd");
    }
    WakeEvent(const WakeEvent&) = delete;
    WakeEvent& operator=(const WakeEvent&) = delete;
    ~WakeEvent() {
        close(fd);
    }
};
#endif
class UdpTransport final : public InterfaceTransport {
#ifdef _WIN32
    SocketEvent readable_, wake_;
#else
    WakeEvent wake_;
    std::vector<pollfd> descriptors_{{wake_.fd, POLLIN, 0}};
#endif
    using Peers = std::map<unsigned, std::unique_ptr<DatagramChannel>>;
    Peers peers_;
    Peers::iterator next_;
    bool multi_;

public:
    UdpTransport(const std::vector<Endpoint>& endpoints, bool multi)
        : InterfaceTransport(endpoints), multi_(multi) {
        for (const auto& endpoint : endpoints) {
            const auto id = multi ? SlaveId(endpoint.address) : 0;
#ifdef _WIN32
            auto channel = ConnectWindowsDatagram(endpoint, readable_.handle);
#else
            int fd = -1;
            auto channel = ConnectLinuxDatagram(endpoint, fd);
            descriptors_.push_back({fd, POLLIN, 0});
#endif
            if (!peers_.emplace(id, std::move(channel)).second)
                throw std::invalid_argument("Duplicate Ethernet peer");
        }
        if (peers_.empty())
            throw std::invalid_argument("No Ethernet peers");
        next_ = peers_.begin();
    }
    bool Send(unsigned slave, const MotorMessages& messages) override {
        return SendPayload(slave, EncodePayload(messages));
    }
    bool SendPayload(unsigned slave, const std::vector<uint8_t>& payload) override {
        return peers_.at(slave)->Send(payload.data(), payload.size());
    }

    MotorMessages Receive(std::vector<ReceivedPinSample>* samples) override {
#ifdef _WIN32
        WSAResetEvent(readable_.handle);
#endif
        MotorMessages result;
        unsigned budget = 64;
        std::array<uint8_t, 1472> packet{};
        for (std::size_t visited = 0; visited < peers_.size() && budget; ++visited) {
            auto& peer = *next_++;
            if (next_ == peers_.end())
                next_ = peers_.begin();
            const unsigned quota = peers_.size() == 1 ? 64 : 16;
            for (unsigned i = 0; i < quota && budget; ++i) {
                const auto size = peer.second->Receive(packet.data(), packet.size());
                if (!size)
                    break;
                --budget;
                const auto t7 = samples ? MonotonicTimeNs() : 0;
                std::vector<ReceivedPinSample> stamps;
                auto messages =
                    DecodePayload(packet.data(), size, nullptr, samples ? &stamps : nullptr);
                if (!messages)
                    continue;
                if (samples)
                    for (auto& stamp : stamps) {
                        stamp.index += result.size();
                        stamp.received_ns = t7;
                        samples->push_back(stamp);
                    }
                for (auto& message : *messages) {
                    if (multi_)
                        message.bus_idx |= static_cast<int>(peer.first << 16);
                    result.push_back(message);
                }
            }
        }
        return result;
    }
    void Wait(int milliseconds) override {
#ifdef _WIN32
        const WSAEVENT events[] = {readable_.handle, wake_.handle};
        const auto result =
            WSAWaitForMultipleEvents(2, events, FALSE, static_cast<DWORD>(milliseconds), FALSE);
        if (result == WSA_WAIT_FAILED)
            SocketError("WSAWaitForMultipleEvents");
        if (result == WSA_WAIT_EVENT_0 + 1)
            WSAResetEvent(wake_.handle);

#else
        const auto count = poll(descriptors_.data(), descriptors_.size(), milliseconds);
        if (count < 0 && errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "UDP poll");
        if (count > 0 && (descriptors_.front().revents & POLLIN)) {
            eventfd_t value;
            while (eventfd_read(wake_.fd, &value) < 0 && errno == EINTR) {}
        }
#endif
    }
    void Notify() override {
#ifdef _WIN32
        WSASetEvent(wake_.handle);
#else
        while (eventfd_write(wake_.fd, 1) < 0 && errno == EINTR) {}
#endif
    }
};
}  // namespace
std::unique_ptr<Transport> CreateUdpTransport(const std::vector<Endpoint>& endpoints, bool multi) {
#ifdef _WIN32
    InitializeWinsock();
#endif
    return std::make_unique<UdpTransport>(endpoints, multi);
}
}  // namespace encos::ethernet
