// SPDX-FileCopyrightText: 2026 Encos
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <gtest/gtest.h>

#include "encos/encos_driver.h"
#include "platform/os.h"
TEST(EthernetUdp, PublishesFactoryAndRejectsInvalidEndpointWithoutHardware) {
#ifndef ENCOS_STATIC_MODE
    encos::platform::SetEnv("ENCOS_PLUGIN_PATH",
                            encos::platform::fs::absolute("./plugins").string());
#endif
    auto types = encos::GetAvailableAdapterTypes();
    ASSERT_NE(std::find(types.begin(), types.end(), "EthernetUdp"), types.end());
    auto interfaces = encos::GetAvailableInterface("EthernetUdp");
    auto expected = encos::platform::GetWiredInterfaceNames();
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(interfaces, expected);
    EXPECT_THROW(encos::MakeAdapter("EthernetUdp", "__missing_network_interface__"),
                 std::invalid_argument);
    EXPECT_THROW(
        encos::MakeAdapter("EthernetUdp", "__missing_network_interface__", "", encos::LogLevel::Off,
                           nlohmann::json{{"tsn", {{"unknown", 1}}}}),
        std::invalid_argument);
}
