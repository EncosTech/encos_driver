# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.18)
if(NOT TARGET EthernetBase)
    add_subdirectory(../utils/ethernetBase ${CMAKE_BINARY_DIR}/plugins/ethernetBase)
endif()
if(MSVC)
    add_compile_options(/utf-8)
endif()
add_library(EthernetUdpAdapterSupport STATIC ethernet_udp_adapter.cc)
set_target_properties(EthernetUdpAdapterSupport PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(EthernetUdpAdapterSupport PUBLIC EthernetBase)
if(NOT ENCOS_STATIC_MODE)
    add_library(EthernetUdpPlugin SHARED plugin_entry.cc)
    encos_configure_plugin_library(EthernetUdpPlugin)
    target_link_libraries(EthernetUdpPlugin PRIVATE EthernetUdpAdapterSupport)
endif()
if(WIN32 AND NOT ENCOS_STATIC_MODE AND ENCOS_BUILD_TESTS)
    add_test(NAME EthernetUdpWindowsPluginSmoke COMMAND EthernetWindowsPluginSmoke EthernetUdp)
    set_tests_properties(EthernetUdpWindowsPluginSmoke PROPERTIES TIMEOUT 15
        ENVIRONMENT "ENCOS_PLUGIN_PATH=$<TARGET_FILE_DIR:EthernetUdpPlugin>")
endif()
if(ENCOS_BUILD_TESTS)
    encos_register_plugin_tests(
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_udp_test.cc
        LIBRARIES EthernetUdpAdapterSupport)
endif()
