# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.18)
project(EncosEthernetBase)
if(MSVC)
    add_compile_options(/utf-8)
endif()
add_library(EthernetProtocol STATIC protocol/gateway_payload.cc protocol/ipv4.cc protocol/management_protocol.cc)
set_target_properties(EthernetProtocol PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(EthernetProtocol PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../..)
target_link_libraries(EthernetProtocol PUBLIC EncosMotorDriverBase)
add_library(EthernetManagement STATIC ethernet_management.cc)
set_target_properties(EthernetManagement PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(EthernetManagement PUBLIC EthernetProtocol)
add_library(EthernetBase STATIC ethernet_base_adapter.cc transport/udp_transport.cc)
set_target_properties(EthernetBase PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(EthernetBase PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../../src)
target_include_directories(EthernetBase PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
target_link_libraries(EthernetBase PUBLIC EthernetManagement)

if(ENCOS_ENABLE_TRACY)
    target_include_directories(EthernetBase PRIVATE ${ENCOS_TRACY_SOURCE_DIR}/public)
    target_compile_definitions(EthernetBase PRIVATE TRACY_ENABLE TRACY_ON_DEMAND)
endif()

if(WIN32)
    target_sources(EthernetManagement PRIVATE transport/windows/datagram.cc)
    target_compile_definitions(EthernetManagement PUBLIC _WIN32_WINNT=0x0600 WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(EthernetManagement PUBLIC ws2_32 iphlpapi)
    target_sources(EthernetBase PRIVATE transport/windows/interface.cc)
    if(ENCOS_STATIC_MODE)
        target_sources(EthernetBase PRIVATE transport/windows/network_configuration.cc)
    else()
        target_link_libraries(EthernetBase PRIVATE shell32)
        add_executable(EthernetNetworkHelperExecutable transport/windows/network_helper.cc
            transport/windows/network_configuration.cc)
        target_link_libraries(EthernetNetworkHelperExecutable PRIVATE iphlpapi)
    endif()
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SYSTEMD REQUIRED libsystemd)
    if(ENCOS_PORTABLE_LINUX)
        pkg_check_modules(ETHERNET_CAP REQUIRED libcap)
        # 可移植镜像通过 CMAKE_PREFIX_PATH 提供静态库，libcap.pc 可能只列出系统目录。
        find_library(ETHERNET_CAP_ARCHIVE NAMES libcap.a
            HINTS ${ETHERNET_CAP_STATIC_LIBRARY_DIRS} REQUIRED)
        set(ENCOS_CAP_LIBRARY "${ETHERNET_CAP_ARCHIVE}")
    endif()
    find_package(Threads REQUIRED)
    target_sources(EthernetBase PRIVATE transport/linux/pin_clock_session.cc)
    add_executable(EthernetPinClockExecutable transport/linux/tsn_clock.cc)
    target_include_directories(EthernetPinClockExecutable PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../../include ${CMAKE_CURRENT_SOURCE_DIR}/../..)
    target_link_libraries(EthernetPinClockExecutable PRIVATE Threads::Threads)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
        target_link_libraries(EthernetPinClockExecutable PRIVATE stdc++fs)
    endif()
    set_target_properties(EthernetPinClockExecutable PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins" INSTALL_RPATH "")
    add_dependencies(EthernetBase EthernetPinClockExecutable)
    target_sources(EthernetManagement PRIVATE transport/linux/datagram.cc)

    add_library(EthernetNetworkControl STATIC transport/linux/network_control.cc transport/linux/tsn_gate_kernel.cc)
    set_target_properties(EthernetNetworkControl PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(EthernetNetworkControl PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../../../../include)
    target_link_libraries(EthernetNetworkControl PUBLIC Threads::Threads)
    target_sources(EthernetBase PRIVATE transport/linux/host_network.cc transport/linux/network_manager.cc
        transport/linux/interface_transport.cc transport/linux/helper_process.cc transport/linux/tsn_gate.cc)
    target_include_directories(EthernetBase PRIVATE ${SYSTEMD_INCLUDE_DIRS})
    target_link_libraries(EthernetBase PRIVATE ${SYSTEMD_LIBRARIES} ${ENCOS_CAP_LIBRARY})
    target_link_libraries(EthernetPinClockExecutable PRIVATE EthernetNetworkControl ${ENCOS_CAP_LIBRARY})
    if(ENCOS_STATIC_MODE)
        target_link_libraries(EthernetBase PRIVATE EthernetNetworkControl)
    else()
        add_executable(EthernetNetworkHelperExecutable transport/linux/network_helper.cc)
        target_link_libraries(EthernetNetworkHelperExecutable PRIVATE EthernetNetworkControl)
    endif()
endif()
if(TARGET EthernetNetworkHelperExecutable)
    set_target_properties(EthernetNetworkHelperExecutable PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins")
    add_dependencies(EthernetBase EthernetNetworkHelperExecutable)
endif()
if(ENCOS_ENABLE_INSTALL)
    install(TARGETS EthernetNetworkHelperExecutable RUNTIME DESTINATION ${ENCOS_PLUGIN_INSTALL_LIBDIR})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        install(TARGETS EthernetPinClockExecutable RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/encos)
        install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/70-encos-ptp.rules DESTINATION lib/udev/rules.d)
        configure_file(
            ${CMAKE_CURRENT_SOURCE_DIR}/../../../../cmake/set_pin_clock_capabilities.sh.in
            ${CMAKE_CURRENT_BINARY_DIR}/set_pin_clock_capabilities.sh
            @ONLY
        )
        install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/set_pin_clock_capabilities.sh
            DESTINATION ${ENCOS_PLUGIN_INSTALL_LIBDIR})
        install(CODE "
            if(\"\$ENV{DESTDIR}\" STREQUAL \"\")
                execute_process(
                    COMMAND \"\${CMAKE_INSTALL_PREFIX}/${ENCOS_PLUGIN_INSTALL_LIBDIR}/set_pin_clock_capabilities.sh\" \"\${CMAKE_INSTALL_PREFIX}\" --reload-udev
                    RESULT_VARIABLE _pin_caps
                )
                if(NOT _pin_caps EQUAL 0)
                    message(FATAL_ERROR \"Failed to authorize EthernetPinClockExecutable.\")
                endif()
            endif()
        ")
        set(PLUGIN_CAPABILITIES "cap_net_admin+ep")
        set(PLUGIN_EXECUTABLE_BASENAME "EthernetNetworkHelperExecutable")
        configure_file(
            ${CMAKE_CURRENT_SOURCE_DIR}/../../../../cmake/set_socket_capabilities.sh.in
            ${CMAKE_CURRENT_BINARY_DIR}/set_ethernet_network_capabilities.sh
            @ONLY
        )
        install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/set_ethernet_network_capabilities.sh
            DESTINATION ${ENCOS_PLUGIN_INSTALL_LIBDIR}
        )
        install(CODE "
            if(\"\$ENV{DESTDIR}\" STREQUAL \"\")
                execute_process(
                    COMMAND \"\${CMAKE_INSTALL_PREFIX}/${ENCOS_PLUGIN_INSTALL_LIBDIR}/set_ethernet_network_capabilities.sh\" \"\${CMAKE_INSTALL_PREFIX}\"
                    RESULT_VARIABLE _setcap_result
                    OUTPUT_VARIABLE _setcap_output
                    ERROR_VARIABLE _setcap_error
                )
                if(_setcap_output)
                    message(STATUS \"\${_setcap_output}\")
                endif()
                if(_setcap_error)
                    message(STATUS \"\${_setcap_error}\")
                endif()
                if(NOT _setcap_result EQUAL 0)
                    message(FATAL_ERROR \"Failed to set capabilities for EthernetNetworkHelperExecutable (exit \${_setcap_result}).\")
                endif()
            endif()
        ")
    endif()
endif()
set(ethernet_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_channel_count_test.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_protocol_test.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_initialization_test.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_discovery_test.cc)
if(WIN32)
    list(APPEND ethernet_tests ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_windows_test.cc)
else()
    list(APPEND ethernet_tests
        ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_datagram_linux_test.cc
        ${CMAKE_CURRENT_SOURCE_DIR}/test/tsn_gate_rollback_test.cc
        ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_host_network_test.cc)
endif()
if(ENCOS_BUILD_TESTS)
    set(ethernet_test_libraries EthernetBase)
    if(NOT WIN32)
        list(APPEND ethernet_test_libraries EthernetNetworkControl)
    endif()
    encos_register_plugin_tests(SOURCES ${ethernet_tests}
        LIBRARIES ${ethernet_test_libraries}
        INCLUDE_DIRECTORIES ${CMAKE_CURRENT_SOURCE_DIR}/../.. ${CMAKE_CURRENT_BINARY_DIR})
endif()
if(WIN32 AND NOT ENCOS_STATIC_MODE AND ENCOS_BUILD_TESTS)
    add_executable(EthernetWindowsPluginSmoke test/ethernet_windows_plugin_smoke.cc)
    target_link_libraries(EthernetWindowsPluginSmoke PRIVATE EncosMotorDriver)
    set_target_properties(EthernetWindowsPluginSmoke PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()
