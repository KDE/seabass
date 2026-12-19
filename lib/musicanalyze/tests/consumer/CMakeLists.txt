# SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
#
# SPDX-License-Identifier: BSD-2-Clause

# A project that uses an installed musicanalyze, the two ways a project
# finds it: find_package and pkg-config. tests/package_test.cmake builds
# it against a fresh install and runs both programs.
cmake_minimum_required(VERSION 3.16)
project(musicanalyze_consumer LANGUAGES CXX)

if(NOT DEFINED MUSICANALYZE_EXPECTED_VERSION)
    message(FATAL_ERROR "Say which version is installed: -DMUSICANALYZE_EXPECTED_VERSION=x.y.z")
endif()

find_package(musicanalyze ${MUSICANALYZE_EXPECTED_VERSION} EXACT CONFIG REQUIRED)
get_target_property(_type musicanalyze::musicanalyze TYPE)
message(STATUS "musicanalyze ${musicanalyze_VERSION}, ${_type}, from ${musicanalyze_DIR}")
if(DEFINED MUSICANALYZE_EXPECT_SHARED)
    if(MUSICANALYZE_EXPECT_SHARED AND NOT _type STREQUAL "SHARED_LIBRARY")
        message(FATAL_ERROR "musicanalyze was built shared and installed as ${_type}")
    elseif(NOT MUSICANALYZE_EXPECT_SHARED AND NOT _type STREQUAL "STATIC_LIBRARY")
        message(FATAL_ERROR "musicanalyze was built static and installed as ${_type}")
    endif()
endif()

add_executable(consumer_cmake consumer.cpp)
target_link_libraries(consumer_cmake PRIVATE musicanalyze::musicanalyze)
target_compile_definitions(consumer_cmake PRIVATE "EXPECTED_VERSION=\"${MUSICANALYZE_EXPECTED_VERSION}\"")

# pkg-config, where there is one: every Linux and macOS build has it, and
# there it is required; MSVC on Windows usually goes without.
find_package(PkgConfig)
if(PkgConfig_FOUND)
    pkg_check_modules(MUSICANALYZE_PC REQUIRED IMPORTED_TARGET musicanalyze=${MUSICANALYZE_EXPECTED_VERSION})
    add_executable(consumer_pkgconfig consumer.cpp)
    target_link_libraries(consumer_pkgconfig PRIVATE PkgConfig::MUSICANALYZE_PC)
    target_compile_definitions(consumer_pkgconfig PRIVATE "EXPECTED_VERSION=\"${MUSICANALYZE_EXPECTED_VERSION}\"")
elseif(NOT WIN32)
    message(FATAL_ERROR "No pkg-config found: the pkg-config file cannot be tried")
endif()
