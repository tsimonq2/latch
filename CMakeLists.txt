# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# The first version that knows how to ask GCC for C++26.
cmake_minimum_required(VERSION 3.30)
project(latch VERSION 0.0.1 LANGUAGES CXX)

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
    message(FATAL_ERROR "latch requires GCC 16 or newer (found ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION})")
endif()

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# latch has no C++ modules, and CMake 3.28 and newer would look for them.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

option(LATCH_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(LATCH_SANITIZERS "Build with address and undefined sanitizers" OFF)
option(LATCH_COVERAGE "Build with gcov coverage" OFF)
option(LATCH_ANALYZER "Build src with GCC -fanalyzer" OFF)

function(latch_warnings target)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wformat=2 -Wnull-dereference -Wundef)
    if(LATCH_WARNINGS_AS_ERRORS)
        target_compile_options(${target} PRIVATE -Werror)
    endif()
    if(LATCH_SANITIZERS)
        target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined)
    endif()
    if(LATCH_COVERAGE)
        target_compile_options(${target} PRIVATE --coverage -O0 -g)
        target_link_options(${target} PRIVATE --coverage)
    endif()
    if(LATCH_ANALYZER)
        target_compile_options(${target} PRIVATE -fanalyzer)
    endif()
endfunction()

add_library(latch_compiler INTERFACE)
target_include_directories(latch_compiler INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(latch_compiler INTERFACE cxx_std_26)

enable_testing()

add_library(latch_version STATIC src/version.cpp)
target_link_libraries(latch_version PUBLIC latch_compiler)
target_compile_definitions(latch_version PUBLIC LATCH_VERSION="${PROJECT_VERSION}")
latch_warnings(latch_version)

find_package(yaml-cpp REQUIRED)
if(TARGET yaml-cpp::yaml-cpp)
    set(LATCH_YAML yaml-cpp::yaml-cpp)
else()
    set(LATCH_YAML yaml-cpp)
endif()

add_library(latch_config STATIC src/config.cpp src/contrast.cpp)
target_link_libraries(latch_config PUBLIC latch_compiler ${LATCH_YAML})
latch_warnings(latch_config)

add_library(latch_state STATIC src/lock_state.cpp src/scale.cpp)
target_link_libraries(latch_state PUBLIC latch_compiler)
latch_warnings(latch_state)

add_executable(lock_state_test tests/lock_state_test.cpp)
target_link_libraries(lock_state_test PRIVATE latch_state)
target_include_directories(lock_state_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(lock_state_test)
add_test(NAME lock_state COMMAND lock_state_test)

add_executable(scale_test tests/scale_test.cpp)
target_link_libraries(scale_test PRIVATE latch_state)
target_include_directories(scale_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(scale_test)
add_test(NAME scale COMMAND scale_test)

enable_language(C)
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(WAYLAND_SERVER REQUIRED IMPORTED_TARGET wayland-server)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(LATCH_PROTO_DIR ${CMAKE_CURRENT_BINARY_DIR}/proto)
file(MAKE_DIRECTORY ${LATCH_PROTO_DIR})
set(LATCH_LOCK_XML ${CMAKE_CURRENT_SOURCE_DIR}/protocols/ext-session-lock-v1.xml)
set(LATCH_LOCK_HEADER ${LATCH_PROTO_DIR}/ext-session-lock-v1-client-protocol.h)
set(LATCH_LOCK_SERVER ${LATCH_PROTO_DIR}/ext-session-lock-v1-server-protocol.h)
set(LATCH_LOCK_CODE ${LATCH_PROTO_DIR}/ext-session-lock-v1-protocol.c)
add_custom_command(
    OUTPUT ${LATCH_LOCK_HEADER} ${LATCH_LOCK_SERVER} ${LATCH_LOCK_CODE}
    COMMAND ${WAYLAND_SCANNER} client-header ${LATCH_LOCK_XML} ${LATCH_LOCK_HEADER}
    COMMAND ${WAYLAND_SCANNER} server-header ${LATCH_LOCK_XML} ${LATCH_LOCK_SERVER}
    COMMAND ${WAYLAND_SCANNER} private-code ${LATCH_LOCK_XML} ${LATCH_LOCK_CODE}
    DEPENDS ${LATCH_LOCK_XML}
    VERBATIM)

set_source_files_properties(${LATCH_LOCK_CODE} PROPERTIES COMPILE_OPTIONS "-w")
add_library(latch_session STATIC src/session.cpp ${LATCH_LOCK_CODE})
target_include_directories(latch_session PUBLIC ${LATCH_PROTO_DIR})
target_link_libraries(latch_session PUBLIC latch_state PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON)
latch_warnings(latch_session)

add_executable(wayland_test tests/wayland_test.cpp)
target_include_directories(wayland_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${LATCH_PROTO_DIR})
target_link_libraries(wayland_test PRIVATE latch_session PkgConfig::WAYLAND_SERVER PkgConfig::XKBCOMMON)
latch_warnings(wayland_test)
add_test(NAME wayland COMMAND wayland_test)

find_package(Qt6 REQUIRED COMPONENTS Widgets DBus)
qt_standard_project_setup()

add_library(latch_ui STATIC src/lock_view.cpp src/settings.cpp src/control.cpp)
target_link_libraries(latch_ui PUBLIC latch_config latch_session Qt6::Widgets)
latch_warnings(latch_ui)

add_executable(lock_view_test tests/lock_view_test.cpp)
target_link_libraries(lock_view_test PRIVATE latch_ui Qt6::Widgets)
target_include_directories(lock_view_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(lock_view_test)
add_test(NAME lock_view COMMAND lock_view_test)

add_executable(settings_test tests/settings_test.cpp)
target_link_libraries(settings_test PRIVATE latch_ui Qt6::Widgets)
target_include_directories(settings_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_compile_definitions(settings_test PRIVATE LATCH_BIN="$<TARGET_FILE:latch>")
add_dependencies(settings_test latch)
latch_warnings(settings_test)
add_test(NAME settings COMMAND settings_test)

pkg_check_modules(PAM REQUIRED IMPORTED_TARGET pam)
add_library(latch_auth STATIC src/auth.cpp)
target_link_libraries(latch_auth PUBLIC latch_compiler PkgConfig::PAM)
latch_warnings(latch_auth)
target_link_libraries(latch_config PUBLIC latch_auth)

add_executable(auth_unit_test tests/auth_unit_test.cpp)
target_link_libraries(auth_unit_test PRIVATE latch_auth)
target_include_directories(auth_unit_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(auth_unit_test)
add_test(NAME auth_unit COMMAND auth_unit_test)

find_library(PAM_WRAPPER pam_wrapper)
if(PAM_WRAPPER)
    get_filename_component(PAM_WRAPPER_DIR "${PAM_WRAPPER}" DIRECTORY)
    find_file(PAM_MATRIX pam_matrix.so
        HINTS "${PAM_WRAPPER_DIR}/pam_wrapper"
        PATH_SUFFIXES pam_wrapper)
endif()
if(PAM_WRAPPER AND PAM_MATRIX)
    add_executable(auth_test tests/auth_test.cpp)
    target_link_libraries(auth_test PRIVATE latch_auth)
    target_include_directories(auth_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_compile_definitions(auth_test PRIVATE
        LATCH_PAM_WRAPPER_PATH="${PAM_WRAPPER}"
        LATCH_PAM_MATRIX_PATH="${PAM_MATRIX}")
    if(LATCH_SANITIZERS)
        execute_process(
            COMMAND ${CMAKE_CXX_COMPILER} -print-file-name=libasan.so
            OUTPUT_VARIABLE LATCH_ASAN_LIB
            OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(EXISTS "${LATCH_ASAN_LIB}")
            target_compile_definitions(auth_test PRIVATE LATCH_ASAN_PRELOAD="${LATCH_ASAN_LIB}")
        endif()
    endif()
    latch_warnings(auth_test)
    add_test(NAME auth COMMAND auth_test)
    set_tests_properties(auth PROPERTIES TIMEOUT 30)
else()
    message(STATUS "libpam_wrapper or pam_matrix.so not found; the live PAM test is skipped")
endif()

add_library(latch_daemon STATIC src/daemon.cpp src/logind.cpp)
target_link_libraries(latch_daemon PUBLIC latch_config Qt6::DBus)
latch_warnings(latch_daemon)

add_executable(daemon_test tests/daemon_test.cpp)
target_link_libraries(daemon_test PRIVATE latch_daemon)
target_include_directories(daemon_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(daemon_test)
add_test(NAME daemon COMMAND daemon_test)

add_executable(logind_display_test tests/logind_display_test.cpp)
target_link_libraries(logind_display_test PRIVATE latch_daemon Qt6::Core Qt6::DBus)
target_include_directories(logind_display_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(logind_display_test)
add_test(NAME logind_display COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/logind_display.sh $<TARGET_FILE:logind_display_test>)
set_tests_properties(logind_display PROPERTIES TIMEOUT 15)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SYSTEMD IMPORTED_TARGET libsystemd)

qt_add_executable(latch src/main.cpp src/runtime.cpp src/cli.cpp)
target_link_libraries(latch PRIVATE latch_ui latch_auth latch_daemon latch_version Qt6::Widgets Qt6::DBus)
if(TARGET PkgConfig::SYSTEMD)
    target_link_libraries(latch PRIVATE PkgConfig::SYSTEMD)
    target_compile_definitions(latch PRIVATE LATCH_HAVE_SYSTEMD=1)
endif()
latch_warnings(latch)

add_test(NAME cmake_version COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake_version.sh ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME cli_version COMMAND latch --version)
set_tests_properties(cli_version PROPERTIES PASS_REGULAR_EXPRESSION "0\\.0\\.1")
add_test(NAME cli_config COMMAND latch --print-config)
add_test(NAME cli_help COMMAND latch --help)
set(LATCH_EXPECT sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/expect_exit.sh)
add_test(NAME cli_missing_config COMMAND ${LATCH_EXPECT} 4 "cannot read /nonexistent/latch.yaml"
         $<TARGET_FILE:latch> --config /nonexistent/latch.yaml)
set_tests_properties(cli_missing_config PROPERTIES
    ENVIRONMENT "HOME=/nonexistent;XDG_CONFIG_HOME=/nonexistent;XDG_CONFIG_DIRS=/nonexistent")
add_test(NAME cli_bad_fd COMMAND ${LATCH_EXPECT} 4 "ready fd must be an integer >= 3"
         $<TARGET_FILE:latch> --ready-fd 1)
add_test(NAME cli_closed_ready_fd COMMAND ${LATCH_EXPECT} 4 "ready fd is not a writable pipe"
         $<TARGET_FILE:latch> --ready-fd 99 --require-lock lock)
add_test(NAME cli_missing_pam COMMAND ${LATCH_EXPECT} 4 "PAM service latch-service-that-does-not-exist is missing"
         $<TARGET_FILE:latch> --pam-service latch-service-that-does-not-exist --require-lock lock)
add_test(NAME daemon_live COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/daemon_live.sh $<TARGET_FILE:latch>)
add_test(NAME direct_lock COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/direct_lock.sh $<TARGET_FILE:latch>)
set_tests_properties(direct_lock PROPERTIES TIMEOUT 60)
add_test(NAME sway_lock COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/sway_lock.sh $<TARGET_FILE:latch>)
set_tests_properties(sway_lock PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
if(PAM_WRAPPER AND PAM_MATRIX)
    set(LATCH_PAM_PRELOAD "${PAM_WRAPPER}")
    if(LATCH_SANITIZERS AND EXISTS "${LATCH_ASAN_LIB}")
        set(LATCH_PAM_PRELOAD "${LATCH_ASAN_LIB}:${PAM_WRAPPER}")
    endif()
    add_test(NAME sway_screen COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/sway_screen.sh $<TARGET_FILE:latch>
             ${LATCH_PAM_PRELOAD} ${PAM_MATRIX})
else()
    add_test(NAME sway_screen COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/sway_screen.sh $<TARGET_FILE:latch>)
endif()
set_tests_properties(sway_screen PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
add_test(NAME sleep_retry COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/sleep_retry.sh $<TARGET_FILE:latch>)
set_tests_properties(sleep_retry PROPERTIES TIMEOUT 20)

qt_add_executable(runtime_lock_test tests/runtime_lock_test.cpp src/runtime.cpp src/control.cpp)
target_link_libraries(runtime_lock_test PRIVATE latch_daemon Qt6::Core Qt6::DBus)
target_include_directories(runtime_lock_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
target_compile_definitions(runtime_lock_test PRIVATE
    FAKE_LOCKER_PATH="${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_locker.sh")
latch_warnings(runtime_lock_test)
qt_add_executable(daemon_driver tests/daemon_driver.cpp src/runtime.cpp src/control.cpp)
target_link_libraries(daemon_driver PRIVATE latch_daemon Qt6::Core Qt6::DBus)
latch_warnings(daemon_driver)
add_test(NAME unlock_signal COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/unlock_signal.sh
         $<TARGET_FILE:daemon_driver> $<TARGET_FILE:latch>)
set_tests_properties(unlock_signal PROPERTIES TIMEOUT 45)
add_test(NAME runtime_lock COMMAND runtime_lock_test)
set_tests_properties(runtime_lock PROPERTIES TIMEOUT 70)
add_test(NAME recovery_retry COMMAND runtime_lock_test retry-chain)
set_tests_properties(recovery_retry PROPERTIES TIMEOUT 40)
add_test(NAME locker_handover COMMAND runtime_lock_test handover)
set_tests_properties(locker_handover PROPERTIES TIMEOUT 60)
set_tests_properties(cli_config PROPERTIES
    PASS_REGULAR_EXPRESSION "ui\\.prompt=Password"
    ENVIRONMENT "HOME=/nonexistent;XDG_CONFIG_HOME=/nonexistent;XDG_CONFIG_DIRS=/nonexistent")

find_program(SCDOC scdoc REQUIRED)
set(LATCH_MAN1 ${CMAKE_CURRENT_BINARY_DIR}/latch.1)
set(LATCH_MAN5 ${CMAKE_CURRENT_BINARY_DIR}/latch.5)
add_custom_command(
    OUTPUT ${LATCH_MAN1}
    COMMAND sh -c "${SCDOC} < ${CMAKE_CURRENT_SOURCE_DIR}/doc/latch.1.scd > ${LATCH_MAN1}"
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/doc/latch.1.scd
    VERBATIM)
add_custom_command(
    OUTPUT ${LATCH_MAN5}
    COMMAND sh -c "${SCDOC} < ${CMAKE_CURRENT_SOURCE_DIR}/doc/latch.5.scd > ${LATCH_MAN5}"
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/doc/latch.5.scd
    VERBATIM)
add_custom_target(latch_man ALL DEPENDS ${LATCH_MAN1} ${LATCH_MAN5})

include(GNUInstallDirs)

# The install script resolves relative directories against the prefix that
# cmake --install uses, so --prefix moves every file together.
set(LATCH_SYSTEMD_USER_UNIT_DIR "" CACHE PATH "Install directory for systemd user units")
set(LATCH_UNITDIR "${LATCH_SYSTEMD_USER_UNIT_DIR}")
set(LATCH_UNITDIR_CHOSEN ON)
if(NOT LATCH_UNITDIR)
    set(LATCH_UNITDIR_CHOSEN OFF)
    set(LATCH_UNITDIR "lib/systemd/user")
    if(CMAKE_INSTALL_PREFIX STREQUAL "/usr" OR CMAKE_INSTALL_PREFIX STREQUAL "/")
        pkg_check_modules(SYSTEMD_UNIT QUIET systemd)
        if(SYSTEMD_UNIT_FOUND)
            pkg_get_variable(LATCH_SYSTEMD_USER_UNIT_FROM_PC systemd systemduserunitdir)
            if(LATCH_SYSTEMD_USER_UNIT_FROM_PC)
                set(LATCH_UNITDIR "${LATCH_SYSTEMD_USER_UNIT_FROM_PC}")
            endif()
        endif()
    endif()
endif()
# Created here, so that an install as root leaves the directory writable.
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/generated)
configure_file(cmake/latch_install.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/latch_install.cmake @ONLY)

install(TARGETS latch RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES ${LATCH_MAN1} DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
install(FILES ${LATCH_MAN5} DESTINATION ${CMAKE_INSTALL_MANDIR}/man5)
install(FILES data/io.github.tsimonq2.latch.desktop data/io.github.tsimonq2.latch.settings.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(SCRIPT ${CMAKE_CURRENT_BINARY_DIR}/latch_install.cmake)

add_test(NAME install_layout COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/install_layout.sh
         ${CMAKE_BINARY_DIR} ${CMAKE_INSTALL_PREFIX} ${CMAKE_INSTALL_SYSCONFDIR} ${LATCH_UNITDIR}
         ${LATCH_UNITDIR_CHOSEN} ${CMAKE_INSTALL_BINDIR} ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(install_layout PROPERTIES TIMEOUT 120)

add_executable(spawn_path_test tests/spawn_path_test.cpp)
target_link_libraries(spawn_path_test PRIVATE latch_compiler)
target_include_directories(spawn_path_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(spawn_path_test)
add_test(NAME spawn_path COMMAND spawn_path_test)

add_executable(locker_record_test tests/locker_record_test.cpp)
target_link_libraries(locker_record_test PRIVATE latch_compiler)
target_include_directories(locker_record_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(locker_record_test)
add_test(NAME locker_record COMMAND locker_record_test)

add_executable(cli_test tests/cli_test.cpp src/cli.cpp)
target_link_libraries(cli_test PRIVATE latch_config latch_auth)
target_include_directories(cli_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(cli_test)
add_test(NAME cli COMMAND cli_test)

add_executable(config_test tests/config_test.cpp)
target_link_libraries(config_test PRIVATE latch_config)
target_include_directories(config_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
latch_warnings(config_test)
add_test(NAME config COMMAND config_test)

# No test may reach the host's compositor, latch daemon, config or logind, and
# none may run forever. A test that needs one of them starts its own and
# overrides these values.
get_property(LATCH_TESTS DIRECTORY PROPERTY TESTS)
foreach(test IN LISTS LATCH_TESTS)
    set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT
        "DBUS_SYSTEM_BUS_ADDRESS=unix:path=/nonexistent/latch-test-bus"
        "HOME=/nonexistent" "XDG_CONFIG_HOME=/nonexistent" "XDG_CONFIG_DIRS=/nonexistent"
        "XDG_RUNTIME_DIR=/nonexistent")
    set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT_MODIFICATION
        "WAYLAND_DISPLAY=unset:" "WAYLAND_SOCKET=unset:" "DISPLAY=unset:")
    get_test_property(${test} TIMEOUT LATCH_TEST_TIMEOUT)
    if(NOT LATCH_TEST_TIMEOUT)
        set_tests_properties(${test} PROPERTIES TIMEOUT 60)
    endif()
endforeach()
