/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * instance.h — finding and talking to the live Hyprland instance.
 *
 * $HYPRLAND_INSTANCE_SIGNATURE is deliberately NOT used. The watcher has to
 * outlive compositor relogs, and after one the inherited signature points at a
 * dead instance directory that still contains socket files. Re-resolving from
 * the directory listing on every (re)connect is the only thing that survives.
 */
#ifndef HYPXRVA_INSTANCE_H
#define HYPXRVA_INSTANCE_H

#include <limits.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char dir[PATH_MAX]; /* .../hypr/<signature>_<time>_<rand> */
    int  fd;            /* connected .socket2.sock, or -1 */
} hva_conn;

/* $XDG_RUNTIME_DIR/hypr, or /run/user/<uid>/hypr. Static storage. */
const char* hva_instance_base_dir(void);

/* Connects to the event socket of the newest *live* instance.
 *
 * Instance directories are ranked by the unix timestamp embedded in their name
 * (then by mtime), newest first, and each is connect-tested in turn: a stale
 * directory's socket file still exists but refuses connections, which makes the
 * connect itself the liveness check.
 *
 * Returns 0 with `out` filled in, or -1 when no instance answered. */
int hva_connect_newest_instance(hva_conn* out);

/* One request/response on `<instance_dir>/.socket.sock` (the hyprctl socket).
 * `request` is a bare command, e.g. "monitors". Returns a malloc(3)'d reply the
 * caller frees, or NULL. */
char* hva_ipc_request(const char* instance_dir, const char* request);

#ifdef __cplusplus
}
#endif

#endif /* HYPXRVA_INSTANCE_H */
