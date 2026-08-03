/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * vaprobe.c — hypxrva-vaprobe, a vainfo that also pulls the trigger.
 *
 * `vainfo` (libva-utils) enumerates profiles and entrypoints, which is exactly
 * half of what has to be verified here: the other half is that a real
 * vaCreateConfig + vaCreateContext for a *decode* entrypoint is refused while
 * an equivalent *encode* pair still succeeds, with the gate closed, on the same
 * display. This tool does both and returns a scriptable exit code, so the
 * validation matrix in scripts/validate.sh needs nothing installed.
 *
 *   hypxrva-vaprobe                     list profiles/entrypoints (vainfo style)
 *   hypxrva-vaprobe --try decode        create a decode config+context
 *   hypxrva-vaprobe --try encode        create an encode config+context
 *
 * Exit: 0 success, 1 the attempt was refused, 2 setup failure.
 */

#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_str.h>

#define DEFAULT_DEVICE "/dev/dri/renderD128"

static void quiet_message(void* ctx, const char* msg) {
    (void)ctx;
    (void)msg;
}

/* libva announces its driver search on the info channel:
 *
 *   Trying to open /usr/lib64/dri-freeworld/iHD_drv_video.so
 *   Found init function __vaDriverInit_1_23
 *
 * — one "Trying to open" per candidate, and the "Found init function" that
 * follows marks the one that took. Which file libva itself resolves is the
 * baseline the shim's own choice has to match, so it is echoed on stdout as a
 * single stable line and everything else stays quiet. */
static char g_last_open_attempt[PATH_MAX];

static void driver_message(void* ctx, const char* msg) {
    (void)ctx;
    if (!msg)
        return;

    const char* trying = strstr(msg, "Trying to open ");
    if (trying) {
        snprintf(g_last_open_attempt, sizeof(g_last_open_attempt), "%s", trying + strlen("Trying to open "));
        g_last_open_attempt[strcspn(g_last_open_attempt, "\r\n")] = '\0';
        return;
    }
    if (strstr(msg, "Found init function") && g_last_open_attempt[0])
        printf("driver-so: %s\n", g_last_open_attempt);
}

static bool is_encode(VAEntrypoint e) {
    return e == VAEntrypointEncSlice || e == VAEntrypointEncSliceLP || e == VAEntrypointEncPicture;
}

int main(int argc, char** argv) {
    const char* device = getenv("HYPXRVA_PROBE_DEVICE");
    const char* mode   = NULL;

    if (!device || !device[0])
        device = DEFAULT_DEVICE;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--device") && i + 1 < argc)
            device = argv[++i];
        else if (!strcmp(argv[i], "--try") && i + 1 < argc)
            mode = argv[++i];
        else {
            fprintf(stderr,
                    "usage: %s [--device /dev/dri/renderDxxx] [--try decode|encode|decode-direct]\n"
                    "exit: 0 ok, 1 refused, 2 setup failure\n",
                    argv[0]);
            return 2;
        }
    }

    int fd = open(device, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "vaprobe: open(%s) failed\n", device);
        return 2;
    }

    VADisplay dpy = vaGetDisplayDRM(fd);
    if (!dpy) {
        fprintf(stderr, "vaprobe: vaGetDisplayDRM failed\n");
        close(fd);
        return 2;
    }

    /* libva's own chatter would drown the evidence these runs are meant to
     * produce; the VA_STATUS values are what matter. */
    vaSetErrorCallback(dpy, quiet_message, NULL);
    vaSetInfoCallback(dpy, driver_message, NULL);

    int      major = 0, minor = 0;
    VAStatus st = vaInitialize(dpy, &major, &minor);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaprobe: vaInitialize failed: %s (0x%x)\n", vaErrorStr(st), st);
        close(fd);
        return 2;
    }

    printf("device: %s\n", device);
    printf("va api: %d.%d\n", major, minor);
    printf("vendor: %s\n", vaQueryVendorString(dpy));

    const int max_profiles    = vaMaxNumProfiles(dpy);
    const int max_entrypoints = vaMaxNumEntrypoints(dpy);

    VAProfile*    profiles    = calloc((size_t)max_profiles, sizeof(*profiles));
    VAEntrypoint* entrypoints = calloc((size_t)max_entrypoints, sizeof(*entrypoints));
    if (!profiles || !entrypoints) {
        free(profiles);
        free(entrypoints);
        vaTerminate(dpy);
        close(fd);
        return 2;
    }

    int num_profiles = 0;
    st               = vaQueryConfigProfiles(dpy, profiles, &num_profiles);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaprobe: vaQueryConfigProfiles failed: %s\n", vaErrorStr(st));
        free(profiles);
        free(entrypoints);
        vaTerminate(dpy);
        close(fd);
        return 2;
    }

    /* Remembered for --try: the first profile offering the wanted class. */
    VAProfile    want_profile    = VAProfileNone;
    VAEntrypoint want_entrypoint = (VAEntrypoint)0;
    bool         found           = false;
    int          n_decode        = 0;
    int          n_encode        = 0;

    /* "decode-direct" asks for a decode config by name instead of by
     * enumeration, so the vaCreateConfig refusal is exercised on its own — a
     * client that cached its profile list before the headset went on takes
     * exactly this path. */
    if (mode && (!strcmp(mode, "decode-direct") || !strcmp(mode, "decode-late"))) {
        want_profile    = VAProfileH264ConstrainedBaseline;
        want_entrypoint = VAEntrypointVLD;
        found           = true;
    }

    for (int i = 0; i < num_profiles; i++) {
        int num_entrypoints = 0;
        if (vaQueryConfigEntrypoints(dpy, profiles[i], entrypoints, &num_entrypoints) != VA_STATUS_SUCCESS)
            continue;

        for (int j = 0; j < num_entrypoints; j++) {
            if (!mode)
                printf("      %-38s: %s\n", vaProfileStr(profiles[i]), vaEntrypointStr(entrypoints[j]));

            if (entrypoints[j] == VAEntrypointVLD)
                n_decode++;
            else if (is_encode(entrypoints[j]))
                n_encode++;

            if (found)
                continue;
            if (mode && !strcmp(mode, "decode") && entrypoints[j] == VAEntrypointVLD) {
                want_profile    = profiles[i];
                want_entrypoint = entrypoints[j];
                found           = true;
            } else if (mode && !strcmp(mode, "encode") && is_encode(entrypoints[j])) {
                want_profile    = profiles[i];
                want_entrypoint = entrypoints[j];
                found           = true;
            }
        }
    }

    if (!mode) {
        printf("summary: %d decode (VLD) entrypoint(s), %d encode entrypoint(s)\n", n_decode, n_encode);
        free(profiles);
        free(entrypoints);
        vaTerminate(dpy);
        close(fd);
        return 0;
    }

    free(profiles);
    free(entrypoints);

    if (!found) {
        printf("try %s: NO ENTRYPOINT ADVERTISED (nothing to create)\n", mode);
        vaTerminate(dpy);
        close(fd);
        return 1;
    }

    printf("try %s: %s / %s\n", mode, vaProfileStr(want_profile), vaEntrypointStr(want_entrypoint));

    /* YUV420 is the one RT format every decode and encode entrypoint on every
     * driver worth testing accepts. */
    VAConfigAttrib attrib = {.type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_YUV420};

    VAConfigID config = VA_INVALID_ID;
    st                = vaCreateConfig(dpy, want_profile, want_entrypoint, &attrib, 1, &config);
    if (st != VA_STATUS_SUCCESS) {
        printf("vaCreateConfig: REFUSED (%s, 0x%x)\n", vaErrorStr(st), st);
        vaTerminate(dpy);
        close(fd);
        return 1;
    }
    printf("vaCreateConfig: ok\n");

    /* "decode-late" reproduces the client that got its config while the headset
     * was off and only reaches vaCreateContext after it went on: the gate is
     * closed between the two calls. */
    if (!strcmp(mode, "decode-late")) {
        const char* flag = getenv("HYPXRVA_FLAG_PATH");
        if (!flag || !flag[0]) {
            printf("decode-late: HYPXRVA_FLAG_PATH must be set\n");
            vaDestroyConfig(dpy, config);
            vaTerminate(dpy);
            close(fd);
            return 2;
        }
        FILE* f = fopen(flag, "w");
        if (!f) {
            printf("decode-late: cannot create %s\n", flag);
            vaDestroyConfig(dpy, config);
            vaTerminate(dpy);
            close(fd);
            return 2;
        }
        fclose(f);
        printf("decode-late: gate closed after vaCreateConfig\n");
    }

    VASurfaceID surfaces[4];
    st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 640, 480, surfaces, 4, NULL, 0);
    if (st != VA_STATUS_SUCCESS) {
        printf("vaCreateSurfaces: FAILED (%s)\n", vaErrorStr(st));
        vaDestroyConfig(dpy, config);
        vaTerminate(dpy);
        close(fd);
        return 2;
    }

    VAContextID context = VA_INVALID_ID;
    st                  = vaCreateContext(dpy, config, 640, 480, VA_PROGRESSIVE, surfaces, 4, &context);
    if (st != VA_STATUS_SUCCESS) {
        printf("vaCreateContext: REFUSED (%s, 0x%x)\n", vaErrorStr(st), st);
        vaDestroySurfaces(dpy, surfaces, 4);
        vaDestroyConfig(dpy, config);
        vaTerminate(dpy);
        close(fd);
        return 1;
    }
    printf("vaCreateContext: ok\n");

    vaDestroyContext(dpy, context);
    vaDestroySurfaces(dpy, surfaces, 4);
    vaDestroyConfig(dpy, config);
    vaTerminate(dpy);
    close(fd);
    return 0;
}
