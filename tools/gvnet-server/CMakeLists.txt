# Standalone gvnet-server build. This is deliberately independent of the GPU
# project and its NOT WIN32 online-module guard: hosting only needs the server,
# protobuf and the platform adapter, not the game, launcher or libexmbonet.
cmake_minimum_required(VERSION 3.20)
project(gvnet-server LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(protobuf_MODULE_COMPATIBLE ON)
find_package(Protobuf CONFIG REQUIRED)

# Test-only: the security suite runs inside Podman, so InContainer() is true there by design.
# This option lets that one test build honor GVNET_TEST_ASSUME_HOST=1 for LAN scenarios. The
# shipped server (build.sh, Containerfile.server, package.sh) is built without it.
option(GVNET_TEST_ALLOW_HOST_OVERRIDE "Test-only host classification override" OFF)

# The server's default-on mapper parses hostile LAN input. Use the pinned 2.3.5 prefix when
# EXMBO_NET_DEPS_ROOT is given; otherwise accept a system miniupnpc only at API version 21
# (2.3.5) or newer. Never silently build against a distro version with the known minixml CVE.
if (DEFINED EXMBO_NET_DEPS_ROOT AND NOT EXMBO_NET_DEPS_ROOT STREQUAL "")
    list(PREPEND CMAKE_PREFIX_PATH "${EXMBO_NET_DEPS_ROOT}")
    find_path(MINIUPNPC_INCLUDE miniupnpc.h
              HINTS "${EXMBO_NET_DEPS_ROOT}/include" PATH_SUFFIXES miniupnpc NO_DEFAULT_PATH)
    find_library(MINIUPNPC_LIBRARY NAMES miniupnpc
                 HINTS "${EXMBO_NET_DEPS_ROOT}/lib" NO_DEFAULT_PATH)
else()
    find_path(MINIUPNPC_INCLUDE miniupnpc.h PATH_SUFFIXES miniupnpc)
    find_library(MINIUPNPC_LIBRARY NAMES miniupnpc)
endif()
if (NOT MINIUPNPC_INCLUDE OR NOT MINIUPNPC_LIBRARY)
    message(FATAL_ERROR
        "miniupnpc 2.3.5 is required for host UPnP mapping; pass -DEXMBO_NET_DEPS_ROOT=<pinned prefix> or install the -dev/-devel 2.3.5 package")
endif()
include(CheckCXXSourceCompiles)
unset(EXMBO_MINIUPNPC_2_3_5 CACHE)
set(CMAKE_REQUIRED_INCLUDES "${MINIUPNPC_INCLUDE}")
check_cxx_source_compiles("
#include <miniupnpc.h>
#if !defined(MINIUPNPC_API_VERSION) || MINIUPNPC_API_VERSION < 21
#error miniupnpc 2.3.5 or newer is required
#endif
int main() { return 0; }" EXMBO_MINIUPNPC_2_3_5)
unset(CMAKE_REQUIRED_INCLUDES)
if (NOT EXMBO_MINIUPNPC_2_3_5)
    message(FATAL_ERROR
        "miniupnpc ${MINIUPNPC_INCLUDE} is older than 2.3.5 (need MINIUPNPC_API_VERSION >= 21); use packaging/net-deps or install 2.3.5")
endif()

set(GVNET_SERVER_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/server/gvnet_server.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/server/platform.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/server/public_addr.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/server/upnp_map.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/core/libraries/network/net_upnp_bounds.cpp)
set(GVNET_PROTO ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/shadnet/shadnet.proto)
protobuf_generate_cpp(GVNET_PROTO_SRCS GVNET_PROTO_HDRS ${GVNET_PROTO})

if (TARGET protobuf::libprotobuf-lite)
    set(GVNET_PROTOBUF_LIB protobuf::libprotobuf-lite)
else()
    set(GVNET_PROTOBUF_LIB protobuf::libprotobuf)
endif()

function(gvnet_link_platform target)
    if (WIN32)
        # ws2_32: Winsock. advapi32: the status file DACL and SID helpers.
        # iphlpapi: GetAdaptersAddresses for LAN discovery and source subnets. shell32: the
        # native UTF-16 command line for non-ASCII file paths. bcrypt: the OS CSPRNG for the
        # per-process room-code hash key.
        target_link_libraries(${target} PRIVATE ws2_32 advapi32 iphlpapi shell32 bcrypt)
    endif()
endfunction()

add_executable(gvnet-server ${GVNET_SERVER_SOURCES} ${GVNET_PROTO_SRCS})
target_include_directories(gvnet-server PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${MINIUPNPC_INCLUDE}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/shim
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/shadps4)
target_link_libraries(gvnet-server PRIVATE ${GVNET_PROTOBUF_LIB} ${MINIUPNPC_LIBRARY})
if (WIN32)
    target_compile_definitions(gvnet-server PRIVATE MINIUPNP_STATICLIB)
endif()
gvnet_link_platform(gvnet-server)
if (GVNET_TEST_ALLOW_HOST_OVERRIDE)
    target_compile_definitions(gvnet-server PRIVATE GVNET_TEST_ALLOW_HOST_OVERRIDE)
endif()

add_executable(gvnet-public-addr-test
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/public_addr_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/server/public_addr.cpp)
target_include_directories(gvnet-public-addr-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/server)

add_executable(gvnet-p2p-policy-test
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/p2p_rewrite_policy_test.cpp)
target_include_directories(gvnet-p2p-policy-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/core/libraries/network)

add_executable(gvnet-p2p-handshake-test
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/p2p_handshake_policy_test.cpp)
target_include_directories(gvnet-p2p-handshake-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/core/libraries/network)

# Per-peer input-stream view (redundant-window coverage, gaps, duplicates) for net-diag.
add_executable(gvnet-p2p-input-window-test
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/p2p_input_window_test.cpp)
target_include_directories(gvnet-p2p-input-window-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/core/libraries/network)

add_executable(gvnet-p2p-relay-test
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/p2p_relay_policy_test.cpp)
target_include_directories(gvnet-p2p-relay-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/core/libraries/network)
target_compile_definitions(gvnet-p2p-relay-test PRIVATE EXMBO_TEST_NET)

add_executable(gvnet-p2p-relay-transport-test
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/p2p_relay_transport_test.cpp)
target_include_directories(gvnet-p2p-relay-transport-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/core/libraries/network)

# Real loopback UDP sockets, three members, A-B blocked: A -> C -> B with a stable endpoint.
add_executable(gvnet-p2p-relay-loopback
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/p2p_relay_loopback.cpp)
target_include_directories(gvnet-p2p-relay-loopback PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/core/libraries/network)
target_compile_definitions(gvnet-p2p-relay-loopback PRIVATE EXMBO_TEST_NET)

# Four-member room through the relay core with a fault-injecting in-process bus: port-0
# destination, symmetric-NAT source port, mid-session endpoint change, host departure.
add_executable(gvnet-p2p-relay-faults
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/p2p_relay_faults.cpp)
target_include_directories(gvnet-p2p-relay-faults PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/core/libraries/network)
target_compile_definitions(gvnet-p2p-relay-faults PRIVATE EXMBO_TEST_NET)

add_executable(gvnet-p2p-bind-test
    ${CMAKE_CURRENT_SOURCE_DIR}/../../tests/p2p_bind_policy_test.cpp)
target_include_directories(gvnet-p2p-bind-test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4/core/libraries/network)

add_executable(gvnet-platform-test
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/server/platform_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/server/platform.cpp)
gvnet_link_platform(gvnet-platform-test)

add_executable(gvnet-server-predicate-test
    ${GVNET_SERVER_SOURCES} ${GVNET_PROTO_SRCS})
target_include_directories(gvnet-server-predicate-test PRIVATE ${CMAKE_CURRENT_BINARY_DIR}
    ${MINIUPNPC_INCLUDE} ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/bbnet/shadps4
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/shim
    ${CMAKE_CURRENT_SOURCE_DIR}/../../gpu/shadps4)
target_compile_definitions(gvnet-server-predicate-test PRIVATE GVNET_TEST)
target_link_libraries(gvnet-server-predicate-test PRIVATE ${GVNET_PROTOBUF_LIB}
    ${MINIUPNPC_LIBRARY})
gvnet_link_platform(gvnet-server-predicate-test)

if (UNIX)
    # The existing plain-C protocol probe; useful against a Windows host from a
    # Linux client. It is POSIX-only, so it is not part of the Windows build.
    add_executable(shadnet-ping ${CMAKE_CURRENT_SOURCE_DIR}/../shadnet-ping.c)
endif()
