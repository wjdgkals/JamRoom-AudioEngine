# SPDX-License-Identifier: GPL-3.0-or-later
# BL-017: two p2pair processes on 127.0.0.1 (virtual devices, nothing played).
# COMMANDs of one execute_process run at the same time; quiet=1: nothing is
# written to the pipe between them, and the keyboard is not read.
string(RANDOM LENGTH 3 ALPHABET 1234567 n)  # ports: two of these tests may run at once
set(pa "13${n}")
math(EXPR pb "${pa} + 5")
file(REMOVE ${DIR}/pair-a.log ${DIR}/pair-b.log)
set(common --allow-network-and-recover peer=127.0.0.1 quiet=1 auto=5 check=1 status_s=5 prio=1)
execute_process(
    COMMAND ${P2PAIR} ${common} port=${pa} peer_port=${pb} seconds=45 log=${DIR}/pair-a.log
    COMMAND ${P2PAIR} ${common} port=${pb} peer_port=${pa} seconds=38 start_s=3 log=${DIR}/pair-b.log
    RESULTS_VARIABLE codes)
foreach(s a b)
    file(READ ${DIR}/pair-${s}.log text)
    message("---- ${s}\n${text}")
    if(NOT text MATCHES "PAIR check PASS")
        set(bad 1)
    endif()
    if(NOT text MATCHES "PAIR build commit=([0-9a-f]+|unknown)")
        message("${s}: the log does not tell the build")
        set(bad 1)
    endif()
    if(NOT text MATCHES "questions=[0-9]+ lost=[0-2] ")
        message("${s}: questions counted as lost on a whole line")
        set(bad 1)
    endif()
    if(NOT text MATCHES "summary quality listened_s=[0-9.]+ original_pct=[0-9.]+ " OR NOT text MATCHES "summary quality_output ticks_cut=[0-9]+ ")
        message("${s}: no quality of what was heard (BL-025)")
        set(bad 1)
    endif()
    if(NOT text MATCHES "summary priority asked=3 accepted=[0-9]+ refused=[0-9]+ ")
        message("${s}: not asked for each of the three ports (BL-052)")
        set(bad 1)
    endif()
    if(NOT text MATCHES "summary interruptions resumed=0 locked=0 other=0 ")
        message("${s}: the peer's end counted as an interruption")
        set(bad 1)
    endif()
endforeach()
if(bad OR NOT codes STREQUAL "0;0")
    message(FATAL_ERROR "pair test failed, exit codes ${codes}")
endif()
