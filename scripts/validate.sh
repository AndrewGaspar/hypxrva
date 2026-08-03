#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
#
# validate.sh — the end-to-end matrix: shim + real driver + real GPU.
#
# Everything runs in an isolated environment. LIBVA_DRIVER_NAME,
# LIBVA_DRIVERS_PATH and HYPXRVA_FLAG_PATH are set per command, never exported
# to anything but the test process, and the flag lives in a scratch directory —
# a live XR session's real flag is never read or written by this script.
#
#   scripts/validate.sh [--build-dir DIR] [--device /dev/dri/renderDxxx] [--keep]

set -uo pipefail

BUILD_DIR=""
DEVICE="${HYPXRVA_DEVICE:-}"
KEEP=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir) BUILD_DIR="$2"; shift 2 ;;
        --device)    DEVICE="$2";    shift 2 ;;
        --keep)      KEEP=1;         shift ;;
        -h|--help)   sed -n '3,12p' "$0"; exit 0 ;;
        *) echo "validate.sh: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

if [[ "${HYPXRVA_GPU_TESTS:-1}" == "0" ]]; then
    echo "SKIP: HYPXRVA_GPU_TESTS=0"
    exit 0
fi

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[[ -n "$BUILD_DIR" ]] || BUILD_DIR="$HERE/../build"
BUILD_DIR="$(cd "$BUILD_DIR" && pwd)"

SHIM="$BUILD_DIR/hypxr_drv_video.so"
PROBE="$BUILD_DIR/hypxrva-vaprobe"

for f in "$SHIM" "$PROBE"; do
    [[ -x "$f" || -f "$f" ]] || { echo "validate.sh: missing $f — build first" >&2; exit 2; }
done

WORK="$(mktemp -d "${TMPDIR:-/tmp}/hypxrva-validate.XXXXXX")"
FLAG="$WORK/va-decode-block"
trap '[[ $KEEP == 1 ]] && echo "artifacts kept in $WORK" || rm -rf "$WORK"' EXIT

# ---------------------------------------------------------------- helpers

PASS=0; FAIL=0
ok()   { PASS=$((PASS+1)); printf '  \033[32mPASS\033[0m %s\n' "$1"; }
bad()  { FAIL=$((FAIL+1)); printf '  \033[31mFAIL\033[0m %s\n' "$1"; }
note() { printf '       %s\n' "$1"; }

block_on()  { : > "$FLAG"; }
block_off() { rm -f "$FLAG"; }

# Run a command with the shim selected. LIBVA_DRIVERS_PATH points ONLY at the
# shim directory: the shim finds the real driver itself (from the DRM fd), so
# the real driver directory does not need to be on the path.
shimmed() {
    env LIBVA_DRIVER_NAME=hypxr \
        LIBVA_DRIVERS_PATH="$BUILD_DIR" \
        HYPXRVA_FLAG_PATH="$FLAG" \
        HYPXRVA_CACHE_MS=0 \
        HYPXRVA_LOG=1 \
        "$@"
}

# Run a command with the stock driver, for the A/B baseline.
bare() {
    env -u LIBVA_DRIVER_NAME -u LIBVA_DRIVERS_PATH "$@"
}

# ------------------------------------------------------- device selection

# Prefer a node that does BOTH decode and encode: the encode-still-works
# assertion is the whole point of this matrix, and a decode-only VA driver
# (nvidia-vaapi-driver, for one) cannot demonstrate it.
if [[ -z "$DEVICE" ]]; then
    fallback=""
    for node in /dev/dri/renderD*; do
        probe_out="$WORK/detect-$(basename "$node").txt"
        bare "$PROBE" --device "$node" >"$probe_out" 2>/dev/null || continue
        [[ -n "$fallback" ]] || fallback="$node"
        if grep -qE '^summary: [0-9]+ decode.*[1-9][0-9]* encode' "$probe_out"; then
            DEVICE="$node"
            break
        fi
    done
    [[ -n "$DEVICE" ]] || DEVICE="$fallback"
fi

if [[ -z "$DEVICE" ]]; then
    echo "SKIP: no render node with a working VA driver"
    exit 0
fi

echo "hypxrva end-to-end matrix"
echo "  build:  $BUILD_DIR"
echo "  device: $DEVICE"
echo "  flag:   $FLAG"
echo

entrypoints_of() { grep -E '^      VAProfile' "$1" | sort; }
count_decode()   { grep -c 'VAEntrypointVLD' "$1"; }
count_encode()   { grep -cE 'VAEntrypointEnc' "$1"; }

# ------------------------------------------------- 1. enumeration, A/B/C

echo "1. entrypoint enumeration"

bare "$PROBE" --device "$DEVICE" >"$WORK/bare.txt" 2>"$WORK/bare.err"
if [[ $? -ne 0 ]]; then
    echo "SKIP: the stock driver cannot initialize on $DEVICE"; cat "$WORK/bare.err"; exit 0
fi

block_off
shimmed "$PROBE" --device "$DEVICE" >"$WORK/shim-open.txt" 2>"$WORK/shim-open.err"
shim_open_rc=$?

block_on
shimmed "$PROBE" --device "$DEVICE" >"$WORK/shim-blocked.txt" 2>"$WORK/shim-blocked.err"
block_off

if [[ $shim_open_rc -ne 0 ]]; then
    bad "shim initializes at all"
    sed 's/^/       /' "$WORK/shim-open.err"
    echo; echo "FAILED: $FAIL, passed: $PASS"; exit 1
fi
ok "shim initializes and forwards to the real driver"
note "$(grep '^vendor:' "$WORK/shim-open.txt")"

# Which .so the shim forwards to is decided before it does anything else, and
# everything downstream is a property of that file. libva's own pick — reported
# by the probe from libva's info channel — is the ground truth: on a
# distribution that ships a codec-stripped driver in dri/ and the complete build
# of the same version in dri-freeworld/, resolving the wrong one costs the whole
# H.264/HEVC/VVC profile set with no error anywhere. Compared by inode, because
# /usr/lib/dri and /usr/lib64/dri are the same directory on a merged-usr system.
libva_pick="$(sed -n 's/^driver-so: //p' "$WORK/bare.txt" | tail -1)"
shim_pick="$(sed -n 's/^hypxrva: real driver: //p' "$WORK/shim-open.err" | tail -1)"

if [[ -z "$libva_pick" ]]; then
    note "libva did not report the driver it opened — skipping the identity check"
elif [[ -z "$shim_pick" ]]; then
    bad "the shim did not log which real driver it forwards to"
elif [[ "$libva_pick" -ef "$shim_pick" ]]; then
    ok "shim forwards to the same .so libva itself opens"
    note "$shim_pick"
else
    bad "shim forwards to a DIFFERENT driver than libva would have opened"
    note "libva: $libva_pick"
    note "shim:  $shim_pick"
    note "$(grep -m1 '^hypxrva: driver search path:' "$WORK/shim-open.err")"
fi

if diff -q <(entrypoints_of "$WORK/bare.txt") <(entrypoints_of "$WORK/shim-open.txt") >/dev/null; then
    ok "flag absent: entrypoint list is byte-identical to the stock driver"
    note "$(grep '^summary:' "$WORK/bare.txt")"
else
    bad "flag absent: entrypoint list differs from the stock driver"
    diff <(entrypoints_of "$WORK/bare.txt") <(entrypoints_of "$WORK/shim-open.txt") | sed 's/^/       /'
fi

blocked_decode=$(count_decode "$WORK/shim-blocked.txt")
if [[ "$blocked_decode" == "0" ]]; then
    ok "flag present: every VAEntrypointVLD is hidden"
else
    bad "flag present: $blocked_decode VLD entrypoint(s) still advertised"
fi

bare_encode=$(count_encode "$WORK/bare.txt")
blocked_encode=$(count_encode "$WORK/shim-blocked.txt")
if [[ "$bare_encode" != "$blocked_encode" ]]; then
    bad "flag present: encode entrypoints changed ($bare_encode -> $blocked_encode)"
elif [[ "$bare_encode" == "0" ]]; then
    ok "flag present: encode entrypoint count unchanged (0)"
    note "this device advertises no encode entrypoints — the encode assertions below are vacuous"
else
    ok "flag present: all $bare_encode encode entrypoints UNCHANGED"
fi

if diff -q <(entrypoints_of "$WORK/bare.txt" | grep -v 'VAEntrypointVLD') \
           <(entrypoints_of "$WORK/shim-blocked.txt") >/dev/null; then
    ok "flag present: the blocked list is exactly the stock list minus VLD"
else
    bad "flag present: the blocked list is not stock-minus-VLD"
    diff <(entrypoints_of "$WORK/bare.txt" | grep -v 'VAEntrypointVLD') \
         <(entrypoints_of "$WORK/shim-blocked.txt") | sed 's/^/       /'
fi

# ------------------------------------------- 2. config/context creation

echo
echo "2. config + context creation"

block_off
if shimmed "$PROBE" --device "$DEVICE" --try decode >"$WORK/try-decode-open.txt" 2>&1; then
    ok "flag absent: decode config+context CREATED"
else
    bad "flag absent: decode creation failed"; sed 's/^/       /' "$WORK/try-decode-open.txt"
fi

block_on
if shimmed "$PROBE" --device "$DEVICE" --try decode >"$WORK/try-decode-blocked.txt" 2>&1; then
    bad "flag present: decode creation SUCCEEDED (it must not)"
else
    ok "flag present: decode creation refused"
    note "$(grep -E 'NO ENTRYPOINT|REFUSED' "$WORK/try-decode-blocked.txt" | head -1)"
fi

# Same again, but asking for H.264/VLD by name rather than by enumeration: this
# is the path a client takes when it cached its profile list before the headset
# went on, and it must hit the vaCreateConfig refusal itself.
if shimmed "$PROBE" --device "$DEVICE" --try decode-direct >"$WORK/try-direct-blocked.txt" 2>&1; then
    bad "flag present: a directly requested VLD config was created (it must not be)"
else
    ok "flag present: a directly requested VLD config is refused by vaCreateConfig"
    note "$(grep -E 'REFUSED' "$WORK/try-direct-blocked.txt" | head -1)"
fi

# And the third interception point: a config obtained BEFORE the don, used
# after it. This one starts with the gate open and closes it mid-run.
block_off
if shimmed "$PROBE" --device "$DEVICE" --try decode-late >"$WORK/try-late.txt" 2>&1; then
    bad "gate closed after vaCreateConfig: the decode context was still created"
else
    ok "gate closed after vaCreateConfig: vaCreateContext refuses the decode context"
    note "$(grep -E 'REFUSED' "$WORK/try-late.txt" | head -1)"
fi
block_on

# The critical safety test: WiVRn's encoder must be untouched by a closed gate.
if [[ "$bare_encode" == "0" ]]; then
    note "no encode entrypoints on this device — skipping the encode safety test"
elif shimmed "$PROBE" --device "$DEVICE" --try encode >"$WORK/try-encode-blocked.txt" 2>&1; then
    ok "flag present: ENCODE config+context created (WiVRn is safe)"
    note "$(grep '^try encode:' "$WORK/try-encode-blocked.txt")"
else
    bad "flag present: ENCODE creation failed — THIS IS THE ONE THING THAT MUST NOT HAPPEN"
    sed 's/^/       /' "$WORK/try-encode-blocked.txt"
fi
block_off

# ------------------------------------------------------------ 3. ffmpeg

echo
echo "3. ffmpeg"

if ! command -v ffmpeg >/dev/null; then
    note "ffmpeg not installed — skipping"
elif [[ "$bare_encode" == "0" ]]; then
    note "no VAAPI encoder on this device to generate a clip with — skipping"
else
    CLIP="$WORK/clip.mp4"

    # Produce the clip with VAAPI *encode* while the gate is CLOSED: proof, in
    # passing, that a blocked session can still encode video.
    block_on
    if shimmed ffmpeg -hide_banner -loglevel error -y \
            -vaapi_device "$DEVICE" \
            -f lavfi -i "testsrc=size=320x240:rate=30:duration=2" \
            -vf 'format=nv12,hwupload' -c:v h264_vaapi "$CLIP" \
            >"$WORK/enc.log" 2>&1 && [[ -s "$CLIP" ]]; then
        ok "flag present: VAAPI h264 ENCODE through the shim succeeded ($(stat -c%s "$CLIP") bytes)"
    else
        bad "flag present: VAAPI encode through the shim failed"
        sed 's/^/       /' "$WORK/enc.log" | head -20
    fi
    block_off

    if [[ -s "$CLIP" ]]; then
        if shimmed ffmpeg -hide_banner -loglevel error -y \
                -hwaccel vaapi -hwaccel_device "$DEVICE" -hwaccel_output_format vaapi \
                -i "$CLIP" -f null - >"$WORK/dec-open.log" 2>&1; then
            ok "flag absent: VAAPI hardware decode through the shim succeeded"
        else
            bad "flag absent: VAAPI hardware decode failed"
            sed 's/^/       /' "$WORK/dec-open.log" | head -20
        fi

        block_on
        shimmed ffmpeg -hide_banner -loglevel error -y \
                -hwaccel vaapi -hwaccel_device "$DEVICE" -hwaccel_output_format vaapi \
                -i "$CLIP" -f null - >"$WORK/dec-blocked.log" 2>&1
        dec_blocked_rc=$?
        block_off

        if grep -q 'BLOCK vaCreate' "$WORK/dec-blocked.log"; then
            ok "flag present: the shim refused the decode context (logged)"
            note "$(grep -m1 'BLOCK vaCreate' "$WORK/dec-blocked.log")"
        else
            bad "flag present: no block was logged for the hardware decode attempt"
        fi

        if [[ $dec_blocked_rc -ne 0 ]]; then
            ok "flag present: hardware decode declined cleanly (ffmpeg exit $dec_blocked_rc, no crash)"
        else
            note "ffmpeg still returned 0 — it fell back internally, which is also fine"
        fi

        if bare ffmpeg -hide_banner -loglevel error -y -i "$CLIP" -f null - >"$WORK/dec-sw.log" 2>&1; then
            ok "software decode of the same clip works (the fallback path is real)"
        else
            bad "software decode of the clip failed"
            sed 's/^/       /' "$WORK/dec-sw.log" | head -20
        fi
    fi
fi

# ------------------------------------------------------ 4. kill switch

echo
echo "4. kill switch"

block_on
if shimmed env HYPXRVA_DISABLE=1 "$PROBE" --device "$DEVICE" --try decode-direct >"$WORK/killswitch.txt" 2>&1; then
    ok "HYPXRVA_DISABLE=1: decode allowed even with the flag present"
else
    bad "HYPXRVA_DISABLE=1 did not disable gating"
    sed 's/^/       /' "$WORK/killswitch.txt"
fi
block_off

echo
echo "passed: $PASS, failed: $FAIL"
[[ $FAIL -eq 0 ]]
