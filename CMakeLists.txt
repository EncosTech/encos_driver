# SPDX-FileCopyrightText: 2026 Encos
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.14)
project(example_igh C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CTest)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_path(IGH_ECRT_INCLUDE_DIR ecrt.h
    PATHS /usr/local/include /usr/include
)
find_library(IGH_ECAT_LIBRARY ethercat
    PATHS /usr/local/lib /usr/lib /usr/lib64
)

if(NOT IGH_ECRT_INCLUDE_DIR OR NOT IGH_ECAT_LIBRARY)
    message(FATAL_ERROR "IGH EtherCAT master headers/libraries not found (ecrt.h / libethercat).")
endif()

add_library(example_igh_core STATIC
    src/adapter_config.c
    src/gateway_pdo.c
    src/igh_gateway.c
    src/can_fd_pdo.c
    src/demo_timing.c
    src/external_device.c
    src/ethercat_layer.c
    src/motor_layer.c
    src/motor_models.c
)

target_include_directories(example_igh_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${IGH_ECRT_INCLUDE_DIR}
)

target_link_libraries(example_igh_core PUBLIC ${IGH_ECAT_LIBRARY} m)

add_executable(example_igh_demo examples/main.c)
target_link_libraries(example_igh_demo PRIVATE example_igh_core)

if(BUILD_TESTING)
    add_executable(example_igh_gateway_tests tests/test_gateway_pdo.c)
    target_link_libraries(example_igh_gateway_tests PRIVATE example_igh_core)
    add_test(NAME example_igh_gateway_tests COMMAND example_igh_gateway_tests)

    add_executable(example_igh_tests tests/test_core.c)
    target_link_libraries(example_igh_tests PRIVATE example_igh_core)
    add_test(NAME example_igh_tests COMMAND example_igh_tests)
endif()

if(BUILD_TESTING)
    add_executable(example_igh_recovery_tests tests/test_recovery.c)
    target_link_libraries(example_igh_recovery_tests PRIVATE example_igh_core)
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=clock_gettime")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_master_receive")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_domain_process")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_domain_state")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_master_state")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_domain_queue")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_master_send")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_slave_config_state")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_master_application_time")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_master_sync_reference_clock")
    target_link_options(example_igh_recovery_tests PRIVATE "-Wl,--wrap=ecrt_master_sync_slave_clocks")
    add_test(NAME example_igh_recovery_tests COMMAND example_igh_recovery_tests)
endif()

add_custom_target(format-check
    COMMAND bash scripts/run_clang_format.sh --check
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    VERBATIM
)
add_custom_target(tidy
    COMMAND bash scripts/run_clang_tidy.sh ${CMAKE_BINARY_DIR}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    VERBATIM
)

if(BUILD_TESTING)
    add_executable(example_igh_adapter_config_tests tests/test_adapter_config.c)
    target_link_libraries(example_igh_adapter_config_tests PRIVATE example_igh_core)
    target_link_options(example_igh_adapter_config_tests PRIVATE "-Wl,--wrap=ecrt_slave_config_sdo32")
    target_link_options(example_igh_adapter_config_tests PRIVATE "-Wl,--wrap=ecrt_slave_config_sdo8")
    add_test(NAME example_igh_adapter_config_tests COMMAND example_igh_adapter_config_tests)
endif()

if(BUILD_TESTING)
    add_executable(example_igh_demo_startup_tests tests/test_demo_startup.c)
    target_link_libraries(example_igh_demo_startup_tests PRIVATE example_igh_core)
    target_link_options(example_igh_demo_startup_tests PRIVATE "-Wl,--wrap=ec_master_open_with_configs" "-Wl,--wrap=sched_setscheduler")
    target_link_options(example_igh_demo_startup_tests PRIVATE "-Wl,--wrap=ec_master_cycle")
    target_link_options(example_igh_demo_startup_tests PRIVATE "-Wl,--wrap=ec_master_send_packet")
    target_link_options(example_igh_demo_startup_tests PRIVATE "-Wl,--wrap=ec_master_close")
    target_link_options(example_igh_demo_startup_tests PRIVATE "-Wl,--wrap=clock_gettime" "-Wl,--wrap=clock_nanosleep")
    add_test(NAME example_igh_demo_startup_tests COMMAND example_igh_demo_startup_tests)
endif()

if(BUILD_TESTING)
    add_executable(example_igh_pdo_registration_tests tests/test_pdo_registration.c)
    target_link_libraries(example_igh_pdo_registration_tests PRIVATE example_igh_core)
    foreach(symbol ecrt_request_master ecrt_release_master ecrt_master ecrt_master_get_slave
                   ecrt_master_get_sync_manager ecrt_master_get_pdo ecrt_master_get_pdo_entry
                   ecrt_master_create_domain ecrt_master_slave_config ecrt_slave_config_pdos
                   ecrt_slave_config_reg_pdo_entry_pos ecrt_domain_reg_pdo_entry_list
                   ecrt_slave_config_dc ecrt_master_select_reference_clock ecrt_master_set_send_interval
                   ecrt_master_activate ecrt_domain_data ecrt_domain_size)
        target_link_options(example_igh_pdo_registration_tests PRIVATE "-Wl,--wrap=${symbol}")
    endforeach()
    add_test(NAME example_igh_pdo_registration_tests COMMAND example_igh_pdo_registration_tests)
endif()

if(BUILD_TESTING)
    add_executable(example_igh_gateway_registration_tests tests/test_igh_gateway.c)
    target_link_libraries(example_igh_gateway_registration_tests PRIVATE example_igh_core)
    foreach(symbol ecrt_master_get_slave ecrt_master_get_sync_manager ecrt_master_get_pdo
                   ecrt_master_get_pdo_entry ecrt_master_sdo_upload ecrt_master_sdo_download
                   ecrt_slave_config_sync_manager ecrt_slave_config_pdo_assign_clear
                   ecrt_slave_config_pdo_assign_add ecrt_slave_config_pdo_mapping_clear
                   ecrt_slave_config_pdo_mapping_add ecrt_slave_config_reg_pdo_entry_pos
                   ecrt_slave_config_create_sdo_request ecrt_sdo_request_timeout
                   ecrt_sdo_request_read ecrt_sdo_request_state ecrt_sdo_request_data
                   ecrt_sdo_request_data_size)
        target_link_options(example_igh_gateway_registration_tests PRIVATE "-Wl,--wrap=${symbol}")
    endforeach()
    add_test(NAME example_igh_gateway_registration_tests COMMAND example_igh_gateway_registration_tests)
endif()
