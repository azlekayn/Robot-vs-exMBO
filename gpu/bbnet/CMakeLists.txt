# sanctuary online module: libexmbonet.so / exmbonet.dll, the PS4 network and PSN
# libraries with the shadNet client (shadp2p, a shadPS4 fork, GPL-2.0), loaded by the runtime only
# for online play (src/runtime_net_online.c). Its headers (include/) extend the port's shim for
# these libraries alone; on ELF everything is hidden and bound to itself (-Bsymbolic) except
# bbnet.h's calls, so its copies of shadPS4's kernel shims and symbol table never meet
# libexmbogpu's. On Windows the DLL exports only the three exmbonet_* functions via
# exmbonet.def.
#
# Dependencies come from the shared Linux+Windows manifest (packaging/net-deps); on Windows the
# caller passes -DEXMBO_NET_DEPS_ROOT. Both OSes use the same pinned manifest
# (packaging/net-deps); the OS shims stay OS-specific.

if (WIN32)
    set(SHADNET_PROTO_GEN "${CMAKE_CURRENT_SOURCE_DIR}/generated")
    set(SHADNET_PROTO_SOURCES "${SHADNET_PROTO_GEN}/shadnet.pb.cc")

    file(GLOB_RECURSE SANCTUARYNET_SOURCES CONFIGURE_DEPENDS shadps4/core/libraries/network/*.cpp
        shadps4/core/libraries/np/*.cpp shadps4/shadnet/*.cpp)
    list(FILTER SANCTUARYNET_SOURCES EXCLUDE REGEX
        "np_trophy|trophy_ui|np_sns_facebook_dialog|np_profile_dialog/|np_commerce/")

    # The exe's static exmbogpu cannot be resolved from the DLL: build the small common
    # support set into the DLL instead. Diag is bridged from the exe in patch 6.
    add_library(exmbonet_support STATIC
        ../shim/common/logging/log.cpp
        ../shim/common/assert.cpp
        ../shadps4/common/thread.cpp
        ../shadps4/common/error.cpp
        ../shadps4/common/string_util.cpp
        ../shadps4/common/path_util.cpp
        shadps4/shadnet/diag_bridge_win.cpp
        shadps4/shadnet/exmbonet_kernel_win.cpp)
    target_include_directories(exmbonet_support PRIVATE
        include shadps4 shadps4/shadnet "${SHADNET_PROTO_GEN}"
        ${CMAKE_CURRENT_SOURCE_DIR} ../shim ../shadps4 ../../src
        "${EXMBO_NET_DEPS_ROOT}/include")
    target_compile_definitions(exmbonet_support PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        FMT_HEADER_ONLY=1 MINIUPNP_STATICLIB
        # thread.cpp's crash hook is defined in exmbo.exe; a PE DLL cannot import it.
        EXMBO_NO_CRASH_THREAD_HOOK=1)

    add_library(exmbonet SHARED ${SANCTUARYNET_SOURCES} "${SHADNET_PROTO_SOURCES}"
        bbnet_glue.cpp "${CMAKE_CURRENT_SOURCE_DIR}/exmbonet.def"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../packaging/net-deps/wepoll/wepoll.c")
    if (TARGET protobuf::libprotobuf-lite)
        set(EXMBO_PROTOBUF_TARGET protobuf::libprotobuf-lite)
    else()
        set(EXMBO_PROTOBUF_TARGET protobuf::libprotobuf)
    endif()
    target_include_directories(exmbonet PRIVATE
        include shadps4 shadps4/shadnet "${SHADNET_PROTO_GEN}"
        ${CMAKE_CURRENT_SOURCE_DIR} ../shim ../shadps4 ../../src
        ../third_party/imgui ../third_party/httplib
        "${EXMBO_NET_DEPS_ROOT}/include" "${MINIUPNPC_INCLUDE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../packaging/net-deps/wepoll")
    target_compile_definitions(exmbonet PRIVATE BOOST_ASIO_STANDALONE NDEBUG
        CPPHTTPLIB_OPENSSL_SUPPORT CPPHTTPLIB_ZLIB_SUPPORT NOMINMAX WIN32_LEAN_AND_MEAN
        FMT_HEADER_ONLY=1 MINIUPNP_STATICLIB)
    target_compile_options(exmbonet PRIVATE -Wno-deprecated-declarations
        -Wno-missing-field-initializers)
    target_link_libraries(exmbonet PRIVATE exmbonet_support
        ${EXMBO_PROTOBUF_TARGET}
        OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB "${MINIUPNPC_LIBRARY}"
        Vulkan::Headers Boost::headers magic_enum::magic_enum
        ws2_32 iphlpapi bcrypt advapi32 crypt32 gdi32 user32 ole32 mswsock winpthread)
    set_target_properties(exmbonet PROPERTIES
        PREFIX "" OUTPUT_NAME "exmbonet"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/gpu"
        LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/exmbonet.def")

    # The Windows server uses the same pinned protobuf-lite source as the client.
    add_executable(gvnet-server server/gvnet_server.cpp server/platform.cpp
        server/public_addr.cpp server/upnp_map.cpp
        shadps4/core/libraries/network/net_upnp_bounds.cpp "${SHADNET_PROTO_SOURCES}")
    target_include_directories(gvnet-server PRIVATE "${SHADNET_PROTO_GEN}"
        "${EXMBO_NET_DEPS_ROOT}/include" "${MINIUPNPC_INCLUDE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/shadps4" "${CMAKE_CURRENT_SOURCE_DIR}/../shim"
        "${CMAKE_CURRENT_SOURCE_DIR}/../shadps4")
    target_compile_definitions(gvnet-server PRIVATE MINIUPNP_STATICLIB)
    target_link_libraries(gvnet-server PRIVATE ${EXMBO_PROTOBUF_TARGET} "${MINIUPNPC_LIBRARY}")
    if (WIN32)
        # platform.cpp: Winsock, DACL/SID, adapter enumeration, native UTF-16 argv, CSPRNG.
        target_link_libraries(gvnet-server PRIVATE ws2_32 advapi32 iphlpapi shell32 bcrypt)
    endif()
    set_target_properties(gvnet-server PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/gpu")

    # Headless Windows gate harness (patch 9): same ShadNet client sources and generated protocol
    # as the module, plus the load-DLL room/UDP/hostile cases. It is a test tool, not shipped.
    add_executable(win-net-harness EXCLUDE_FROM_ALL
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/win_net_harness.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/shadnet_elfinfo_init.cpp"
        shadps4/shadnet/client.cpp
        "${SHADNET_PROTO_SOURCES}")
    target_include_directories(win-net-harness PRIVATE
        include shadps4 shadps4/shadnet "${SHADNET_PROTO_GEN}"
        ${CMAKE_CURRENT_SOURCE_DIR} ../shim ../shadps4 ../../src
        "${EXMBO_NET_DEPS_ROOT}/include")
    target_compile_definitions(win-net-harness PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        FMT_HEADER_ONLY=1)
    target_link_libraries(win-net-harness PRIVATE exmbonet_support
        ${EXMBO_PROTOBUF_TARGET} ws2_32 iphlpapi)
    set_target_properties(win-net-harness PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/gpu")

    # W5c: the host mapper used by gvnet-server, against the same recording fake IGD. A short
    # lease/renew makes the gate see the renewal and the explicit delete.
    add_executable(win-net-upnp-map EXCLUDE_FROM_ALL
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/win_net_upnp_map.cpp"
        server/upnp_map.cpp server/public_addr.cpp
        shadps4/core/libraries/network/net_upnp_bounds.cpp)
    target_include_directories(win-net-upnp-map PRIVATE
        server shadps4 ../shim ../shadps4
        "${EXMBO_NET_DEPS_ROOT}/include" "${MINIUPNPC_INCLUDE}")
    target_compile_definitions(win-net-upnp-map PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        MINIUPNP_STATICLIB)
    target_link_libraries(win-net-upnp-map PRIVATE "${MINIUPNPC_LIBRARY}" ws2_32 iphlpapi)
    set_target_properties(win-net-upnp-map PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/gpu")

    # W5: the module's own UPnP client (not a reimplementation), so an off setting is proven to
    # skip discovery and an on setting is proven to reach a recording fake IGD.
    add_executable(win-net-upnp EXCLUDE_FROM_ALL
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/win_net_upnp.cpp"
        shadps4/core/libraries/network/net_upnp.cpp
        shadps4/core/libraries/network/net_upnp_bounds.cpp)
    target_include_directories(win-net-upnp PRIVATE
        include shadps4 shadps4/shadnet
        ${CMAKE_CURRENT_SOURCE_DIR} ../shim ../shadps4
        "${EXMBO_NET_DEPS_ROOT}/include" "${MINIUPNPC_INCLUDE}")
    target_compile_definitions(win-net-upnp PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        FMT_HEADER_ONLY=1 MINIUPNP_STATICLIB)
    target_link_libraries(win-net-upnp PRIVATE exmbonet_support
        "${MINIUPNPC_LIBRARY}" ws2_32 iphlpapi)
    set_target_properties(win-net-upnp PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/gpu")
else()
    # Linux reference build: unchanged until patch 0 (shared dependency manifest) re-baselines it.
    set(SHADNET_PROTO_OUT "${CMAKE_CURRENT_BINARY_DIR}/shadnet_proto_gen")
    file(MAKE_DIRECTORY "${SHADNET_PROTO_OUT}")
    add_custom_command(
        OUTPUT "${SHADNET_PROTO_OUT}/shadnet.pb.cc" "${SHADNET_PROTO_OUT}/shadnet.pb.h"
        COMMAND protobuf::protoc "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/shadps4/shadnet"
                "--cpp_out=${SHADNET_PROTO_OUT}" "${CMAKE_CURRENT_SOURCE_DIR}/shadps4/shadnet/shadnet.proto"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shadps4/shadnet/shadnet.proto")
    file(GLOB_RECURSE SANCTUARYNET_SOURCES CONFIGURE_DEPENDS shadps4/core/libraries/network/*.cpp
        shadps4/core/libraries/np/*.cpp shadps4/shadnet/*.cpp)
    # Trophies and the system dialogs stay in the C runtime; their shadPS4 versions need the
    # emulator's UI layers.
    list(FILTER SANCTUARYNET_SOURCES EXCLUDE REGEX
        "np_trophy|trophy_ui|np_sns_facebook_dialog|np_profile_dialog/|np_commerce/")

    add_library(exmbonet SHARED ${SANCTUARYNET_SOURCES} "${SHADNET_PROTO_OUT}/shadnet.pb.cc"
        bbnet_glue.cpp)
    # The module's own headers first, then the port's shim and shadPS4 (common/, logging).
    target_include_directories(exmbonet PRIVATE include shadps4 shadps4/shadnet "${SHADNET_PROTO_OUT}"
        ${CMAKE_CURRENT_SOURCE_DIR} ../shim ../shadps4 ../../src
        ../third_party/imgui ../third_party/httplib
        "${EXMBO_NET_DEPS_ROOT}/include")
    target_compile_definitions(exmbonet PRIVATE BOOST_ASIO_STANDALONE NDEBUG
        CPPHTTPLIB_OPENSSL_SUPPORT CPPHTTPLIB_ZLIB_SUPPORT FMT_HEADER_ONLY=1)
    target_compile_options(exmbonet PRIVATE -fvisibility=hidden -fvisibility-inlines-hidden
        -Wno-deprecated-declarations -Wno-missing-field-initializers)
    target_link_options(exmbonet PRIVATE -Wl,-Bsymbolic -Wl,--exclude-libs,ALL
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exmbonet.map)
    # libexmbogpu (already in the process) provides shadPS4's common code: logging, threads' names.
    set_target_properties(exmbonet PROPERTIES BUILD_RPATH "\$ORIGIN" INSTALL_RPATH "\$ORIGIN"
        # Use only the install RUNPATH: no build-tree or linked-library absolute paths. The
        # module is loaded from its install directory and the portable gate requires $ORIGIN.
        SKIP_BUILD_RPATH TRUE
        BUILD_WITH_INSTALL_RPATH TRUE
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}" # beside libexmbogpu.so, where the runtime looks
        LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/exmbonet.map")
    target_link_libraries(exmbonet PRIVATE exmbogpu protobuf::libprotobuf-lite
        OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB "${MINIUPNPC_LIBRARY}" Vulkan::Headers
        Boost::headers magic_enum::magic_enum)
    target_include_directories(exmbonet PRIVATE "${MINIUPNPC_INCLUDE}")

    # gvnet-server (server/gvnet_server.cpp): a small shadNet server for playing instances of the game
    # with each other on one computer or a LAN (matchmaking rooms and the players' addresses).
    add_executable(gvnet-server server/gvnet_server.cpp server/platform.cpp
        server/public_addr.cpp server/upnp_map.cpp
        shadps4/core/libraries/network/net_upnp_bounds.cpp "${SHADNET_PROTO_OUT}/shadnet.pb.cc")
    target_include_directories(gvnet-server PRIVATE "${SHADNET_PROTO_OUT}" "${MINIUPNPC_INCLUDE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/shadps4" "${CMAKE_CURRENT_SOURCE_DIR}/../shim"
        "${CMAKE_CURRENT_SOURCE_DIR}/../shadps4")
    target_compile_definitions(gvnet-server PRIVATE MINIUPNP_STATICLIB)
    target_link_libraries(gvnet-server PRIVATE protobuf::libprotobuf-lite "${MINIUPNPC_LIBRARY}")
    set_target_properties(gvnet-server PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

    # The server's predicate suite (tests/gvnet_server_test.cpp is #include'd at the end of
    # gvnet_server.cpp under GVNET_TEST; it defines main()). EXCLUDE_FROM_ALL so a normal build
    # does not pay for it; `build.sh --test` builds and runs it, so a green gate proves the
    # security filters, the one-room-list rules and the STUN binding predicates too. The Windows
    # server gets the same target from the standalone tools/gvnet-server project.
    add_executable(gvnet-server-predicate-test EXCLUDE_FROM_ALL
        server/gvnet_server.cpp server/platform.cpp
        server/public_addr.cpp server/upnp_map.cpp
        shadps4/core/libraries/network/net_upnp_bounds.cpp "${SHADNET_PROTO_OUT}/shadnet.pb.cc")
    target_include_directories(gvnet-server-predicate-test PRIVATE
        "${SHADNET_PROTO_OUT}" "${MINIUPNPC_INCLUDE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/shadps4" "${CMAKE_CURRENT_SOURCE_DIR}/../shim"
        "${CMAKE_CURRENT_SOURCE_DIR}/../shadps4")
    target_compile_definitions(gvnet-server-predicate-test PRIVATE MINIUPNP_STATICLIB GVNET_TEST)
    target_link_libraries(gvnet-server-predicate-test PRIVATE protobuf::libprotobuf-lite
        "${MINIUPNPC_LIBRARY}")
    set_target_properties(gvnet-server-predicate-test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()

# Keep the pinned dependency prefix out of the module's debug info/__FILE__ strings even when
# the caller supplies an absolute EXMBO_NET_DEPS_ROOT (e.g. a developer scratch prefix).
if (EXMBO_NET_DEPS_ROOT)
    target_compile_options(exmbonet PRIVATE
        "-ffile-prefix-map=${EXMBO_NET_DEPS_ROOT}=/opt/netdeps"
        "-fdebug-prefix-map=${EXMBO_NET_DEPS_ROOT}=/opt/netdeps"
        "-fmacro-prefix-map=${EXMBO_NET_DEPS_ROOT}=/opt/netdeps")
endif()

# Shared-dependency build info (patch 0). The TU static_asserts the pinned OpenSSL header and
# returns libcrypto's OPENSSL_VERSION_TEXT; --undefined keeps it in the module even with LTO and
# --exclude-libs, so the built .so/.dll carries the version string the package smoke test checks.
target_sources(exmbonet PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/net_deps_build_info.cpp")
target_link_options(exmbonet PRIVATE "-Wl,--undefined=sanctuary_net_deps_openssl_version")


# Test-only network hooks: a release build compiles the environment-driven pair block out.
if (TARGET exmbonet AND EXMBO_TEST_NET)
    target_compile_definitions(exmbonet PRIVATE EXMBO_TEST_NET)
endif()
