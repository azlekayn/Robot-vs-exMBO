#!/usr/bin/env python3
# Emits the lite-driver registry from the top-level messages in shadnet.proto.
import re
import sys

if len(sys.argv) != 2:
    sys.exit("usage: gen_proto_lite_registry.py shadnet.proto")

package = "shadnet"
depth = 0
names = []
with open(sys.argv[1], encoding="utf-8") as handle:
    for line in handle:
        stripped = line.strip()
        match = re.match(r"package\s+([A-Za-z_][A-Za-z0-9_]*)\s*;", stripped)
        if match:
            package = match.group(1)
        if depth == 0:
            match = re.match(r"message\s+([A-Za-z_][A-Za-z0-9_]*)\s*\{", stripped)
            if match:
                names.append(match.group(1))
        depth += line.count("{") - line.count("}")
        depth = max(depth, 0)

for name in names:
    print(f"ENTRY({package}, {name}),")
