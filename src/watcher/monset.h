/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * monset.h — the set of currently *plugged* XR monitors.
 *
 * This is the whole state machine of the watcher, kept pure (no I/O, no
 * globals) so the socket2 parsing can be unit tested against synthetic event
 * streams.
 *
 * Why the set and not the edges: HypXRland plugs an XR monitor when the headset
 * is donned and the session is visible, and unplugs it on doff. Those are
 * ordinary hotplug events, so a doff of a two-monitor XR desktop emits two
 * `monitorremoved`s and only the *last* one means "the session is no longer on
 * your face". Tracking membership makes that fall out for free, and makes every
 * event idempotent — which matters because `monitoradded` and `monitoraddedv2`
 * both fire for the same monitor.
 */
#ifndef HYPXRVA_MONSET_H
#define HYPXRVA_MONSET_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hva_monset hva_monset;

hva_monset* hva_monset_new(void);
void        hva_monset_free(hva_monset* s);

size_t hva_monset_count(const hva_monset* s);
bool   hva_monset_contains(const hva_monset* s, const char* name);
bool   hva_monset_clear(hva_monset* s); /* true if it had anything */

/* Name of the i-th member, in insertion order, or NULL. */
const char* hva_monset_at(const hva_monset* s, size_t i);

/* Comma-joined member list, for logs. Writes into `buf` and returns it. */
const char* hva_monset_join(const hva_monset* s, char* buf, size_t buf_size);

/* An XR monitor is one HypXRland created: the "XR-" name prefix. Notably NOT
 * Hyprland's "FALLBACK" headless output, which appears and disappears around
 * the same transitions and must never be mistaken for one. */
bool hva_is_xr_monitor(const char* name);

bool hva_monset_add(hva_monset* s, const char* name);    /* true if changed */
bool hva_monset_remove(hva_monset* s, const char* name); /* true if changed */

/* Applies one socket2 line, e.g.
 *
 *     monitoradded>>XR-main
 *     monitoraddedv2>>3,XR-main,Headset quad
 *     monitorremoved>>XR-main
 *     monitorremovedv2>>3,XR-main,Headset quad
 *
 * Trailing newlines are tolerated; unknown events and non-XR monitors are
 * ignored. Returns true if the set changed. */
bool hva_monset_apply_event(hva_monset* s, const char* line);

/* Replaces the set from the plain-text reply to the `monitors` IPC request,
 * whose per-monitor blocks start with "Monitor <name> (ID <n>):". That request
 * lists *enabled* monitors only, which is exactly the plugged set. Returns true
 * if the set changed. */
bool hva_monset_sync_from_monitors_reply(hva_monset* s, const char* reply);

#ifdef __cplusplus
}
#endif

#endif /* HYPXRVA_MONSET_H */
