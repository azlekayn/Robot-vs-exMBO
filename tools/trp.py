#!/usr/bin/env python3
"""PS4 trophy package (TROPHY00.TRP) reader.

The update's pack is a plain container: a 0x60-byte header, a table of 64-byte names (the header's
BE u32 at 0x10 is the entry count, at 0x14 the name length), then the entries back to back. The
encrypted variant (some base-game packs) has random bytes from offset 0, and this tool says so
instead of guessing.

  trp.py list <file.trp>              names of the entries, in order
  trp.py extract <file.trp> <outdir>  writes every entry (icons end up as TROPnnn.PNG)

Icons are carved at their PNG signature: the pack stores them without an index we can trust, and a
PNG runs to the next signature (or the end of the file). Text (TROPCONF.ESFM) is encrypted even in
the plain pack; the launcher decrypts it at runtime with the user's trophy key and the game's NP
communication ID, so this tool only lists/extracts the container entries. It never prints a key.
"""
import sys
from pathlib import Path

PNG = b"\x89PNG\r\n\x1a\n"
HEADER = 0x60


def entries(data: bytes) -> list[str]:
    count = int.from_bytes(data[0x10:0x14], "big")
    name_len = int.from_bytes(data[0x14:0x18], "big") or 64
    if not 0 < count <= 512 or name_len > 256:
        raise ValueError("not a plain trophy package (the header is encrypted)")
    return [data[HEADER + i * name_len:HEADER + (i + 1) * name_len].split(b"\0")[0].decode()
            for i in range(count)]


def carve(data: bytes) -> list[tuple[str, int, int]]:
    """(name, offset, size) per icon, in name order: the icons start at the first PNG after the
    text entries, one after the other."""
    names = [n for n in entries(data) if n.upper().endswith(".PNG")]
    starts = []
    at = data.find(PNG)
    while at != -1 and len(starts) < len(names):
        starts.append(at)
        at = data.find(PNG, at + 1)
    out = []
    for i, name in enumerate(names):
        start = starts[i]
        end = starts[i + 1] if i + 1 < len(starts) else len(data)
        out.append((name, start, end - start))
    return out


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    data = Path(sys.argv[2]).read_bytes()
    try:
        if sys.argv[1] == "list":
            for name in entries(data):
                print(name)
        elif sys.argv[1] == "extract":
            out = Path(sys.argv[3])
            out.mkdir(parents=True, exist_ok=True)
            for name, start, size in carve(data):
                (out / name).write_bytes(data[start:start + size])
                print(f"{name}\t{size}")
        else:
            print(__doc__)
            return 2
    except (ValueError, IndexError) as error:
        print(f"{sys.argv[2]}: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
