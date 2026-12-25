# SPDX-License-Identifier: GPL-3.0-or-later
# BL-017: two p2pair processes on 127.0.0.1 (virtual devices, nothing played).
# COMMANDs of one execute_process run at the same time; quiet=1: nothing is
# written to the pipe between them, and the keyboard is not read.
set(common --allow-network-and-recover peer=127.0.0.1 quiet=1 auto=5 check=1 status_s=5)
execute_process(
    COMMAND ${P2PAIR} ${common} port=21820 peer_port=21830 seconds=45 log=${DIR}/pair-a.log
    COMMAND ${P2PAIR} ${common} port=21830 peer_port=21820 seconds=38 start_s=3 log=${DIR}/pair-b.log
    RESULTS_VARIABLE codes)
foreach(s a b)
    file(READ ${DIR}/pair-${s}.log text)
    message("---- ${s}\n${text}")
    if(NOT text MATCHES "PAIR check PASS")
        set(bad 1)
    endif()
    # Both processes use one clock here.
    if(NOT text MATCHES "peer_clock_ppm=-?[0-2]\\.[0-9]+ \\(above")
        message("${s}: the clock difference of one and the same clock is not near 0")
        set(bad 1)
    endif()
endforeach()
if(bad OR NOT codes STREQUAL "0;0")
    message(FATAL_ERROR "pair test failed, exit codes ${codes}")
endif()
