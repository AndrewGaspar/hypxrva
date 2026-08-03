/* SPDX-License-Identifier: BSD-3-Clause */
/* resolve.c — see resolve.h. */

#define _GNU_SOURCE
#include "resolve.h"

#include "../common/log.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#ifndef HYPXRVA_LIBVA_DRIVERDIR
#define HYPXRVA_LIBVA_DRIVERDIR "/usr/lib/dri"
#endif

char* hypxrva_kernel_driver_name(int drm_fd, char* out, size_t out_size) {
    if (drm_fd < 0 || !out || out_size == 0)
        return NULL;

    struct stat st;
    if (fstat(drm_fd, &st) != 0 || !S_ISCHR(st.st_mode))
        return NULL;

    char path[128];
    snprintf(path, sizeof(path), "/sys/dev/char/%u:%u/device/uevent", major(st.st_rdev), minor(st.st_rdev));

    FILE* f = fopen(path, "re");
    if (!f)
        return NULL;

    char  line[512];
    char* result = NULL;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "DRIVER=", 7) != 0)
            continue;
        char* v = line + 7;
        v[strcspn(v, "\r\n")] = '\0';
        if (v[0]) {
            snprintf(out, out_size, "%s", v);
            result = out;
        }
        break;
    }
    fclose(f);
    return result;
}

/* Kernel driver -> VA driver name candidates, in preference order. Mirrors
 * libva's va_drm_get_driver_name()/mesa's mapping closely enough for the
 * hardware anyone runs an XR compositor on; the generic sweep below covers the
 * rest. */
static const char* const* candidates_for_kernel_driver(const char* kdrv) {
    static const char* const amd[]     = {"radeonsi", NULL};
    static const char* const radeon[]  = {"r600", "radeonsi", NULL};
    static const char* const intel[]   = {"iHD", "i965", NULL};
    static const char* const nouveau[] = {"nouveau", NULL};
    static const char* const nvidia[]  = {"nvidia", NULL};
    static const char* const virtio[]  = {"virtio_gpu", "virtio", NULL};
    static const char* const vmwgfx[]  = {"vmwgfx", NULL};

    if (!kdrv)
        return NULL;
    if (!strcmp(kdrv, "amdgpu"))
        return amd;
    if (!strcmp(kdrv, "radeon"))
        return radeon;
    if (!strcmp(kdrv, "i915") || !strcmp(kdrv, "xe"))
        return intel;
    if (!strcmp(kdrv, "nouveau"))
        return nouveau;
    if (!strcmp(kdrv, "nvidia") || !strcmp(kdrv, "nvidia-drm"))
        return nvidia;
    if (!strcmp(kdrv, "virtio_gpu") || !strcmp(kdrv, "virtio-gpu"))
        return virtio;
    if (!strcmp(kdrv, "vmwgfx"))
        return vmwgfx;
    return NULL;
}

static const char* const g_all_candidates[] = {"radeonsi", "iHD", "i965", "r600", "nouveau", "nvidia", "virtio_gpu", NULL};

/* Last-resort directories, used only for what the build-time libva driverdir and
 * the environment did not already name. Plain directories only — the sibling
 * expansion below applies to these exactly as it applies to everything else. */
static const char* const g_fallback_dirs[] = {
    "/usr/lib64/dri", "/usr/lib/dri", "/usr/lib/x86_64-linux-gnu/dri", "/usr/lib/aarch64-linux-gnu/dri", "/usr/local/lib/dri", NULL,
};

/* The codec-split siblings, in the order Fedora's libva searches them. */
static const char* const g_sibling_suffixes[] = {"-nonfree", "-freeworld", NULL};

/* ------------------------------------------------------ the search path */

#define HYPXRVA_MAX_SEARCH_DIRS 64

struct dirlist {
    char*  v[HYPXRVA_MAX_SEARCH_DIRS];
    size_t n;
};

static void dirlist_add(struct dirlist* dl, const char* dir) {
    if (!dir || !dir[0] || dl->n >= HYPXRVA_MAX_SEARCH_DIRS)
        return;
    for (size_t i = 0; i < dl->n; i++)
        if (!strcmp(dl->v[i], dir))
            return; /* already queued, earlier and therefore at higher priority */
    char* copy = strdup(dir);
    if (copy)
        dl->v[dl->n++] = copy;
}

/* Adds `dir` preceded by its codec-split siblings.
 *
 * Distributions that cannot ship patent-encumbered codecs — Fedora, and
 * everyone downstream of it — install a codec-stripped driver in `dri/` and let
 * third-party repositories drop the complete build of the SAME driver, same
 * version, same vendor string, into `dri-nonfree/` and `dri-freeworld/`. Fedora
 * expresses the preference in libva's compiled-in driver path:
 *
 *     -Ddriverdir="%{_libdir}/dri-nonfree:%{_libdir}/dri-freeworld:%{_libdir}/dri"
 *
 * and then, in the same spec file, rewrites libva.pc back to the single plain
 * directory — "Don't break assumption, set driverdir as one single dir". So
 * pkg-config reports `/usr/lib64/dri` and libva at runtime searches three
 * directories with the plain one LAST. Asking libva.pc where the drivers are is
 * therefore not merely incomplete on such a system; it is answered with the one
 * directory holding the driver you must not pick. Nothing in the resolved .so
 * says so afterwards: it initializes, forwards, and reports the same vendor
 * string, and only H.264, HEVC and VVC are missing.
 *
 * Hence: every plain directory this resolver considers, from any source, is
 * expanded the way Fedora's libva expands its own. A directory that already
 * names a sibling is taken as given. */
static void dirlist_add_expanded(struct dirlist* dl, const char* dir) {
    if (!dir || !dir[0])
        return;

    const size_t len = strlen(dir);
    for (size_t i = 0; g_sibling_suffixes[i]; i++) {
        const size_t slen = strlen(g_sibling_suffixes[i]);
        if (len >= slen && !strcmp(dir + len - slen, g_sibling_suffixes[i])) {
            dirlist_add(dl, dir);
            return;
        }
    }

    for (size_t i = 0; g_sibling_suffixes[i]; i++) {
        char sibling[PATH_MAX];
        if (snprintf(sibling, sizeof(sibling), "%s%s", dir, g_sibling_suffixes[i]) < (int)sizeof(sibling))
            dirlist_add(dl, sibling);
    }
    dirlist_add(dl, dir);
}

/* A libva driver *path* is a colon-separated LIST of directories, not one
 * directory — that is true of $LIBVA_DRIVERS_PATH and of the compiled-in
 * default alike. Treating the list as a single path silently searches a
 * directory that cannot exist, and the search then falls through to whatever
 * generic guess comes next. */
static void dirlist_add_path(struct dirlist* dl, const char* path) {
    if (!path || !path[0])
        return;
    char* copy = strdup(path);
    if (!copy)
        return;
    char* save = NULL;
    for (char* tok = strtok_r(copy, ":", &save); tok; tok = strtok_r(NULL, ":", &save))
        dirlist_add_expanded(dl, tok);
    free(copy);
}

static void dirlist_clear(struct dirlist* dl) {
    for (size_t i = 0; i < dl->n; i++)
        free(dl->v[i]);
    dl->n = 0;
}

/* The ordered, de-duplicated directory list, most authoritative first:
 *
 *   1. $HYPXRVA_REAL_DRIVERS_PATH — ours, for tests and for rescue.
 *   2. $LIBVA_DRIVERS_PATH        — libva's own override. Selecting the shim is
 *                                   normally done by pointing this at the shim's
 *                                   directory, in which case the recursion guard
 *                                   skips it and the rest of the list decides.
 *   3. The libva driverdir this was built against, as reported by libva.pc.
 *   4. The usual locations.
 *
 * Each is a colon-separated path list and is split as one, and every plain
 * directory in the result is preceded by its codec-split siblings — see
 * dirlist_add_expanded(), which is where the interesting failure lives. */
static void build_search_dirs(struct dirlist* dl) {
    dirlist_add_path(dl, getenv("HYPXRVA_REAL_DRIVERS_PATH"));
    dirlist_add_path(dl, getenv("LIBVA_DRIVERS_PATH"));
    dirlist_add_path(dl, HYPXRVA_LIBVA_DRIVERDIR);
    for (size_t i = 0; g_fallback_dirs[i]; i++)
        dirlist_add_expanded(dl, g_fallback_dirs[i]);
}

size_t hypxrva_driver_search_dirs(char*** out) {
    if (!out)
        return 0;
    *out = NULL;

    struct dirlist dl = {{0}, 0};
    build_search_dirs(&dl);
    if (dl.n == 0)
        return 0;

    char** v = calloc(dl.n, sizeof(*v));
    if (!v) {
        dirlist_clear(&dl);
        return 0;
    }
    for (size_t i = 0; i < dl.n; i++)
        v[i] = dl.v[i]; /* ownership moves to the caller */
    const size_t n = dl.n;
    dl.n           = 0;
    *out           = v;
    return n;
}

void hypxrva_free_search_dirs(char** dirs, size_t n) {
    if (!dirs)
        return;
    for (size_t i = 0; i < n; i++)
        free(dirs[i]);
    free(dirs);
}

/* ---------------------------------------------------------- the search */

/* True when `path` and `self` name the same file. */
static int same_file(const char* path, const char* self) {
    if (!self)
        return 0;
    struct stat a, b;
    if (stat(path, &a) != 0 || stat(self, &b) != 0)
        return 0;
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

static char* try_candidate(const char* dir, const char* name, const char* self_path) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s_drv_video.so", dir, name) >= (int)sizeof(path))
        return NULL;
    if (access(path, R_OK) != 0)
        return NULL;
    if (same_file(path, self_path)) {
        hypxrva_logf("skipping %s: that is us (recursion guard)", path);
        return NULL;
    }
    return strdup(path);
}

/* Calls `fn` for every search directory, stopping at the first non-NULL result. */
static char* for_each_dir(char* (*fn)(const char* dir, void* user), void* user) {
    struct dirlist dl = {{0}, 0};
    build_search_dirs(&dl);

    char* got = NULL;
    for (size_t i = 0; i < dl.n && !got; i++)
        got = fn(dl.v[i], user);

    dirlist_clear(&dl);
    return got;
}

struct name_search {
    const char* const* names;
    const char*        self_path;
};

static char* search_names_in_dir(const char* dir, void* user) {
    struct name_search* s = user;
    for (size_t i = 0; s->names[i]; i++) {
        char* got = try_candidate(dir, s->names[i], s->self_path);
        if (got)
            return got;
    }
    return NULL;
}

/* One line naming every directory the search will visit. Cheap, and the
 * difference between "the shim loaded the wrong driver" being a five-minute
 * diagnosis and a five-day one. */
static void log_search_dirs(void) {
    if (!hypxrva_log_enabled())
        return;

    struct dirlist dl = {{0}, 0};
    build_search_dirs(&dl);

    char   line[3072];
    size_t at = 0;
    for (size_t i = 0; i < dl.n && at + 1 < sizeof(line); i++) {
        int n = snprintf(line + at, sizeof(line) - at, "%s%s", i ? ":" : "", dl.v[i]);
        if (n < 0 || (size_t)n >= sizeof(line) - at)
            break;
        at += (size_t)n;
    }
    line[at] = '\0';
    hypxrva_logf("driver search path: %s", line);
    dirlist_clear(&dl);
}

char* hypxrva_resolve_real_driver(int drm_fd, const char* self_path) {
    log_search_dirs();

    /* 1. Explicit override. */
    const char* forced = getenv("HYPXRVA_REAL_DRIVER");
    if (forced && forced[0]) {
        if (strchr(forced, '/')) {
            if (access(forced, R_OK) != 0) {
                hypxrva_warnf("HYPXRVA_REAL_DRIVER=%s is not readable", forced);
                return NULL;
            }
            if (same_file(forced, self_path)) {
                hypxrva_warnf("HYPXRVA_REAL_DRIVER=%s points at the shim itself; refusing", forced);
                return NULL;
            }
            return strdup(forced);
        }
        const char* const  names[] = {forced, NULL};
        struct name_search s       = {names, self_path};
        char*              got     = for_each_dir(search_names_in_dir, &s);
        if (got)
            return got;
        hypxrva_warnf("HYPXRVA_REAL_DRIVER=%s: no %s_drv_video.so in any search dir", forced, forced);
        return NULL;
    }

    /* 2. What the kernel says is driving this fd. */
    char kdrv[64];
    if (hypxrva_kernel_driver_name(drm_fd, kdrv, sizeof(kdrv))) {
        const char* const* names = candidates_for_kernel_driver(kdrv);
        hypxrva_logf("drm fd %d is driven by '%s'%s", drm_fd, kdrv, names ? "" : " (no known VA driver mapping)");
        if (names) {
            struct name_search s   = {names, self_path};
            char*              got = for_each_dir(search_names_in_dir, &s);
            if (got)
                return got;
        }
    }

    /* 3. Anything that exists. Better a wrong guess that fails cleanly in
     *    vaInitialize than no driver at all. */
    struct name_search s = {g_all_candidates, self_path};
    return for_each_dir(search_names_in_dir, &s);
}
