#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run lock and pause switch for scheduled development runs (see AUTONOMY.md).
# The lock lives in .autonomy/lock on the branch; a push race decides who holds it.
#
#   autonomy.sh check                 print mode and lock; exit 0 = may run,
#                                     10 = paused, 11 = held by a live run
#   autonomy.sh acquire <run-id>      take the lock (commit + push); exit 0, 11 held, 12 lost race
#   autonomy.sh heartbeat <run-id>    refresh the heartbeat (commit + push)
#   autonomy.sh release <run-id> [note]  free the lock (commit + push)
#
# Env: AUTONOMY_BRANCH (default research/autonomous-audio), AUTONOMY_REMOTE (origin),
#      AUTONOMY_STALE_SECONDS (21600 = 6 h), AUTONOMY_NOW (epoch seconds, tests only).
set -euo pipefail
BR=${AUTONOMY_BRANCH:-research/autonomous-audio}
RM=${AUTONOMY_REMOTE:-origin}
STALE=${AUTONOMY_STALE_SECONDS:-21600}
ROOT=$(git rev-parse --show-toplevel)
LOCK="$ROOT/.autonomy/lock"
CTRL="$ROOT/.autonomy/control"
now() { echo "${AUTONOMY_NOW:-$(date -u +%s)}"; }
iso() { date -u -d "@$1" +%Y-%m-%dT%H:%M:%SZ; }
get() { sed -n "s/^$2=//p" "$1" | head -1; }
gitc() { git -C "$ROOT" -c user.name=wjdgkals -c user.email=148939372+wjdgkals@users.noreply.github.com "$@"; }

sync() {
  git -C "$ROOT" fetch -q "$RM" "$BR"
  local cur; cur=$(git -C "$ROOT" rev-parse --abbrev-ref HEAD)
  [ "$cur" = "$BR" ] || { echo "autonomy: not on $BR (on $cur)" >&2; exit 2; }
  # Fast-forward only: never drop local commits.
  git -C "$ROOT" merge -q --ff-only "$RM/$BR" || { echo "autonomy: local branch diverged from $RM/$BR; resolve by hand" >&2; exit 2; }
}

write_lock() {  # state holder started heartbeat note
  printf 'state=%s\nholder=%s\nstarted=%s\nheartbeat=%s\nnote=%s\n' "$1" "$2" "$3" "$4" "$5" > "$LOCK"
}

push_or_lose() {  # message
  gitc add "$LOCK"
  # The lock alone: work that is staged stays staged.
  gitc commit -q --allow-empty -m "$1" -m "Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>" --only -- "$LOCK"
  if ! git -C "$ROOT" push -q "$RM" "HEAD:$BR" 2>/dev/null; then
    git -C "$ROOT" reset -q --keep HEAD~1  # drops the lock commit, not unfinished work
    git -C "$ROOT" fetch -q "$RM" "$BR" && git -C "$ROOT" merge -q --ff-only "$RM/$BR" || true
    return 1
  fi
}

status() {  # sets MODE STATE HOLDER AGE
  MODE=$(get "$CTRL" mode); MODE=${MODE:-active}
  STATE=$(get "$LOCK" state); HOLDER=$(get "$LOCK" holder)
  local hb; hb=$(get "$LOCK" heartbeat)
  if [ "$STATE" = held ] && [ -n "$hb" ] && [ "$hb" != - ]; then
    AGE=$(( $(now) - $(date -u -d "$hb" +%s) ))
  else AGE=none; fi
}
# A held lock is live unless its heartbeat is older than STALE. A heartbeat in
# the future (clock skew) counts as live.
live() { [ "$STATE" = held ] && { [ "$AGE" = none ] || [ "$AGE" -lt "$STALE" ]; }; }

cmd=${1:-check}
case "$cmd" in
check)
  sync; status
  echo "mode=$MODE lock=$STATE holder=$HOLDER heartbeat_age_s=$AGE"
  [ "$MODE" = paused ] && { echo "autonomy: paused by the user"; exit 10; }
  if live; then echo "autonomy: another run holds the lock"; exit 11; fi
  [ "$STATE" = held ] && echo "autonomy: stale lock from $HOLDER (age ${AGE}s): may take over"
  exit 0 ;;
acquire)
  id=${2:?run id}; sync; status
  [ "$MODE" = paused ] && { echo "autonomy: paused"; exit 10; }
  if live; then echo "autonomy: held by $HOLDER"; exit 11; fi
  note=-; [ "$STATE" = held ] && note="stale takeover from $HOLDER"
  t=$(iso "$(now)"); write_lock held "$id" "$t" "$t" "$note"
  push_or_lose "autonomy: lock $id" || { echo "autonomy: lost the race"; exit 12; }
  echo "autonomy: acquired by $id ($note)" ;;
heartbeat)
  id=${2:?run id}; sync; status
  [ "$STATE" = held ] && [ "$HOLDER" = "$id" ] || { echo "autonomy: lock not held by $id (holder=$HOLDER)"; exit 11; }
  write_lock held "$id" "$(get "$LOCK" started)" "$(iso "$(now)")" "$(get "$LOCK" note)"
  push_or_lose "autonomy: heartbeat $id" || { echo "autonomy: heartbeat push failed"; exit 12; }
  echo "autonomy: heartbeat $id" ;;
release)
  id=${2:?run id}; note=${3:--}; sync; status
  [ "$STATE" = held ] && [ "$HOLDER" = "$id" ] || { echo "autonomy: lock not held by $id (holder=$HOLDER)"; exit 11; }
  write_lock free - - - "last=$id $(iso "$(now)") $note"
  push_or_lose "autonomy: release $id" || { echo "autonomy: release push failed"; exit 12; }
  echo "autonomy: released by $id" ;;
*) echo "usage: autonomy.sh check|acquire|heartbeat|release" >&2; exit 2 ;;
esac
