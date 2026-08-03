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

static const char* const g_default_dirs[] = {
    HYPXRVA_LIBVA_DRIVERDIR, "/usr/lib/dri", "/usr/lib64/dri", "/usr/lib/x86_64-linux-gnu/dri", "/usr/local/lib/dri", "/usr/lib/aarch64-linux-gnu/dri", NULL,
};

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
    const char* env = getenv("HYPXRVA_REAL_DRIVERS_PATH");
    if (env && env[0]) {
        char* copy = strdup(env);
        if (copy) {
            char* save = NULL;
            for (char* tok = strtok_r(copy, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
                if (!tok[0])
                    continue;
                char* got = fn(tok, user);
                if (got) {
                    free(copy);
                    return got;
                }
            }
            free(copy);
        }
    }

    for (size_t i = 0; g_default_dirs[i]; i++) {
        /* Skip duplicates of an earlier entry (HYPXRVA_LIBVA_DRIVERDIR is very
         * often /usr/lib/dri as well). */
        int dup = 0;
        for (size_t j = 0; j < i; j++)
            if (!strcmp(g_default_dirs[i], g_default_dirs[j]))
                dup = 1;
        if (dup)
            continue;

        char* got = fn(g_default_dirs[i], user);
        if (got)
            return got;
    }
    return NULL;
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

char* hypxrva_resolve_real_driver(int drm_fd, const char* self_path) {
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
