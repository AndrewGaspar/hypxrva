/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * test_resolve.cpp — finding the real driver, and never finding ourselves.
 */

#include "doctest.h"

extern "C" {
#include "../src/shim/resolve.h"
}

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <glob.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

std::string tmp_dir() {
    std::string d = std::string(HYPXRVA_TEST_TMP) + "/dri";
    mkdir(HYPXRVA_TEST_TMP, 0700);
    mkdir(d.c_str(), 0700);
    return d;
}

std::string make_fake_driver(const char* name) {
    const std::string path = tmp_dir() + "/" + name + "_drv_video.so";
    FILE*             f    = fopen(path.c_str(), "w");
    REQUIRE(f != nullptr);
    fputs("not really an elf", f);
    fclose(f);
    return path;
}

/* Owns an open render node, or -1 when the box has no GPU. */
struct RenderNode {
    int fd = -1;
    RenderNode() {
        glob_t g{};
        if (glob("/dev/dri/renderD*", 0, nullptr, &g) == 0 && g.gl_pathc > 0)
            fd = open(g.gl_pathv[0], O_RDWR | O_CLOEXEC);
        globfree(&g);
    }
    ~RenderNode() {
        if (fd >= 0)
            close(fd);
    }
};

struct EnvGuard {
    ~EnvGuard() {
        unsetenv("HYPXRVA_REAL_DRIVER");
        unsetenv("HYPXRVA_REAL_DRIVERS_PATH");
        unsetenv("LIBVA_DRIVERS_PATH");
    }
};

std::vector<std::string> search_dirs() {
    char** v = nullptr;
    size_t n = hypxrva_driver_search_dirs(&v);
    std::vector<std::string> out;
    for (size_t i = 0; i < n; i++)
        out.emplace_back(v[i]);
    hypxrva_free_search_dirs(v, n);
    return out;
}

long index_of(const std::vector<std::string>& v, const std::string& want) {
    const auto it = std::find(v.begin(), v.end(), want);
    return it == v.end() ? -1 : (it - v.begin());
}

std::vector<std::string> split_colons(const std::string& s) {
    std::vector<std::string> out;
    size_t                   at = 0;
    while (at <= s.size()) {
        const size_t end = s.find(':', at);
        if (end == std::string::npos) {
            if (at < s.size())
                out.push_back(s.substr(at));
            break;
        }
        if (end > at)
            out.push_back(s.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

} // namespace

TEST_CASE("kernel driver name comes from sysfs") {
    CHECK(hypxrva_kernel_driver_name(-1, nullptr, 0) == nullptr);

    char buf[64];
    CHECK(hypxrva_kernel_driver_name(-1, buf, sizeof(buf)) == nullptr);

    /* A regular file is not a character device and must not be mistaken for
     * one. */
    const std::string plain = std::string(HYPXRVA_TEST_TMP) + "/plain";
    FILE*             f     = fopen(plain.c_str(), "w");
    REQUIRE(f != nullptr);
    fclose(f);
    int pfd = open(plain.c_str(), O_RDONLY);
    REQUIRE(pfd >= 0);
    CHECK(hypxrva_kernel_driver_name(pfd, buf, sizeof(buf)) == nullptr);
    close(pfd);

    RenderNode node;
    if (node.fd < 0) {
        MESSAGE("no render node on this box; skipping the live sysfs lookup");
        return;
    }
    const char* name = hypxrva_kernel_driver_name(node.fd, buf, sizeof(buf));
    REQUIRE(name != nullptr);
    MESSAGE("render node kernel driver: " << name);
    CHECK(strlen(name) > 0);
}

TEST_CASE("explicit override by absolute path") {
    EnvGuard          guard;
    const std::string fake = make_fake_driver("fake");

    setenv("HYPXRVA_REAL_DRIVER", fake.c_str(), 1);
    char* got = hypxrva_resolve_real_driver(-1, nullptr);
    REQUIRE(got != nullptr);
    CHECK(std::string(got) == fake);
    free(got);

    setenv("HYPXRVA_REAL_DRIVER", "/nonexistent/nope_drv_video.so", 1);
    CHECK(hypxrva_resolve_real_driver(-1, nullptr) == nullptr);
}

TEST_CASE("explicit override by driver name searches the driver path") {
    EnvGuard          guard;
    const std::string fake = make_fake_driver("fake");

    setenv("HYPXRVA_REAL_DRIVERS_PATH", tmp_dir().c_str(), 1);
    setenv("HYPXRVA_REAL_DRIVER", "fake", 1);

    char* got = hypxrva_resolve_real_driver(-1, nullptr);
    REQUIRE(got != nullptr);
    CHECK(std::string(got) == fake);
    free(got);

    setenv("HYPXRVA_REAL_DRIVER", "nosuchdriver", 1);
    CHECK(hypxrva_resolve_real_driver(-1, nullptr) == nullptr);
}

TEST_CASE("the recursion guard refuses to load the shim as its own backend") {
    EnvGuard          guard;
    const std::string fake = make_fake_driver("fake");

    /* By path... */
    setenv("HYPXRVA_REAL_DRIVER", fake.c_str(), 1);
    CHECK(hypxrva_resolve_real_driver(-1, fake.c_str()) == nullptr);

    /* ...and by name, where it must fall through rather than return itself. */
    setenv("HYPXRVA_REAL_DRIVERS_PATH", tmp_dir().c_str(), 1);
    setenv("HYPXRVA_REAL_DRIVER", "fake", 1);
    CHECK(hypxrva_resolve_real_driver(-1, fake.c_str()) == nullptr);
}

/* The Fedora bug, as a unit test.
 *
 * libva's driver path — $LIBVA_DRIVERS_PATH and the compiled-in driverdir alike
 * — is a colon-separated LIST. Fedora sets it to
 * "<libdir>/dri-nonfree:<libdir>/dri-freeworld:<libdir>/dri" so that the
 * complete, patent-encumbered build of a driver (RPM Fusion, in dri-freeworld/)
 * wins over the codec-stripped one Fedora itself ships in dri/. Both are the
 * same driver at the same version with the same vendor string; only the H.264,
 * HEVC and VVC profiles differ. A resolver that treats the list as one directory
 * finds nothing there, falls through to a generic guess, lands on dri/, and
 * hands the caller a driver that silently cannot decode or encode H.264. */
TEST_CASE("the search path is a list of directories, never a colon-joined string") {
    EnvGuard guard;
    setenv("HYPXRVA_REAL_DRIVERS_PATH", "/hypxrva-one:/hypxrva-two", 1);
    setenv("LIBVA_DRIVERS_PATH", "/libva-one:/libva-two", 1);

    const std::vector<std::string> dirs = search_dirs();
    REQUIRE(dirs.size() > 4);

    for (const auto& d : dirs) {
        CAPTURE(d);
        CHECK(d.find(':') == std::string::npos);
    }

    /* Both overrides split, both in order, ours ahead of libva's. */
    CHECK(index_of(dirs, "/hypxrva-one") == 0);
    CHECK(index_of(dirs, "/hypxrva-two") == 1);
    CHECK(index_of(dirs, "/libva-one") == 2);
    CHECK(index_of(dirs, "/libva-two") == 3);

    /* Every component of the libva driverdir this was built against is present
     * as a directory of its own. */
    for (const auto& component : split_colons(HYPXRVA_LIBVA_DRIVERDIR)) {
        CAPTURE(component);
        CHECK(index_of(dirs, component) >= 0);
    }

    /* And among the built-in guesses the codec-complete sibling is searched
     * before the stripped one, exactly as libva orders them where both exist.
     * A directory the build-time driverdir named itself is exempt: that list is
     * authoritative and already in libva's own order. */
    const std::vector<std::string> driverdir = split_colons(HYPXRVA_LIBVA_DRIVERDIR);
    for (const char* base : {"/usr/lib64", "/usr/lib"}) {
        const std::string plain_dir = std::string(base) + "/dri";
        if (std::find(driverdir.begin(), driverdir.end(), plain_dir) != driverdir.end())
            continue;
        const long freeworld = index_of(dirs, std::string(base) + "/dri-freeworld");
        const long plain     = index_of(dirs, plain_dir);
        CAPTURE(base);
        CHECK(freeworld >= 0);
        CHECK(plain >= 0);
        CHECK(freeworld < plain);
    }

    /* Listed once each, however many sources name them. */
    std::vector<std::string> sorted = dirs;
    std::sort(sorted.begin(), sorted.end());
    CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
}

TEST_CASE("LIBVA_DRIVERS_PATH is searched, but cannot make the shim load itself") {
    EnvGuard          guard;
    const std::string decoy = make_fake_driver("iHD");

    setenv("LIBVA_DRIVERS_PATH", tmp_dir().c_str(), 1);

    /* Honoured: libva's own override outranks anything compiled in. */
    char* got = hypxrva_resolve_real_driver(-1, nullptr);
    REQUIRE(got != nullptr);
    CHECK(std::string(got) == decoy);
    free(got);

    /* The supported way to select the shim is to point LIBVA_DRIVERS_PATH at the
     * directory the shim lives in, so in every real deployment that variable
     * names our own directory. Honouring it therefore has to stay subordinate to
     * the recursion guard. */
    char* guarded = hypxrva_resolve_real_driver(-1, decoy.c_str());
    if (guarded) {
        CHECK(std::string(guarded) != decoy);
        free(guarded);
    }
}

TEST_CASE("a real system driver is discoverable without any override") {
    EnvGuard guard;
    unsetenv("HYPXRVA_REAL_DRIVER");
    unsetenv("HYPXRVA_REAL_DRIVERS_PATH");
    unsetenv("LIBVA_DRIVERS_PATH");

    RenderNode node;
    char*      got = hypxrva_resolve_real_driver(node.fd, nullptr);
    if (!got) {
        MESSAGE("no VA driver installed on this box; skipping");
        return;
    }
    MESSAGE("resolved real driver: " << std::string(got));
    CHECK(access(got, R_OK) == 0);
    CHECK(std::string(got).find("_drv_video.so") != std::string::npos);
    free(got);
}
