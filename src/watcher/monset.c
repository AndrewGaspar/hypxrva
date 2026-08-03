/* SPDX-License-Identifier: BSD-3-Clause */
/* monset.c — see monset.h. */

#include "monset.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XR_PREFIX "XR-"

struct hva_monset {
    char** names;
    size_t count;
    size_t cap;
};

hva_monset* hva_monset_new(void) {
    return calloc(1, sizeof(hva_monset));
}

void hva_monset_free(hva_monset* s) {
    if (!s)
        return;
    for (size_t i = 0; i < s->count; i++)
        free(s->names[i]);
    free(s->names);
    free(s);
}

size_t hva_monset_count(const hva_monset* s) {
    return s ? s->count : 0;
}

const char* hva_monset_at(const hva_monset* s, size_t i) {
    if (!s || i >= s->count)
        return NULL;
    return s->names[i];
}

bool hva_monset_contains(const hva_monset* s, const char* name) {
    if (!s || !name)
        return false;
    for (size_t i = 0; i < s->count; i++)
        if (!strcmp(s->names[i], name))
            return true;
    return false;
}

bool hva_monset_clear(hva_monset* s) {
    if (!s || s->count == 0)
        return false;
    for (size_t i = 0; i < s->count; i++)
        free(s->names[i]);
    s->count = 0;
    return true;
}

const char* hva_monset_join(const hva_monset* s, char* buf, size_t buf_size) {
    if (!buf || buf_size == 0)
        return "";
    buf[0]  = '\0';
    size_t n = 0;
    for (size_t i = 0; s && i < s->count; i++) {
        int w = snprintf(buf + n, buf_size - n, "%s%s", n ? "," : "", s->names[i]);
        if (w < 0 || (size_t)w >= buf_size - n)
            break;
        n += (size_t)w;
    }
    return buf;
}

bool hva_is_xr_monitor(const char* name) {
    if (!name || !name[0])
        return false;
    if (!strcmp(name, "FALLBACK"))
        return false;
    return strncmp(name, XR_PREFIX, sizeof(XR_PREFIX) - 1) == 0;
}

bool hva_monset_add(hva_monset* s, const char* name) {
    if (!s || !name || !name[0] || hva_monset_contains(s, name))
        return false;

    if (s->count == s->cap) {
        size_t cap  = s->cap ? s->cap * 2 : 4;
        char** grown = realloc(s->names, cap * sizeof(*s->names));
        if (!grown)
            return false;
        s->names = grown;
        s->cap   = cap;
    }

    char* copy = strdup(name);
    if (!copy)
        return false;
    s->names[s->count++] = copy;
    return true;
}

bool hva_monset_remove(hva_monset* s, const char* name) {
    if (!s || !name)
        return false;
    for (size_t i = 0; i < s->count; i++) {
        if (strcmp(s->names[i], name))
            continue;
        free(s->names[i]);
        memmove(&s->names[i], &s->names[i + 1], (s->count - i - 1) * sizeof(*s->names));
        s->count--;
        return true;
    }
    return false;
}

/* Copies `src` up to `len` bytes into `out`, NUL-terminating. */
static void copy_bounded(char* out, size_t out_size, const char* src, size_t len) {
    if (len >= out_size)
        len = out_size - 1;
    memcpy(out, src, len);
    out[len] = '\0';
}

/* v2 payloads are "<id>,<name>,<description>"; the description may itself
 * contain commas, so the name is the second field only up to the *next* comma,
 * and a missing third field is fine. */
static bool name_from_v2(const char* data, char* out, size_t out_size) {
    const char* first = strchr(data, ',');
    if (!first)
        return false;
    const char* name = first + 1;
    const char* end  = strchr(name, ',');
    size_t      len  = end ? (size_t)(end - name) : strlen(name);
    if (len == 0)
        return false;
    copy_bounded(out, out_size, name, len);
    return true;
}

bool hva_monset_apply_event(hva_monset* s, const char* line) {
    if (!s || !line)
        return false;

    const char* sep = strstr(line, ">>");
    if (!sep)
        return false;

    const size_t evlen = (size_t)(sep - line);
    char         event[64];
    if (evlen >= sizeof(event))
        return false;
    copy_bounded(event, sizeof(event), line, evlen);

    char        data[512];
    const char* raw = sep + 2;
    size_t      len = strcspn(raw, "\r\n");
    copy_bounded(data, sizeof(data), raw, len);

    char name[256];
    int  add;

    if (!strcmp(event, "monitoradded")) {
        add = 1;
        copy_bounded(name, sizeof(name), data, strlen(data));
    } else if (!strcmp(event, "monitorremoved")) {
        add = 0;
        copy_bounded(name, sizeof(name), data, strlen(data));
    } else if (!strcmp(event, "monitoraddedv2")) {
        add = 1;
        if (!name_from_v2(data, name, sizeof(name)))
            return false;
    } else if (!strcmp(event, "monitorremovedv2")) {
        add = 0;
        if (!name_from_v2(data, name, sizeof(name)))
            return false;
    } else
        return false;

    if (!hva_is_xr_monitor(name))
        return false;

    return add ? hva_monset_add(s, name) : hva_monset_remove(s, name);
}

bool hva_monset_sync_from_monitors_reply(hva_monset* s, const char* reply) {
    if (!s)
        return false;

    hva_monset* fresh = hva_monset_new();
    if (!fresh)
        return false;

    for (const char* p = reply; p && *p;) {
        const char* eol  = strchr(p, '\n');
        size_t      llen = eol ? (size_t)(eol - p) : strlen(p);

        if (llen > 8 && !strncmp(p, "Monitor ", 8)) {
            const char* name = p + 8;
            /* "Monitor XR-main (ID 3):" — the name runs to " (ID ". */
            const char* idmark = strstr(name, " (ID ");
            if (idmark && (size_t)(idmark - p) < llen) {
                char buf[256];
                copy_bounded(buf, sizeof(buf), name, (size_t)(idmark - name));
                if (hva_is_xr_monitor(buf))
                    hva_monset_add(fresh, buf);
            }
        }

        if (!eol)
            break;
        p = eol + 1;
    }

    /* Diff before swapping, so callers only act on real transitions. */
    bool changed = fresh->count != s->count;
    if (!changed)
        for (size_t i = 0; i < fresh->count; i++)
            if (!hva_monset_contains(s, fresh->names[i])) {
                changed = true;
                break;
            }

    for (size_t i = 0; i < s->count; i++)
        free(s->names[i]);
    free(s->names);

    s->names = fresh->names;
    s->count = fresh->count;
    s->cap   = fresh->cap;
    free(fresh);

    return changed;
}
