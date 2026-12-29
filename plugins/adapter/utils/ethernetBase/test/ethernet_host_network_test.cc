// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>

#include "external/json.hpp"
#include "utils/ethernetBase/transport/linux/host_network.h"
#include "utils/ethernetBase/transport/linux/tsn_gate.h"

namespace encos::ethernet {
TEST(EthernetHostNetwork, TemporaryAddressOnManagedDhcpDoesNotCountAsStatic) {
    HostNetworkState state;
    state.managed = true;
    state.configured = true;
    state.available_for_activation = true;

    EXPECT_EQ(SelectHostNetworkAction(state), HostNetworkAction::ActivateNetworkManager);
}

TEST(EthernetHostNetwork, UsesExistingStaticAddressWithoutTakingOver) {
    HostNetworkState state;
    state.managed = true;
    state.configured = true;
    state.static_profile = true;

    EXPECT_EQ(SelectHostNetworkAction(state), HostNetworkAction::Reuse);
    state.managed = false;
    EXPECT_EQ(SelectHostNetworkAction(state), HostNetworkAction::Reuse);
}

TEST(EthernetHostNetwork, RequiresAnExplicitlyDedicatedUnmanagedInterface) {
    HostNetworkState state;
    EXPECT_THROW(SelectHostNetworkAction(state), std::runtime_error);
    state.exclusive = true;
    EXPECT_EQ(SelectHostNetworkAction(state), HostNetworkAction::ConfigureDirect);
}

TEST(EthernetHostNetwork, RejectsTakingOverAnInterfaceInUse) {
    HostNetworkState state;
    state.managed = true;
    state.available_for_activation = true;
    state.occupied = true;
    EXPECT_THROW(SelectHostNetworkAction(state), std::runtime_error);
    state.occupied = false;
    state.available_for_activation = false;
    state.exclusive = true;
    EXPECT_THROW(SelectHostNetworkAction(state), std::runtime_error);
}

class EthernetGateRequest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets), 0);
    }
    void TearDown() override {
        for (const int fd : sockets)
            if (fd >= 0)
                close(fd);
    }
    void Reply(const nlohmann::json& response) {
        const auto packet = response.dump();
        ASSERT_EQ(send(sockets[1], packet.data(), packet.size(), 0), ssize_t(packet.size()));
    }
    nlohmann::json TakeRequest() {
        char packet[1024];
        const ssize_t size = recv(sockets[1], packet, sizeof(packet), MSG_DONTWAIT);
        return size > 0 ? nlohmann::json::parse(packet, packet + size) : nullptr;
    }

    int sockets[2] = {-1, -1};
};

TEST_F(EthernetGateRequest, SendsRequestedWindowAndAcceptsResolvedAutomaticPhase) {
    const std::vector<std::string> gateways{"192.0.2.7"};
    TsnSubscription tsn{true, 4000, 1000, 50, UINT32_MAX};
    Reply({{"state", "active"},
           {"interface", "nic"},
           {"ifindex", 2},
           {"gateways", gateways},
           {"port", 5000},
           {"period_us", 1000},
           {"motor_window_bp", 4000},
           {"guard_us", 50},
           {"phase_us", 250}});
    EXPECT_EQ(RequestTsnGate(sockets[0], "nic", 2, tsn, gateways, 5000), 250U);
    const nlohmann::json expected = {{"op", "on"},           {"interface", "nic"},
                                     {"gateways", gateways}, {"port", 5000},
                                     {"period_us", 1000},    {"motor_window_bp", 4000},
                                     {"guard_us", 50},       {"phase_us", nullptr}};
    EXPECT_EQ(TakeRequest(), expected);
}

TEST_F(EthernetGateRequest, RejectsGateWithDifferentWindowAndSurfacesDaemonErrors) {
    const std::vector<std::string> gateways{"192.0.2.7"};
    TsnSubscription tsn{true, 4000, 1000, 50, 250};
    Reply({{"state", "active"},
           {"interface", "nic"},
           {"ifindex", 2},
           {"gateways", gateways},
           {"port", 5000},
           {"period_us", 1000},
           {"motor_window_bp", 5500},
           {"guard_us", 50},
           {"phase_us", 250}});
    EXPECT_THROW(RequestTsnGate(sockets[0], "nic", 2, tsn, gateways, 5000), std::runtime_error);
    EXPECT_EQ(TakeRequest().at("phase_us"), 250);
    Reply({{"state", "error"}, {"error", "interface busy"}});
    try {
        (void) RequestTsnGate(sockets[0], "nic", 2, tsn, gateways, 5000);
        FAIL() << "service declined the request";
    } catch (const std::runtime_error& err) {
        EXPECT_NE(std::string(err.what()).find("interface busy"), std::string::npos);
    }
}

TEST_F(EthernetGateRequest, ExplicitOffIsScopedToRequestedInterface) {
    TsnSubscription off;
    off.explicit_gate_off = true;
    Reply({{"state", "off"}, {"interface", "nic"}, {"ifindex", 2}});
    EXPECT_EQ(RequestTsnGate(sockets[0], "nic", 2, off, {}, 0), UINT32_MAX);
    EXPECT_EQ(TakeRequest(), (nlohmann::json{{"op", "off"}, {"interface", "nic"}}));
    Reply({{"state", "off"}, {"interface", "other"}, {"ifindex", 2}});
    EXPECT_THROW(RequestTsnGate(sockets[0], "nic", 2, off, {}, 0), std::runtime_error);
}
}  // namespace encos::ethernet
