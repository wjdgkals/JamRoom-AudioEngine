# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.22)
project(JamRoomAudioEngine VERSION 0.1.0 LANGUAGES C CXX)

# Standalone build of the P2 (direct AOO) audio engine: shared Audio Core,
# device layer, P2 engine, deterministic tests and real-time tools.
# Linux and Windows (MSVC x64). No audio device is opened by any test.

option(JAE_BUILD_TOOLS "Build the real-time tools (p2dev; p2win on Windows)" ON)
option(JAE_WINDOWS_DEVICE "Build the JUCE WASAPI adapter targets (Windows only)" ${WIN32})
option(JAE_ASIO "JUCE ASIO in the Windows adapter (needs a local official ASIO SDK; not in CI)" OFF)
set(JAE_ASIO_SDK "" CACHE PATH "Official Steinberg ASIO SDK root (local copy, never committed)")
option(JAE_BRIDGE_PLUGIN "Stage 4.5.5j: build the JamRoom Bridge VST3 plugin (JUCE, VST3 SDK under GPLv3)" OFF)
option(JAE_AOO_OFFICIAL "Stage 4.5.5h research: also build aoobench_official on official AOO v2.0-pre4 (fetched; engine unchanged)" OFF)
option(JAE_AOO_LOG "Debugging only: let AOO write its warnings to stderr, from the engine's workers" OFF)
set(JAE_SANITIZE "" CACHE STRING "GCC/Clang sanitizers, e.g. address,undefined or thread")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # Same optimisation as the original research build (-O2 -DNDEBUG).
    set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG")
    set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")
    if(JAE_SANITIZE)
        add_compile_options(-fsanitize=${JAE_SANITIZE} -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=${JAE_SANITIZE})
    endif()
elseif(JAE_SANITIZE)
    message(FATAL_ERROR "JAE_SANITIZE needs GCC or Clang")
endif()
if(MSVC)
    # Static runtime for every target (core, AOO, JUCE tools alike): one runtime per link.
    # As a subproject: the program's own choice, or its link fails (LNK2038).
    if(PROJECT_IS_TOP_LEVEL)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
    add_compile_options(/utf-8 /permissive-)
endif()
if(WIN32)
    add_compile_definitions(NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
if(JAE_ASIO AND NOT JAE_WINDOWS_DEVICE)
    message(FATAL_ERROR "JAE_ASIO needs JAE_WINDOWS_DEVICE")
endif()
if(JAE_WINDOWS_DEVICE AND NOT (WIN32 AND MSVC))
    message(FATAL_ERROR "JAE_WINDOWS_DEVICE needs Windows with MSVC")
endif()

find_package(Threads REQUIRED)
include(cmake/SonoBus.cmake)

# ------------------------------------------------------------ Audio Core
add_library(jamroom_audio_core STATIC
    src/core/audio_core.cpp src/core/engine_control.cpp src/core/control_client.cpp src/core/v1_compat.cpp)
target_include_directories(jamroom_audio_core PUBLIC include)
# What the headers need, for every program that links any of the targets: the
# settings above reach only this directory (tests/consumer).
target_compile_features(jamroom_audio_core PUBLIC cxx_std_17)
if(WIN32)
    target_compile_definitions(jamroom_audio_core PUBLIC NOMINMAX)
endif()

# ------------------------------- AOO (pinned, PCM only; two one-line changes: cmake/AooPatch.cmake)
include(cmake/AooPatch.cmake)
jae_aoo_patched_source(${JAE_AOO_DIR} JAE_AOO_SOURCE_CPP)
jae_aoo_patched_sink(${JAE_AOO_DIR} JAE_AOO_SINK_CPP)
jae_aoo_patched_osc(${JAE_AOO_DIR} JAE_AOO_OSC_CPP)
add_library(jae_aoo STATIC
    ${JAE_AOO_DIR}/lib/src/codec_pcm.cpp ${JAE_AOO_DIR}/lib/src/common.cpp
    ${JAE_AOO_DIR}/lib/src/net_utils.cpp ${JAE_AOO_DIR}/lib/src/sync.cpp
    ${JAE_AOO_DIR}/lib/src/time.cpp ${JAE_AOO_SOURCE_CPP}
    ${JAE_AOO_SINK_CPP}
    ${JAE_AOO_DIR}/deps/oscpack/osc/OscOutboundPacketStream.cpp
    ${JAE_AOO_OSC_CPP}
    ${JAE_AOO_DIR}/deps/oscpack/osc/OscTypes.cpp)
target_compile_definitions(jae_aoo PUBLIC AOO_STATIC AOO_TIMEFILTER_CHECK=0 USE_CODEC_OPUS=0)
# AOO writes to stderr from the RX and TX workers, a line or more per lost
# datagram; a console or pipe that does not take it stops the worker for good.
if(NOT JAE_AOO_LOG)
    target_compile_definitions(jae_aoo PUBLIC LOGLEVEL=-1)
endif()
target_include_directories(jae_aoo SYSTEM PUBLIC
    ${JAE_AOO_DIR}/lib/src ${JAE_AOO_DIR}/lib ${JAE_AOO_DIR}/deps ${JAE_AOO_DIR}/deps/oscpack)
target_include_directories(jae_aoo PUBLIC src/engine)  # JamroomAoo.hpp: what the patched sink.cpp shares with the engine
target_link_libraries(jae_aoo PUBLIC Threads::Threads)
if(WIN32)
    target_link_libraries(jae_aoo PUBLIC ws2_32)
endif()

# ------------------------------------------- device layer + P2 engine (headers)
add_library(jae_device INTERFACE)
target_include_directories(jae_device INTERFACE platform/windows platform/windows/device)
target_link_libraries(jae_device INTERFACE jamroom_audio_core Threads::Threads)

# Stage 4.5.5j: PCM bridge (plugin <-> body, shared memory) and HostBackend.
add_library(jae_bridge INTERFACE)
target_include_directories(jae_bridge INTERFACE platform)
target_link_libraries(jae_bridge INTERFACE jae_device)
if(UNIX AND NOT APPLE)
    target_link_libraries(jae_bridge INTERFACE rt)  # shm_open (older glibc)
endif()

add_library(jae_engine INTERFACE)
target_include_directories(jae_engine INTERFACE src/engine platform/windows tools)
if(JAE_BUILD_TOOLS)
    include(cmake/BuildId.cmake)  # for the logs of the tools
    jae_write_build_id("${CMAKE_CURRENT_BINARY_DIR}/generated")
    target_include_directories(jae_engine INTERFACE "${CMAKE_CURRENT_BINARY_DIR}/generated")
endif()
target_link_libraries(jae_engine INTERFACE jae_device jae_aoo)
if(WIN32)
    target_link_libraries(jae_engine INTERFACE winmm avrt)  # platform/windows/EngineHost.hpp
endif()

set(jae_warnings $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wshadow>)

if(PROJECT_IS_TOP_LEVEL)
    include(CTest)  # tests only when built on its own, not as a subproject
endif()
if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
    add_executable(measure_test tests/engine/measure.cpp)
    target_link_libraries(measure_test PRIVATE jae_engine)
    target_compile_options(measure_test PRIVATE ${jae_warnings})
    foreach(s clean late shift gap silent truncated joint reanchor locked)
        add_test(NAME measure_${s} COMMAND measure_test ${s})
    endforeach()
    # Audio Core regression (unchanged suites and scenarios).
    foreach(suite control_state control_client v1_compat core_pcm)
        add_executable(${suite} tests/core/${suite}.cpp)
        target_link_libraries(${suite} PRIVATE jamroom_audio_core Threads::Threads)
    endforeach()
    foreach(s fill timing capacity generations races loss handoff allocation)
        add_test(NAME control_${s} COMMAND control_state ${s})
    endforeach()
    add_test(NAME control_client_lifecycle COMMAND control_client)
    add_test(NAME control_v1_wire_contract COMMAND v1_compat)
    foreach(s mono_golden stop isolated_tones formats aliases missing_pcm bounds supply_hold supply_fill stereo loud no_allocation)
        add_test(NAME core_${s} COMMAND core_pcm ${s})
    endforeach()

    # Device layer regression (virtual device, DeviceSession gates, timeline).
    add_executable(device_virtual tests/device/virtual_test.cpp)
    add_executable(device_session tests/device/session_test.cpp)
    add_executable(device_timeline tests/device/timeline_test.cpp)
    foreach(t device_virtual device_session device_timeline)
        target_include_directories(${t} PRIVATE tests/support)
        target_link_libraries(${t} PRIVATE jae_device)
    endforeach()
    foreach(s 128 256 variable timeline lifecycle timing safety hold fill)
        add_test(NAME virtual_${s} COMMAND device_virtual ${s})
    endforeach()
    foreach(s selection negotiation locked levels faults handoff final_gate 128 256 status)
        add_test(NAME session_${s} COMMAND device_session ${s})
    endforeach()
    # BL-053: the own input's level, its start and what an app is told of it.
    add_executable(device_input tests/device/input_test.cpp)
    target_link_libraries(device_input PRIVATE jae_device)
    foreach(s gain start monitor exact again uncaptured level)
        add_test(NAME input_${s} COMMAND device_input ${s})
    endforeach()
    # PcmFeed (test-only helper) exercises the session's source gates.
    foreach(s frames variable underrun stale restart gates silence stall threads generation overflow reuse config claim)
        add_test(NAME session_feed_${s} COMMAND device_session feed_${s})
    endforeach()
    foreach(s rate burst generation threads session boundary restart_floor step)
        add_test(NAME timeline_${s} COMMAND device_timeline ${s})
    endforeach()

    # Stage 4.5.5j: PCM bridge and HostBackend (deterministic; crash uses fork on POSIX).
    add_executable(bridge_test tests/bridge/bridge_test.cpp)
    target_link_libraries(bridge_test PRIVATE jae_bridge)
    target_compile_options(bridge_test PRIVATE ${jae_warnings})
    set(jae_bridge_cases integrity_fixed integrity_variable stereo rates restart_epoch restart_race displaced offline stop_resume body_restart
        multi_instance overflow_underrun ceiling safety_stop session oversize_in_place bypass mode_switch time_axis underrun_cause daw_calls)
    if(NOT WIN32)
        list(APPEND jae_bridge_cases crash)
    endif()
    foreach(s ${jae_bridge_cases})
        add_test(NAME bridge_${s} COMMAND bridge_test ${s})
    endforeach()
    foreach(b 64 128 256)
        add_test(NAME bridge_realtime_${b} COMMAND bridge_test realtime_${b} 5)
        set_tests_properties(bridge_realtime_${b} PROPERTIES LABELS realtime)
    endforeach()
    # 4.5.5j.1 CP3: the body's event and hybrid wake (poll is the cases above).
    foreach(w event hybrid)
        add_test(NAME bridge_realtime_128_${w} COMMAND bridge_test realtime_128 5 0 ${w})
        set_tests_properties(bridge_realtime_128_${w} PROPERTIES LABELS realtime)
    endforeach()

    # A hang ends here; under ThreadSanitizer some take 15 minutes on a CI runner.
    set(jae_engine_limit 900)
    if(JAE_SANITIZE MATCHES "thread")
        set(jae_engine_limit 2400)
    endif()
    # P2 engine: deterministic virtual-time suite (real AOO over loopback UDP).
    add_executable(vdev tests/engine/vdev.cpp)
    target_link_libraries(vdev PRIVATE jae_engine)
    target_compile_options(vdev PRIVATE ${jae_warnings})
    add_test(NAME engine_vdev COMMAND vdev)
    set_tests_properties(engine_vdev PROPERTIES TIMEOUT 600 LABELS engine)
    # Stage 4.5.5d: deterministic multi-participant scenarios (one CTest each).
    add_executable(mdev tests/engine/mdev.cpp)
    target_link_libraries(mdev PRIVATE jae_engine jae_bridge)
    target_compile_options(mdev PRIVATE ${jae_warnings})
    if(WIN32)  # a crash prints a symbolized stack (tests/engine/WinCrash.hpp)
        target_link_libraries(mdev PRIVATE dbghelp winmm)
    endif()
    if(MSVC)
        target_compile_options(mdev PRIVATE /Zi)
        target_link_options(mdev PRIVATE /DEBUG)
    endif()
    foreach(s n2 n3 n4 n6 n8 mix leave burst allgone reuse stop restart variable ceiling tx-cadence
              send-stop-race send-revoke send-revoke-session send-stop-reopen send-revoke-race send-reopen-race
              send-resend-stop send-resend-revoke send-resend-mute send-resend-on send-fault
              send-again-revoke send-again-session send-again-away send-again-told send-again-close send-again-fault send-again-faulted send-again-closed
              send-again-plain send-again-lease  # BL-057, BL-058
              send-orders send-orders-at-once open-busy)  # BL-059
        add_test(NAME engine_multi_${s} COMMAND mdev ${s})
        set_tests_properties(engine_multi_${s} PROPERTIES TIMEOUT ${jae_engine_limit} LABELS engine)
    endforeach()
    # BL-014: the concealer alone (docs/CONCEAL_BL014.md).
    add_executable(conceal_test tests/engine/conceal_test.cpp)
    target_link_libraries(conceal_test PRIVATE jae_engine)
    target_compile_options(conceal_test PRIVATE ${jae_warnings})
    foreach(s quality drums callbacks limits stereo seams work)
        add_test(NAME engine_conceal_${s} COMMAND conceal_test ${s})
    endforeach()
    # BL-051: when to send copies, the rule alone (docs/REPEAT_BL050.md, section 8).
    add_executable(repeat_rule_test tests/engine/repeat_rule_test.cpp)
    target_link_libraries(repeat_rule_test PRIVATE jae_engine)
    target_compile_options(repeat_rule_test PRIVATE ${jae_warnings})
    foreach(s helps useless full rough changes hostile)
        add_test(NAME engine_repeat_rule_${s} COMMAND repeat_rule_test ${s})
    endforeach()
    # BL-016: the sink's resampler alone (docs/RESAMPLER_BL016.md).
    add_executable(resampler_test tests/engine/resampler_test.cpp)
    target_link_libraries(resampler_test PRIVATE jae_engine)
    target_compile_options(resampler_test PRIVATE ${jae_warnings})
    foreach(s same response copy channels edge fold cost)
        add_test(NAME engine_resampler_${s} COMMAND resampler_test ${s})
    endforeach()
    # BL-017: two engines that know each other by address (docs/PAIR_TEST_GUIDE_KO.md).
    add_executable(remote_test tests/engine/remote_test.cpp)
    target_link_libraries(remote_test PRIVATE jae_engine)
    target_compile_options(remote_test PRIVATE ${jae_warnings})
    foreach(s late restart strangers ports clock messages hostile cut garbled greedy jump formats overrun stale bursts priority)
        add_test(NAME engine_remote_${s} COMMAND remote_test ${s})
        set_tests_properties(engine_remote_${s} PROPERTIES TIMEOUT ${jae_engine_limit} LABELS engine)
    endforeach()
    # BL-045: what a program sets up for the workers (platform/windows/EngineHost.hpp).
    add_executable(host_test tests/engine/host_test.cpp)
    target_link_libraries(host_test PRIVATE jae_engine)
    target_compile_options(host_test PRIVATE ${jae_warnings})
    foreach(s waits engine)
        add_test(NAME engine_host_${s} COMMAND host_test ${s})
        set_tests_properties(engine_host_${s} PROPERTIES TIMEOUT 60 LABELS realtime)
    endforeach()
    # BL-023: a separate program that uses the engine as docs/INTEGRATION.md says.
    if(NOT JAE_SANITIZE)
        add_test(NAME consumer_build COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR} -DSONOBUS=${JAE_SONOBUS_DIR}
            -DDIR=${CMAKE_CURRENT_BINARY_DIR}/consumer -DGENERATOR=${CMAKE_GENERATOR} -DPLATFORM=${CMAKE_GENERATOR_PLATFORM}
            -DASIO=${JAE_ASIO} -DSDK=${JAE_ASIO_SDK}
            -P ${PROJECT_SOURCE_DIR}/tests/consumer/consumer_test.cmake)
        set_tests_properties(consumer_build PROPERTIES TIMEOUT 1200 LABELS engine)  # Windows: builds JUCE too
    endif()
    # Stage 4.5.5e: per-participant faults, resync and concealment (docs/RECOVERY_455E.md).
    foreach(s gap1 gap2 gap5 gap10 gap50ms gap100ms gap500ms gap3s conceal1 conceal10 conceal500ms conceal-shape loss5
              conceal-loss-256 conceal-loss-256-slow conceal-loss-256-fast conceal-loss-128 conceal-loss-128-slow conceal-loss-128-fast  # BL-014
              conceal-loss-64 conceal-loss-64-slow conceal-loss-64-fast conceal-mix-256 conceal-mix-128 conceal-mix-64 conceal-pair
              conceal-resync-256 conceal-resync-128 conceal-resync-64 conceal-resync-mix-256 conceal-resync-mix-128 conceal-resync-mix-64
              conceal-sizes-64-256 conceal-sizes-128-256 conceal-sizes-256-128 conceal-sizes-256-64
              fill-return-256 fill-return-128 fill-return-64 fill-repeat fill-long fill-stop fill-fault fill-revoke fill-leave  # APR-006
              fill-again fill-variable fill-both fill-options fill-flap fill-rate fill-restart
              fill-takeover fill-budget fill-account
              adapt-late-256 adapt-late-128 adapt-late-64 adapt-once-256-25 adapt-once-128-20 adapt-once-128-30  # BL-013 C2, BL-010 R2
              adapt-once-64-14 adapt-once-64-20 adapt-long adapt-lost adapt-same adapt-ramp adapt-again adapt-three
              adapt-trouble adapt-stop adapt-mixed adapt-hold-off adapt-often adapt-first adapt-drift
              first-late-256 first-late-128 first-late-64 first-late-join first-late-needed  # BL-031
              adapt-kept adapt-reuse adapt-account adapt-margin adapt-budget adapt-return
              policy-same policy-late-256 policy-late-128 policy-late-64 policy-once-256 policy-once-128 policy-once-64 policy-step  # BL-013 C4
              policy-rhythm policy-switch policy-three policy-trouble-low policy-trouble-stability policy-stop-low policy-stop-stability
              answer-256 answer-128 answer-64 answer-steady answer-late answer-mixed answer-load answer-stop answer-held  # BL-013 C4: lost blocks
              resync-bursts-1024-128 resync-bursts-512-64 resync-bursts-512-128 resync-bursts-384-128  # BL-030
              resync-bursts-768-256 resync-bursts-768-128 resync-bursts-192-64 resync-bursts-long resync-twice
              resync-bursts-1024-128-adapt resync-bursts-512-64-adapt resync-bursts-1024-64-adapt resync-bursts-512-128-adapt
              resync-bursts-384-128-adapt resync-bursts-768-256-adapt resync-bursts-768-128-adapt resync-bursts-192-64-adapt
              backlog multi lastone variable-gap allout silence silence-all reuse-gap stop-resync restart-gap
              lastone-plain pair-gap pair-stall pair-hold slack-hold slack-stall slack-limit slack-other guard-dose  # BL-001
              guard-step defaults  # APR-003
              goal-256 goal-128 goal-64 goal-drift goal-same goal-adapt goal-bursts goal-rhythm goal-reuse goal-quality  # BL-011
              headroom-256 headroom-128 headroom-64 headroom-mixed headroom-trouble headroom-adapt headroom-idle headroom-quality  # BL-004
              early-recover  # BL-026
              trim-start trim-open trim-race trim-late  # BL-012 B3
              trim-resync-256 trim-resync-128 trim-resync-64 trim-resync-phase trim-resync-repeat trim-resync-burst  # BL-012 B3b
              refill-start refill-outage refill-late refill-mix-2-256 refill-mix-2-128 refill-mix-3-256
              refill-mix-3-128 refill-mix-4-256 refill-mix-4-128 refill-short refill-loss  # BL-027
              slot-wait slot-two slot-same slot-limit  # BL-012 B2
              txlate-stall txlate-limit txlate-variable  # BL-019
              heard-256 heard-128 heard-64  # BL-025
              hold-return hold-old hold-timeout hold-repeat hold-stop hold-fault hold-leave hold-stale  # APR-002
              recover-256 recover-128 recover-64 recover-irregular-256 recover-irregular-128 recover-irregular-64
              recover-burst recover-callbacks recover-ends recover-unheard recover-three recover-log  # BL-010
              device-held-256 device-held-128  # BL-028
              margin-hold-256 margin-hold-128 margin-hold-64 margin-buffer margin-advice-256 margin-advice-128 margin-advice-64
              margin-other-256 margin-other-128 margin-other-64  # BL-013 C1
              resend-loss-256-10 resend-loss-128-5 resend-loss-128-10 resend-loss-64-5 resend-loss-64-10
              resend-order resend-two resend-mix-256-10 resend-mix-128-5 resend-mix-64-5 resend-mix-64-10 resend-same resend-three  # BL-029
              resend-load-256-10 resend-load-128-10 resend-load-64-5 resend-load-64-10 resend-follows resend-zeros resend-spell resend-again resend-needless
              resend-options-256 resend-options-128 resend-options-64 resend-buffer  # APR-005
              repeat-loss-256-10 repeat-loss-128-5 repeat-loss-128-10 repeat-loss-64-5 repeat-loss-64-10
              repeat-same-256 repeat-same-128 repeat-same-64 repeat-stop repeat-back-256 repeat-back-128 repeat-back-64 repeat-back-512 repeat-answers repeat-stall repeat-options-256 repeat-options-128 repeat-options-64 repeat-parts repeat-parts-swapped  # BL-050
              repeat-auto-loss-256 repeat-auto-loss-128 repeat-auto-loss-64 repeat-auto-narrow-256 repeat-auto-narrow-128 repeat-auto-narrow-64
              repeat-auto-narrow-256-queue repeat-auto-narrow-128-queue repeat-auto-narrow-64-queue repeat-auto-options repeat-auto-stop repeat-auto-four repeat-auto-spike repeat-auto-device repeat-auto-both repeat-auto-leave  # BL-051
              six-256 six-128 six-64 six-mixed-256 six-mixed-128 six-mixed-64 six-mixed-256-options six-mixed-128-options six-mixed-64-options
              six-leave-256 six-leave-128 six-leave-64 repeat-auto-six-256 repeat-auto-six-128 loud-six-256 loud-six-128  # BL-054
              six-full-256 six-full-128 six-full-line-256 six-full-line-128  # BL-023
              mixed-wireless-256 mixed-wireless-128 mixed-wireless-64 mixed-lossy-256 mixed-lossy-128 mixed-lossy-64  # BL-024
              mixed-busy-256 mixed-busy-128 mixed-busy-64 mixed-everything-256 mixed-everything-128 mixed-everything-64
              mixed-other-256 mixed-other-128 mixed-other-64 mixed-repeat
              life-size-256 life-size-128 life-size-64 life-closed-256 life-closed-128 life-closed-64 life-often-256 life-often-128 life-often-64  # BL-022
              life-daw-size-256 life-daw-size-128 life-daw-size-64 life-daw-closed-256 life-daw-closed-128 life-daw-closed-64
              life-daw-often-256 life-daw-often-128 life-daw-often-64
              daw-rate-same-256 daw-rate-same-128 daw-rate-same-64 daw-rate-other-256 daw-rate-other-128 daw-rate-other-64  # BL-055
              life-adapt life-hang-256 life-hang-128 life-hang-64
              life-short-256 life-short-128 life-short-64 life-short-slip-256 life-short-slip-128 life-short-slip-64
              life-short-same-256 life-short-same-128 life-short-same-64 life-short-long-256 life-short-long-128 life-short-long-64
              life-short-mix-256 life-short-mix-128 life-short-mix-64 life-short-workers-256 life-short-workers-128 life-short-workers-64
              life-short-catch-256 life-short-catch-128 life-short-catch-64 life-short-log-256 life-short-log-128 life-short-log-64 life-short-stop-256 life-short-stop-128 life-short-stop-64
              life-short-rough-256 life-short-rough-128 life-short-rough-64
              stereo-mixed-256 stereo-mixed-128 stereo-mixed-64 stereo-mixed-variable-256 stereo-mixed-variable-128 stereo-mixed-variable-64  # BL-015
              stereo-same-256 stereo-same-128 stereo-same-64 stereo-loss-256 stereo-loss-128 stereo-loss-64
              stereo-daw-256 stereo-daw-128 stereo-daw-64 stereo-balance stereo-change stereo-stop stereo-load stereo-parts-512 stereo-parts-1024 stereo-parts-rough
              sinc-same-256 sinc-same-128 sinc-same-64 sinc-quality sinc-rates rate-ticks rate-far-256 rate-far-128 rate-far-64 rate-blocks rate-fold  # BL-016
              pair-callbacks-256 pair-callbacks-128 pair-callbacks-64 pair-resend pair-rough pair-late pair-rates pair-advice pair-change pair-start  # BL-037
              drift-plain drift-adapt drift-conceal drift-stereo drift-sinc drift-all drift-reopen drift-bursts-128 drift-bursts-64 drift-callbacks-256 drift-callbacks-128 uneven-callbacks-256 uneven-callbacks-128 drift-calms headroom-policy
              drift-blocks-64-256 drift-blocks-128-256 drift-blocks-64-128 drift-blocks-256-128  # APR-008
              overrun-late-128 overrun-late-64 overrun-stall-128 overrun-stall-64  # BL-040
              autolead-same-256 autolead-same-128 autolead-same-64 autolead-long-256 autolead-long-128 autolead-long-64 autolead-vary-256 autolead-vary-128 autolead-vary-64 autolead-reopen-256 autolead-reopen-128 autolead-reopen-64 autolead-daw-256 autolead-daw-128 autolead-daw-64 autolead-announced-256 autolead-announced-128 autolead-announced-64 autolead-odd-256 autolead-odd-128 autolead-odd-64 autolead-rough-256 autolead-rough-128 autolead-rough-64 autolead-queue autolead-refused  # APR-010
              callback-long-256 callback-long-128 callback-long-64  # BL-041
              life-stall-policy-256 life-stall-policy-128 life-stall-policy-64  # APR-009
              summary-256 summary-128 summary-64 summary-device-256 summary-device-128 summary-device-64
              summary-waiting-256 summary-waiting-128 summary-waiting-64 summary-level-256 summary-level-128 summary-level-64  # BL-023
              loud-256 loud-128 loud-64  # BL-049
              input-256 input-128 input-64  # BL-053
              candidate-256 candidate-128 candidate-64  # BL-023
              stream-again-256 stream-again-128 stream-again-64
              stream-again-rough-256 stream-again-rough-128 stream-again-rough-64 account-blocks  # BL-042
              again-lost-128 again-lost-64 again-lost-uneven again-lost-extra again-calm  # BL-043
              margin-drain-256 margin-drain-128 margin-drain-64  # BL-044
              goal-gap-256 goal-gap-128 goal-gap-128-slow goal-gap-64 band-256 band-128 band-64  # BL-046
              goal-lent goal-lent-used goal-lent-again goal-lent-backlog goal-lent-stood  # BL-047, BL-054
              never-256 never-128 never-64 never-larger never-paced never-holds never-from)  # BL-048
        add_test(NAME engine_recovery_${s} COMMAND mdev ${s})
        set_tests_properties(engine_recovery_${s} PROPERTIES TIMEOUT ${jae_engine_limit} LABELS engine)
    endforeach()
    # BL-016: some of them again with the better resampler for everyone.
    foreach(s conceal-loss-128-slow conceal-resync-mix-64 conceal-sizes-256-64 conceal-sizes-64-256 fill-account answer-128 heard-256
              stereo-same-128 stereo-loss-256 goal-128 headroom-128 mixed-everything-128 life-short-128 rate-far-256 rate-far-128 rate-far-64 rate-blocks)
        add_test(NAME engine_sinc_${s} COMMAND mdev ${s})
        set_tests_properties(engine_sinc_${s} PROPERTIES TIMEOUT ${jae_engine_limit} LABELS engine ENVIRONMENT MDEV_SINC=1)
    endforeach()
    # Stage 4.5.5f: device clock deviation, stalls and re-anchor (docs/CLOCK_455F.md).
    foreach(s clock-fixed clock-variable-same clock-variable clock-ppm25 clock-ppm50 clock-ppm100 clock-ppm200 clock-slow clock-host clock-jitter clock-stall
              reanchor-sim-listener reanchor-sim-sender reanchor-hw-listener reanchor-hw-sender)
        add_test(NAME engine_clock_${s} COMMAND mdev ${s})
        set_tests_properties(engine_clock_${s} PROPERTIES TIMEOUT 1800 LABELS engine)
    endforeach()
    # BL-025: the numbers of tools/PlayingQuality.hpp on known signals.
    add_executable(playing_quality_test tests/engine/playing_quality_test.cpp)
    target_include_directories(playing_quality_test PRIVATE tools)
    target_link_libraries(playing_quality_test PRIVATE jae_engine)
    target_compile_options(playing_quality_test PRIVATE ${jae_warnings})
    if(WIN32)
        target_link_libraries(playing_quality_test PRIVATE ws2_32 winmm)
    endif()
    foreach(s ticks listening device)
        add_test(NAME engine_playing_quality_${s} COMMAND playing_quality_test ${s})
        set_tests_properties(engine_playing_quality_${s} PROPERTIES TIMEOUT 120 LABELS engine)
    endforeach()
    add_test(NAME engine_quality COMMAND mdev quality)  # 4.5.5f CP6: synthetic signals through the path
    set_tests_properties(engine_quality PROPERTIES TIMEOUT 1800 LABELS engine)
    add_test(NAME engine_clock_hour COMMAND mdev clock-hour)  # one hour of virtual time (~20 min)
    set_tests_properties(engine_clock_hour PROPERTIES TIMEOUT 7200 LABELS "engine;long")
    foreach(s 256 128 64 six-256 six-128)  # BL-048, BL-054: 20 minutes of virtual time each (~1 min; six: ~10 min, 6 GB)
        add_test(NAME engine_session_${s} COMMAND mdev session-${s})
        set_tests_properties(engine_session_${s} PROPERTIES TIMEOUT 7200 LABELS "engine;long")
    endforeach()
endif()

if(JAE_BUILD_TOOLS)
    # Stage 4.5.5j: the engine through the PCM bridge (mock DAW) vs a direct device.
    add_executable(p2bridge tools/p2bridge.cpp)
    target_link_libraries(p2bridge PRIVATE jae_engine jae_bridge)
    target_compile_options(p2bridge PRIVATE ${jae_warnings})
    if(WIN32)
        target_link_libraries(p2bridge PRIVATE ws2_32 winmm avrt)
    endif()
    if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
        # BL-017: the body for a real DAW and its log, with a scripted DAW.
        # Not named bridge_*: bridge.yml runs those and builds only bridge_test.
        add_executable(body_session_test tests/bridge/body_session_test.cpp)
        target_include_directories(body_session_test PRIVATE tools)
        target_link_libraries(body_session_test PRIVATE jae_engine jae_bridge)
        target_compile_options(body_session_test PRIVATE ${jae_warnings})
        if(WIN32)
            target_link_libraries(body_session_test PRIVATE ws2_32 winmm)
        endif()
        add_test(NAME body_log_steps COMMAND body_session_test steps)
        set_tests_properties(body_log_steps PROPERTIES TIMEOUT 60)
        add_test(NAME body_log_session COMMAND body_session_test session ${CMAKE_CURRENT_BINARY_DIR})
        set_tests_properties(body_log_session PROPERTIES TIMEOUT 120 LABELS realtime)
        add_test(NAME body_log_rates COMMAND body_session_test rates ${CMAKE_CURRENT_BINARY_DIR})
        set_tests_properties(body_log_rates PROPERTIES TIMEOUT 120 LABELS realtime)
        add_test(NAME body_log_refused COMMAND body_session_test refused ${CMAKE_CURRENT_BINARY_DIR})
        set_tests_properties(body_log_refused PROPERTIES TIMEOUT 120 LABELS realtime)
    endif()
    add_executable(p2dev tools/p2dev.cpp)
    target_link_libraries(p2dev PRIVATE jae_engine)
    target_compile_options(p2dev PRIVATE ${jae_warnings})
    if(WIN32)
        target_link_libraries(p2dev PRIVATE winmm)  # timeBeginPeriod (tools/WinTimer.hpp)
    endif()
    # BL-017: one side of a session between two processes or computers.
    add_executable(p2pair tools/p2pair.cpp)
    target_link_libraries(p2pair PRIVATE jae_engine)
    target_compile_options(p2pair PRIVATE ${jae_warnings})
    if(WIN32)
        target_link_libraries(p2pair PRIVATE ws2_32 winmm)
    endif()
    # BL-018: delay and gaps of any program from an outside recording.
    add_executable(p2rec tools/p2rec.cpp)
    target_link_libraries(p2rec PRIVATE jae_engine)
    target_compile_options(p2rec PRIVATE ${jae_warnings})
    if(WIN32)
        target_link_libraries(p2rec PRIVATE ws2_32)
    endif()
    if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
        # Two processes on this computer; the second starts 3 s after the first.
        add_test(NAME engine_pair_realtime COMMAND ${CMAKE_COMMAND} -DP2PAIR=$<TARGET_FILE:p2pair> -DDIR=${CMAKE_CURRENT_BINARY_DIR}
            -P ${PROJECT_SOURCE_DIR}/tests/engine/pair_test.cmake)
        set_tests_properties(engine_pair_realtime PROPERTIES TIMEOUT 120 LABELS realtime)
        # BL-056: six processes, each connected with the five others.
        add_test(NAME engine_pair_six COMMAND ${CMAKE_COMMAND} -DP2PAIR=$<TARGET_FILE:p2pair> -DDIR=${CMAKE_CURRENT_BINARY_DIR}
            -P ${PROJECT_SOURCE_DIR}/tests/engine/pair_six_test.cmake)
        set_tests_properties(engine_pair_six PROPERTIES TIMEOUT 120 LABELS realtime)
        add_executable(path_latency_test tests/engine/path_latency_test.cpp)
        target_link_libraries(path_latency_test PRIVATE jae_engine)
        target_compile_options(path_latency_test PRIVATE ${jae_warnings})
        if(WIN32)
            target_link_libraries(path_latency_test PRIVATE ws2_32)
        endif()
        add_test(NAME path_latency COMMAND path_latency_test)
        set_tests_properties(path_latency PROPERTIES TIMEOUT 120)
        add_executable(recording_test tests/engine/recording_test.cpp)
        target_link_libraries(recording_test PRIVATE jae_engine)
        target_compile_options(recording_test PRIVATE ${jae_warnings})
        if(WIN32)
            target_link_libraries(recording_test PRIVATE ws2_32)
        endif()
        add_test(NAME recording COMMAND recording_test)
        set_tests_properties(recording PROPERTIES TIMEOUT 300)
        add_executable(pair_session_test tests/engine/pair_session_test.cpp)
        target_link_libraries(pair_session_test PRIVATE jae_engine)
        target_compile_options(pair_session_test PRIVATE ${jae_warnings})
        if(WIN32)
            target_link_libraries(pair_session_test PRIVATE ws2_32 winmm)
        endif()
        add_test(NAME pair_options COMMAND pair_session_test options ${CMAKE_CURRENT_BINARY_DIR})  # BL-056
        add_test(NAME pair_keys COMMAND pair_session_test keys ${CMAKE_CURRENT_BINARY_DIR})  # BL-057
        set_tests_properties(pair_keys PROPERTIES TIMEOUT 60)
        add_test(NAME pair_console COMMAND pair_session_test console ${CMAKE_CURRENT_BINARY_DIR})  # BL-017
        set_tests_properties(pair_console PROPERTIES TIMEOUT 60)
        foreach(s held reopen silent stall self leave latency echo large own three back)
            add_test(NAME engine_pair_${s} COMMAND pair_session_test ${s} ${CMAKE_CURRENT_BINARY_DIR})
            set_tests_properties(engine_pair_${s} PROPERTIES TIMEOUT 120 LABELS realtime)
        endforeach()
    endif()
    # Stage 4.5.5d: N participants in a full mesh, same fixture and criteria.
    add_executable(p2lat tools/p2lat.cpp)  # 4.5.5i: latency decomposition, virtual time
    target_link_libraries(p2lat PRIVATE jae_engine)
    target_compile_options(p2lat PRIVATE ${jae_warnings})
    if(WIN32)
        target_link_libraries(p2lat PRIVATE ws2_32)
    endif()
    add_executable(p2multi tools/p2multi.cpp)
    target_link_libraries(p2multi PRIVATE jae_engine)
    target_compile_options(p2multi PRIVATE ${jae_warnings})
    if(WIN32)
        target_link_libraries(p2multi PRIVATE winmm psapi avrt)  # timeBeginPeriod; peak working set; MMCSS
    endif()
    if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
        add_test(NAME engine_multi_realtime COMMAND p2multi --allow-loopback-and-recover 4 20)
        set_tests_properties(engine_multi_realtime PROPERTIES TIMEOUT 300 LABELS realtime)
    endif()
    if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
        # Real-time loopback: two threaded virtual devices, real AOO over loopback
        # UDP, synthetic PCM, explicit Recover, 18 s. Wall-clock: label realtime.
        add_test(NAME engine_loopback_realtime COMMAND p2dev --allow-loopback-and-recover 18)
        set_tests_properties(engine_loopback_realtime PROPERTIES TIMEOUT 120 LABELS realtime)
    endif()
endif()

# ------------------------------------- Stage 4.5.5h: AOO comparison bench
# One source, two builds: aoobench_legacy (the engine's pinned SonoBus AOO)
# and, with JAE_AOO_OFFICIAL, aoobench_official (official AOO v2.0-pre4).
# Deterministic virtual timeline (no socket, device or wall clock).
add_executable(aoobench_legacy tools/aoobench/aoobench.cpp)
target_link_libraries(aoobench_legacy PRIVATE jae_aoo)
target_compile_definitions(aoobench_legacy PRIVATE JAE_AOO_OFFICIAL_IMPL=0)
target_compile_options(aoobench_legacy PRIVATE ${jae_warnings})
if(JAE_AOO_OFFICIAL)
    include(cmake/AooOfficial.cmake)
    add_executable(aoobench_official tools/aoobench/aoobench.cpp)
    target_link_libraries(aoobench_official PRIVATE aoo)
    target_compile_definitions(aoobench_official PRIVATE JAE_AOO_OFFICIAL_IMPL=1)
    target_compile_options(aoobench_official PRIVATE ${jae_warnings})
    if(WIN32)
        target_link_libraries(aoobench_official PRIVATE ws2_32)
    endif()
endif()
if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
    set(jae_aoobench_impls legacy)
    if(JAE_AOO_OFFICIAL)
        list(APPEND jae_aoobench_impls official)
    endif()
    foreach(impl ${jae_aoobench_impls})
        # 2 participants, 128/128, 20 ms buffer, mild jitter: every click
        # identified, no gap after start (exit code).
        add_test(NAME aoobench_${impl}_2p COMMAND aoobench_${impl} n=2 dev=128 net=128 buf_ms=20 secs=10)
        set_tests_properties(aoobench_${impl}_2p PROPERTIES TIMEOUT 300 LABELS aoo)
    endforeach()
endif()

# ------------------------------------------------ JamRoom Bridge VST3 plugin
# Stage 4.5.5j CP4. The plugin is the DAW side of the PCM bridge only: no
# network code, no audio device (docs/VST3_BRIDGE_IO.md). Built in CI on
# Windows (and locally on Linux); not distributed (docs/LICENSING.md).
function(jae_add_bridge_plugin)
    jae_verify_manifest("${JAE_SONOBUS_DIR}" "${PROJECT_SOURCE_DIR}/third_party/manifests/juce_plugin.sha256")
    juce_add_plugin(jamroom_bridge
        PRODUCT_NAME "JamRoom Bridge"
        COMPANY_NAME "JamRoom"
        PLUGIN_MANUFACTURER_CODE Jmrm
        PLUGIN_CODE Jrbr
        FORMATS VST3
        IS_SYNTH FALSE
        NEEDS_MIDI_INPUT FALSE
        NEEDS_MIDI_OUTPUT FALSE
        EDITOR_WANTS_KEYBOARD_FOCUS FALSE
        COPY_PLUGIN_AFTER_BUILD FALSE
        VST3_CATEGORIES Fx Network)
    target_sources(jamroom_bridge PRIVATE plugin/bridge/BridgePlugin.cpp)
    target_compile_definitions(jamroom_bridge PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0
        JUCE_DISPLAY_SPLASH_SCREEN=0)
    target_link_libraries(jamroom_bridge PRIVATE jae_bridge juce::juce_audio_processors juce::juce_gui_basics
        juce::juce_recommended_config_flags)
    # A minimal VST3 test host for the plugin binary (no audio device; the
    # body runs as its own process: p2bridge mode=body).
    juce_add_console_app(bridgehost PRODUCT_NAME "JamRoom Bridge test host")
    target_sources(bridgehost PRIVATE tools/bridgehost/bridgehost.cpp)
    target_compile_definitions(bridgehost PRIVATE JUCE_PLUGINHOST_VST3=1 JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
    target_link_libraries(bridgehost PRIVATE jae_bridge juce::juce_audio_processors juce::juce_recommended_config_flags)
endfunction()

# ------------------------------------------------------- Windows device adapter
if(JAE_WINDOWS_DEVICE)
    include(cmake/VerifyManifest.cmake)
    set(jae_juce_allow)
    if(JAE_ASIO)
        # tools/asio/asio_compat.py retypes 10 declarations in this one file for
        # the official SDK headers; its result (LF-normalised) is also accepted.
        set(jae_juce_allow ALLOW deps/juce/modules/juce_audio_devices/native/juce_ASIO_windows.cpp
            f39b8e9a53ee45bd7e92ebf4c2fe4e1d623c79ae34f27682a42126528e522fdf)
    endif()
    jae_verify_manifest("${JAE_SONOBUS_DIR}" "${PROJECT_SOURCE_DIR}/third_party/manifests/juce.sha256" ${jae_juce_allow})
    if(JAE_ASIO AND (NOT EXISTS "${JAE_ASIO_SDK}/common/iasiodrv.h" OR NOT EXISTS "${JAE_ASIO_SDK}/common/asiosys.h"))
        message(FATAL_ERROR "JAE_ASIO_SDK must be the official SDK root with common/ headers")
    endif()
    if(NOT TARGET juce::juce_audio_devices)  # an app that has its own JUCE keeps it
        add_subdirectory("${JAE_JUCE_DIR}" juce EXCLUDE_FROM_ALL)
    endif()
    set(jae_juce_added ON)

    # The real device (platform/windows/device/JuceWasapi.hpp) for any program:
    # these tools and an app (docs/INTEGRATION.md). JUCE's modules compile in
    # the target that links this.
    add_library(jae_juce_device INTERFACE)
    target_link_libraries(jae_juce_device INTERFACE jae_device juce::juce_audio_devices)
    target_compile_definitions(jae_juce_device INTERFACE JUCE_WASAPI=1 JUCE_DIRECTSOUND=0
        JUCE_ASIO=$<BOOL:${JAE_ASIO}> JUCE_ALSA=0 JUCE_JACK=0 JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0)
    if(JAE_ASIO)
        target_include_directories(jae_juce_device INTERFACE "${JAE_ASIO_SDK}/common")
    endif()

    if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
        juce_add_console_app(device_juce PRODUCT_NAME "JamRoom AudioEngine JUCE adapter test")
        target_sources(device_juce PRIVATE tests/device/juce_test.cpp)
        target_include_directories(device_juce PRIVATE tools)
        target_link_libraries(device_juce PRIVATE jae_juce_device shell32)
        add_test(NAME juce_glue COMMAND device_juce glue)
        add_test(NAME juce_messages COMMAND device_juce messages)
        add_test(NAME juce_names COMMAND device_juce names)
        add_test(NAME juce_wasapi_list COMMAND device_juce wasapi_list)
        add_test(NAME juce_asio COMMAND device_juce asio)
        set_tests_properties(juce_glue juce_messages juce_names juce_wasapi_list juce_asio PROPERTIES LABELS windows-juce TIMEOUT 120)
    endif()

    if(JAE_BUILD_TOOLS)
        juce_add_console_app(p2win PRODUCT_NAME "JamRoom AudioEngine P2")
        target_sources(p2win PRIVATE tools/p2win/p2win.cpp)
        target_link_libraries(p2win PRIVATE jae_engine jae_bridge jae_juce_device winmm avrt shell32)
    endif()
endif()

if(JAE_BRIDGE_PLUGIN)
    if(NOT jae_juce_added)
        jae_verify_manifest("${JAE_SONOBUS_DIR}" "${PROJECT_SOURCE_DIR}/third_party/manifests/juce.sha256")
        add_subdirectory("${JAE_JUCE_DIR}" juce EXCLUDE_FROM_ALL)
    endif()
    jae_add_bridge_plugin()
endif()
