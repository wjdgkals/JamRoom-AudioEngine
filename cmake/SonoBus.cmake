# SPDX-License-Identifier: GPL-3.0-or-later
# The only external source: SonoBus at a fixed commit, used for its bundled AOO
# (deps/aoo) and JUCE 7 (deps/juce). No SonoBus application or processor source
# is compiled. Either point JAE_SONOBUS_SOURCE at an existing checkout of the
# pinned commit, or let configure fetch exactly that commit (git, depth 1).
set(JAE_SONOBUS_REVISION 35f1062dab196b9838a4bb529c4bf6592b7f5987)
set(JAE_SONOBUS_URL https://github.com/sonosaurus/sonobus.git)
set(JAE_SONOBUS_SOURCE "" CACHE PATH "Existing SonoBus checkout at ${JAE_SONOBUS_REVISION} (empty: fetch)")

find_package(Git REQUIRED)
if(JAE_SONOBUS_SOURCE)
    set(JAE_SONOBUS_DIR "${JAE_SONOBUS_SOURCE}")
else()
    set(JAE_SONOBUS_DIR "${CMAKE_BINARY_DIR}/_deps/sonobus")
    if(NOT EXISTS "${JAE_SONOBUS_DIR}/.git")
        file(MAKE_DIRECTORY "${JAE_SONOBUS_DIR}")
        foreach(step "init -q" "remote add origin ${JAE_SONOBUS_URL}"
                     "fetch -q --depth 1 origin ${JAE_SONOBUS_REVISION}"
                     "-c advice.detachedHead=false checkout -q FETCH_HEAD")
            separate_arguments(args UNIX_COMMAND "${step}")
            execute_process(COMMAND "${GIT_EXECUTABLE}" -c core.autocrlf=false ${args}
                WORKING_DIRECTORY "${JAE_SONOBUS_DIR}" RESULT_VARIABLE rc)
            if(NOT rc EQUAL 0)
                file(REMOVE_RECURSE "${JAE_SONOBUS_DIR}")
                message(FATAL_ERROR "Fetching SonoBus ${JAE_SONOBUS_REVISION} failed (git ${step})")
            endif()
        endforeach()
    endif()
endif()

if(EXISTS "${JAE_SONOBUS_DIR}/.git")
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${JAE_SONOBUS_DIR}" rev-parse HEAD
        OUTPUT_VARIABLE rev OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0 OR NOT rev STREQUAL JAE_SONOBUS_REVISION)
        message(FATAL_ERROR "SonoBus tree is not at ${JAE_SONOBUS_REVISION}")
    endif()
else()
    message(STATUS "SonoBus tree has no .git: relying on the file manifests only")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/VerifyManifest.cmake")
jae_verify_manifest("${JAE_SONOBUS_DIR}" "${PROJECT_SOURCE_DIR}/third_party/manifests/aoo.sha256")
set(JAE_AOO_DIR "${JAE_SONOBUS_DIR}/deps/aoo")
set(JAE_JUCE_DIR "${JAE_SONOBUS_DIR}/deps/juce")
