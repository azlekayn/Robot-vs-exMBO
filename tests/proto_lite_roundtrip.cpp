// SPDX-License-Identifier: GPL-2.0-or-later
// Lite-runtime decode/re-serialize driver for the shadNet wire golden corpus.
//
// The shipping module/server are built with `optimize_for = LITE_RUNTIME` and therefore cannot
// use reflection. This driver links the same generated lite types as the shipping build, parses
// every corpus message and requires a byte-identical re-serialization. The full-protobuf
// proto_golden tool owns generation and semantic comparison; this proves the shipping runtime
// decodes and emits the same bytes.
//
// build: g++ ... tests/proto_lite_roundtrip.cpp $work/lite/shadnet.pb.cc <lite + absl>
// run:   proto-lite-roundtrip <corpus-dir> <manifest.tsv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "shadnet.pb.h"

namespace {

template <typename T>
bool RoundTrip(const std::string& bytes) {
    T message;
    if (!message.ParseFromString(bytes)) {
        return false;
    }
    return message.SerializeAsString() == bytes;
}

struct Entry {
    const char* name;
    bool (*check)(const std::string&);
};

#define ENTRY(ns, name) {#ns "." #name, &RoundTrip<ns::name>}

const Entry kEntries[] = {
#include "registry.inc"
};

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s <corpus-dir> <manifest.tsv>\n", argv[0]);
        return 2;
    }
    std::map<std::string, bool (*)(const std::string&)> by_name;
    for (const Entry& entry : kEntries) {
        by_name[entry.name] = entry.check;
    }

    std::ifstream manifest(argv[2]);
    if (!manifest) {
        std::fprintf(stderr, "cannot read %s\n", argv[2]);
        return 2;
    }

    std::size_t checked = 0;
    std::string line;
    while (std::getline(manifest, line)) {
        if (line.rfind("messages\t", 0) == 0) {
            continue;
        }
        const std::size_t tab = line.find('\t');
        const std::size_t tab2 = tab == std::string::npos ? tab : line.find('\t', tab + 1);
        if (tab == std::string::npos || tab2 == std::string::npos) {
            std::fprintf(stderr, "malformed manifest line: %s\n", line.c_str());
            return 1;
        }
        const std::string type = line.substr(0, tab);
        const std::string file = line.substr(tab2 + 1);
        const auto it = by_name.find(type);
        if (it == by_name.end()) {
            std::fprintf(stderr, "lite build has no generated type for %s\n", type.c_str());
            return 1;
        }
        std::ifstream input(std::string(argv[1]) + "/" + file, std::ios::binary);
        if (!input) {
            std::fprintf(stderr, "cannot read corpus file %s\n", file.c_str());
            return 1;
        }
        const std::string bytes((std::istreambuf_iterator<char>(input)),
                                std::istreambuf_iterator<char>());
        if (!it->second(bytes)) {
            std::fprintf(stderr, "lite round-trip mismatch: %s (%s)\n", type.c_str(),
                         file.c_str());
            return 1;
        }
        ++checked;
    }
    if (checked != sizeof(kEntries) / sizeof(kEntries[0])) {
        std::fprintf(stderr, "corpus covered %zu of %zu lite types\n", checked,
                     sizeof(kEntries) / sizeof(kEntries[0]));
        return 1;
    }
    std::printf("proto-lite-roundtrip: PASS (%zu messages)\n", checked);
    return 0;
}
