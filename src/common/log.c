/* SPDX-License-Identifier: BSD-3-Clause */
/* log.c — see log.h. */

#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char* g_tag     = "hypxrva";
static bool        g_enabled = false;

static int truthy(const char* v, int fallback) {
    if (!v || !v[0])
        return fallback;
    if (!strcmp(v, "0") || !strcmp(v, "false") || !strcmp(v, "no"))
        return 0;
    if (!strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "yes"))
        return 1;
    return fallback;
}

void hypxrva_log_init(const char* tag, bool default_on) {
    if (tag && tag[0])
        g_tag = tag;
    g_enabled = truthy(getenv("HYPXRVA_LOG"), default_on ? 1 : 0) != 0;
}

bool hypxrva_log_enabled(void) {
    return g_enabled;
}

static void emit(const char* fmt, va_list ap) {
    /* Generous, because the one line that most needs to survive intact is the
     * shim's driver search path — a couple of dozen directories. */
    char line[4096];
    int  n = snprintf(line, sizeof(line), "%s: ", g_tag);
    if (n < 0 || (size_t)n >= sizeof(line))
        return;
    int m = vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, ap);
    if (m < 0)
        return;
    size_t len = (size_t)n + (size_t)m;
    if (len > sizeof(line) - 2)
        len = sizeof(line) - 2;
    line[len++] = '\n';
    /* One write(2): interleaving with the host process' own stderr stays sane. */
    ssize_t ignored = write(STDERR_FILENO, line, len);
    (void)ignored;
}

void hypxrva_logf(const char* fmt, ...) {
    if (!g_enabled)
        return;
    va_list ap;
    va_start(ap, fmt);
    emit(fmt, ap);
    va_end(ap);
}

void hypxrva_warnf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    emit(fmt, ap);
    va_end(ap);
}
