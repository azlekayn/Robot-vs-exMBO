# Generated shadNet protobuf pair (checked in for Windows)

`shadnet.pb.cc`, `shadnet.pb.h` and the descriptor (hash only, binary) are generated from
`../shadps4/shadnet/shadnet.proto` by the **pinned protobuf 36.2 protoc** from
`packaging/net-deps` (same source tree as the static runtime). Windows consumes these files; it
never runs a Windows protoc.

Regenerate after changing the `.proto`:

```sh
.agent-work/net-deps/linux/bin/protoc -I gpu/bbnet/shadps4/shadnet \
    --cpp_out=gpu/bbnet/generated gpu/bbnet/shadps4/shadnet/shadnet.proto
.agent-work/net-deps/linux/bin/protoc -I gpu/bbnet/shadps4/shadnet \
    --descriptor_set_out=gpu/bbnet/generated/shadnet.desc --include_imports \
    gpu/bbnet/shadps4/shadnet/shadnet.proto
(cd gpu/bbnet/generated && sha256sum shadnet.pb.cc shadnet.pb.h > SHA256SUMS)
sha256sum gpu/bbnet/generated/shadnet.desc | awk '{print $1}' > gpu/bbnet/generated/shadnet.desc.sha256
```

`tests/run-proto-golden.sh` regenerates with the same protoc and fails if the checked-in pair
differs from the fresh output, or if the descriptor hash differs from `shadnet.desc.sha256`.
