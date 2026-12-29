# SPDX-FileCopyrightText: Ben Briedis
# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(midi2toMPE LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(JACK REQUIRED IMPORTED_TARGET jack)
# The ALSA sequencer's MIDI 2.0 support arrived in alsa-lib 1.2.10.
pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa>=1.2.10)
# OSC, for the NSM session protocol.
pkg_check_modules(LIBLO REQUIRED IMPORTED_TARGET liblo)
find_package(Threads REQUIRED)

# The conversion, with no I/O in it, so tests can drive it directly.
add_library(converter_core STATIC src/converter.cpp src/settings.cpp)
target_include_directories(converter_core PUBLIC src)
target_compile_options(converter_core PRIVATE -Wall -Wextra)

add_executable(midi2toMPE src/main.cpp src/alsaSeq.cpp src/nsmClient.cpp)
target_link_libraries(midi2toMPE PRIVATE converter_core PkgConfig::JACK PkgConfig::ALSA
                      PkgConfig::LIBLO Threads::Threads)
target_compile_options(midi2toMPE PRIVATE -Wall -Wextra)

include(GNUInstallDirs)
install(TARGETS midi2toMPE)
# Lets session managers (RaySession and others) list it as an NSM client.
install(FILES data/midi2toMPE.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)

enable_testing()
add_executable(converter_test tests/converterTest.cpp)
target_link_libraries(converter_test PRIVATE converter_core)
add_test(NAME converter COMMAND converter_test ${CMAKE_CURRENT_BINARY_DIR})
