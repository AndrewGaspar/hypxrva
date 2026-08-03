/* SPDX-License-Identifier: BSD-3-Clause */
/* gate.c — flag path resolution + the cached existence check. See gate.h. */

#include "gate.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FLAG_LEAF "hypxr/va-decode-block"

static char            g_path[4096];
static char            g_dir[4096];
static pthread_once_t  g_once  = PTHREAD_ONCE_INIT;
static int             g_ttlms = -1;

/* Packed cache: (millis << 1) | blocked. A zero value means "no sample yet";
 * a monotonic clock reading of exactly 0ms is indistinguishable from that, and
 * the only consequence is one extra access(2) in the first millisecond of
 * uptime. */
static atomic_uint_least64_t g_cache = 0;

static void resolve_path(void) {
    const char* env = getenv("HYPXRVA_FLAG_PATH");
    if (env && env[0])
        snprintf(g_path, sizeof(g_path), "%s", env);
    else {
        const char* xdg = getenv("XDG_RUNTIME_DIR");
        if (xdg && xdg[0])
            snprintf(g_path, sizeof(g_path), "%s/%s", xdg, FLAG_LEAF);
        else
            snprintf(g_path, sizeof(g_path), "/run/user/%u/%s", (unsigned)getuid(), FLAG_LEAF);
    }

    snprintf(g_dir, sizeof(g_dir), "%s", g_path);
    char* slash = strrchr(g_dir, '/');
    if (slash && slash != g_dir)
        *slash = '\0';
    else
        snprintf(g_dir, sizeof(g_dir), ".");

    /* TTL of the existence cache. */
    g_ttlms          = 20;
    const char* ttl  = getenv("HYPXRVA_CACHE_MS");
    if (ttl && ttl[0]) {
        char*    end = NULL;
        long     v   = strtol(ttl, &end, 10);
        if (end && *end == '\0' && v >= 0 && v <= 1000)
            g_ttlms = (int)v;
    }
}

const char* hypxrva_flag_path(void) {
    pthread_once(&g_once, resolve_path);
    return g_path;
}

const char* hypxrva_flag_dir(void) {
    pthread_once(&g_once, resolve_path);
    return g_dir;
}

bool hypxrva_flag_exists(void) {
    return access(hypxrva_flag_path(), F_OK) == 0;
}

static uint64_t now_ms(void) {
    struct timespec ts;
#ifdef CLOCK_MONOTONIC_COARSE
    if (clock_gettime(CLOCK_MONOTONIC_COARSE, &ts) != 0)
#endif
        if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
            return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

bool hypxrva_decode_blocked(void) {
    (void)hypxrva_flag_path(); /* forces resolve_path(), which sets g_ttlms */

    const uint64_t now = now_ms();

    if (g_ttlms > 0) {
        const uint64_t cached = atomic_load_explicit(&g_cache, memory_order_relaxed);
        if (cached != 0) {
            const uint64_t stamp = cached >> 1;
            if (now >= stamp && now - stamp < (uint64_t)g_ttlms)
                return (cached & 1u) != 0;
        }
    }

    const bool blocked = hypxrva_flag_exists();
    atomic_store_explicit(&g_cache, (now << 1) | (blocked ? 1u : 0u), memory_order_relaxed);
    return blocked;
}
