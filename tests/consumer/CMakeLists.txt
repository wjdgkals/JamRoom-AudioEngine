# SPDX-License-Identifier: GPL-3.0-or-later
# BL-023: a program of its own that uses the engine as docs/INTEGRATION.md says.
# It sets nothing the engine needs: what is missing here is missing for every
# program. Configured and built by the test consumer_build (consumer_test.cmake).
cmake_minimum_required(VERSION 3.22)
project(JaeConsumer LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 14)  # MSVC's default, and older than the engine's

set(JAE_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
add_subdirectory("${JAE_ROOT}" jae EXCLUDE_FROM_ALL)

add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE jae_engine)
if(TARGET jae_juce_device)  # Windows: the real device, too
    target_link_libraries(consumer PRIVATE jae_juce_device)
    target_compile_definitions(consumer PRIVATE CONSUMER_REAL_DEVICE)
endif()
