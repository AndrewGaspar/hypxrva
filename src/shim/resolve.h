/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * resolve.h — finding the REAL libva driver the shim must forward to.
 *
 * The shim is selected with LIBVA_DRIVER_NAME=hypxr, which by construction
 * destroys libva's own driver auto-detection for the process. Everything libva
 * would have figured out we therefore have to figure out again, from the DRM fd
 * libva handed us.
 */
#ifndef HYPXRVA_RESOLVE_H
#define HYPXRVA_RESOLVE_H

#include <stddef.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Kernel driver name for an open DRM fd ("amdgpu", "i915", "nvidia", ...),
 * read from /sys/dev/char/<major>:<minor>/device/uevent. No libdrm dependency:
 * the shim is loaded into other people's processes, so it links nothing it does
 * not strictly need.
 *
 * Writes into `out` and returns it, or NULL on failure. */
char* hypxrva_kernel_driver_name(int drm_fd, char* out, size_t out_size);

/* Absolute path of the real VA driver .so to dlopen, or NULL if none was found.
 *
 * Resolution order:
 *   1. $HYPXRVA_REAL_DRIVER — either an absolute path to a .so, or a bare
 *      driver name such as "radeonsi".
 *   2. The kernel driver name for `drm_fd`, mapped to its VA driver
 *      candidates (amdgpu -> radeonsi, i915 -> iHD/i965, ...).
 *   3. Every known candidate, in order, in every search directory.
 *
 * Search directories: see hypxrva_driver_search_dirs(). `self_path` (may be
 * NULL) is the shim's own .so path; any candidate that resolves to it is
 * skipped, so the shim can never load itself.
 *
 * Returns a malloc(3)'d string the caller frees. */
char* hypxrva_resolve_real_driver(int drm_fd, const char* self_path);

/* The ordered, de-duplicated list of directories the resolver searches:
 * $HYPXRVA_REAL_DRIVERS_PATH, then $LIBVA_DRIVERS_PATH, then the libva
 * driverdir this was built against, then the usual locations.
 *
 * Every one of those is a libva driver *path* — a colon-separated list of
 * directories — and is split as one. Every plain directory in the result is then
 * preceded by its `-nonfree` and `-freeworld` siblings, in that order.
 *
 * Distributions that strip patent-encumbered codecs ship the stripped driver in
 * `dri/` and let third-party repositories drop the complete build of the same
 * driver into `dri-nonfree/` and `dri-freeworld/`. Fedora builds libva with
 * driverdir="<libdir>/dri-nonfree:<libdir>/dri-freeworld:<libdir>/dri" and then
 * rewrites libva.pc to report the plain directory alone — so pkg-config answers
 * this question with precisely the directory that must not win, and the sibling
 * expansion is what puts it back.
 *
 * Writes a malloc(3)'d vector of malloc(3)'d strings into `*out` and returns its
 * length; free with hypxrva_free_search_dirs(). Exposed for the tests. */
size_t hypxrva_driver_search_dirs(char*** out);
void   hypxrva_free_search_dirs(char** dirs, size_t n);

#ifdef __cplusplus
}
#endif

#endif /* HYPXRVA_RESOLVE_H */
