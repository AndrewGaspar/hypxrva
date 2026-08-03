cmake_minimum_required(VERSION 3.20)
project(hypxrva LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# gnu11, not c11: every one of these translation units is POSIX code (clock_gettime,
# strdup, O_CLOEXEC, flock), and the shim in particular is glibc-facing by nature.
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 17)   # tests only (doctest)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

# libva is needed for its *headers* everywhere and for its *library* only in the
# probe tool. The shim must never link libva: it is loaded BY libva, exactly like
# a real driver, and a driver that pulls libva back in is asking for two copies
# of its state in one process.
pkg_check_modules(LIBVA REQUIRED libva)
pkg_check_modules(LIBVA_DRM REQUIRED IMPORTED_TARGET libva-drm)
pkg_get_variable(LIBVA_DRIVERDIR libva driverdir)
if(NOT LIBVA_DRIVERDIR)
    set(LIBVA_DRIVERDIR "/usr/lib/dri")
endif()
message(STATUS "hypxrva: libva ${LIBVA_VERSION}, driver dir ${LIBVA_DRIVERDIR}")

add_compile_options(-Wall -Wextra)

# ---- shared bits (the flag file + logging), used by the shim and the watcher ----
add_library(hypxrva_common STATIC
    src/common/gate.c
    src/common/log.c
)
target_link_libraries(hypxrva_common PUBLIC Threads::Threads)

# ---- component 1: the libva interposer driver ----
# Named exactly like a real VA driver so LIBVA_DRIVER_NAME=hypxr finds it.
add_library(hypxr_drv_video MODULE
    src/shim/driver.c
    src/shim/resolve.c
)
set_target_properties(hypxr_drv_video PROPERTIES
    PREFIX ""
    C_VISIBILITY_PRESET hidden
)
target_include_directories(hypxr_drv_video PRIVATE ${LIBVA_INCLUDE_DIRS})
target_compile_definitions(hypxr_drv_video PRIVATE HYPXRVA_LIBVA_DRIVERDIR="${LIBVA_DRIVERDIR}")
target_link_libraries(hypxr_drv_video PRIVATE hypxrva_common ${CMAKE_DL_LIBS} Threads::Threads)
# Export the __vaDriverInit_* ladder and nothing else, including the symbols the
# static common library drags in.
target_link_options(hypxr_drv_video PRIVATE
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/shim/hypxr.map")
set_property(TARGET hypxr_drv_video APPEND PROPERTY LINK_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shim/hypxr.map)

# ---- component 2: the session watcher ----
add_library(hypxrva_watcher_core STATIC
    src/watcher/monset.c
    src/watcher/instance.c
)
target_link_libraries(hypxrva_watcher_core PUBLIC hypxrva_common)

add_executable(hypxrva-watcher src/watcher/main.c)
target_link_libraries(hypxrva-watcher PRIVATE hypxrva_watcher_core)

# ---- the probe tool (a vainfo that also creates configs/contexts) ----
add_executable(hypxrva-vaprobe tools/vaprobe.c)
target_link_libraries(hypxrva-vaprobe PRIVATE PkgConfig::LIBVA_DRM)

# ---- tests ----
enable_testing()

add_executable(hypxrva_tests
    tests/tests_main.cpp
    tests/test_monset.cpp
    tests/test_gate.cpp
    tests/test_resolve.cpp
)
target_include_directories(hypxrva_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${LIBVA_INCLUDE_DIRS}
)
target_sources(hypxrva_tests PRIVATE src/shim/resolve.c)
target_compile_definitions(hypxrva_tests PRIVATE
    HYPXRVA_LIBVA_DRIVERDIR="${LIBVA_DRIVERDIR}"
    HYPXRVA_TEST_TMP="${CMAKE_CURRENT_BINARY_DIR}/test-tmp"
)
target_link_libraries(hypxrva_tests PRIVATE hypxrva_watcher_core)

file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test-tmp)

# The gate resolves its flag path once per process, so the two cache regimes are
# two ctest invocations of the same binary rather than two test cases.
add_test(NAME hypxrva_tests COMMAND hypxrva_tests --test-case-exclude=*cache-ttl*)
set_tests_properties(hypxrva_tests PROPERTIES
    ENVIRONMENT "HYPXRVA_FLAG_PATH=${CMAKE_CURRENT_BINARY_DIR}/test-tmp/flag-uncached;HYPXRVA_CACHE_MS=0")

add_test(NAME hypxrva_tests_cache COMMAND hypxrva_tests --test-case=*cache-ttl*)
set_tests_properties(hypxrva_tests_cache PROPERTIES
    ENVIRONMENT "HYPXRVA_FLAG_PATH=${CMAKE_CURRENT_BINARY_DIR}/test-tmp/flag-cached;HYPXRVA_CACHE_MS=200")

# The watcher against a fake compositor: instance resolution, initial sync, the
# event loop, flag management and relog recovery. No GPU, no live session.
add_executable(hypxrva_fake_hypr tests/fake_hypr.c)

add_test(NAME hypxrva_watcher_e2e
         COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/watcher-e2e.sh --build-dir ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(hypxrva_watcher_e2e PROPERTIES TIMEOUT 120)

# The end-to-end matrix (shim + real driver + real GPU). Registered only when a
# render node exists; set HYPXRVA_GPU_TESTS=0 in the environment to skip it.
file(GLOB HYPXRVA_RENDER_NODES "/dev/dri/renderD*")
if(HYPXRVA_RENDER_NODES)
    add_test(NAME hypxrva_gpu_matrix
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/validate.sh --build-dir ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(hypxrva_gpu_matrix PROPERTIES TIMEOUT 300)
else()
    message(STATUS "hypxrva: no /dev/dri render node — end-to-end GPU matrix not registered")
endif()

# ---- install (user-local by default; see install.sh) ----
install(TARGETS hypxr_drv_video LIBRARY DESTINATION lib/hypxrva)
install(TARGETS hypxrva-watcher hypxrva-vaprobe RUNTIME DESTINATION bin)
