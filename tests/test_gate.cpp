/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * test_gate.cpp — the flag file contract.
 *
 * The flag path is resolved once per process, so the two cache regimes are two
 * ctest invocations of this binary with different environments (see
 * CMakeLists.txt): HYPXRVA_CACHE_MS=0 for the transition tests below, and
 * HYPXRVA_CACHE_MS=200 for the cache-ttl case.
 */

#include "doctest.h"

extern "C" {
#include "../src/common/gate.h"
}

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace {
/* Run directly (rather than through ctest) the environment is not set up, and
 * these cases would otherwise operate on whatever the real flag path resolves
 * to — which on this machine is a live session's gate. Refuse instead. */
bool sandboxed() {
    const char* p = getenv("HYPXRVA_FLAG_PATH");
    return p && strstr(p, "test-tmp/flag-") != nullptr;
}

void make_flag() {
    FILE* f = fopen(hypxrva_flag_path(), "w");
    REQUIRE(f != nullptr);
    fclose(f);
}
void drop_flag() {
    remove(hypxrva_flag_path());
}
} // namespace

TEST_CASE("gate: the flag path is taken from the environment") {
    if (!sandboxed()) {
        MESSAGE("HYPXRVA_FLAG_PATH is not the test sandbox; run this through ctest");
        return;
    }
    const std::string path = hypxrva_flag_path();
    CHECK(path.find("test-tmp/flag-") != std::string::npos);

    /* Stable across calls — callers hold the pointer. */
    CHECK(hypxrva_flag_path() == path);

    const std::string dir = hypxrva_flag_dir();
    CHECK(path.rfind(dir + "/", 0) == 0);
    CHECK(dir.find("test-tmp") != std::string::npos);
}

TEST_CASE("gate: existence is the whole protocol") {
    if (!sandboxed()) {
        MESSAGE("HYPXRVA_FLAG_PATH is not the test sandbox; run this through ctest");
        return;
    }
    drop_flag();
    CHECK_FALSE(hypxrva_flag_exists());
    CHECK_FALSE(hypxrva_decode_blocked());

    make_flag();
    CHECK(hypxrva_flag_exists());
    CHECK(hypxrva_decode_blocked());

    drop_flag();
    CHECK_FALSE(hypxrva_flag_exists());
    CHECK_FALSE(hypxrva_decode_blocked());
}

TEST_CASE("gate: an empty file and a file with contents both count") {
    if (!sandboxed()) {
        MESSAGE("HYPXRVA_FLAG_PATH is not the test sandbox; run this through ctest");
        return;
    }
    drop_flag();

    FILE* f = fopen(hypxrva_flag_path(), "w");
    REQUIRE(f != nullptr);
    fputs("xr-monitors=XR-main\npid=1234\n", f);
    fclose(f);

    CHECK(hypxrva_decode_blocked());
    drop_flag();
}

TEST_CASE("gate: cache-ttl bounds the syscall rate") {
    if (!sandboxed()) {
        MESSAGE("HYPXRVA_FLAG_PATH is not the test sandbox; run this through ctest");
        return;
    }
    /* This case runs with HYPXRVA_CACHE_MS=200. */
    drop_flag();
    CHECK_FALSE(hypxrva_decode_blocked()); /* primes the cache with "allowed" */

    make_flag();
    /* Within the TTL the cached answer is still served — that is the point of
     * the cache, and 200ms of staleness on a don is imperceptible. */
    CHECK_FALSE(hypxrva_decode_blocked());
    /* ...while the uncached probe always tells the truth. */
    CHECK(hypxrva_flag_exists());

    std::this_thread::sleep_for(std::chrono::milliseconds(260));
    CHECK(hypxrva_decode_blocked());

    drop_flag();
    CHECK(hypxrva_decode_blocked()); /* still cached as blocked */
    std::this_thread::sleep_for(std::chrono::milliseconds(260));
    CHECK_FALSE(hypxrva_decode_blocked());
}
