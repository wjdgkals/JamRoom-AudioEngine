#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run all profiles even when an individual diagnostic fails. Missing results
# are an infrastructure error, distinct from a complete, failing measurement.
set -euo pipefail
bin=${1:?path to p2multi}
mkdir -p logs
: > analysis6.log
total=0
failed=0
complete=0
run() {
    local name=$1 r out rc metrics
    shift
    for r in 1 2; do
        out="logs/a6_${name}_r$r.txt"
        rc=0
        "$bin" --allow-loopback-and-recover 6 20 "$@" > "$out" 2>&1 || rc=$?
        total=$((total + 1))
        if (( rc != 0 )); then failed=$((failed + 1)); fi
        if grep -q '^summary participants=6 ' "$out" && grep -Eq '^verdict (PASS|FAIL)' "$out" &&
            [[ $(grep -c '^peer=' "$out") == 6 && $(grep -c '^vdev ' "$out") == 6 ]]; then
            complete=$((complete + 1))
        fi
        metrics=$(awk '
            /^peer=|^vdev |^config / {
                for (i=1; i<=NF; ++i) {
                    split($i,a,"="); k=a[1]; x=a[2]+0
                    if (k=="mmcss_threads") mm=a[2]
                    if (x>mx[k]) mx[k]=x
                    sum[k]+=x
                }
            }
            END {printf "mmcss=%s entry_max_us=%d entry_over_2ms=%d render_max_us=%d rx_wake_max_us=%d rx_tick_max_us=%d missing=%d not_ready=%d",
                mm,mx["entry_late_max_us"],sum["entry_late_over_2ms"],mx["render_max_us"],mx["rx_wake_late_max_us"],
                mx["rx_tick_max_us"],sum["missing_after"],sum["not_ready_after"]}' "$out")
        echo "a6=$name run=$r rc=$rc $metrics $(grep '^summary' "$out" || true)" | tee -a analysis6.log
        grep -E '^(config|process|diag|coverage_total|vdev |peer=|verdict)' "$out" >> analysis6.log || true
    done
    return 0
}
run default
run vdev_sleep vdev_spin_us=0
run no_mmcss mmcss=0
run no_guard occ=0
echo "analysis6_attempts=$total complete=$complete failures=$failed" | tee -a analysis6.log
if [[ -n ${GITHUB_STEP_SUMMARY:-} ]]; then
    {
        echo '### Six-peer diagnostic (audio failures recorded separately)'
        echo '~~~'
        grep -E '^(a6=|analysis6_attempts=)' analysis6.log
        echo '~~~'
    } >> "$GITHUB_STEP_SUMMARY"
fi
if (( failed )); then echo "::warning::$failed of $total six-peer diagnostics returned nonzero"; fi
[[ $total == 8 && $complete == 8 ]]
