# SPDX-License-Identifier: GPL-3.0-or-later
# BL-023: configures, builds and runs tests/consumer in a new directory.
file(REMOVE_RECURSE "${DIR}")
set(platform)
if(PLATFORM)
    set(platform -A "${PLATFORM}")
endif()
function(step name)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "FAILED ${name} (${rc})")
    endif()
endfunction()
step(configure "${CMAKE_COMMAND}" -S "${ROOT}/tests/consumer" -B "${DIR}" -G "${GENERATOR}" ${platform}
    -DCMAKE_BUILD_TYPE=Release "-DJAE_ROOT=${ROOT}" "-DJAE_SONOBUS_SOURCE=${SONOBUS}"
    "-DJAE_ASIO=${ASIO}" "-DJAE_ASIO_SDK=${SDK}")
step(build "${CMAKE_COMMAND}" --build "${DIR}" --config Release --target consumer)
find_program(exe consumer PATHS "${DIR}" "${DIR}/Release" NO_DEFAULT_PATH)
if(NOT exe)
    message(FATAL_ERROR "FAILED no program")
endif()
step(run "${exe}")
