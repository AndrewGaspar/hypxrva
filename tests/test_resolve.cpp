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
 * Fedora cannot ship patent-encumbered codecs, so it ships a codec-stripped
 * driver in dri/ and lets third-party repositories drop the complete build of
 * the same driver, same version, same vendor string, into dri-nonfree/ and
 * dri-freeworld/. Its libva.spec builds libva with
 *
 *     -Ddriverdir="%{_libdir}/dri-nonfree:%{_libdir}/dri-freeworld:%{_libdir}/dri"
 *
 * and then, twelve lines later, rewrites libva.pc back to the single plain
 * directory — "Don't break assumption, set driverdir as one single dir". So
 * pkg-config reports /usr/lib64/dri while libva at runtime searches three
 * directories with that one LAST: the build-time answer to "where are the
 * drivers" is precisely the directory that must not win. Take it at face value
 * and you load a driver that initializes, forwards and reports the same vendor
 * string, and simply has no H.264, HEVC or VVC — decode or encode.
 *
 * Hence: split every path list, and expand every plain directory into its
 * siblings — including, above all, the one pkg-config named. */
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

    /* Every plain directory, whatever named it, is preceded by its siblings in
     * libva's order. */
    auto check_siblings = [&](const std::string& plain) {
        CAPTURE(plain);
        const long nonfree   = index_of(dirs, plain + "-nonfree");
        const long freeworld = index_of(dirs, plain + "-freeworld");
        const long at        = index_of(dirs, plain);
        CHECK(nonfree >= 0);
        CHECK(freeworld >= 0);
        CHECK(at >= 0);
        CHECK(nonfree < freeworld);
        CHECK(freeworld < at);
    };

    /* Both overrides split, both in order, ours ahead of libva's. */
    CHECK(index_of(dirs, "/hypxrva-one-nonfree") == 0);
    CHECK(index_of(dirs, "/hypxrva-one-freeworld") == 1);
    CHECK(index_of(dirs, "/hypxrva-one") == 2);
    check_siblings("/hypxrva-two");
    check_siblings("/libva-one");
    check_siblings("/libva-two");
    CHECK(index_of(dirs, "/hypxrva-two") < index_of(dirs, "/libva-one-nonfree"));

    /* The build-time driverdir: present, and — the case that escaped the first
     * fix — behind its own siblings, not ahead of everything. */
    for (const auto& component : split_colons(HYPXRVA_LIBVA_DRIVERDIR))
        check_siblings(component);

    /* And the built-in guesses. */
    check_siblings("/usr/lib64/dri");
    check_siblings("/usr/lib/dri");

    /* A directory that already names a sibling is taken as given, never
     * expanded again. */
    CHECK(index_of(dirs, "/usr/lib64/dri-nonfree-nonfree") < 0);
    CHECK(index_of(dirs, "/usr/lib64/dri-freeworld-nonfree") < 0);

    /* Listed once each, however many sources name them. */
    std::vector<std::string> sorted = dirs;
    std::sort(sorted.begin(), sorted.end());
    CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
}

TEST_CASE("a directory that already names a codec-split sibling is taken as given") {
    EnvGuard guard;
    setenv("HYPXRVA_REAL_DRIVERS_PATH", "/opt/dri-nonfree:/opt/dri-freeworld", 1);

    const std::vector<std::string> dirs = search_dirs();
    CHECK(index_of(dirs, "/opt/dri-nonfree") == 0);
    CHECK(index_of(dirs, "/opt/dri-freeworld") == 1);
    CHECK(index_of(dirs, "/opt/dri-nonfree-nonfree") < 0);
    CHECK(index_of(dirs, "/opt/dri-freeworld-freeworld") < 0);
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
