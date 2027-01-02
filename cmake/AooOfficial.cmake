# SPDX-License-Identifier: GPL-3.0-or-later
# Stage 4.5.5h research only: official AOO (https://github.com/Spacechild1/aoo,
# BSD-3-Clause style "Standard Improved BSD License") at the v2.0-pre4 tag,
# built from its own CMake with networking (AOO_NET) and Opus off, PCM only.
# It is linked only into aoobench_official; the engine and every other target
# keep the pinned SonoBus AOO. Both libraries define namespace aoo and the
# oscpack symbols, so no binary links both.
# Either point JAE_AOO_OFFICIAL_SOURCE at a checkout of the pinned commit, or
# let configure fetch exactly that commit (git, depth 1). The tree is checked
# against third_party/manifests/aoo_official.sha256 before it is used.
set(JAE_AOO_OFFICIAL_REVISION dc2a5be2962ba02d6cebe297f31f2774f34e7bc7)  # tag v2.0-pre4, 2024-10-11
set(JAE_AOO_OFFICIAL_URL https://github.com/Spacechild1/aoo.git)
set(JAE_AOO_OFFICIAL_SOURCE "" CACHE PATH "Existing official AOO checkout at ${JAE_AOO_OFFICIAL_REVISION} (empty: fetch)")

find_package(Git REQUIRED)
if(JAE_AOO_OFFICIAL_SOURCE)
    set(JAE_AOO_OFFICIAL_DIR "${JAE_AOO_OFFICIAL_SOURCE}")
else()
    set(JAE_AOO_OFFICIAL_DIR "${CMAKE_BINARY_DIR}/_deps/aoo_official")
    if(NOT EXISTS "${JAE_AOO_OFFICIAL_DIR}/.git")
        file(MAKE_DIRECTORY "${JAE_AOO_OFFICIAL_DIR}")
        foreach(step "init -q" "remote add origin ${JAE_AOO_OFFICIAL_URL}"
                     "fetch -q --depth 1 origin ${JAE_AOO_OFFICIAL_REVISION}"
                     "-c advice.detachedHead=false checkout -q FETCH_HEAD")
            separate_arguments(args UNIX_COMMAND "${step}")
            execute_process(COMMAND "${GIT_EXECUTABLE}" -c core.autocrlf=false ${args}
                WORKING_DIRECTORY "${JAE_AOO_OFFICIAL_DIR}" RESULT_VARIABLE rc)
            if(NOT rc EQUAL 0)
                file(REMOVE_RECURSE "${JAE_AOO_OFFICIAL_DIR}")
                message(FATAL_ERROR "Fetching official AOO ${JAE_AOO_OFFICIAL_REVISION} failed (git ${step})")
            endif()
        endforeach()
    endif()
endif()
if(EXISTS "${JAE_AOO_OFFICIAL_DIR}/.git")
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${JAE_AOO_OFFICIAL_DIR}" rev-parse HEAD
        OUTPUT_VARIABLE rev OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0 OR NOT rev STREQUAL JAE_AOO_OFFICIAL_REVISION)
        message(FATAL_ERROR "Official AOO tree is not at ${JAE_AOO_OFFICIAL_REVISION}")
    endif()
endif()
include("${CMAKE_CURRENT_LIST_DIR}/VerifyManifest.cmake")
jae_verify_manifest("${JAE_AOO_OFFICIAL_DIR}" "${PROJECT_SOURCE_DIR}/third_party/manifests/aoo_official.sha256")

set(AOO_NET OFF CACHE BOOL "" FORCE)
set(AOO_USE_OPUS OFF CACHE BOOL "" FORCE)
set(AOO_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(AOO_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(AOO_BUILD_SERVER OFF CACHE BOOL "" FORCE)
set(AOO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(AOO_BUILD_PD_EXTERNAL OFF CACHE BOOL "" FORCE)
set(AOO_BUILD_SC_EXTENSION OFF CACHE BOOL "" FORCE)
set(AOO_LOG_LEVEL "Warning" CACHE STRING "" FORCE)
set(AOO_STATIC_RUNTIME OFF CACHE BOOL "" FORCE)
set(AOO_INSTALL_LIBRARY OFF CACHE BOOL "" FORCE)
set(AOO_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(AOO_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
add_subdirectory("${JAE_AOO_OFFICIAL_DIR}" aoo_official EXCLUDE_FROM_ALL)
