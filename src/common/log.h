/* SPDX-License-Identifier: BSD-3-Clause */
/* log.h — one-line stderr logging shared by the shim and the watcher. */
#ifndef HYPXRVA_LOG_H
#define HYPXRVA_LOG_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Enable logging if $HYPXRVA_LOG is "1"/"true"/"yes", disable it if it is
 * "0"/"false"/"no", and fall back to `default_on` when it is unset. `tag` is
 * prefixed to every line and must have static storage duration.
 *
 * The shim calls this with default_on = false (it lives inside other people's
 * processes); the watcher calls it with default_on = true (its stderr is the
 * journal). */
void hypxrva_log_init(const char* tag, bool default_on);

bool hypxrva_log_enabled(void);

/* Writes "<tag>: <formatted>\n" to stderr in a single write when enabled. */
void hypxrva_logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

/* Always writes, regardless of the enable flag. For fatal/one-shot diagnostics. */
void hypxrva_warnf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

#ifdef __cplusplus
}
#endif

#endif /* HYPXRVA_LOG_H */
