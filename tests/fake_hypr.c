/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * fake_hypr.c — a Hyprland impersonator, for testing hypxrva-watcher end to end.
 *
 * Creates the two sockets a real instance directory has, answers the `monitors`
 * IPC request from a file, and plays a scripted event timeline on the event
 * socket. That covers everything in the watcher that the unit tests cannot:
 * instance resolution, the initial sync, the event loop, flag management, and
 * reconnection to a *different* instance directory after a relog.
 *
 *   fake_hypr <instance-dir> <step>...
 *
 *     sleep:<ms>          wait
 *     emit:<line>         write "<line>\n" to the connected event socket
 *     close               close the event socket (the watcher sees EOF)
 *     exit                terminate
 *
 * The reply to `monitors` is read from <instance-dir>/monitors.txt at request
 * time, so a test can change it between connections.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int listen_unix(const char* dir, const char* name) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    unlink(path);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "fake_hypr: path too long: %s\n", path);
        return -1;
    }
    memcpy(addr.sun_path, path, strlen(path));

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
        fprintf(stderr, "fake_hypr: cannot listen on %s: %s\n", path, strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void serve_ipc(int listen_fd, const char* dir) {
    int fd = accept(listen_fd, NULL, NULL);
    if (fd < 0)
        return;

    char req[512];
    ssize_t n = read(fd, req, sizeof(req) - 1);
    if (n > 0) {
        req[n] = '\0';
        req[strcspn(req, "\r\n")] = '\0';
    }

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/monitors.txt", dir);
    FILE* f = fopen(path, "re");
    if (f) {
        char   buf[4096];
        size_t r;
        while ((r = fread(buf, 1, sizeof(buf), f)) > 0) {
            ssize_t w = write(fd, buf, r);
            (void)w;
        }
        fclose(f);
    }
    fprintf(stderr, "fake_hypr: served request '%s'\n", n > 0 ? req : "");
    close(fd);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: fake_hypr <instance-dir> <step>...\n");
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);

    const char* dir = argv[1];
    mkdir(dir, 0700);

    int ipc = listen_unix(dir, ".socket.sock");
    int evt = listen_unix(dir, ".socket2.sock");
    if (ipc < 0 || evt < 0)
        return 2;

    int       event_fd = -1;
    int       step     = 2;
    long long deadline = now_ms();

    for (;;) {
        struct pollfd pfds[2] = {
            {.fd = ipc, .events = POLLIN},
            {.fd = evt, .events = POLLIN},
        };

        long long wait = deadline - now_ms();
        if (wait < 0)
            wait = 0;

        int pr = poll(pfds, 2, (int)(wait > 1000 ? 1000 : wait));
        if (pr < 0 && errno == EINTR)
            continue;

        if (pfds[0].revents & POLLIN)
            serve_ipc(ipc, dir);

        if (pfds[1].revents & POLLIN) {
            int fd = accept(evt, NULL, NULL);
            if (fd >= 0) {
                if (event_fd >= 0)
                    close(event_fd);
                event_fd = fd;
                fprintf(stderr, "fake_hypr: event socket connected\n");
            }
        }

        if (now_ms() < deadline)
            continue;

        if (step >= argc) {
            /* Script exhausted: keep serving until killed. */
            deadline = now_ms() + 1000;
            continue;
        }

        const char* s = argv[step++];
        if (!strncmp(s, "sleep:", 6)) {
            deadline = now_ms() + atoll(s + 6);
        } else if (!strncmp(s, "emit:", 5)) {
            if (event_fd >= 0) {
                char line[1200];
                int  len = snprintf(line, sizeof(line), "%s\n", s + 5);
                ssize_t w = write(event_fd, line, (size_t)len);
                (void)w;
                fprintf(stderr, "fake_hypr: emitted %s\n", s + 5);
            } else
                fprintf(stderr, "fake_hypr: nobody connected, dropped %s\n", s + 5);
        } else if (!strcmp(s, "close")) {
            if (event_fd >= 0) {
                close(event_fd);
                event_fd = -1;
                fprintf(stderr, "fake_hypr: closed the event socket\n");
            }
        } else if (!strcmp(s, "exit")) {
            fprintf(stderr, "fake_hypr: exiting\n");
            break;
        } else {
            fprintf(stderr, "fake_hypr: unknown step '%s'\n", s);
            return 2;
        }
    }

    if (event_fd >= 0)
        close(event_fd);
    close(ipc);
    close(evt);
    return 0;
}
