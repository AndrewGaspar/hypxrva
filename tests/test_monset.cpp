/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * test_monset.cpp — the watcher's state machine, driven by synthetic socket2
 * streams. Every line below is verbatim in the shape Hyprland emits it.
 */

#include "doctest.h"

extern "C" {
#include "../src/watcher/monset.h"
}

#include <memory>
#include <string>

namespace {
struct Set {
    hva_monset* s;
    Set() : s(hva_monset_new()) {}
    ~Set() { hva_monset_free(s); }
    operator hva_monset*() const { return s; }
    size_t      count() const { return hva_monset_count(s); }
    bool        has(const char* n) const { return hva_monset_contains(s, n); }
    bool        feed(const std::string& line) { return hva_monset_apply_event(s, line.c_str()); }
    std::string join() const {
        char buf[512];
        return hva_monset_join(s, buf, sizeof(buf));
    }
};
} // namespace

TEST_CASE("xr monitor predicate") {
    CHECK(hva_is_xr_monitor("XR-main"));
    CHECK(hva_is_xr_monitor("XR-1"));
    CHECK(hva_is_xr_monitor("XR-"));

    /* Hyprland's headless stand-in appears around the very same don/doff
     * transitions. Mistaking it for an XR monitor would pin the gate closed for
     * the entire desktop session. */
    CHECK_FALSE(hva_is_xr_monitor("FALLBACK"));

    CHECK_FALSE(hva_is_xr_monitor("eDP-1"));
    CHECK_FALSE(hva_is_xr_monitor("DP-3"));
    CHECK_FALSE(hva_is_xr_monitor("HEADLESS-2"));
    CHECK_FALSE(hva_is_xr_monitor("xr-main")); /* case sensitive on purpose */
    CHECK_FALSE(hva_is_xr_monitor(""));
    CHECK_FALSE(hva_is_xr_monitor(nullptr));
}

TEST_CASE("v1 and v2 events for the same monitor are idempotent") {
    Set s;

    /* Hyprland emits both spellings for every plug. The set must not
     * double-count, or the doff would leave a phantom member behind. */
    CHECK(s.feed("monitoradded>>XR-main"));
    CHECK_FALSE(s.feed("monitoraddedv2>>3,XR-main,HypXRland quad"));
    CHECK(s.count() == 1);

    CHECK(s.feed("monitorremoved>>XR-main"));
    CHECK_FALSE(s.feed("monitorremovedv2>>3,XR-main,HypXRland quad"));
    CHECK(s.count() == 0);
}

TEST_CASE("v2 payloads with commas in the description") {
    Set s;
    CHECK(s.feed("monitoraddedv2>>7,XR-2,Some, comma-laden, description"));
    CHECK(s.has("XR-2"));
    CHECK(s.count() == 1);

    CHECK(s.feed("monitorremovedv2>>7,XR-2,Some, comma-laden, description"));
    CHECK(s.count() == 0);
}

TEST_CASE("v2 payload without a description") {
    Set s;
    CHECK(s.feed("monitoraddedv2>>7,XR-3"));
    CHECK(s.has("XR-3"));
}

TEST_CASE("trailing newlines and carriage returns are tolerated") {
    Set s;
    CHECK(s.feed("monitoradded>>XR-main\n"));
    CHECK(s.has("XR-main"));
    CHECK(s.feed("monitorremovedv2>>3,XR-main,d\r\n"));
    CHECK(s.count() == 0);
}

TEST_CASE("unrelated events and monitors never move the set") {
    Set s;
    CHECK_FALSE(s.feed("workspace>>3"));
    CHECK_FALSE(s.feed("openwindow>>abc,1,firefox,Title"));
    CHECK_FALSE(s.feed("monitoradded>>eDP-1"));
    CHECK_FALSE(s.feed("monitoraddedv2>>0,DP-3,Dell"));
    CHECK_FALSE(s.feed("monitoradded>>FALLBACK"));
    CHECK_FALSE(s.feed("monitorremoved>>eDP-1"));
    CHECK_FALSE(s.feed("garbage without a separator"));
    CHECK_FALSE(s.feed(">>orphan"));
    CHECK(s.count() == 0);
}

TEST_CASE("removing a monitor that was never added is not a change") {
    Set s;
    CHECK_FALSE(s.feed("monitorremoved>>XR-main"));
    CHECK(s.count() == 0);
}

TEST_CASE("a full don/doff cycle of a two-monitor XR desktop") {
    Set s;

    /* Don: the compositor plugs both XR monitors. The gate must close on the
     * FIRST one. */
    CHECK(s.feed("monitoraddedv2>>3,XR-main,quad"));
    CHECK(s.count() == 1);
    CHECK(s.feed("monitoraddedv2>>4,XR-2,quad"));
    CHECK(s.count() == 2);
    CHECK(s.join() == "XR-main,XR-2");

    /* A physical display hotplugging mid-session is noise. */
    CHECK_FALSE(s.feed("monitoraddedv2>>5,DP-1,LG"));

    /* Doff: unplugged one at a time. The gate must stay closed until the LAST
     * one is gone — this is why membership is tracked instead of edges. */
    CHECK(s.feed("monitorremovedv2>>3,XR-main,quad"));
    CHECK(s.count() == 1);
    CHECK(s.has("XR-2"));
    CHECK(s.feed("monitorremovedv2>>4,XR-2,quad"));
    CHECK(s.count() == 0);
}

TEST_CASE("initial sync from a monitors reply") {
    Set s;

    /* Verbatim shape of hyprctl's plain-text `monitors` reply (which lists
     * enabled — that is, plugged — monitors only). */
    static const char* reply = "Monitor XR-main (ID 0):\n"
                               "\t2560x1440@90.00000 at 0x0\n"
                               "\tdescription: \n"
                               "\tactive workspace: 7 (7)\n"
                               "\tdisabled: false\n"
                               "\n"
                               "Monitor eDP-1 (ID 1):\n"
                               "\t2880x1800@120.00000 at 2560x0\n"
                               "\tdescription: Samsung Display Corp.\n"
                               "\tdisabled: false\n"
                               "\n"
                               "Monitor XR-2 (ID 2):\n"
                               "\t2560x1440@60.00000 at 2048x0\n"
                               "\tdisabled: false\n"
                               "\n";

    CHECK(hva_monset_sync_from_monitors_reply(s, reply));
    CHECK(s.count() == 2);
    CHECK(s.has("XR-main"));
    CHECK(s.has("XR-2"));
    CHECK_FALSE(s.has("eDP-1"));

    /* Re-syncing identical state reports "no change", so the watcher does not
     * churn the flag file on every reconnect. */
    CHECK_FALSE(hva_monset_sync_from_monitors_reply(s, reply));

    /* Crash recovery: a watcher restarted while the headset is off syncs to an
     * XR-less desktop and clears the stale flag. */
    CHECK(hva_monset_sync_from_monitors_reply(s, "Monitor eDP-1 (ID 1):\n\tdisabled: false\n\n"));
    CHECK(s.count() == 0);
}

TEST_CASE("monitors reply edge cases") {
    Set s;
    CHECK_FALSE(hva_monset_sync_from_monitors_reply(s, ""));
    CHECK(s.count() == 0);

    /* A word that merely starts with "Monitor" is not a monitor block. */
    CHECK_FALSE(hva_monset_sync_from_monitors_reply(s, "Monitors are great\nMonitor XR-x without the id marker\n"));
    CHECK(s.count() == 0);

    /* No trailing newline on the last block. */
    CHECK(hva_monset_sync_from_monitors_reply(s, "Monitor XR-9 (ID 4):"));
    CHECK(s.has("XR-9"));
}

TEST_CASE("clear reports whether anything was dropped") {
    Set s;
    CHECK_FALSE(hva_monset_clear(s));
    s.feed("monitoradded>>XR-main");
    CHECK(hva_monset_clear(s));
    CHECK(s.count() == 0);
}
