/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * test_resolve.cpp — finding the real driver, and never finding ourselves.
 */

#include "doctest.h"

extern "C" {
#include "../src/shim/resolve.h"
}

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <glob.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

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
    }
};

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

TEST_CASE("a real system driver is discoverable without any override") {
    EnvGuard guard;
    unsetenv("HYPXRVA_REAL_DRIVER");
    unsetenv("HYPXRVA_REAL_DRIVERS_PATH");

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
