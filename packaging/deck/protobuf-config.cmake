# Minimal CMake package config for Ubuntu 24.04's protobuf package. The distro ships the
# libraries/tools but no protobuf-config.cmake; gpu/CMakeLists.txt asks for CONFIG mode.
# This file is installed into /usr/local/lib/cmake/protobuf/ by Containerfile.deck and is
# also passed explicitly as -DProtobuf_DIR for the portable build.
set(Protobuf_FOUND TRUE)
set(Protobuf_VERSION "3.21.12")
if(NOT TARGET protobuf::libprotobuf)
    add_library(protobuf::libprotobuf SHARED IMPORTED)
    set_target_properties(protobuf::libprotobuf PROPERTIES
        IMPORTED_LOCATION "/usr/lib/x86_64-linux-gnu/libprotobuf.so.32.0.12"
        IMPORTED_SONAME "libprotobuf.so.32"
        INTERFACE_INCLUDE_DIRECTORIES "/usr/include")
endif()
if(NOT TARGET protobuf::protoc)
    add_executable(protobuf::protoc IMPORTED)
    set_target_properties(protobuf::protoc PROPERTIES IMPORTED_LOCATION "/usr/bin/protoc")
endif()
