# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.18)
if(NOT TARGET EthernetBase)
    add_subdirectory(../utils/ethernetBase ${CMAKE_BINARY_DIR}/plugins/ethernetBase)
endif()
if(MSVC)
    add_compile_options(/utf-8)
endif()
add_library(EthernetAdapterSupport STATIC ethernet_adapter.cc)
set_target_properties(EthernetAdapterSupport PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(EthernetAdapterSupport PUBLIC EthernetBase)
target_include_directories(EthernetAdapterSupport PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../../src)
if(ENCOS_ENABLE_TRACY)
    target_include_directories(EthernetAdapterSupport PRIVATE ${ENCOS_TRACY_SOURCE_DIR}/public)
    target_compile_definitions(EthernetAdapterSupport PRIVATE TRACY_ENABLE TRACY_ON_DEMAND)
endif()
if(NOT WIN32)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(XDP REQUIRED IMPORTED_TARGET libxdp)
    pkg_check_modules(BPF REQUIRED IMPORTED_TARGET libbpf)
    find_program(BPF_CLANG NAMES clang clang-20 clang-19 clang-18 clang-17 clang-16 REQUIRED)
    set(_ethernet_link_libraries PkgConfig::XDP PkgConfig::BPF)
    if(ENCOS_PORTABLE_LINUX)
        pkg_check_modules(ETHERNET_PORTABLE REQUIRED libxdp libbpf libelf zlib libcap)
        find_library(ETHERNET_CAP_ARCHIVE NAMES libcap.a
            PATHS ${ETHERNET_PORTABLE_STATIC_LIBRARY_DIRS} NO_DEFAULT_PATH REQUIRED)
        set(ENCOS_CAP_LIBRARY "${ETHERNET_CAP_ARCHIVE}")
        set(_ethernet_link_libraries "")
        foreach(_library IN LISTS ETHERNET_PORTABLE_STATIC_LIBRARIES)
            if(_library MATCHES "^(pthread|dl|rt|m)$")
                list(APPEND _ethernet_link_libraries "${_library}")
            else()
                unset(_ethernet_archive CACHE)
                find_library(_ethernet_archive NAMES "lib${_library}.a"
                    PATHS ${ETHERNET_PORTABLE_STATIC_LIBRARY_DIRS} NO_DEFAULT_PATH REQUIRED)
                list(APPEND _ethernet_link_libraries "${_ethernet_archive}")
            endif()
        endforeach()
    endif()
    set(_ethernet_bpf_includes "")
    foreach(_include IN LISTS XDP_INCLUDE_DIRS BPF_INCLUDE_DIRS)
        list(APPEND _ethernet_bpf_includes "-I${_include}")
    endforeach()
    set(bpf_output "${CMAKE_BINARY_DIR}/plugins/ethernet_xdp.bpf.o")
    add_custom_command(OUTPUT "${bpf_output}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/plugins"
        COMMAND ${BPF_CLANG} -O2 -g -target bpf
            -I/usr/include/${CMAKE_LIBRARY_ARCHITECTURE} -I${CMAKE_CURRENT_SOURCE_DIR}/..
            ${_ethernet_bpf_includes}
            -c ${CMAKE_CURRENT_SOURCE_DIR}/transport/linux/xdp.bpf.c -o ${bpf_output}
        DEPENDS transport/linux/xdp.bpf.c transport/linux/xdp_shared.h VERBATIM)
    add_custom_target(EthernetXdpFilter DEPENDS "${bpf_output}")
    target_sources(EthernetAdapterSupport PRIVATE transport/linux/xdp.cc transport/linux/factory.cc)
    target_link_libraries(EthernetAdapterSupport PRIVATE ${_ethernet_link_libraries} ${ENCOS_CAP_LIBRARY})
    target_include_directories(EthernetAdapterSupport PRIVATE ${XDP_INCLUDE_DIRS} ${BPF_INCLUDE_DIRS})
    add_library(EthernetXdpBootstrap STATIC transport/linux/xdp_bootstrap.cc)
    set_target_properties(EthernetXdpBootstrap PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(EthernetAdapterSupport PRIVATE EthernetXdpBootstrap)
    add_library(EthernetXdpSession STATIC transport/linux/xdp_session.cc)
    set_target_properties(EthernetXdpSession PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(EthernetXdpSession PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
    target_include_directories(EthernetXdpSession PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../../../include ${XDP_INCLUDE_DIRS} ${BPF_INCLUDE_DIRS})
    target_link_libraries(EthernetXdpSession PUBLIC EthernetXdpBootstrap ${_ethernet_link_libraries}
        ${ENCOS_CAP_LIBRARY})
    if(ENCOS_STATIC_MODE)
        set(bpf_header "${CMAKE_CURRENT_BINARY_DIR}/ethernet_xdp_embedded.generated.h")
        add_custom_command(OUTPUT "${bpf_header}"
            COMMAND ${CMAKE_COMMAND} "-DINPUT=${bpf_output}" "-DOUTPUT=${bpf_header}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_bpf.cmake"
            DEPENDS "${bpf_output}" embed_bpf.cmake VERBATIM)
        target_sources(EthernetAdapterSupport PRIVATE "${bpf_header}")
        target_include_directories(EthernetAdapterSupport PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
        target_link_libraries(EthernetAdapterSupport PRIVATE EthernetXdpSession)
    else()
        add_executable(EthernetXdpBrokerExecutable transport/linux/xdp_broker.cc)
        target_link_libraries(EthernetXdpBrokerExecutable PRIVATE EthernetXdpSession)
        add_dependencies(EthernetXdpBrokerExecutable EthernetXdpFilter)
        set(ethernet_helper EthernetXdpBrokerExecutable)
    endif()
endif()
if(ethernet_helper)
    set_target_properties(${ethernet_helper} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins")
endif()
if(NOT ENCOS_STATIC_MODE)
    add_library(EthernetPlugin SHARED plugin_entry.cc)
    encos_configure_plugin_library(EthernetPlugin)
    target_link_libraries(EthernetPlugin PRIVATE EthernetAdapterSupport)
    if(TARGET EthernetXdpBrokerExecutable)
        add_dependencies(EthernetPlugin EthernetXdpBrokerExecutable)
    endif()
endif()
if(ENCOS_ENABLE_INSTALL AND NOT WIN32)
    install(TARGETS EthernetXdpBrokerExecutable RUNTIME DESTINATION ${ENCOS_PLUGIN_INSTALL_LIBDIR})
    install(FILES ${bpf_output} DESTINATION ${ENCOS_PLUGIN_INSTALL_LIBDIR})
    set(PLUGIN_CAPABILITIES "cap_net_raw,cap_net_admin,cap_bpf+ep")
    set(PLUGIN_EXECUTABLE_BASENAME "EthernetXdpBrokerExecutable")
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../cmake/set_socket_capabilities.sh.in
        ${CMAKE_CURRENT_BINARY_DIR}/set_ethernet_capabilities.sh
        @ONLY
    )
    install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/set_ethernet_capabilities.sh
        DESTINATION ${ENCOS_PLUGIN_INSTALL_LIBDIR}
    )
    install(CODE "
        if(\"\$ENV{DESTDIR}\" STREQUAL \"\")
            execute_process(
                COMMAND \"\${CMAKE_INSTALL_PREFIX}/${ENCOS_PLUGIN_INSTALL_LIBDIR}/set_ethernet_capabilities.sh\" \"\${CMAKE_INSTALL_PREFIX}\"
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
                message(FATAL_ERROR \"Failed to set capabilities for EthernetXdpBrokerExecutable (exit \${_setcap_result}).\")
            endif()
        endif()
    ")
endif()
if(ENCOS_BUILD_TESTS AND NOT WIN32)
    encos_register_plugin_tests(
        SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_xdp_test.cc
        LIBRARIES EthernetAdapterSupport EthernetXdpSession)
    if(ENCOS_STATIC_MODE AND NOT WIN32)
        encos_register_plugin_tests(
            SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/test/ethernet_static_test.cc
            LIBRARIES EthernetAdapterSupport EthernetXdpSession
            INCLUDE_DIRECTORIES ${CMAKE_CURRENT_BINARY_DIR})
    endif()
endif()
if(WIN32 AND NOT ENCOS_STATIC_MODE AND ENCOS_BUILD_TESTS)
    add_test(NAME EthernetWindowsPluginSmoke COMMAND EthernetWindowsPluginSmoke Ethernet)
    set_tests_properties(EthernetWindowsPluginSmoke PROPERTIES TIMEOUT 15
        ENVIRONMENT "ENCOS_PLUGIN_PATH=$<TARGET_FILE_DIR:EthernetPlugin>")
endif()
