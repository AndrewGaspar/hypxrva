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
