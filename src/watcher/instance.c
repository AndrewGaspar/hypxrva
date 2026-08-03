/* SPDX-License-Identifier: BSD-3-Clause */
/* instance.c — see instance.h. */

#define _GNU_SOURCE
#include "instance.h"

#include "../common/log.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_INSTANCES 64

const char* hva_instance_base_dir(void) {
    static char base[PATH_MAX];
    if (base[0])
        return base;

    const char* xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0])
        snprintf(base, sizeof(base), "%s/hypr", xdg);
    else
        snprintf(base, sizeof(base), "/run/user/%u/hypr", (unsigned)getuid());
    return base;
}

struct candidate {
    char               name[NAME_MAX + 1];
    unsigned long long stamp; /* from the directory name */
    long long          mtime;
};

/* Instance directories are "<signature>_<unix time>_<random>". Pull out the
 * second-to-last underscore field; anything unparseable sorts oldest. */
static unsigned long long stamp_of(const char* name) {
    const char* last = strrchr(name, '_');
    if (!last || last == name)
        return 0;

    const char* p = last - 1;
    while (p > name && *p != '_')
        p--;
    if (*p != '_')
        return 0;

    char*              end   = NULL;
    unsigned long long value = strtoull(p + 1, &end, 10);
    if (!end || end != last)
        return 0;
    return value;
}

static int by_recency(const void* a, const void* b) {
    const struct candidate* x = a;
    const struct candidate* y = b;
    if (x->stamp != y->stamp)
        return x->stamp < y->stamp ? 1 : -1;
    if (x->mtime != y->mtime)
        return x->mtime < y->mtime ? 1 : -1;
    return strcmp(y->name, x->name);
}

static int connect_unix(const char* path, int timeout_ms) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        hypxrva_logf("socket path too long: %s", path);
        return -1;
    }
    memcpy(addr.sun_path, path, strlen(path));

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;

    if (timeout_ms > 0) {
        struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

int hva_connect_newest_instance(hva_conn* out) {
    if (!out)
        return -1;
    out->fd     = -1;
    out->dir[0] = '\0';

    const char* base = hva_instance_base_dir();
    DIR*        d    = opendir(base);
    if (!d) {
        hypxrva_logf("cannot open %s: %s", base, strerror(errno));
        return -1;
    }

    struct candidate cands[MAX_INSTANCES];
    size_t           n = 0;

    struct dirent* de;
    while ((de = readdir(d)) && n < MAX_INSTANCES) {
        if (de->d_name[0] == '.')
            continue;

        char probe[PATH_MAX];
        if (snprintf(probe, sizeof(probe), "%s/%s/.socket2.sock", base, de->d_name) >= (int)sizeof(probe))
            continue;

        struct stat st;
        if (stat(probe, &st) != 0)
            continue;

        snprintf(cands[n].name, sizeof(cands[n].name), "%s", de->d_name);
        cands[n].stamp = stamp_of(de->d_name);
        cands[n].mtime = (long long)st.st_mtime;
        n++;
    }
    closedir(d);

    if (n == 0) {
        hypxrva_logf("no Hyprland instance directories under %s", base);
        return -1;
    }

    qsort(cands, n, sizeof(cands[0]), by_recency);

    for (size_t i = 0; i < n; i++) {
        char sock[PATH_MAX];
        if (snprintf(sock, sizeof(sock), "%s/%s/.socket2.sock", base, cands[i].name) >= (int)sizeof(sock))
            continue;

        int fd = connect_unix(sock, 2000);
        if (fd < 0)
            continue;

        if (snprintf(out->dir, sizeof(out->dir), "%s/%s", base, cands[i].name) >= (int)sizeof(out->dir)) {
            close(fd);
            continue;
        }
        out->fd = fd;
        hypxrva_logf("connected to instance %s%s", cands[i].name, i ? " (skipped newer, dead ones)" : "");
        return 0;
    }

    hypxrva_logf("found %zu instance dir(s) under %s, none accepting connections", n, base);
    return -1;
}

char* hva_ipc_request(const char* instance_dir, const char* request) {
    if (!instance_dir || !request)
        return NULL;

    char sock[PATH_MAX];
    if (snprintf(sock, sizeof(sock), "%s/.socket.sock", instance_dir) >= (int)sizeof(sock))
        return NULL;

    int fd = connect_unix(sock, 2000);
    if (fd < 0) {
        hypxrva_logf("hyprctl socket connect failed: %s", strerror(errno));
        return NULL;
    }

    const size_t len     = strlen(request);
    size_t       written = 0;
    while (written < len) {
        ssize_t w = write(fd, request + written, len - written);
        if (w <= 0) {
            close(fd);
            return NULL;
        }
        written += (size_t)w;
    }

    size_t cap  = 8192;
    size_t used = 0;
    char*  buf  = malloc(cap);
    if (!buf) {
        close(fd);
        return NULL;
    }

    for (;;) {
        if (used + 4096 + 1 > cap) {
            size_t next  = cap * 2;
            char*  grown = realloc(buf, next);
            if (!grown) {
                free(buf);
                close(fd);
                return NULL;
            }
            buf = grown;
            cap = next;
        }
        ssize_t r = read(fd, buf + used, cap - used - 1);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        used += (size_t)r;
    }

    close(fd);
    buf[used] = '\0';
    return buf;
}
