#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
#
# watcher-e2e.sh — hypxrva-watcher against a fake compositor.
#
# Everything is isolated: XDG_RUNTIME_DIR is redirected into a scratch tree, so
# the watcher under test resolves *only* the fake instances created here and can
# neither see nor touch a live session. Processes are killed by recorded PID,
# never by name.
#
#   tests/watcher-e2e.sh --build-dir <dir>

set -uo pipefail

BUILD_DIR=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        *) echo "watcher-e2e.sh: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[[ -n "$BUILD_DIR" ]] || BUILD_DIR="$HERE/../build"
BUILD_DIR="$(cd "$BUILD_DIR" && pwd)"

WATCHER="$BUILD_DIR/hypxrva-watcher"
FAKE="$BUILD_DIR/hypxrva_fake_hypr"
for f in "$WATCHER" "$FAKE"; do
    [[ -x "$f" ]] || { echo "watcher-e2e.sh: missing $f — build first" >&2; exit 2; }
done

WORK="$(mktemp -d "${TMPDIR:-/tmp}/hypxrva-e2e.XXXXXX")"
RUNTIME="$WORK/run"
INST1="$RUNTIME/hypr/deadbeef_1700000000_111"
INST2="$RUNTIME/hypr/deadbeef_1700000100_222"
FLAG="$WORK/flag"

FAKE1_PID=""; FAKE2_PID=""; WATCHER_PID=""
cleanup() {
    # By recorded PID only, never by name.
    for pid in "$WATCHER_PID" "$FAKE1_PID" "$FAKE2_PID"; do
        [[ -n "$pid" ]] && kill "$pid" 2>/dev/null
    done
    sleep 0.2
    for pid in "$WATCHER_PID" "$FAKE1_PID" "$FAKE2_PID"; do
        [[ -n "$pid" ]] && kill -9 "$pid" 2>/dev/null
    done
    rm -rf "$WORK"
}
trap cleanup EXIT

mkdir -p "$INST1" "$INST2"
export XDG_RUNTIME_DIR="$RUNTIME"

PASS=0; FAIL=0
ok()  { PASS=$((PASS+1)); printf '  \033[32mPASS\033[0m %s\n' "$1"; }
bad() { FAIL=$((FAIL+1)); printf '  \033[31mFAIL\033[0m %s\n' "$1"; }

# Waits for the flag to reach a state. <exists|absent> <timeout-sec>
wait_flag() {
    local want="$1"
    local limit="$2"
    local deadline=$((SECONDS + limit))
    while (( SECONDS <= deadline )); do
        if [[ "$want" == exists && -e "$FLAG" ]]; then return 0; fi
        if [[ "$want" == absent && ! -e "$FLAG" ]]; then return 0; fi
        sleep 0.1
    done
    return 1
}

expect() { # <exists|absent> <timeout> <description>
    if wait_flag "$1" "$2"; then ok "$3"; else bad "$3 (flag did not become $1 within ${2}s)"; fi
}

echo "hypxrva watcher end-to-end"
echo "  runtime: $RUNTIME"
echo "  flag:    $FLAG"
echo

# An XR-less desktop, to start with.
printf 'Monitor eDP-1 (ID 1):\n\tdisabled: false\n\n' > "$INST1/monitors.txt"
# The instance the watcher should relog onto, already showing an XR monitor.
printf 'Monitor eDP-1 (ID 1):\n\tdisabled: false\n\nMonitor XR-2 (ID 5):\n\tdisabled: false\n\n' > "$INST2/monitors.txt"

# A stale flag from a previous session, which the initial sync must clear.
: > "$FLAG"

"$FAKE" "$INST1" \
    sleep:1000 \
    emit:'monitoraddedv2>>3,XR-main,HypXRland quad' \
    sleep:1500 \
    emit:'monitorremovedv2>>3,XR-main,HypXRland quad' \
    sleep:1200 \
    emit:'monitoradded>>XR-main' \
    sleep:1200 \
    close \
    sleep:300 \
    exit \
    >"$WORK/fake1.log" 2>&1 &
FAKE1_PID=$!

sleep 0.3

HYPXRVA_LOG=1 "$WATCHER" --flag-path "$FLAG" >"$WORK/watcher.log" 2>&1 &
WATCHER_PID=$!

expect absent 5 "initial sync on an XR-less desktop clears a stale flag"
expect exists 5 "monitoraddedv2 for XR-main closes the gate"
expect absent 5 "monitorremovedv2 for XR-main opens it again"
expect exists 5 "the v1 spelling of the event works too"
expect absent 8 "a closed event socket clears the flag"

# Instance 1 is now gone but its socket files remain — exactly what a relog
# leaves behind. The watcher must skip that directory and find instance 2.
"$FAKE" "$INST2" sleep:60000 >"$WORK/fake2.log" 2>&1 &
FAKE2_PID=$!

expect exists 20 "after a relog, the watcher reconnects to the newest live instance and syncs XR-2"

kill -TERM "$WATCHER_PID" 2>/dev/null
if wait_flag absent 5; then
    ok "SIGTERM clears the flag on the way out"
else
    bad "SIGTERM left the flag behind"
fi
WATCHER_PID=""

echo
echo "passed: $PASS, failed: $FAIL"
if [[ $FAIL -ne 0 ]]; then
    echo "--- watcher log ---"; cat "$WORK/watcher.log"
    echo "--- fake1 log ---";   cat "$WORK/fake1.log"
    echo "--- fake2 log ---";   cat "$WORK/fake2.log" 2>/dev/null
fi
[[ $FAIL -eq 0 ]]
