#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run N p2dev trials sequentially; every run is kept (no reruns). Prints one summary line per run.
#   trials.sh BIN OUTDIR N SECONDS [key=value ...]
set -u
bin=$1 out=$2 n=$3 sec=$4; shift 4
mkdir -p "$out"
for i in $(seq 1 "$n"); do
    f="$out/r$i.txt"
    "$bin" --allow-loopback-and-recover "$sec" "$@" >"$f" 2>"$f.err"; rc=$?
    echo "rc=$rc" >>"$f"
    printf 'r%s rc=%s %s %s\n' "$i" "$rc" \
      "$(grep -E '^e2e' "$f" | sed -E 's/.*(e2e [ab]->[ab]).*identified_pct=([0-9.]+).*p50=([0-9.]+) p95=[0-9.]+ p99=([0-9.]+).*max=([0-9.]+) reacquired=([0-9]+)/\1 id=\2 p50=\3 p99=\4 max=\5 re=\6/' | tr '\n' ' ')" \
      "$(grep -E '^peer' "$f" | sed -E 's/peer=([ab]).*silenced_after_recover=([0-9]+).*tx_late=([0-9]+).*rx_late=([0-9]+) .*rx_wake_late_max_us=([0-9]+) clock_steps=([0-9]+).*sim_late=([0-9]+).*/\1:lock=\2,txl=\3,rxl=\4,wake=\5,steps=\6,simlate=\7/' | tr '\n' ' ')"
done
