/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * driver.c — hypxr_drv_video.so, the hypxrva libva interposer.
 *
 * WHAT IT IS
 * ----------
 * A VA driver that is not a driver: it dlopens the real one (radeonsi, iHD, …),
 * lets it initialize the VADriverContext exactly as it normally would, and then
 * replaces four entries of the vtable the real driver just filled in. Everything
 * else — every other entrypoint, the VPP/Wayland/GLX/protected sub-vtables,
 * pDriverData, the version fields, the vendor string — is the real driver's,
 * untouched, with zero forwarding cost.
 *
 * WHY THE VTABLE AND NOT A FORWARDING TABLE
 * -----------------------------------------
 * struct VADriverVTable is allocated by libva and filled in by the driver's
 * __vaDriverInit_<major>_<minor>. Because libva owns the allocation and calls
 * through ctx->vtable->fn for every operation, a shim only has to patch the
 * pointers it cares about after the real init returns. That keeps us
 * ABI-complete by construction: a libva that grows a 63rd vtable slot, or a
 * driver that implements one we have never heard of, needs no change here.
 *
 * WHAT IT GATES
 * -------------
 * When $XDG_RUNTIME_DIR/hypxr/va-decode-block exists (see ../common/gate.h):
 *
 *   vaQueryConfigEntrypoints  VAEntrypointVLD is filtered out of the results.
 *   vaCreateConfig            VAEntrypointVLD is refused with
 *                             VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT.
 *   vaCreateContext           a context on a VLD config is refused likewise
 *                             (covers configs created before the flag appeared).
 *
 * VAEntrypointEncSlice, EncSliceLP, EncPicture, EncPictureLP, VideoProc, FEI,
 * Stats and ProtectedContent are never touched, in any code path, at any time.
 * WiVRn's encoder is structurally unaffected even if it loads this shim.
 *
 * Every internal failure fails OPEN (forwards to the real driver). Blocking
 * decode is a performance optimization; breaking video is not an acceptable
 * failure mode for it.
 */

#define _GNU_SOURCE

#include "../common/gate.h"
#include "../common/log.h"
#include "resolve.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_drmcommon.h>
#include <va/va_version.h>

/* ------------------------------------------------------------------ types */

typedef VAStatus (*va_init_fn)(VADriverContextP ctx);

typedef VAStatus (*fn_QueryConfigEntrypoints)(VADriverContextP, VAProfile, VAEntrypoint*, int*);
typedef VAStatus (*fn_QueryConfigAttributes)(VADriverContextP, VAConfigID, VAProfile*, VAEntrypoint*, VAConfigAttrib*, int*);
typedef VAStatus (*fn_CreateConfig)(VADriverContextP, VAProfile, VAEntrypoint, VAConfigAttrib*, int, VAConfigID*);
typedef VAStatus (*fn_CreateContext)(VADriverContextP, VAConfigID, int, int, int, VASurfaceID*, int, VAContextID*);
typedef VAStatus (*fn_Terminate)(VADriverContextP);

struct display {
    VADriverContextP          ctx;
    void*                     real_handle;
    fn_QueryConfigEntrypoints real_query_entrypoints;
    fn_QueryConfigAttributes  real_query_attributes;
    fn_CreateConfig           real_create_config;
    fn_CreateContext          real_create_context;
    fn_Terminate              real_terminate;
    int                       max_attributes;
    struct display*           next;
};

static struct display* g_displays = NULL;
static pthread_mutex_t g_lock     = PTHREAD_MUTEX_INITIALIZER;

/* Copies the record for `ctx` into `out`. Records are inserted by the init
 * function and removed by vaTerminate, both of which the caller (libva, on
 * behalf of the app) serializes against ordinary use of the same display. */
static int snapshot(VADriverContextP ctx, struct display* out) {
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (struct display* d = g_displays; d; d = d->next) {
        if (d->ctx == ctx) {
            *out  = *d;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

/* -------------------------------------------------------------- the gate */

/* The only entrypoint hypxrva ever blocks.
 *
 * VAEntrypointIDCT/MoComp/Deblocking are also decode-side, but they are dead
 * partial-acceleration entrypoints that no modern driver exposes, and the whole
 * value of this project rests on never mis-blocking something. One entrypoint,
 * exactly named. */
static inline int is_blockable_decode(VAEntrypoint ep) {
    return ep == VAEntrypointVLD;
}

static const char* entrypoint_name(VAEntrypoint ep) {
    switch (ep) {
        case VAEntrypointVLD: return "VLD";
        case VAEntrypointIZZ: return "IZZ";
        case VAEntrypointIDCT: return "IDCT";
        case VAEntrypointMoComp: return "MoComp";
        case VAEntrypointDeblocking: return "Deblocking";
        case VAEntrypointEncSlice: return "EncSlice";
        case VAEntrypointEncPicture: return "EncPicture";
        case VAEntrypointEncSliceLP: return "EncSliceLP";
        case VAEntrypointVideoProc: return "VideoProc";
        case VAEntrypointFEI: return "FEI";
        case VAEntrypointStats: return "Stats";
        case VAEntrypointProtectedTEEComm: return "ProtectedTEEComm";
        case VAEntrypointProtectedContent: return "ProtectedContent";
        default: return "?";
    }
}

/* ----------------------------------------------------------- the wrappers */

static VAStatus shim_QueryConfigEntrypoints(VADriverContextP ctx, VAProfile profile, VAEntrypoint* entrypoint_list, int* num_entrypoints) {
    struct display d;
    if (!snapshot(ctx, &d) || !d.real_query_entrypoints)
        return VA_STATUS_ERROR_INVALID_CONTEXT;

    VAStatus st = d.real_query_entrypoints(ctx, profile, entrypoint_list, num_entrypoints);
    if (st != VA_STATUS_SUCCESS || !entrypoint_list || !num_entrypoints || *num_entrypoints <= 0)
        return st;

    if (!hypxrva_decode_blocked())
        return st;

    const int in = *num_entrypoints;
    int       out = 0;
    for (int i = 0; i < in; i++) {
        if (is_blockable_decode(entrypoint_list[i]))
            continue;
        entrypoint_list[out++] = entrypoint_list[i];
    }
    if (out != in)
        hypxrva_logf("hidden VLD from profile %d entrypoints (%d -> %d) [flag present]", (int)profile, in, out);
    *num_entrypoints = out;
    return VA_STATUS_SUCCESS;
}

static VAStatus shim_CreateConfig(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib* attrib_list, int num_attribs, VAConfigID* config_id) {
    struct display d;
    if (!snapshot(ctx, &d) || !d.real_create_config)
        return VA_STATUS_ERROR_INVALID_CONTEXT;

    if (is_blockable_decode(entrypoint) && hypxrva_decode_blocked()) {
        hypxrva_logf("BLOCK vaCreateConfig(profile=%d, entrypoint=VLD) -> UNSUPPORTED_ENTRYPOINT [flag present]", (int)profile);
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }

    VAStatus st = d.real_create_config(ctx, profile, entrypoint, attrib_list, num_attribs, config_id);
    if (hypxrva_log_enabled())
        hypxrva_logf("allow vaCreateConfig(profile=%d, entrypoint=%s) -> %d", (int)profile, entrypoint_name(entrypoint), (int)st);
    return st;
}

/* Entrypoint of an existing config, via the real driver. Returns -1 when it
 * cannot be determined — callers must then fail open. */
static int config_entrypoint(VADriverContextP ctx, const struct display* d, VAConfigID config_id) {
    if (!d->real_query_attributes)
        return -1;

    int n = d->max_attributes;
    if (n <= 0 || n > 256)
        n = 32;

    VAConfigAttrib* attribs = calloc((size_t)n, sizeof(*attribs));
    if (!attribs)
        return -1;

    VAProfile    profile    = VAProfileNone;
    VAEntrypoint entrypoint = (VAEntrypoint)0;
    int          num        = n;

    VAStatus st = d->real_query_attributes(ctx, config_id, &profile, &entrypoint, attribs, &num);
    free(attribs);

    if (st != VA_STATUS_SUCCESS)
        return -1;
    return (int)entrypoint;
}

static VAStatus shim_CreateContext(VADriverContextP ctx, VAConfigID config_id, int picture_width, int picture_height, int flag, VASurfaceID* render_targets, int num_render_targets,
                                   VAContextID* context) {
    struct display d;
    if (!snapshot(ctx, &d) || !d.real_create_context)
        return VA_STATUS_ERROR_INVALID_CONTEXT;

    /* Only pay for the lookup when the gate is closed. */
    if (hypxrva_decode_blocked()) {
        const int ep = config_entrypoint(ctx, &d, config_id);
        if (ep >= 0 && is_blockable_decode((VAEntrypoint)ep)) {
            hypxrva_logf("BLOCK vaCreateContext(config=%u, entrypoint=VLD, %dx%d) -> UNSUPPORTED_ENTRYPOINT [flag present]", (unsigned)config_id, picture_width, picture_height);
            return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
        }
        if (ep < 0)
            hypxrva_logf("vaCreateContext(config=%u): entrypoint unknown, failing open", (unsigned)config_id);
    }

    return d.real_create_context(ctx, config_id, picture_width, picture_height, flag, render_targets, num_render_targets, context);
}

static VAStatus shim_Terminate(VADriverContextP ctx) {
    struct display* self = NULL;

    pthread_mutex_lock(&g_lock);
    for (struct display** pp = &g_displays; *pp; pp = &(*pp)->next) {
        if ((*pp)->ctx == ctx) {
            self = *pp;
            *pp  = self->next;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (!self)
        return VA_STATUS_ERROR_INVALID_CONTEXT;

    VAStatus st = self->real_terminate ? self->real_terminate(ctx) : VA_STATUS_SUCCESS;

    /* dlopen(3) refcounts, so this is symmetric with our dlopen in init and the
     * real driver stays mapped while any other display still uses it. */
    if (self->real_handle)
        dlclose(self->real_handle);
    free(self);

    hypxrva_logf("terminated display %p", (void*)ctx);
    return st;
}

/* ----------------------------------------------------------------- init */

#define MAX_PROBE_MINOR 64

/* Mirrors libva's own search: try the requested minor and walk down, since a
 * driver built against an older libva exports an older init symbol. If that
 * fails, walk up — a driver built against a *newer* libva than the app's is
 * unusual but recoverable, and this only runs once per display. */
static va_init_fn find_real_init(void* handle, int requested_minor, char* chosen, size_t chosen_size) {
    char sym[64];
    for (int m = requested_minor; m >= 0; m--) {
        snprintf(sym, sizeof(sym), "__vaDriverInit_%d_%d", VA_MAJOR_VERSION, m);
        va_init_fn fn = (va_init_fn)dlsym(handle, sym);
        if (fn) {
            snprintf(chosen, chosen_size, "%s", sym);
            return fn;
        }
    }
    for (int m = requested_minor + 1; m <= MAX_PROBE_MINOR; m++) {
        snprintf(sym, sizeof(sym), "__vaDriverInit_%d_%d", VA_MAJOR_VERSION, m);
        va_init_fn fn = (va_init_fn)dlsym(handle, sym);
        if (fn) {
            snprintf(chosen, chosen_size, "%s", sym);
            return fn;
        }
    }
    return NULL;
}

/* Our own .so path, for the recursion guard. */
static const char* self_path(void) {
    static char     path[4096];
    static int      done = 0;
    static pthread_mutex_t once = PTHREAD_MUTEX_INITIALIZER;

    pthread_mutex_lock(&once);
    if (!done) {
        Dl_info info;
        if (dladdr((void*)(uintptr_t)&find_real_init, &info) && info.dli_fname)
            snprintf(path, sizeof(path), "%s", info.dli_fname);
        done = 1;
    }
    pthread_mutex_unlock(&once);

    return path[0] ? path : NULL;
}

static int drm_fd_of(VADriverContextP ctx) {
    if (!ctx->drm_state)
        return -1;
    return ((struct drm_state*)ctx->drm_state)->fd;
}

static VAStatus hypxrva_init(VADriverContextP ctx, int requested_minor) {
    hypxrva_log_init("hypxrva", false);

    const char* self = self_path();
    char*       real = hypxrva_resolve_real_driver(drm_fd_of(ctx), self);
    if (!real) {
        hypxrva_warnf("could not locate a real VA driver to forward to; "
                      "set HYPXRVA_REAL_DRIVER=<name|path>");
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    /* Logged before the dlopen, on its own line, in a fixed format: which .so we
     * picked is the single most important fact about a shimmed session, it has
     * to survive an init that then fails, and scripts/validate.sh asserts on it
     * that we picked the same file libva itself would have opened. */
    hypxrva_logf("real driver: %s", real);

    void* handle = dlopen(real, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        hypxrva_warnf("dlopen(%s) failed: %s", real, dlerror());
        free(real);
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    char       sym[64] = "";
    va_init_fn init    = find_real_init(handle, requested_minor, sym, sizeof(sym));
    if (!init) {
        hypxrva_warnf("%s exports no __vaDriverInit_%d_* symbol", real, VA_MAJOR_VERSION);
        dlclose(handle);
        free(real);
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    /* Let the real driver build the context exactly as it always does. */
    VAStatus st = init(ctx);
    if (st != VA_STATUS_SUCCESS) {
        hypxrva_warnf("%s %s failed: %d", real, sym, (int)st);
        dlclose(handle);
        free(real);
        return st;
    }

    /* Kill switch: forward with no interception at all. Useful as a belt to the
     * wivrn.service.d bypass's braces, and as an instant escape hatch if the
     * shim is ever suspected of anything. */
    const char* disable = getenv("HYPXRVA_DISABLE");
    if (disable && (!strcmp(disable, "1") || !strcmp(disable, "true") || !strcmp(disable, "yes"))) {
        hypxrva_warnf("HYPXRVA_DISABLE set — pure passthrough to %s (no gating)", real);
        free(real);
        /* Deliberately leak `handle`: with no vaTerminate hook there is nobody
         * to dlclose it, and libva will dlclose the shim itself anyway. */
        return VA_STATUS_SUCCESS;
    }

    if (!ctx->vtable) {
        hypxrva_warnf("%s left ctx->vtable NULL; passthrough", real);
        free(real);
        return VA_STATUS_SUCCESS;
    }

    struct display* d = calloc(1, sizeof(*d));
    if (!d) {
        free(real);
        return VA_STATUS_SUCCESS; /* fail open: the real driver is already live */
    }

    d->ctx                    = ctx;
    d->real_handle            = handle;
    d->real_query_entrypoints = ctx->vtable->vaQueryConfigEntrypoints;
    d->real_query_attributes  = ctx->vtable->vaQueryConfigAttributes;
    d->real_create_config     = ctx->vtable->vaCreateConfig;
    d->real_create_context    = ctx->vtable->vaCreateContext;
    d->real_terminate         = ctx->vtable->vaTerminate;
    d->max_attributes         = ctx->max_attributes;

    pthread_mutex_lock(&g_lock);
    d->next    = g_displays;
    g_displays = d;
    pthread_mutex_unlock(&g_lock);

    /* Patch only what we gate. Every other slot stays the real driver's. */
    if (d->real_query_entrypoints)
        ctx->vtable->vaQueryConfigEntrypoints = shim_QueryConfigEntrypoints;
    if (d->real_create_config)
        ctx->vtable->vaCreateConfig = shim_CreateConfig;
    if (d->real_create_context)
        ctx->vtable->vaCreateContext = shim_CreateContext;
    ctx->vtable->vaTerminate = shim_Terminate;

    hypxrva_logf("display %p -> %s (%s), vendor '%s', gate '%s' (%s)", (void*)ctx, real, sym, ctx->str_vendor ? ctx->str_vendor : "?", hypxrva_flag_path(),
                 hypxrva_decode_blocked() ? "decode BLOCKED" : "decode allowed");

    free(real);
    return VA_STATUS_SUCCESS;
}

/* ------------------------------------------------- exported init symbols */

/*
 * libva picks the driver init symbol like this (va.c):
 *
 *     for (i = 0; i <= VA_MINOR_VERSION; i++)
 *         dlsym(handle, "__vaDriverInit_<major>_<VA_MINOR_VERSION - i>")
 *
 * — it starts at *its own* minor version and walks down. A shim that exported
 * only the minor it was built against would therefore be invisible to any libva
 * older than its build host. Exporting the whole ladder makes the shim work
 * against every libva 1.x, and each rung remembers which minor was asked for so
 * we can start the real driver's symbol search at the same place libva would
 * have.
 */
#define HYPXRVA_EXPORT __attribute__((visibility("default")))

#define DEFINE_INIT(minor)                                                                                                                                                         \
    HYPXRVA_EXPORT VAStatus __vaDriverInit_1_##minor(VADriverContextP ctx);                                                                                                        \
    HYPXRVA_EXPORT VAStatus __vaDriverInit_1_##minor(VADriverContextP ctx) {                                                                                                       \
        return hypxrva_init(ctx, minor);                                                                                                                                           \
    }

DEFINE_INIT(0)
DEFINE_INIT(1)
DEFINE_INIT(2)
DEFINE_INIT(3)
DEFINE_INIT(4)
DEFINE_INIT(5)
DEFINE_INIT(6)
DEFINE_INIT(7)
DEFINE_INIT(8)
DEFINE_INIT(9)
DEFINE_INIT(10)
DEFINE_INIT(11)
DEFINE_INIT(12)
DEFINE_INIT(13)
DEFINE_INIT(14)
DEFINE_INIT(15)
DEFINE_INIT(16)
DEFINE_INIT(17)
DEFINE_INIT(18)
DEFINE_INIT(19)
DEFINE_INIT(20)
DEFINE_INIT(21)
DEFINE_INIT(22)
DEFINE_INIT(23)
DEFINE_INIT(24)
DEFINE_INIT(25)
DEFINE_INIT(26)
