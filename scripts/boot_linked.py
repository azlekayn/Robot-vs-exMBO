"""One reader/writer layout for ``out/boot-linked.bin`` (the probe's linked image).

``prepare.py`` writes G3PROBE2, ``link_libc.py`` G3PROBE4 and ``link_modules.py`` the linked
image. The linked image has three versions: G3PROBE5 (before the native unwind tables), G3PROBE6
(with the executable's and each module's ``.eh_frame``/``.eh_frame_hdr`` values) and G3PROBE7 (with
each region's ``DT_FINI``, the proof that lets the RCP/RSQRT scanner tell data after the last code
from code the `.eh_frame` does not describe). Keep the writer and every reader here, so a version
bump cannot leave a reader behind.

The parser validates lengths and the image extent before returning anything; an unknown magic
names the supported versions instead of failing later with a confusing struct error.
"""
from __future__ import annotations

from dataclasses import dataclass
import struct

MAGIC5 = b'G3PROBE5'
MAGIC6 = b'G3PROBE6'
MAGIC7 = b'G3PROBE7'
CURRENT_MAGIC = MAGIC7
KNOWN_MAGICS = (MAGIC5, MAGIC6, MAGIC7)

HEADER = struct.Struct('<8s6Q')
PROCPARAM = struct.Struct('<Q')
TLS = struct.Struct('<4Q')
MODULE_COUNT = struct.Struct('<Q')
UNWIND = struct.Struct('<3Q')
DT_FINI = struct.Struct('<Q')
MODULE5 = struct.Struct('<7Q')
MODULE6 = struct.Struct('<10Q')
MODULE7 = struct.Struct('<11Q')
BINDING_COUNT = struct.Struct('<Q')
BINDING = struct.Struct('<3Q')
SEGMENT = struct.Struct('<3Q')
NAME_SIZE = 128
RELOCATION = struct.Struct('<QQqq')

MODULE5_FIELDS = ('base', 'size', 'init', 'tls_address', 'tls_memsz', 'tls_filesz', 'tls_module')
MODULE6_FIELDS = MODULE5_FIELDS + ('eh_frame', 'eh_frame_hdr', 'eh_frame_size')
MODULE7_FIELDS = MODULE6_FIELDS + ('dt_fini',)

MAX_MODULES = 64
MAX_SEGMENTS = 64
MAX_IMPORTS = 100_000
MAX_RELOCATIONS = 1_000_000
MAX_IMAGE = 512 * 1024 * 1024


class BootLinkedError(ValueError):
    """The file is not a linked image this build understands."""


@dataclass(frozen=True)
class Layout:
    magic: bytes
    size: int
    entry: int
    nsegments: int
    nrelocs: int
    nimports: int
    flags: int
    procparam: int
    tls: tuple[int, ...]
    unwind: tuple[int, ...] | None
    dt_fini: int | None
    modules: tuple[tuple[int, ...], ...]
    bindings_start: int
    nbindings: int
    segments_start: int
    names_start: int
    relocations_start: int
    image_start: int

    @property
    def version(self) -> int:
        return {MAGIC5: 5, MAGIC6: 6, MAGIC7: 7}[self.magic]


def _need(data: bytes, pos: int, size: int, source: str, what: str) -> None:
    if pos < 0 or size < 0 or pos + size > len(data):
        raise BootLinkedError(
            f'{source}: truncated while reading {what} (need {pos + size} bytes, have {len(data)})'
        )


def read_layout(data: bytes, source: str = 'boot-linked.bin') -> Layout:
    """The header and table offsets of a linked image, without copying the image."""
    if len(data) < HEADER.size:
        raise BootLinkedError(
            f'{source}: too short for a linked image ({len(data)} bytes, need at least {HEADER.size})'
        )
    magic, size, entry, nsegments, nrelocs, nimports, flags = HEADER.unpack_from(data, 0)
    if magic not in KNOWN_MAGICS:
        shown = magic.decode('ascii', 'backslashreplace').rstrip('\0')
        raise BootLinkedError(
            f'{source}: unknown linked-image version {shown!r}; expected '
            f'{MAGIC5.decode()}, {MAGIC6.decode()} or {MAGIC7.decode()} (run link_modules.py first)'
        )
    if not size or size > MAX_IMAGE:
        raise BootLinkedError(f'{source}: invalid image size {size}')
    if entry >= size:
        raise BootLinkedError(f'{source}: entry {entry:#x} is outside the image')
    if not 0 < nsegments <= MAX_SEGMENTS:
        raise BootLinkedError(f'{source}: invalid segment count {nsegments}')
    if nrelocs > MAX_RELOCATIONS:
        raise BootLinkedError(f'{source}: invalid relocation count {nrelocs}')
    if nimports > MAX_IMPORTS:
        raise BootLinkedError(f'{source}: invalid import count {nimports}')

    pos = HEADER.size
    _need(data, pos, PROCPARAM.size + TLS.size + MODULE_COUNT.size, source, 'the TLS/module header')
    procparam = PROCPARAM.unpack_from(data, pos)[0]
    pos += PROCPARAM.size
    tls = TLS.unpack_from(data, pos)
    pos += TLS.size
    nmodules = MODULE_COUNT.unpack_from(data, pos)[0]
    pos += MODULE_COUNT.size
    if nmodules > MAX_MODULES:
        raise BootLinkedError(f'{source}: invalid module count {nmodules}')

    module_struct = {MAGIC5: MODULE5, MAGIC6: MODULE6, MAGIC7: MODULE7}[magic]
    unwind = None
    dt_fini = None
    if magic in (MAGIC6, MAGIC7):
        _need(data, pos, UNWIND.size, source, 'the executable unwind table')
        unwind = UNWIND.unpack_from(data, pos)
        pos += UNWIND.size
    if magic == MAGIC7:
        _need(data, pos, DT_FINI.size, source, 'the executable DT_FINI')
        dt_fini = DT_FINI.unpack_from(data, pos)[0]
        pos += DT_FINI.size
    _need(data, pos, nmodules * module_struct.size, source, 'the module table')
    modules = tuple(
        module_struct.unpack_from(data, pos + i * module_struct.size) for i in range(nmodules)
    )
    pos += nmodules * module_struct.size

    _need(data, pos, BINDING_COUNT.size, source, 'the binding count')
    nbindings = BINDING_COUNT.unpack_from(data, pos)[0]
    pos += BINDING_COUNT.size
    if nbindings > nimports:
        raise BootLinkedError(f'{source}: {nbindings} bindings for {nimports} imports')
    _need(data, pos, nbindings * BINDING.size, source, 'the bindings')
    bindings_start = pos
    pos += nbindings * BINDING.size

    _need(data, pos, nsegments * SEGMENT.size, source, 'the segment table')
    segments_start = pos
    pos += nsegments * SEGMENT.size

    _need(data, pos, nimports * NAME_SIZE, source, 'the import names')
    names_start = pos
    pos += nimports * NAME_SIZE

    _need(data, pos, nrelocs * RELOCATION.size, source, 'the relocations')
    relocations_start = pos
    pos += nrelocs * RELOCATION.size

    _need(data, pos, size, source, 'the image')
    return Layout(magic, size, entry, nsegments, nrelocs, nimports, flags, procparam, tls,
                  unwind, dt_fini, modules, bindings_start, nbindings, segments_start, names_start,
                  relocations_start, pos)


@dataclass(frozen=True)
class BootLinked:
    layout: Layout
    modules: tuple[tuple[int, ...], ...]
    bindings: tuple[tuple[int, int, int], ...]
    segments: tuple[tuple[int, int, int], ...]
    names: tuple[str, ...]
    image: bytes

    @property
    def magic(self) -> bytes:
        return self.layout.magic

    @property
    def size(self) -> int:
        return self.layout.size

    @property
    def entry(self) -> int:
        return self.layout.entry


def read(data: bytes, source: str = 'boot-linked.bin') -> BootLinked:
    """Parse a linked image and copy its image bytes."""
    layout = read_layout(data, source)
    names = tuple(
        data[layout.names_start + i * NAME_SIZE:
             layout.names_start + (i + 1) * NAME_SIZE].split(b'\0', 1)[0].decode('utf-8', 'replace')
        for i in range(layout.nimports)
    )
    bindings = tuple(
        BINDING.unpack_from(data, layout.bindings_start + i * BINDING.size)
        for i in range(layout.nbindings)
    )
    segments = tuple(
        SEGMENT.unpack_from(data, layout.segments_start + i * SEGMENT.size)
        for i in range(layout.nsegments)
    )
    image = data[layout.image_start:layout.image_start + layout.size]
    return BootLinked(layout, layout.modules, bindings, segments, names, image)


def read_file(path) -> BootLinked:
    try:
        data = path.read_bytes()
    except OSError as error:
        raise BootLinkedError(f'{path}: {error}') from error
    return read(data, str(path))


def module_bases(data: bytes, source: str = 'boot-linked.bin') -> list[int]:
    """Module base addresses in the writer's order (link_modules.py's table)."""
    return [module[0] for module in read_layout(data, source).modules]


def segments_and_image(data: bytes, source: str = 'boot-linked.bin'):
    linked = read(data, source)
    return list(linked.segments), linked.image


def write_header(stream, *, size: int, entry: int, nsegments: int, nrelocs: int, nimports: int,
                 flags: int, procparam: int, tls, modules, unwind=None, dt_fini=None,
                 magic: bytes = CURRENT_MAGIC) -> None:
    """Write the header through the module table; link_modules.py and the tests share it.

    `dt_fini` is the executable's DT_FINI address (0 when its dynamic table has none); each
    module row carries its own as the last field of G3PROBE7.
    """
    if magic not in KNOWN_MAGICS:
        raise BootLinkedError(f'unknown linked-image version {magic!r}')
    if magic in (MAGIC6, MAGIC7) and unwind is None:
        raise BootLinkedError(f'{magic.decode()} needs the executable unwind values')
    if magic == MAGIC7 and dt_fini is None:
        raise BootLinkedError('G3PROBE7 needs the executable DT_FINI (0 when it has none)')
    rows = [tuple(module) for module in modules]
    fields = {MAGIC5: MODULE5_FIELDS, MAGIC6: MODULE6_FIELDS, MAGIC7: MODULE7_FIELDS}[magic]
    if any(len(row) != len(fields) for row in rows):
        raise BootLinkedError(f'{magic.decode()} modules need {len(fields)} fields each')
    stream.write(HEADER.pack(magic, size, entry, nsegments, nrelocs, nimports, flags))
    stream.write(PROCPARAM.pack(procparam))
    stream.write(TLS.pack(*tls))
    stream.write(MODULE_COUNT.pack(len(rows)))
    if magic in (MAGIC6, MAGIC7):
        stream.write(UNWIND.pack(*unwind))
    if magic == MAGIC7:
        stream.write(DT_FINI.pack(dt_fini))
    module_struct = {MAGIC5: MODULE5, MAGIC6: MODULE6, MAGIC7: MODULE7}[magic]
    for row in rows:
        stream.write(module_struct.pack(*row))
