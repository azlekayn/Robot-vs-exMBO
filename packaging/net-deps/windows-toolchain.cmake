# Toolchain for the pinned Windows network dependency prefix.
# Cross-compiles with the host clang/lld against the MSYS2 CLANG64 sysroot, and adds the pinned
# dependency prefix to CMake's find roots. The same source trees and options are used on Linux.
include("${CMAKE_CURRENT_LIST_DIR}/../windows/cross-toolchain.cmake")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES EXMBO_NET_DEPS_ROOT)

# abseil's cctz uses open(2)+O_NONBLOCK on non-MSVC toolchains. MinGW's <fcntl.h> has no
# O_NONBLOCK; 0 preserves the intended read-only open (the fstat regular-file check follows).
set(CMAKE_CXX_FLAGS_INIT "${CMAKE_CXX_FLAGS_INIT} -DO_NONBLOCK=0")

set(_netdeps_prefix "")
if (DEFINED EXMBO_NET_DEPS_ROOT AND NOT EXMBO_NET_DEPS_ROOT STREQUAL "")
    set(_netdeps_prefix "${EXMBO_NET_DEPS_ROOT}")
elseif (DEFINED ENV{EXMBO_NET_DEPS_ROOT})
    set(_netdeps_prefix "$ENV{EXMBO_NET_DEPS_ROOT}")
elseif (DEFINED ENV{NETDEPS_PREFIX})
    set(_netdeps_prefix "$ENV{NETDEPS_PREFIX}")
endif()
if (_netdeps_prefix STREQUAL "")
    message(FATAL_ERROR "Set EXMBO_NET_DEPS_ROOT (or NETDEPS_PREFIX for packaging/net-deps/build.sh)")
endif()
get_filename_component(_netdeps_prefix "${_netdeps_prefix}" ABSOLUTE)
list(APPEND CMAKE_FIND_ROOT_PATH "${_netdeps_prefix}")
set(CMAKE_PREFIX_PATH "${_netdeps_prefix}")
set(CMAKE_INSTALL_PREFIX "${_netdeps_prefix}")
