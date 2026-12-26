"""Find the guest instructions whose result depends on the host CPU, and describe where to patch.

Two families:
  * MOVBE, LZCNT, BMI1, F16C: Haswell-only on Intel. A host without them gets one jmp per site
    into a stub that runs isa_emulate (src/isa_emulate.c).
  * RCPPS, RSQRTPS, RCPSS, RSQRTSS: the console's (AMD) approximations. Intel and AMD return
    different bits for the same input, so two players drift apart (#9, the desync checker). Their
    stubs compute the exact IEEE result instead (1/sqrt(s), 1/s from sqrtss/divss), which is
    identical on every host and within 1 ulp of the console (the game Newton-refines).

scan_segment decodes one executable segment with iced-x86 and classifies each site:
JMP (5+ bytes: a jump to a stub at the site), JMP_RELOCATE (shorter: the 5-byte jump also covers
the instruction after it, which moves into the stub), JMP_CHAIN (4 bytes followed by another
RCP/RSQRT site: the jump covers that site's first byte, so the stub chains into its stub),
INT3 (trapped at run time; the general instruction kinds only) or UNSUPPORTED (an encoding the
stubs cannot emulate). An RCP/RSQRT encoding is only code when the image's function table says so:
the .eh_frame records of the executable and of every linked module give each function's exact
[start, end) range, and the site has to sit on an instruction boundary of a decode from its
function's start. An encoding inside a function whose own decode never lands on it is data (an
operand, a constants table or padding the sweep walked into) and is left out of the table, because
a stub patched there would rewrite a value the game reads.

An encoding outside every FDE has no such proof (hand-written asm, thunks and static libraries
built without unwind tables have no .eh_frame records), so it is not called data either: it is
`unproven`. Nothing in this image can prove such a region is code — the entry point is one address,
the branch targets a sweep reports are invented by a sweep over data, and a decode from any start
runs through zero padding (`00 00` is `add [rax], al`) and lands on everything — so it is counted
in the header (`unproven`) and left out of the table.

G3PROBE7 adds one proof that is not a disassembly guess: each region's DT_FINI is the last code in
its text segment, so after decoding `.fini` to its `ret` and walking the 16-byte `jmp [rip+disp32]`
PLT cells that follow it, every remaining encoding in that region is data by the layout. The proof
census prints those bounds; with them the retail image's 20 encodings are data (0 unproven) and
the loader advertises exact FP instead of withholding it. The .eh_frame walk itself has to cover
its whole section: a record that runs past the end, an unknown CIE or a missing terminator makes
the table unavailable rather than silently shortening every later function.

Every encoding the sweep saw is counted in the header (`seen`), so the loader can check that each
one became a site, an unsupported site, data or unproven — none can silently vanish.

Usage: isa_rewrite.py out/boot-linked.bin --out out
Reads the G3PROBE7 image, scans its executable segments and writes
<out>/isa-rewrite.bin (format G3ISA4: HEADER, then one RECORD per site).
"""
import argparse
from dataclasses import dataclass
import hashlib
from pathlib import Path
import struct
import sys
from prepare import span
import boot_linked  # noqa: E402

try:
    import iced_x86
    from iced_x86 import Code, Decoder, FlowControl, Mnemonic, OpKind, Register, RegisterExt
except ImportError:
    iced_x86 = OpKind = Mnemonic = None   # main() says so

(KIND_MOVBE_LOAD, KIND_MOVBE_STORE, KIND_LZCNT, KIND_TZCNT, KIND_ANDN, KIND_BEXTR,
 KIND_BLSI, KIND_BLSMSK, KIND_BLSR, KIND_VCVTPH2PS, KIND_VCVTPS2PH,
 KIND_RCPPS, KIND_RSQRTPS, KIND_RCPSS, KIND_RSQRTSS) = range(1, 16)
MODE_JMP, MODE_JMP_RELOCATE, MODE_INT3, MODE_UNSUPPORTED, MODE_JMP_CHAIN, MODE_STUB_ONLY = range(6)
# How the instruction copied into a stub runs there: as decoded, with its RIP-relative
# displacement fixed, as a widened short branch, or with its wide branch displacement fixed.
(RELOC_VERBATIM, RELOC_IPREL, RELOC_JCC8, RELOC_JMP8, RELOC_REL32) = range(5)
NO_REG = 0xFF
MEM_NONE, MEM_DST, MEM_SRC = 0, 1, 2
HEADER = struct.Struct('<8sQ32sIIIII4x')                  # magic, image size, sha256, sites, unsupported, seen, data, unproven
RECORD = struct.Struct('<QBBBBBBBBBBBBBB2xq15sB15sx')    # mirrors IsaSite in the C loader
MAGIC = b'G3ISA4\0\0'
PLT_CELL = 16
SET_OF_KIND = {KIND_MOVBE_LOAD: 'MOVBE', KIND_MOVBE_STORE: 'MOVBE', KIND_LZCNT: 'LZCNT',
               KIND_TZCNT: 'BMI1', KIND_ANDN: 'BMI1', KIND_BEXTR: 'BMI1', KIND_BLSI: 'BMI1',
               KIND_BLSMSK: 'BMI1', KIND_BLSR: 'BMI1', KIND_VCVTPH2PS: 'F16C', KIND_VCVTPS2PH: 'F16C',
               KIND_RCPPS: 'FPEXACT', KIND_RSQRTPS: 'FPEXACT', KIND_RCPSS: 'FPEXACT',
               KIND_RSQRTSS: 'FPEXACT'}
FP_KINDS = (KIND_RCPPS, KIND_RSQRTPS, KIND_RCPSS, KIND_RSQRTSS)
VEX_MNEMONICS = ()   # filled in below: iced names the VEX forms VRCPPS, VRCPSS, VRSQRTPS, VRSQRTSS
SCALAR_KINDS = (KIND_RCPSS, KIND_RSQRTSS)
SET_NAMES = ('MOVBE', 'BMI1', 'LZCNT', 'F16C', 'FPEXACT')
JMP_BYTES = 5
IMMEDIATES = iced_x86 and (OpKind.IMMEDIATE8, OpKind.IMMEDIATE16, OpKind.IMMEDIATE32,
                           OpKind.IMMEDIATE64, OpKind.IMMEDIATE8_2ND)


@dataclass
class Site:
    offset: int
    length: int
    kind: int
    width: int
    mode: int
    dst: int
    src1: int       # source operand register; NO_REG when the source is the memory operand
    src2: int       # scalar VEX: where bits 127:32 come from (vvvv); legacy scalar: dst
    mem_slot: int   # 0 none, 1 dst, 2 src
    base: int
    index: int
    scale: int
    mem_flags: int  # bit 0: RIP-relative, disp is the absolute target
    disp: int
    original: bytes
    relocated: bytes
    reloc_kind: int = RELOC_VERBATIM   # how relocated[] runs in the stub
    reloc_disp_at: int = 0             # offset of its RIP-relative or relative displacement
    data: bool = False                 # inside an FDE, but the function's decode never lands here
    unproven: bool = False             # outside every FDE: neither proven code nor proven data


VEX_MNEMONICS = iced_x86 and (Mnemonic.VRCPPS, Mnemonic.VRCPSS, Mnemonic.VRSQRTPS, Mnemonic.VRSQRTSS)


def kind_of(ins):
    m = ins.mnemonic
    if m == Mnemonic.MOVBE:
        return KIND_MOVBE_LOAD if ins.op0_kind == OpKind.REGISTER else KIND_MOVBE_STORE
    return {Mnemonic.LZCNT: KIND_LZCNT, Mnemonic.TZCNT: KIND_TZCNT, Mnemonic.ANDN: KIND_ANDN,
            Mnemonic.BEXTR: KIND_BEXTR, Mnemonic.BLSI: KIND_BLSI, Mnemonic.BLSMSK: KIND_BLSMSK,
            Mnemonic.BLSR: KIND_BLSR, Mnemonic.VCVTPH2PS: KIND_VCVTPH2PS,
            Mnemonic.VCVTPS2PH: KIND_VCVTPS2PH, Mnemonic.RCPPS: KIND_RCPPS,
            Mnemonic.RSQRTPS: KIND_RSQRTPS, Mnemonic.RCPSS: KIND_RCPSS,
            Mnemonic.RSQRTSS: KIND_RSQRTSS, Mnemonic.VRCPPS: KIND_RCPPS,
            Mnemonic.VRSQRTPS: KIND_RSQRTPS, Mnemonic.VRCPSS: KIND_RCPSS,
            Mnemonic.VRSQRTSS: KIND_RSQRTSS}.get(m)


def register_number(reg):
    return NO_REG if reg == Register.NONE else RegisterExt.number(reg)


def memory_fields(ins, site):
    """Fills site's memory-operand fields from the instruction's memory operand; unsupported?"""
    unsupported = (ins.segment_prefix != Register.NONE or ins.has_lock_prefix
                   or any(r != Register.NONE and RegisterExt.size(r) != 8
                          for r in (ins.memory_base, ins.memory_index)))
    if ins.is_ip_rel_memory_operand:
        site.mem_flags, site.disp = 1, ins.ip_rel_memory_address
    else:
        site.base, site.index = register_number(ins.memory_base), register_number(ins.memory_index)
        site.scale = ins.memory_index_scale
        site.disp = ins.memory_displacement  # iced reports it as u64; the table stores int64
        site.disp -= (1 << 64) if site.disp >= 1 << 63 else 0
    return unsupported


def fp_site_of(ins, kind, original):
    """An RCP/RSQRT site: the destination, the source value, and the upper-bits register."""
    # width: lanes the stub computes (1 scalar, 4 = 128-bit, 8 = 256-bit); it must fit the
    # record's u8 width field, so it is not a bit count like the general kinds'.
    site = Site(ins.ip, ins.len, kind,
                1 if kind in SCALAR_KINDS else RegisterExt.size(ins.op0_register) // 4,
                0, register_number(ins.op0_register), NO_REG, NO_REG, 0, NO_REG, NO_REG, 0, 0, 0,
                original, b'')
    if ins.op_kind(ins.op_count - 1) == OpKind.MEMORY:
        site.mem_slot = MEM_SRC
        unsupported = memory_fields(ins, site)
    else:
        site.src1 = register_number(ins.op_register(ins.op_count - 1))
        unsupported = ins.segment_prefix != Register.NONE or ins.has_lock_prefix
    if kind in SCALAR_KINDS:
        # vrcpss/vrsqrtss: bits 127:32 come from operand 1 (vvvv); legacy rcpss/rsqrtss keep
        # the destination's. src2 = dst lets the stub use one merge form for both.
        site.src2 = register_number(ins.op_register(1)) if ins.mnemonic in VEX_MNEMONICS else site.dst
    site.mode = MODE_UNSUPPORTED if unsupported else MODE_JMP if ins.len >= JMP_BYTES else MODE_INT3
    return site


def site_of(ins, kind, original):
    """Operands in order fill dst, src1, src2; the memory operand leaves its slot NO_REG."""
    if kind in FP_KINDS:
        return fp_site_of(ins, kind, original)
    regs, mem_slot, width = [NO_REG] * 3, 0, 0
    for i in range(ins.op_count):
        if ins.op_kind(i) == OpKind.REGISTER:
            regs[i] = register_number(ins.op_register(i))
            width = width or RegisterExt.size(ins.op_register(i)) * 8
        elif ins.op_kind(i) == OpKind.MEMORY:
            mem_slot = 1 if i == 0 else 2
    if SET_OF_KIND[kind] == 'F16C':
        width = 0
    site = Site(ins.ip, ins.len, kind, width, 0, *regs, mem_slot, NO_REG, NO_REG, 0, 0, 0, original, b'')
    unsupported = SET_OF_KIND[kind] == 'F16C'
    if mem_slot:
        unsupported |= memory_fields(ins, site)
    site.mode = MODE_UNSUPPORTED if unsupported else MODE_JMP if ins.len >= JMP_BYTES else MODE_INT3
    return site


def is_plain(ins, end):
    """Candidate to be moved into a short site's stub for the general kinds (as they always were)."""
    return (ins.code != Code.INVALID and ins.flow_control == FlowControl.NEXT
            and not ins.is_ip_rel_memory_operand and not ins.has_rep_prefix
            and not ins.has_repne_prefix and kind_of(ins) is None and ins.next_ip <= end)


def copy_kind(ins):
    """How `ins` can run inside a stub: (RELOC_*, displacement offset), or None."""
    if ins.code == Code.INVALID or ins.has_rep_prefix or ins.has_repne_prefix:
        return None
    if ins.is_ip_rel_memory_operand:
        if any(ins.op_kind(i) in IMMEDIATES for i in range(ins.op_count)):
            return None           # the displacement would not be the last field
        if ins.len < 4:
            return None           # no room for a disp32 (never seen; the field would underflow)
        return RELOC_IPREL, ins.len - 4
    if ins.flow_control in (FlowControl.CONDITIONAL_BRANCH, FlowControl.UNCONDITIONAL_BRANCH,
                            FlowControl.CALL) and ins.op0_kind == OpKind.NEAR_BRANCH64:
        if ins.len == 2:
            return (RELOC_JCC8 if ins.flow_control == FlowControl.CONDITIONAL_BRANCH else RELOC_JMP8), 1
        if ins.len < 4:
            return None           # a 3-byte near branch does not exist; refuse instead of underflowing
        return RELOC_REL32, ins.len - 4
    if ins.flow_control in (FlowControl.NEXT, FlowControl.RETURN, FlowControl.INDIRECT_BRANCH,
                            FlowControl.INTERRUPT):
        return RELOC_VERBATIM, 0
    return None


# ---- the function table: .eh_frame records (CIE/FDE) of the executable and every module ----------

def _uleb(data, pos):
    value = shift = 0
    while True:
        byte = data[pos]
        pos += 1
        value |= (byte & 0x7f) << shift
        shift += 7
        if not byte & 0x80:
            return value, pos


def _sleb(data, pos):
    value = shift = 0
    while True:
        byte = data[pos]
        pos += 1
        value |= (byte & 0x7f) << shift
        shift += 7
        if not byte & 0x80:
            if byte & 0x40:
                value -= 1 << shift
            return value, pos


def _encoded(data, pos, encoding, where):
    """A DWARF EH pointer/value of `encoding` at `pos`; `where` is its own address (for pcrel)."""
    form, application = encoding & 0x0f, encoding & 0x70
    if form == 0x00:
        value, size = struct.unpack_from('<Q', data, pos)[0], 8
    elif form in (0x03, 0x0b):
        value = struct.unpack_from('<i' if form == 0x0b else '<I', data, pos)[0]
        size = 4
    elif form in (0x04, 0x0c):
        value = struct.unpack_from('<q' if form == 0x0c else '<Q', data, pos)[0]
        size = 8
    elif form == 0x02:
        value, size = struct.unpack_from('<H', data, pos)[0], 2
    elif form == 0x0a:
        value, size = struct.unpack_from('<H', data, pos)[0], 2
    elif form == 0x01:
        value, size = data[pos], 1
    elif form == 0x09:
        value, size = struct.unpack_from('<b', data, pos)[0], 1
    else:
        raise ValueError(f'unsupported .eh_frame encoding {encoding:#x}')
    if application == 0x10:                 # pcrel: relative to this field's own address
        value += where
    elif application == 0x30:               # datarel
        value += where
    elif application:
        raise ValueError(f'unsupported .eh_frame application {encoding:#x}')
    return value, pos + size


def eh_frame_ranges(image, at, size, base):
    """[start, end) image offsets of the functions in the .eh_frame at `at` (module at `base`).

    The walk must consume the whole section (a zero terminator, then padding at most): a record
    that runs past the end, an unknown CIE or a missing terminator raises, because the walk would
    otherwise stop early and every later function would silently lose its extent."""
    out, pos, end, cies = [], at, at + size, {}
    while pos + 4 <= end:
        length = struct.unpack_from('<I', image, pos)[0]
        if length == 0:
            break                           # the section's zero terminator
        if length == 0xffffffff:
            raise ValueError(f'.eh_frame at {at:#x}: 64-bit record lengths are not supported ({pos:#x})')
        record, stop = pos + 4, pos + 4 + length
        if stop > end:
            raise ValueError(f'.eh_frame at {at:#x}: the record at {pos:#x} runs past the section '
                             f'({stop:#x} > {end:#x})')
        cie_id = struct.unpack_from('<I', image, record)[0]
        if cie_id == 0:                     # CIE: keep its FDE pointer encoding
            try:
                p = record + 4
                version = image[p]
                aug_end = image.index(b'\0', p + 1, stop)
                aug = image[p + 1:aug_end].decode('ascii', 'replace')
                p = aug_end + 1
                _, p = _uleb(image, p)      # code alignment
                _, p = _sleb(image, p)      # data alignment
                _, p = (_uleb(image, p) if version >= 4 else (image[p], p + 1))   # return address register
                encoding = 0x1b
                if aug.startswith('z'):
                    p += 1                  # augmentation data length
                    for letter in aug[1:]:
                        if letter == 'R':
                            encoding = image[p]
                            p += 1
                        elif letter == 'L':
                            p += 1
                        elif letter == 'P':
                            pointer_encoding = image[p]
                            p += 1
                            _, p = _encoded(image, p, pointer_encoding, p - base)
                        elif letter != 'S':
                            break
            except (IndexError, ValueError, struct.error) as error:
                raise ValueError(f'.eh_frame at {at:#x}: malformed CIE at {pos:#x} ({error})') from None
            if p > stop:
                raise ValueError(f'.eh_frame at {at:#x}: CIE at {pos:#x} overruns its record')
            cies[pos] = encoding
        else:                               # FDE: the function it covers
            encoding = cies.get(record - cie_id)
            if encoding is None:
                raise ValueError(f'.eh_frame at {at:#x}: FDE at {record:#x} names an unknown CIE')
            try:
                start, p = _encoded(image, record + 4, encoding, record + 4 - base)
                span, p = _encoded(image, p, encoding & 0x0f, 0)
            except (IndexError, ValueError, struct.error) as error:
                raise ValueError(f'.eh_frame at {at:#x}: malformed FDE at {record:#x} ({error})') from None
            if p > stop:
                raise ValueError(f'.eh_frame at {at:#x}: FDE at {record:#x} overruns its record')
            out.append((base + start, base + start + span))
        pos = stop
    else:
        raise ValueError(f'.eh_frame at {at:#x}: no terminator in {size} bytes')
    if any(image[pos + 4:end]):
        raise ValueError(f'.eh_frame at {at:#x}: the walk stopped at {pos:#x} of {end:#x} and the rest is not padding')
    return out


def function_ranges(data):
    """[start, end) image offsets of every function in a G3PROBE6 image (empty without unwind)."""
    linked = boot_linked.read(data)
    layout = linked.layout
    if not layout.unwind:
        return []                           # G3PROBE5: no function table, so no proof either way
    ranges = []
    for base, eh_frame, eh_frame_size in [(0, layout.unwind[0], layout.unwind[2])] + [
            (row[0], row[7], row[9]) for row in layout.modules]:
        if eh_frame and eh_frame_size:
            ranges.extend(eh_frame_ranges(linked.image, eh_frame, eh_frame_size, base))
    return sorted(r for r in ranges if r[1] > r[0])


def decodes_onto(code, address, start, offset, stop):
    """True when a decode that starts at `start` lands exactly on `offset` (never past `stop`)."""
    pos = max(start, address)
    limit = min(stop, address + len(code))
    while pos <= offset < limit:
        if pos == offset:
            return True
        ins = next(iter(Decoder(64, code[pos - address:limit - address], ip=pos)))
        if ins.code == Code.INVALID or ins.len == 0:
            return False
        pos += ins.len
    return False


def at_instruction_boundary(code, address, offset, ranges):
    """True when a decode from the enclosing function's start lands exactly on `offset`."""
    enclosed = next((r for r in ranges if r[0] <= offset < r[1]), None)
    return enclosed is not None and decodes_onto(code, address, enclosed[0], offset, enclosed[1])


def scan_segment(code, address, ranges=(), bounds=()):
    """Sites of one executable segment loaded at address, in address order.

    `ranges` are the function extents (function_ranges) of the whole image; without them (a
    G3PROBE5 image has no function table) no RCP/RSQRT encoding can be proven code, so all of them
    are `unproven` and exact FP is never claimed for such a table.

    An encoding outside every FDE is `unproven`, not data: the image's entry point is one offset
    and the branch targets a sweep reports are invented by a sweep over a data region, while a
    decode from any start runs through zero padding (`00 00` is `add [rax], al`) and lands on
    everything, so neither disassembles a region into proof. G3PROBE7 adds one proof that does not
    come from disassembly: each region's `DT_FINI` is the last code in its text, so with `bounds`
    (code_bounds) an encoding at or after the end of `.fini` and its PLT is data by the layout."""
    if iced_x86 is None:
        raise RuntimeError('iced_x86 is not installed')
    end = address + len(code)
    sites, targets, short = [], set(), []
    pending = None   # a short site waiting for the instruction after it
    for ins in Decoder(64, code, ip=address):
        if ins.flow_control in (FlowControl.UNCONDITIONAL_BRANCH, FlowControl.CONDITIONAL_BRANCH,
                                FlowControl.CALL) and ins.op0_kind == OpKind.NEAR_BRANCH64:
            targets.add(ins.near_branch_target)
        if pending is not None:
            short.append((pending, ins))
        pending = None
        kind = kind_of(ins)
        if kind is None:
            continue
        site = site_of(ins, kind, code[ins.ip - address:ins.next_ip - address])
        sites.append(site)
        if site.mode == MODE_INT3:
            pending = site
    by_offset = {s.offset: s for s in sites}
    for site, ins in short:
        if ins.ip in targets:
            continue                                    # general kinds: int3 fallback
        if ins.ip in by_offset:
            continue                                    # handled below (chain) or left trapped
        if site.kind not in FP_KINDS:
            if not is_plain(ins, end) or site.length + ins.len < JMP_BYTES:
                continue
            site.mode, site.relocated = MODE_JMP_RELOCATE, code[ins.ip - address:ins.next_ip - address]
            continue
        copy = copy_kind(ins)
        if copy is None or site.length + ins.len < JMP_BYTES:
            continue
        site.mode, site.relocated = MODE_JMP_RELOCATE, code[ins.ip - address:ins.next_ip - address]
        site.reloc_kind, site.reloc_disp_at = copy
    for site in sites:
        # The jump's fifth byte lands on the next site's first byte. When that site is another
        # RCP/RSQRT site nothing branches to, the pair still patches: this site's stub chains
        # into the next site's stub, whose bytes are then never executed. A STUB_ONLY site is only
        # ever entered through the chain, so it carries no relocated instruction of its own: the
        # loader refuses a STUB_ONLY record with a relocation (and used to refuse the whole pair).
        partner = by_offset.get(site.offset + site.length)
        if (site.kind in FP_KINDS and site.mode == MODE_INT3 and partner is not None
                and partner.kind in FP_KINDS and partner.offset not in targets
                and partner.mode in (MODE_JMP, MODE_JMP_RELOCATE)
                and JMP_BYTES - site.length <= partner.length):
            site.mode, partner.mode = MODE_JMP_CHAIN, MODE_STUB_ONLY
            partner.relocated, partner.reloc_kind, partner.reloc_disp_at = b'', RELOC_VERBATIM, 0
    if ranges:
        # The sweep can walk into data and miss the code after it, so every function is decoded
        # from its own start as well; a site only it finds has no relocated successor (mode JMP,
        # or UNSUPPORTED when it is short), which is safe: it is never dropped.
        for start, stop in ranges:
            lo, hi = max(start, address), min(stop, end)
            if hi <= lo:
                continue
            for ins in Decoder(64, code[lo - address:hi - address], ip=lo):
                kind = kind_of(ins)
                if kind is None or ins.ip in by_offset:
                    continue
                site = site_of(ins, kind, code[ins.ip - address:ins.next_ip - address])
                if site.mode == MODE_INT3:
                    site.mode = MODE_UNSUPPORTED
                sites.append(site)
                by_offset[site.offset] = site
    for site in sites:
        if site.kind not in FP_KINDS:
            continue
        if not ranges:
            # No function table (G3PROBE5): nothing about this encoding can be proven.
            site.unproven, site.mode = True, MODE_UNSUPPORTED
        elif at_instruction_boundary(code, address, site.offset, ranges):
            pass                                    # a function's own decode lands here: code
        elif any(start <= site.offset < stop for start, stop in ranges):
            # Inside a function whose decode never lands here: an operand or embedded data.
            site.data, site.mode = True, MODE_UNSUPPORTED
        else:
            # Outside every FDE: data only when the region's DT_FINI/PLT bound proves no code can
            # be here (G3PROBE7), otherwise neither code nor data. Such an encoding is never
            # patched (a stub on a constant table would rewrite a value the game reads).
            if any(start <= site.offset < region_end and site.offset >= code_end
                   for start, region_end, code_end in bounds):
                site.data, site.mode = True, MODE_UNSUPPORTED
            else:
                site.unproven, site.mode = True, MODE_UNSUPPORTED
        if not (site.data or site.unproven) and site.mode == MODE_INT3:
            # A trapped RCP/RSQRT site cannot be emulated exactly (the trap path carries no XMM
            # state), so it must never be patched that way: fail loudly at load instead.
            site.mode = MODE_UNSUPPORTED
    return sorted(sites, key=lambda s: s.offset)


def code_bound(image, dt_fini, limit):
    """End of the code that starts at `dt_fini` (a region's DT_FINI), or 0 when unprovable.

    DT_FINI is the module's `.fini`, the last function in its text; the 16-byte `jmp [rip+disp32]`
    cells that follow (cc-padded) are its PLT. Decoding from DT_FINI to the first `ret` and walking
    those cells ends the code, so everything from there on is data by the layout - not by
    disassembly, which cannot prove a constant table is not code (FIX3 measured exactly this on the
    retail image: .fini ends at 0xb8f3fc and 944 cells end at 0xb92f00, .rodata's start)."""
    if iced_x86 is None:
        raise RuntimeError('iced_x86 is not installed')
    if not dt_fini or dt_fini >= min(limit, len(image)):
        return 0
    end = 0
    for ins in Decoder(64, image[dt_fini:min(limit, len(image))], ip=dt_fini):
        if ins.flow_control == FlowControl.RETURN:
            end = ins.next_ip
            break
    if not end:
        return 0
    pos = (end + 15) & ~15
    while pos + PLT_CELL <= min(limit, len(image)):
        if image[pos] != 0xff or image[pos + 1] != 0x25:
            break
        disp = struct.unpack_from('<i', image, pos + 2)[0]
        if not 0 <= pos + 6 + disp < len(image):
            break
        if any(byte not in (0xcc, 0x90) for byte in image[pos + 6:pos + PLT_CELL]):
            break
        pos += PLT_CELL
    return pos


def code_bounds(data):
    """[(region_start, region_end, code_end)] for every G3PROBE7 region whose DT_FINI proves where
    its code ends (code_bound); empty without the field (G3PROBE5/6) or when it proves nothing."""
    linked = boot_linked.read(data)
    layout = linked.layout
    if layout.version < 7:
        return []
    image = linked.image
    bounds = []
    first = layout.modules[0][0] if layout.modules else len(image)
    if layout.dt_fini:
        end = code_bound(image, layout.dt_fini, first)
        if end:
            bounds.append((0, first, end))
    for row in layout.modules:
        start, size, dt_fini = row[0], row[1], row[10]
        stop = min(start + size, len(image))
        if start <= dt_fini < stop:
            end = code_bound(image, dt_fini, stop)
            if end:
                bounds.append((start, stop, end))
    return bounds


def fde_coverage(ranges, segments):
    """(executable bytes, bytes inside an FDE) over the executable segments."""
    executable = covered = 0
    for address, size, flags in segments:
        if not flags & 1:
            continue
        stop = address + size
        executable += size
        pos = address
        for start, end in sorted(ranges):
            if end <= pos or start >= stop:
                continue
            lo, hi = max(start, address, pos), min(end, stop)
            if hi > lo:
                covered += hi - lo
                pos = hi
    return executable, covered


def read_boot_linked(data, source='boot-linked.bin'):
    """Segments (address, size, flags) and image of a G3PROBE5/6 file, in link_modules.py's order."""
    return boot_linked.segments_and_image(data, source)


def encode_table(image, sites):
    """The G3ISA4 file for `sites`: the data and unproven ones are counted, never written."""
    live = [s for s in sites if not s.data and not s.unproven]
    unsupported = sum(s.mode == MODE_UNSUPPORTED for s in live)
    table = [HEADER.pack(MAGIC, len(image), hashlib.sha256(image).digest(), len(live), unsupported,
                         sum(s.kind in FP_KINDS for s in sites), sum(s.data for s in sites),
                         sum(s.unproven for s in sites))]
    for s in sorted(live, key=lambda s: s.offset):   # the C loader rejects records out of order
        table.append(RECORD.pack(s.offset, s.length, s.kind, s.width, s.mode, s.dst, s.src1, s.src2, s.mem_slot,
                                 s.base, s.index, s.scale, s.mem_flags, s.reloc_kind, s.reloc_disp_at,
                                 s.disp, s.original, len(s.relocated), s.relocated))
    return b''.join(table)


def summary(sites):
    live = [s for s in sites if not s.data and not s.unproven]
    sets = [SET_OF_KIND[s.kind] for s in live]
    modes = [s.mode for s in live]
    per_set = ', '.join(f'{name} {sets.count(name)}' for name in SET_NAMES)
    return (f'ISA: {len(live)} sites ({per_set}); {modes.count(MODE_JMP_RELOCATE)} relocated, '
            f'{modes.count(MODE_INT3)} int3, {modes.count(MODE_UNSUPPORTED)} unsupported, '
            f'{modes.count(MODE_JMP_CHAIN)} chained, {sum(s.data for s in sites)} data')


def proof_line(sites, ranges, segments, bounds=()):
    """The proof census: how every RCP/RSQRT encoding the sweep saw was classified, how much of
    the executable segments the .eh_frame covers, and where each region's DT_FINI/PLT proof puts
    the end of its code (nothing there is `unproven` any more)."""
    fp = [s for s in sites if s.kind in FP_KINDS]
    data = sum(s.data for s in fp)
    unproven = sum(s.unproven for s in fp)
    executable, covered = fde_coverage(ranges, segments)
    ends = ', '.join(f'{end:#x}' for _, _, end in bounds) or 'none'
    return (f'ISA: proof: {len(fp)} RCP/RSQRT encodings = {len(fp) - data - unproven} code + '
            f'{data} data + {unproven} unproven; {len(ranges)} FDEs cover {covered} of '
            f'{executable} executable bytes; {len(bounds)} DT_FINI/PLT bounds end at {ends}')


def fixture_code():
    """Code behind tests/data/isa_fixture.bin, loaded by the C loader test."""
    return b''.join(bytes.fromhex(h) for h in (
        'c4e270f3c9',              # blsr ecx, ecx                 JMP
        '0f38f108', '90',          # movbe [rax], ecx; nop         JMP_RELOCATE
        'c4e270f7050c000000',      # bextr eax, [rip+0xc], ecx     JMP
        '66f30fbdc1',              # lzcnt ax, cx                  JMP
        'f3480fbcc1',              # tzcnt rax, rcx                JMP
        '0f38f108', 'ebfe',        # movbe [rax], ecx; jmp $       INT3
        'f30f53c1', '90',          # rcpss xmm0, xmm1; nop         FP: JMP_RELOCATE
        'c5fa52c1', '90',          # vrsqrtss xmm0,xmm0,xmm1; nop  FP: JMP_RELOCATE
        'c5f853548808',            # vrcpps xmm2, [rax+rcx*4+8]    FP: JMP (SIB operand)
        '0f523b', '31c0',          # rsqrtps xmm7, [rbx]; xor eax,eax  FP: JMP_RELOCATE
        'f30f53c1', '7402', '31c0',  # rcpss xmm0,xmm1; je +2; xor eax,eax  FP: JMP_RELOCATE, JCC8
        # A back-to-back RCP/RSQRT pair whose second site is itself a short branch's predecessor:
        # the first becomes JMP_CHAIN and the second STUB_ONLY. The STUB_ONLY record used to keep
        # the JCC8 relocation the pair pass demoted, and the loader refused the whole table.
        'f30f53c1',                # rcpss xmm0, xmm1              FP: JMP_CHAIN
        'c5fa52c1',                # vrsqrtss xmm0,xmm0,xmm1       FP: STUB_ONLY
        '7402', '31c0',            # je +2; xor eax,eax            (the demoted relocation)
        'c3'))                     # ret


def main(argv):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('boot', type=Path)
    p.add_argument('--out', type=Path, default=Path(__file__).resolve().parent.parent / 'out')
    a = p.parse_args(argv)
    try:
        if iced_x86 is None:
            raise RuntimeError('iced_x86 is not installed')
        data = a.boot.read_bytes()
        segments, image = read_boot_linked(data)
        ranges = function_ranges(data)
        bounds = code_bounds(data)
        sites = [site for address, size, flags in segments if flags & 1
                 for site in scan_segment(span(image, address, size), address, ranges, bounds)]
        (a.out / 'isa-rewrite.bin').write_bytes(encode_table(image, sites))
    except (OSError, ValueError, RuntimeError, IndexError, struct.error) as e:
        print(f'ISA: rewrite table unavailable ({e})')
        return 1
    print(summary(sites))
    print(proof_line(sites, ranges, segments, bounds))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
