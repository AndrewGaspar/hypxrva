/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * gate.h — the hypxrva decode-block flag.
 *
 * The flag is a plain file whose *existence* is the entire protocol:
 *
 *     $XDG_RUNTIME_DIR/hypxr/va-decode-block
 *
 * It exists  => an XR session is live (headset donned and visible), so new
 *               hardware *decode* contexts must be refused.
 * It is gone => normal operation, hardware decode allowed.
 *
 * This file is a stable public interface (see README, "The flag file"). The
 * watcher maintains it today; the compositor could maintain it directly
 * tomorrow without any change to the shim.
 */
#ifndef HYPXRVA_GATE_H
#define HYPXRVA_GATE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Absolute path of the flag file. Resolved once, on first call:
 *
 *   1. $HYPXRVA_FLAG_PATH          (verbatim; used by tests and by the
 *                                   watcher's read-only live runs)
 *   2. $XDG_RUNTIME_DIR/hypxr/va-decode-block
 *   3. /run/user/<uid>/hypxr/va-decode-block
 *
 * Never returns NULL. The returned pointer is owned by this module.
 */
const char* hypxrva_flag_path(void);

/* Directory component of hypxrva_flag_path(), same ownership rules. */
const char* hypxrva_flag_dir(void);

/* True when the flag file exists right now. Uncached: one access(2) per call. */
bool hypxrva_flag_exists(void);

/* True when new hardware decode contexts must be refused.
 *
 * Cached for HYPXRVA_CACHE_MS milliseconds (default 20, clamped to [0, 1000]);
 * this bounds the syscall rate for clients that hammer vaCreateConfig while
 * keeping the gate's reaction to a don/doff effectively instantaneous. Safe to
 * call from any thread.
 */
bool hypxrva_decode_blocked(void);

#ifdef __cplusplus
}
#endif

#endif /* HYPXRVA_GATE_H */
