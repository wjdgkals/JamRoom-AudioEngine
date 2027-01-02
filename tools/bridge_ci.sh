#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Stage 4.5.5j: plugin-binary and two-process checks for the JamRoom Bridge
# (no DAW, no audio device, loopback only). Used by .github/workflows/bridge.yml
# on Linux and Windows (Git Bash).
#   tools/bridge_ci.sh <build dir> <pluginval executable or -> [config]
# Every step is printed and counted; a failed step is reported, never retried.
set -u
B=$1
PV=$2
CFG=${3:-Release}
fails=0
note() { echo "== $*"; }
step() {  # step <name> <command...>
    local name=$1; shift
    note "$name"
    "$@"
    local rc=$?
    echo "step=$name rc=$rc"
    [ $rc -eq 0 ] || fails=$((fails + 1))
}
pick() { find "$B" -type f -name "$1" -not -path '*/CMakeFiles/*' | head -1; }
VST=$(find "$B" -type d -name 'JamRoom Bridge.vst3' | head -1)
# JUCE console app: <build>/bridgehost_artefacts/<config>/<name>[.exe]
HOST=$(find "$B" -type f -path '*bridgehost_artefacts*' \( -name '*.exe' -o -perm -u+x \) | head -1)
BODY=$(pick p2bridge); [ -n "$BODY" ] || BODY=$(pick p2bridge.exe)
echo "vst3=${VST:+found} host=${HOST:+found} body=${BODY:+found}"
[ -n "$VST" ] && [ -n "$HOST" ] && [ -n "$BODY" ] || { echo "::error::plugin, test host or p2bridge not built"; exit 2; }

if [ "$PV" != "-" ]; then
    # Linux: editor tests on a virtual display. Windows: editor tests skipped.
    xv=""; gui="--skip-gui-tests"
    command -v xvfb-run >/dev/null 2>&1 && { xv="xvfb-run -a"; gui=""; }
    # No body running: the plugin must pass through and stay valid.
    step pluginval_no_body $xv "$PV" --strictness-level 10 $gui --validate-in-process --timeout-ms 600000 "$VST"
fi

# Two processes: the body (p2bridge mode=body) and the test host loading the
# plugin binary. The body runs long enough for every phase.
"$BODY" --allow-loopback-and-recover 180 mode=body block=256 lead=2 aoo_ms=10 > body.log 2>&1 &
bp=$!
sleep 3
step host_locked "$HOST" "$VST" locked 6
step host_recover_256 "$HOST" "$VST" recover 8 256
step host_rate_96k "$HOST" "$VST" rate 4
# BL-055: a project at 44.1 kHz, then back at 48 kHz.
step host_recover_256_44k1 "$HOST" "$VST" recover 8 256 44100
step host_recover_128_44k1 "$HOST" "$VST" recover 8 128 44100
step host_recover_128 "$HOST" "$VST" recover 8 128
step host_recover_64 "$HOST" "$VST" recover 8 64
if [ "$PV" != "-" ]; then
    # pluginval with the body serving: every prepare/release cycle is an
    # epoch change for the body; the body must recover each time (locked).
    step pluginval_with_body $xv "$PV" --strictness-level 10 $gui --validate-in-process --timeout-ms 600000 "$VST"
    step host_recover_after_pluginval "$HOST" "$VST" recover 8 256
fi
kill $bp 2>/dev/null; sleep 1; kill -9 $bp 2>/dev/null; wait $bp 2>/dev/null
step host_body_gone "$HOST" "$VST" nobody 3
note "body log (events)"
grep -v -e '^status' -e '^event' body.log | sort | uniq -c | sort -rn | head -40
note "body recover sequence (4.5.5j.1: abs_us is the clock of the hosts' recover lines)"
grep '^event' body.log | head -200
# BL-026: why A's output ended (fault = the plugin was released, expected
# between phases), and every interruption of the stream A plays.
note "body output ends and stream interruptions"
grep -E '^event .* (a_output_ended|a_stream from=playing)' body.log | tail -60
grep '^status' body.log | tail -3
echo "bridge_ci_failed_steps=$fails"
[ $fails -eq 0 ]
