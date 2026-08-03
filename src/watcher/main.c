/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * main.c — hypxrva-watcher.
 *
 * Maintains $XDG_RUNTIME_DIR/hypxr/va-decode-block from compositor state:
 * the flag exists exactly while at least one XR- monitor is plugged.
 *
 * HypXRland plugs its XR monitors when the headset is donned and the session is
 * visible, and unplugs them on doff (monitors_follow_session). Those transitions
 * surface on Hyprland's event socket as ordinary monitoradded/monitorremoved
 * events, so the watcher is event driven end to end — it polls nothing.
 *
 * Failure behaviour is uniform: whenever the watcher is not certain an XR
 * session is live, the flag is removed. A dead compositor, a lost socket, a
 * failed initial sync and SIGTERM all end with hardware decode available again.
 */

#define _GNU_SOURCE

#include "../common/gate.h"
#include "../common/log.h"
#include "instance.h"
#include "monset.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BACKOFF_MIN_MS 250
#define BACKOFF_MAX_MS 5000
#define DEFAULT_GIVEUP_SEC 600

static volatile sig_atomic_t g_stop      = 0;
static int                   g_wake_r    = -1;
static int                   g_wake_w    = -1;

static void on_signal(int sig) {
    g_stop = sig;
    if (g_wake_w >= 0) {
        const char b = 1;
        ssize_t    n = write(g_wake_w, &b, 1);
        (void)n;
    }
}

static long long now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec;
}

/* mkdir -p for the flag file's directory. */
static int ensure_dir(const char* dir) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", dir);

    for (char* p = tmp + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
            return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

struct opts {
    const char* flag_path;
    bool        dry_run;
    bool        once;
    long long   giveup_sec;
};

/* Creates or removes the flag. The file's *existence* is the protocol; its
 * contents are informational only (they make `cat` on it useful when
 * debugging), and it is renamed into place so no reader ever sees it half
 * written. */
static void set_flag(const struct opts* o, const hva_monset* set, bool want) {
    static int last = -1;

    char names[1024];
    hva_monset_join(set, names, sizeof(names));

    if (o->dry_run) {
        if (last != (int)want)
            hypxrva_warnf("[dry-run] would %s %s (xr monitors: %s)", want ? "create" : "remove", o->flag_path, names[0] ? names : "none");
        last = (int)want;
        return;
    }

    if (want) {
        char tmp[PATH_MAX];
        snprintf(tmp, sizeof(tmp), "%s.tmp.%d", o->flag_path, (int)getpid());

        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) {
            hypxrva_warnf("cannot create %s: %s", tmp, strerror(errno));
            return;
        }
        char line[1200];
        int  len = snprintf(line, sizeof(line), "xr-monitors=%s\npid=%d\n", names, (int)getpid());
        if (len > 0) {
            ssize_t w = write(fd, line, (size_t)len);
            (void)w;
        }
        close(fd);

        if (rename(tmp, o->flag_path) != 0) {
            hypxrva_warnf("cannot rename %s -> %s: %s", tmp, o->flag_path, strerror(errno));
            unlink(tmp);
            return;
        }
        if (last != 1)
            hypxrva_warnf("decode BLOCKED — xr monitors: %s", names);
    } else {
        if (unlink(o->flag_path) != 0 && errno != ENOENT)
            hypxrva_warnf("cannot remove %s: %s", o->flag_path, strerror(errno));
        else if (last != 0)
            hypxrva_warnf("decode allowed — no xr monitors");
    }

    last = (int)want;
}

static void sync_flag(const struct opts* o, const hva_monset* set) {
    set_flag(o, set, hva_monset_count(set) > 0);
}

/* Waits up to `timeout_ms`, returning early on a signal. */
static void nap(int timeout_ms) {
    struct pollfd pfd = {.fd = g_wake_r, .events = POLLIN};
    poll(&pfd, 1, timeout_ms);
}

static void usage(FILE* out) {
    fprintf(out,
            "usage: hypxrva-watcher [options]\n"
            "\n"
            "Maintains the hypxrva decode-block flag from Hyprland's XR monitor state.\n"
            "\n"
            "  --flag-path <path>   Flag file to manage (default: $HYPXRVA_FLAG_PATH, or\n"
            "                       $XDG_RUNTIME_DIR/hypxr/va-decode-block).\n"
            "  --dry-run            Track and report, never touch the flag file. Use this\n"
            "                       to observe a live session without affecting it.\n"
            "  --once               Sync from the compositor once, report, and exit.\n"
            "  --give-up <seconds>  Exit cleanly after this long with no reachable\n"
            "                       compositor (default %d; a fresh session's autostart\n"
            "                       brings a new watcher up).\n"
            "  -h, --help           This.\n"
            "\n"
            "Environment: HYPXRVA_FLAG_PATH, HYPXRVA_GIVEUP_SEC, HYPXRVA_LOG=0 to quieten.\n",
            DEFAULT_GIVEUP_SEC);
}

int main(int argc, char** argv) {
    hypxrva_log_init("hypxrva-watcher", true);

    struct opts o = {
        .flag_path  = NULL,
        .dry_run    = false,
        .once       = false,
        .giveup_sec = DEFAULT_GIVEUP_SEC,
    };

    const char* env_giveup = getenv("HYPXRVA_GIVEUP_SEC");
    if (env_giveup && env_giveup[0]) {
        char*     end = NULL;
        long long v   = strtoll(env_giveup, &end, 10);
        if (end && *end == '\0' && v >= 0)
            o.giveup_sec = v;
    }

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--flag-path") && i + 1 < argc)
            o.flag_path = argv[++i];
        else if (!strcmp(argv[i], "--dry-run"))
            o.dry_run = true;
        else if (!strcmp(argv[i], "--once"))
            o.once = true;
        else if (!strcmp(argv[i], "--give-up") && i + 1 < argc)
            o.giveup_sec = strtoll(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(stdout);
            return 0;
        } else {
            fprintf(stderr, "hypxrva-watcher: unknown argument '%s'\n\n", argv[i]);
            usage(stderr);
            return 2;
        }
    }

    if (!o.flag_path)
        o.flag_path = hypxrva_flag_path();

    char flag_dir[PATH_MAX];
    snprintf(flag_dir, sizeof(flag_dir), "%s", o.flag_path);
    char* slash = strrchr(flag_dir, '/');
    if (slash && slash != flag_dir)
        *slash = '\0';
    else
        snprintf(flag_dir, sizeof(flag_dir), ".");

    if (ensure_dir(flag_dir) != 0) {
        hypxrva_warnf("cannot create %s: %s", flag_dir, strerror(errno));
        return 1;
    }

    /* Single instance, per flag file: a --flag-path test run never contends
     * with the session's real watcher. */
    if (!o.once) {
        char lock_path[PATH_MAX];
        snprintf(lock_path, sizeof(lock_path), "%s.lock", o.flag_path);

        int lock_fd = open(lock_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (lock_fd < 0) {
            hypxrva_warnf("cannot open lock %s: %s", lock_path, strerror(errno));
            return 1;
        }
        if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
            hypxrva_warnf("another watcher already owns %s — exiting", lock_path);
            return 0;
        }
        /* lock_fd stays open for the process lifetime, on purpose. */
    }

    int wake[2];
    if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0) {
        hypxrva_warnf("pipe2: %s", strerror(errno));
        return 1;
    }
    g_wake_r = wake[0];
    g_wake_w = wake[1];

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    hva_monset* set = hva_monset_new();
    if (!set)
        return 1;

    hypxrva_warnf("watching %s (flag: %s%s)", hva_instance_base_dir(), o.flag_path, o.dry_run ? ", dry-run" : "");

    hva_conn  conn        = {.fd = -1};
    int       backoff     = BACKOFF_MIN_MS;
    long long last_seen   = now_sec();
    char      linebuf[65536];
    size_t    linelen     = 0;
    int       exit_code   = 0;

    while (!g_stop) {
        if (conn.fd < 0) {
            if (hva_connect_newest_instance(&conn) != 0) {
                if (o.once) {
                    hypxrva_warnf("no live compositor");
                    exit_code = 1;
                    break;
                }
                if (o.giveup_sec > 0 && now_sec() - last_seen > o.giveup_sec) {
                    hypxrva_warnf("no compositor for %llds — exiting (a new session will start a new watcher)", (long long)(now_sec() - last_seen));
                    break;
                }
                nap(backoff);
                backoff = backoff * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : backoff * 2;
                continue;
            }

            backoff   = BACKOFF_MIN_MS;
            last_seen = now_sec();
            linelen   = 0;

            /* Initial sync: `monitors` lists enabled (= plugged) monitors, so a
             * watcher started mid-session, or restarted after a crash that left
             * a stale flag behind, converges immediately. */
            char* reply = hva_ipc_request(conn.dir, "monitors");
            if (reply) {
                hva_monset_sync_from_monitors_reply(set, reply);
                free(reply);
            } else {
                hypxrva_warnf("initial monitor sync failed; assuming no XR monitors");
                hva_monset_clear(set);
            }

            char names[1024];
            hypxrva_warnf("synced: %zu xr monitor(s) [%s]", hva_monset_count(set), hva_monset_join(set, names, sizeof(names)));
            sync_flag(&o, set);

            if (o.once)
                break;
        }

        struct pollfd pfds[2] = {
            {.fd = g_wake_r, .events = POLLIN},
            {.fd = conn.fd, .events = POLLIN},
        };

        int pr = poll(pfds, 2, 60000);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            hypxrva_warnf("poll: %s", strerror(errno));
            break;
        }
        if (g_stop)
            break;

        last_seen = now_sec();

        if (pfds[0].revents & POLLIN) {
            char drain[64];
            while (read(g_wake_r, drain, sizeof(drain)) > 0) {}
        }

        if (!(pfds[1].revents & (POLLIN | POLLHUP | POLLERR)))
            continue;

        ssize_t r = read(conn.fd, linebuf + linelen, sizeof(linebuf) - linelen - 1);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            hypxrva_warnf("event socket closed — compositor gone or relogged");
            close(conn.fd);
            conn.fd = -1;
            hva_monset_clear(set);
            sync_flag(&o, set);
            nap(backoff);
            continue;
        }

        linelen += (size_t)r;
        linebuf[linelen] = '\0';

        bool  changed = false;
        char* start   = linebuf;
        for (;;) {
            char* nl = memchr(start, '\n', linelen - (size_t)(start - linebuf));
            if (!nl)
                break;
            *nl = '\0';
            if (hva_monset_apply_event(set, start)) {
                changed = true;
                hypxrva_logf("event: %s", start);
            }
            start = nl + 1;
        }

        /* Keep the tail; drop it if a single line ever exceeds the buffer (it
         * cannot: Hyprland truncates event payloads to 1 KiB). */
        size_t remaining = linelen - (size_t)(start - linebuf);
        memmove(linebuf, start, remaining);
        linelen = remaining;
        if (linelen >= sizeof(linebuf) - 1)
            linelen = 0;

        if (changed) {
            char names[1024];
            hypxrva_logf("xr monitors now: %zu [%s]", hva_monset_count(set), hva_monset_join(set, names, sizeof(names)));
            sync_flag(&o, set);
        }
    }

    if (g_stop)
        hypxrva_warnf("signal %d — shutting down", (int)g_stop);

    if (!o.once) {
        hva_monset_clear(set);
        sync_flag(&o, set);
    }

    if (conn.fd >= 0)
        close(conn.fd);
    hva_monset_free(set);
    close(wake[0]);
    close(wake[1]);
    return exit_code;
}
