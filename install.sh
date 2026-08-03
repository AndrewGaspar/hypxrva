#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
#
# install.sh — build and install hypxrva into the user's home. No sudo, ever:
# the shim goes to ~/.local/lib/hypxrva/ (a directory that must contain nothing
# else, because LIBVA_DRIVERS_PATH points at it), the watcher and the probe tool
# to ~/.local/bin/.
#
#   ./install.sh [--prefix ~/.local] [--skip-tests] [--build-dir build]

set -euo pipefail

PREFIX="${PREFIX:-$HOME/.local}"
BUILD_DIR="build"
RUN_TESTS=1

while [[ $# -gt 0 ]]; do
    case "$1" in
        --prefix)     PREFIX="$2";    shift 2 ;;
        --build-dir)  BUILD_DIR="$2"; shift 2 ;;
        --skip-tests) RUN_TESTS=0;    shift ;;
        -h|--help)    sed -n '3,10p' "$0"; exit 0 ;;
        *) echo "install.sh: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$HERE"

if [[ "$PREFIX" == /usr* ]]; then
    echo "install.sh: refusing to install outside \$HOME (prefix '$PREFIX')" >&2
    exit 2
fi

LIBDIR="$PREFIX/lib/hypxrva"
BINDIR="$PREFIX/bin"

echo "==> configuring ($BUILD_DIR)"
cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null

echo "==> building"
cmake --build "$BUILD_DIR" -j"$(nproc)" >/dev/null

if [[ $RUN_TESTS == 1 ]]; then
    echo "==> testing"
    ctest --test-dir "$BUILD_DIR" --output-on-failure
fi

echo "==> installing to $PREFIX"
install -Dm755 "$BUILD_DIR/hypxr_drv_video.so" "$LIBDIR/hypxr_drv_video.so"
install -Dm755 "$BUILD_DIR/hypxrva-watcher"    "$BINDIR/hypxrva-watcher"
install -Dm755 "$BUILD_DIR/hypxrva-vaprobe"    "$BINDIR/hypxrva-vaprobe"

cat <<EOF

installed:
  $LIBDIR/hypxr_drv_video.so
  $BINDIR/hypxrva-watcher
  $BINDIR/hypxrva-vaprobe

Nothing is active yet — hypxrva only does something once the environment
selects the shim and something starts the watcher. Both steps are in the
README, "Integration"; the short version is:

  1. Session environment (~/.config/uwsm/env), then log out and back in:
       export LIBVA_DRIVER_NAME=hypxr
       export LIBVA_DRIVERS_PATH=$LIBDIR

  2. Exempt the WiVRn encoder (systemctl --user edit wivrn.service):
       [Service]
       Environment=LIBVA_DRIVER_NAME=radeonsi

  3. Start the watcher from the compositor config:
       exec-once = $BINDIR/hypxrva-watcher

Verify with: hypxrva-vaprobe | tail -1
EOF
