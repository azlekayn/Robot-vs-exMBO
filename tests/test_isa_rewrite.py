"""Site discovery and classification for the Haswell instruction rewrite."""
from paths import ROOT
import contextlib
import hashlib
import io
import os
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path
import isa_rewrite
import boot_linked as boot

BLSR_ECX = bytes.fromhex('c4e270f3c9')          # blsr ecx, ecx            (5)
MOVBE_STORE = bytes.fromhex('0f38f108')          # movbe [rax], ecx         (4)
BEXTR_RIP = bytes.fromhex('c4e270f7050c000000')  # bextr eax, [rip+0xc], ecx (9)
LZCNT_AX = bytes.fromhex('66f30fbdc1')           # lzcnt ax, cx             (5)
TZCNT_RAX = bytes.fromhex('f3480fbcc1')          # tzcnt rax, rcx           (5)
NOP, RET, JMP_SELF = b'\x90', b'\xc3', bytes.fromhex('ebfe')
MOV_RIP = bytes.fromhex('8b0500000000')          # mov eax, [rip+0]         (6)
MOV_FS = bytes.fromhex('648b042500000000')       # mov eax, fs:[0]          (8): not a site


def function(span, address=0):
    """One function covering `span`: the function extents scan_segment needs for proof."""
    return [(address, address + len(span))]


@unittest.skipUnless(isa_rewrite.iced_x86, 'pip install iced-x86')
class ScanSegmentTests(unittest.TestCase):
    def test_blsr_is_a_jmp_site(self):
        s, = isa_rewrite.scan_segment(BLSR_ECX, 0x1000, function(BLSR_ECX, 0x1000))
        self.assertEqual((s.offset, s.length, s.kind, s.width, s.mode), (0x1000, 5, isa_rewrite.KIND_BLSR, 32, isa_rewrite.MODE_JMP))
        self.assertEqual((s.dst, s.src1, s.src2, s.mem_slot), (1, 1, isa_rewrite.NO_REG, 0))
        self.assertEqual((s.original, s.relocated), (BLSR_ECX, b''))

    def test_bextr_rip_relative_memory_source(self):
        s, = isa_rewrite.scan_segment(BEXTR_RIP, 0x1000, function(BEXTR_RIP, 0x1000))
        self.assertEqual((s.kind, s.width, s.dst, s.src1, s.src2, s.mem_slot), (isa_rewrite.KIND_BEXTR, 32, 0, isa_rewrite.NO_REG, 1, 2))
        self.assertEqual((s.base, s.index, s.mem_flags, s.disp), (isa_rewrite.NO_REG, isa_rewrite.NO_REG, 1, 0x1000 + 9 + 0xc))

    def test_sixteen_bit_lzcnt_and_sixty_four_bit_tzcnt(self):
        code = LZCNT_AX + TZCNT_RAX
        a, b = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((a.kind, a.width, a.length), (isa_rewrite.KIND_LZCNT, 16, 5))
        self.assertEqual((b.kind, b.width, b.dst, b.src1), (isa_rewrite.KIND_TZCNT, 64, 0, 1))

    def test_four_byte_store_relocates_a_plain_next_instruction(self):
        code = MOVBE_STORE + NOP + RET
        s, = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((s.kind, s.mode, s.mem_slot, s.base, s.dst, s.src1), (isa_rewrite.KIND_MOVBE_STORE, isa_rewrite.MODE_JMP_RELOCATE, 1, 0, isa_rewrite.NO_REG, 1))
        self.assertEqual(s.relocated, NOP)

    def test_four_byte_site_falls_back_to_int3(self):
        for tail in (JMP_SELF, MOV_RIP, BLSR_ECX, b''):       # branch, RIP-relative, another site, end of segment
            code = MOVBE_STORE + tail
            s = isa_rewrite.scan_segment(code, 0, function(code))[0]
            self.assertEqual((s.mode, s.relocated), (isa_rewrite.MODE_INT3, b''), tail.hex())

    def test_next_instruction_that_is_a_branch_target_blocks_relocation(self):
        code = bytes.fromhex('eb04') + MOVBE_STORE + NOP + RET   # jmp +4 lands on the nop
        s = [site for site in isa_rewrite.scan_segment(code, 0, function(code)) if site.kind == isa_rewrite.KIND_MOVBE_STORE][0]
        self.assertEqual(s.mode, isa_rewrite.MODE_INT3)

    def test_unsupported_encodings(self):
        for code, why in ((b'\x64' + BEXTR_RIP, 'segment prefix'), (b'\x67' + MOVBE_STORE, '32-bit address'),
                          (bytes.fromhex('c4e2791310'), 'vcvtph2ps xmm2, [rax]')):
            code += RET
            s, = isa_rewrite.scan_segment(code, 0, function(code))
            self.assertEqual(s.mode, isa_rewrite.MODE_UNSUPPORTED, why)
        code = bytes.fromhex('c4e2791310') + RET
        self.assertEqual(isa_rewrite.scan_segment(code, 0, function(code))[0].kind, isa_rewrite.KIND_VCVTPH2PS)

    def test_negative_displacement_is_signed(self):
        code = bytes.fromhex('0f38f048f8')
        s, = isa_rewrite.scan_segment(code, 0, function(code))   # movbe ecx, [rax-8]
        self.assertEqual((s.kind, s.disp, s.base, s.mem_slot), (isa_rewrite.KIND_MOVBE_LOAD, -8, 0, 2))

    def test_sib_memory_operand(self):
        code = bytes.fromhex('c4e2e0f2449108')
        s, = isa_rewrite.scan_segment(code, 0, function(code))   # andn rax, rbx, [rcx+rdx*4+8]
        self.assertEqual((s.kind, s.width, s.dst, s.src1, s.src2, s.mem_slot), (isa_rewrite.KIND_ANDN, 64, 0, 3, isa_rewrite.NO_REG, 2))
        self.assertEqual((s.base, s.index, s.scale, s.mem_flags, s.disp), (1, 2, 4, 0, 8))

    def test_non_sites_are_ignored(self):
        code = MOV_FS + RET
        self.assertEqual(isa_rewrite.scan_segment(code, 0, function(code)), [])


RCPSS_XMM0_XMM1 = bytes.fromhex('f30f53c1')        # rcpss xmm0, xmm1              (4)
VRSQRTSS = bytes.fromhex('c5fa52c1')                # vrsqrtss xmm0, xmm0, xmm1     (4)
VRCPPS_SIB = bytes.fromhex('c5f853548808')          # vrcpps xmm2, [rax+rcx*4+8]    (6)
VRSQRTPS_YMM = bytes.fromhex('c5fc52ca')            # vrsqrtps ymm1, ymm2           (4)
RSQRTPS_MEM = bytes.fromhex('0f523b')               # rsqrtps xmm7, [rbx]           (3)
NOP2 = bytes.fromhex('31c0')                        # xor eax, eax                  (2)
JCC8 = bytes.fromhex('7402')                        # je +2                         (2)
JMP8 = bytes.fromhex('eb02')                        # jmp +2                        (2)
REL32 = bytes.fromhex('e900000000')                 # jmp +0                        (5)


@unittest.skipUnless(isa_rewrite.iced_x86, 'pip install iced-x86')
class RcpRsqrtSiteTests(unittest.TestCase):
    """The console's approximations (#9): what the stub needs to reproduce them exactly."""

    def test_scalar_site_keeps_the_destination_and_upper_bits(self):
        code = RCPSS_XMM0_XMM1 + NOP2
        s, = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((s.kind, s.width, s.dst, s.src1, s.src2, s.mem_slot),
                         (isa_rewrite.KIND_RCPSS, 1, 0, 1, 0, 0))

    def test_vex_scalar_names_the_upper_bits_register(self):
        code = bytes.fromhex('c5f252c2') + NOP2   # vrsqrtss xmm0, xmm1, xmm2
        s, = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((s.kind, s.width, s.dst, s.src1, s.src2), (isa_rewrite.KIND_RSQRTSS, 1, 0, 2, 1))

    def test_packed_sites_carry_lanes_and_the_memory_operand(self):
        code = VRCPPS_SIB + VRSQRTPS_YMM
        a, b = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((a.kind, a.width, a.dst, a.src1, a.mem_slot), (isa_rewrite.KIND_RCPPS, 4, 2, isa_rewrite.NO_REG, 2))
        self.assertEqual((a.base, a.index, a.scale, a.disp), (0, 1, 4, 8))
        self.assertEqual((b.kind, b.width, b.dst, b.src1), (isa_rewrite.KIND_RSQRTPS, 8, 1, 2))

    def test_short_site_relocates_the_instruction_after_it(self):
        code = RSQRTPS_MEM + NOP2
        s, = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((s.mode, s.width, s.relocated, s.reloc_kind), (isa_rewrite.MODE_JMP_RELOCATE, 4, NOP2, isa_rewrite.RELOC_VERBATIM))

    def test_rip_relative_successor_gets_an_address_fixup(self):
        code = RCPSS_XMM0_XMM1 + MOV_RIP   # rcpss; mov eax, [rip+0]
        s, = isa_rewrite.scan_segment(code, 0x100, function(code, 0x100))
        self.assertEqual((s.mode, s.reloc_kind, s.reloc_disp_at), (isa_rewrite.MODE_JMP_RELOCATE, isa_rewrite.RELOC_IPREL, 2))

    def test_short_branch_successor_is_widened(self):
        for branch, kind in ((JCC8, isa_rewrite.RELOC_JCC8), (JMP8, isa_rewrite.RELOC_JMP8)):
            code = RCPSS_XMM0_XMM1 + branch + NOP2
            s, = isa_rewrite.scan_segment(code, 0, function(code))
            self.assertEqual((s.mode, s.reloc_kind, s.reloc_disp_at), (isa_rewrite.MODE_JMP_RELOCATE, kind, 1))
            self.assertEqual(s.relocated, branch)

    def test_wide_branch_successor_gets_a_rel32_fixup(self):
        code = RCPSS_XMM0_XMM1 + REL32
        s, = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((s.mode, s.reloc_kind, s.reloc_disp_at), (isa_rewrite.MODE_JMP_RELOCATE, isa_rewrite.RELOC_REL32, 1))

    def test_next_site_chains_instead_of_being_trapped(self):
        code = RSQRTPS_MEM + VRSQRTSS + NOP + RET
        a, b = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((a.mode, b.mode), (isa_rewrite.MODE_JMP_CHAIN, isa_rewrite.MODE_STUB_ONLY))

    def test_a_chained_partner_drops_the_relocation_it_was_demoted_with(self):
        # vrcpss; vrsqrtss; je +2: the pair chains (first JMP_CHAIN, second STUB_ONLY) and the
        # second site is itself the predecessor of a short branch. A STUB_ONLY site is only ever
        # entered through the chain, so it keeps no relocation — the loader refused the whole
        # table when it did (relocation => JMP_RELOCATE), which was finding 1 again.
        code = RCPSS_XMM0_XMM1 + VRSQRTSS + JCC8 + NOP2
        a, b = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((a.mode, b.mode), (isa_rewrite.MODE_JMP_CHAIN, isa_rewrite.MODE_STUB_ONLY))
        self.assertEqual((b.relocated, b.reloc_kind, b.reloc_disp_at), (b'', isa_rewrite.RELOC_VERBATIM, 0))
        # The same pair with a wide branch and with a RIP-relative successor: the demotion always
        # clears the copy, whichever fixup the scanner had chosen for the partner.
        for successor, kind in ((REL32, isa_rewrite.RELOC_REL32), (MOV_RIP, isa_rewrite.RELOC_IPREL)):
            code = RCPSS_XMM0_XMM1 + VRSQRTSS + successor
            a, b = isa_rewrite.scan_segment(code, 0, function(code))
            self.assertEqual((a.mode, b.mode, b.reloc_kind, b.relocated),
                             (isa_rewrite.MODE_JMP_CHAIN, isa_rewrite.MODE_STUB_ONLY, isa_rewrite.RELOC_VERBATIM, b''), kind)

    def test_a_site_that_cannot_be_rewritten_is_refused_not_trapped(self):
        code = RSQRTPS_MEM + b'\x90' + RET   # 1-byte successor
        s, = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual(s.mode, isa_rewrite.MODE_UNSUPPORTED)

    def test_an_encoding_off_its_function_boundary_is_data(self):
        # Only the function table decides: an RCP/RSQRT encoding the enclosing function's own
        # decode never lands on is a value inside an instruction or a data table (R3 pass-3). The
        # sweep (from 0) reaches 0x12 as `rsqrtps`; the function at 0x11 decodes `c0 0f 52` there
        # (`ror byte [rdi], 0x52`), so the encoding is an operand, not code.
        code = bytearray(0x30)
        code[0x11:0x15] = bytes.fromhex('c00f523b')   # 0x11 c0 0f 52 3b: rsqrtps at 0x12
        code[0x10] = 0x31
        code[0x11] = 0xc0
        code[0x12:0x15] = bytes.fromhex('0f523b')
        frame = eh_frame([(0x11, 0x10)], len(code))
        image = bytes(code) + frame
        data = boot_linked([(image, len(image), 5)], unwind=(len(code), 0, len(frame)))
        ranges = isa_rewrite.function_ranges(data)
        self.assertEqual(ranges, [(0x11, 0x21)])
        sites = isa_rewrite.scan_segment(bytes(code), 0, ranges)
        self.assertEqual([(s.offset, s.data, s.unproven, s.mode) for s in sites],
                         [(0x12, True, False, isa_rewrite.MODE_UNSUPPORTED)])
        self.assertIn('1 data', isa_rewrite.summary(sites))
        self.assertIn('1 data + 0 unproven', isa_rewrite.proof_line(sites, ranges, [(0, len(image), 5)]))

    def test_an_encoding_outside_every_function_is_unproven_not_data(self):
        # Finding 4: a site outside every FDE used to become `data`, and data is trusted, so live
        # code without an FDE (hand-written asm, a thunk, -fno-unwind-tables) vanished silently.
        code = (bytes(0x10) + RSQRTPS_MEM + NOP2 + b'\xc3'
                + bytes(0x40 - 0x16) + RSQRTPS_MEM + NOP2 + bytes(0x40))
        frame = eh_frame([(0x10, 6)], len(code))
        image = code + frame
        data = boot_linked([(image, len(image), 5)], unwind=(len(code), 0, len(frame)))
        ranges = isa_rewrite.function_ranges(data)
        sites = isa_rewrite.scan_segment(code, 0, ranges)
        self.assertEqual([(s.offset, s.data, s.unproven) for s in sites],
                         [(0x10, False, False), (0x40, False, True)])
        self.assertIn('0 data + 1 unproven', isa_rewrite.proof_line(sites, ranges, [(0, len(image), 5)]))

    def test_a_known_start_does_not_prove_an_encoding_outside_the_function_table(self):
        # Data padding decodes cleanly, so "disassemble from a known start" is not a proof: a
        # decode runs from the nearest FDE start (0x10) through the zero padding and lands exactly
        # on 0x40. The image's entry point is one more offset and proves nothing either, so the
        # encoding stays unproven and the loader withholds exact FP for the table.
        code = (bytes(0x10) + RSQRTPS_MEM + NOP2 + b'\xc3'
                + bytes(0x40 - 0x16) + RSQRTPS_MEM + NOP2 + bytes(0x40))
        frame = eh_frame([(0x10, 6)], len(code))
        image = code + frame
        data = boot_linked([(image, len(image), 5)], unwind=(len(code), 0, len(frame)), entry=0x40)
        ranges = isa_rewrite.function_ranges(data)
        sites = isa_rewrite.scan_segment(code, 0, ranges)
        self.assertEqual([(s.offset, s.data, s.unproven) for s in sites],
                         [(0x10, False, False), (0x40, False, True)])

    def test_without_a_function_table_every_fp_encoding_is_unproven(self):
        # G3PROBE5 has no unwind info: nothing can be proven, so no exact FP is ever claimed.
        code = RCPSS_XMM0_XMM1 + NOP2 + BLSR_ECX + RET
        sites = isa_rewrite.scan_segment(code, 0)
        self.assertEqual([(s.kind, s.unproven, s.mode) for s in sites],
                         [(isa_rewrite.KIND_RCPSS, True, isa_rewrite.MODE_UNSUPPORTED),
                          (isa_rewrite.KIND_BLSR, False, isa_rewrite.MODE_JMP)])

    def test_the_general_kinds_are_unchanged(self):
        code = BLSR_ECX + NOP + RET
        s, = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual((s.mode, s.width), (isa_rewrite.MODE_JMP, 32))


def eh_frame(ranges, address=0):
    """A .eh_frame with one CIE (zR, pcrel sdata4) and one FDE per (start, size) pair; the
    FDE pointers are relative to `address`, the section's own address in the image."""
    body = b'\x01zR\0\x01\x78\x10\x01\x1b\x0c\x07\x08'
    out = struct.pack('<II', len(body) + 4, 0) + body
    for start, size in ranges:
        record = address + len(out)                    # where this FDE's length field starts
        body = struct.pack('<ii', start - record - 8, size)
        out += struct.pack('<II', len(body) + 4, record + 4 - address) + body
    return out + b'\0\0\0\0'                           # the section's zero terminator


def boot_linked(segments, unwind=(0, 0, 0), entry=0, magic=boot.CURRENT_MAGIC, dt_fini=0):
    """Fake linked image as link_modules.py writes it: (code, size, flags) segments laid out from
    address 0, no modules, bindings, names or relocations. G3PROBE7 by default; `dt_fini` is the
    executable's DT_FINI (0 = no proof), `magic=boot.MAGIC6` builds the older image without it."""
    image = b''.join(code.ljust(size, b'\0') for code, size, flags in segments)
    table, address = [], 0
    for code, size, flags in segments:
        table.append((address, size, flags))
        address += size
    out = io.BytesIO()
    boot.write_header(out, size=len(image), entry=entry, nsegments=len(table), nrelocs=0,
                      nimports=0, flags=1, procparam=0, tls=(0, 0, 0, 0), modules=[], unwind=unwind,
                      dt_fini=dt_fini, magic=magic)
    out.write(boot.BINDING_COUNT.pack(0))
    for segment in table:
        out.write(boot.SEGMENT.pack(*segment))
    out.write(image)
    return out.getvalue()


def run_main(argv):
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        code = isa_rewrite.main(argv)
    return code, out.getvalue()


def plt_cell(disp=0):
    """One 16-byte PLT cell: `jmp [rip+disp32]` then cc padding (what the real image has)."""
    return bytes.fromhex('ff25') + struct.pack('<i', disp) + b'\xcc' * 10


@unittest.skipUnless(isa_rewrite.iced_x86, 'pip install iced-x86')
class CodeBoundsTests(unittest.TestCase):
    """G3PROBE7's DT_FINI/PLT bound: the one proof that is not a disassembly guess."""

    def image(self):
        code = bytearray(0x50)
        code[0x0f] = 0xc3                    # the only function, [0x00, 0x10)
        code[0x10] = 0xc3                    # .fini: one ret, DT_FINI points here
        code[0x20:0x30] = plt_cell(0)        # two PLT cells ...
        code[0x30:0x40] = plt_cell(0)
        code[0x40:0x43] = RSQRTPS_MEM        # an encoding in the data after the PLT
        frame = eh_frame([(0, 0x10)], len(code))
        return bytes(code) + frame


    def test_the_bound_is_the_end_of_fini_plus_its_plt_cells(self):
        image = self.image()
        self.assertEqual(isa_rewrite.code_bound(image, 0x10, len(image)), 0x40)
        # Without DT_FINI, or with one that is not code, nothing is proven.
        self.assertEqual(isa_rewrite.code_bound(image, 0, len(image)), 0)
        self.assertEqual(isa_rewrite.code_bound(image, 0x50, len(image)), 0)

    def test_g3probe7_proves_an_outside_fde_encoding_is_data(self):
        image = self.image()
        seven = boot_linked([(image, len(image), 5)], unwind=(0x50, 0, len(image) - 0x50),
                            dt_fini=0x10)
        bounds = isa_rewrite.code_bounds(seven)
        self.assertEqual(bounds, [(0, len(image), 0x40)])
        ranges = isa_rewrite.function_ranges(seven)
        sites = isa_rewrite.scan_segment(image, 0, ranges, bounds)
        self.assertEqual([(s.offset, s.data, s.unproven, s.mode) for s in sites if s.kind in isa_rewrite.FP_KINDS],
                         [(0x40, True, False, isa_rewrite.MODE_UNSUPPORTED)])
        self.assertIn('1 data + 0 unproven', isa_rewrite.proof_line(sites, ranges, [(0, len(image), 5)], bounds))
        self.assertIn('1 DT_FINI/PLT bounds end at 0x40',
                      isa_rewrite.proof_line(sites, ranges, [(0, len(image), 5)], bounds))

    def test_g3probe6_still_calls_the_same_encoding_unproven(self):
        image = self.image()
        six = boot_linked([(image, len(image), 5)], unwind=(0x50, 0, len(image) - 0x50),
                          magic=boot.MAGIC6)
        self.assertEqual(isa_rewrite.code_bounds(six), [])
        ranges = isa_rewrite.function_ranges(six)
        sites = isa_rewrite.scan_segment(image, 0, ranges)
        self.assertEqual([(s.offset, s.data, s.unproven) for s in sites if s.kind in isa_rewrite.FP_KINDS],
                         [(0x40, False, True)])

    def test_a_bound_never_covers_code_inside_a_function(self):
        # An encoding at or after the bound but INSIDE an FDE is still code: the FDE check runs
        # first, and a bound only classifies encodings no function describes.
        image = self.image()
        seven = boot_linked([(image, len(image), 5)], unwind=(0x50, 0, len(image) - 0x50), dt_fini=0x10)
        bounds = isa_rewrite.code_bounds(seven)
        sites = isa_rewrite.scan_segment(image, 0, [(0, 0x50)], bounds)
        site = next(s for s in sites if s.kind in isa_rewrite.FP_KINDS)
        self.assertFalse(site.data or site.unproven, 'inside an FDE, the encoding is code again')


class ReadBootLinkedTests(unittest.TestCase):
    def test_read_boot_linked_returns_segments_and_image(self):
        data = boot_linked([(BLSR_ECX + RET, 0x1000, 5), (b'data', 0x2000, 6)])
        segments, image = isa_rewrite.read_boot_linked(data)
        self.assertEqual(segments, [(0, 0x1000, 5), (0x1000, 0x2000, 6)])
        self.assertEqual(len(image), 0x3000)
        self.assertEqual((image[:6], image[0x1000:0x1004]), (BLSR_ECX + RET, b'data'))

    def test_read_boot_linked_rejects_bad_magic_and_truncation(self):
        data = boot_linked([(RET, 0x1000, 5)])
        with self.assertRaisesRegex(ValueError, "unknown linked-image version 'G3PROBE4'"):
            isa_rewrite.read_boot_linked(b'G3PROBE4' + data[8:])
        with self.assertRaisesRegex(ValueError, 'truncated'):
            isa_rewrite.read_boot_linked(data[:-1])

    def test_records_are_sixty_four_bytes(self):
        self.assertEqual((isa_rewrite.HEADER.size, isa_rewrite.RECORD.size), (72, 64))

    def test_main_without_iced_x86(self):
        saved, isa_rewrite.iced_x86 = isa_rewrite.iced_x86, None
        try:
            code, out = run_main(['missing.bin', '--out', '.'])
        finally:
            isa_rewrite.iced_x86 = saved
        self.assertEqual((code, out), (1, 'ISA: rewrite table unavailable (iced_x86 is not installed)\n'))


class EhFrameWalkTests(unittest.TestCase):
    """Finding 4: a walk that truncates used to shorten every later function without a word."""

    def frame(self):
        return eh_frame([(0x10, 0x20), (0x40, 0x20)], 0)

    def test_a_complete_section_walks_to_its_terminator(self):
        frame = self.frame()
        self.assertEqual(isa_rewrite.eh_frame_ranges(frame, 0, len(frame), 0), [(0x10, 0x30), (0x40, 0x60)])

    def test_a_record_that_runs_past_the_section_raises(self):
        frame = self.frame()
        with self.assertRaisesRegex(ValueError, r'runs past the section'):
            isa_rewrite.eh_frame_ranges(frame, 0, len(frame) - 8, 0)

    def test_a_missing_terminator_raises(self):
        frame = self.frame()[:-4]
        with self.assertRaisesRegex(ValueError, 'no terminator'):
            isa_rewrite.eh_frame_ranges(frame, 0, len(frame), 0)

    def test_bytes_after_the_terminator_that_are_not_padding_raise(self):
        frame = self.frame() + b'\x01\x02\x03\x04'
        with self.assertRaisesRegex(ValueError, 'is not padding'):
            isa_rewrite.eh_frame_ranges(frame, 0, len(frame), 0)

    def test_a_sixty_four_bit_record_length_raises(self):
        frame = struct.pack('<II', 0xffffffff, 0) + bytes(16)
        with self.assertRaisesRegex(ValueError, '64-bit record lengths'):
            isa_rewrite.eh_frame_ranges(frame, 0, len(frame), 0)

    def test_an_fde_that_names_an_unknown_cie_raises(self):
        frame = eh_frame([(0x10, 0x20)], 0)
        body = bytearray(frame)
        cie = struct.unpack_from('<I', body, 0)[0]           # the CIE record's length
        struct.pack_into('<I', body, 4 + cie + 4, 0x7fffffff)  # the first FDE's CIE pointer
        with self.assertRaisesRegex(ValueError, 'unknown CIE'):
            isa_rewrite.eh_frame_ranges(bytes(body), 0, len(body), 0)


@unittest.skipUnless(isa_rewrite.iced_x86, 'pip install iced-x86')
class TableTests(unittest.TestCase):
    def test_encode_table_header_and_record(self):
        code = BLSR_ECX + MOVBE_STORE + NOP + RET
        sites = isa_rewrite.scan_segment(code, 0x2000, function(code, 0x2000))
        image = bytes(0x2000) + code
        table = isa_rewrite.encode_table(image, sites)
        magic, size, sha, count, unsupported, seen, data, unproven = isa_rewrite.HEADER.unpack_from(table, 0)
        self.assertEqual((magic, size, sha, count, unsupported), (b'G3ISA4\0\0', len(image), hashlib.sha256(image).digest(), 2, 0))
        self.assertEqual((seen, data, unproven), (0, 0, 0))
        self.assertEqual(len(table), 72 + 2 * 64)
        offset, length, kind, width, mode, dst, src1, src2, mem_slot, base, index, scale, flags, reloc_kind, reloc_at, \
            disp, original, rl, relocated = isa_rewrite.RECORD.unpack_from(table, 72 + 64)
        self.assertEqual((offset, length, kind, mode, mem_slot, base, rl, relocated[:rl], reloc_kind),
                         (0x2005, 4, isa_rewrite.KIND_MOVBE_STORE, isa_rewrite.MODE_JMP_RELOCATE, 1, 0, 1, NOP,
                          isa_rewrite.RELOC_VERBATIM))
        self.assertEqual(original[:length], MOVBE_STORE)

    def test_encode_table_keeps_negative_displacement(self):
        code = bytes.fromhex('0f38f048f8') + RET   # movbe ecx, [rax-8]
        sites = isa_rewrite.scan_segment(code, 0, function(code))
        record = isa_rewrite.RECORD.unpack_from(isa_rewrite.encode_table(b'', sites), 72)
        self.assertEqual(record[15], -8)

    def test_encode_table_sorts_records_by_offset(self):
        late = isa_rewrite.scan_segment(BLSR_ECX, 0x2000, function(BLSR_ECX, 0x2000))
        early = isa_rewrite.scan_segment(BLSR_ECX, 0x1000, function(BLSR_ECX, 0x1000))
        table = isa_rewrite.encode_table(bytes(0x3000), late + early)
        offsets = [isa_rewrite.RECORD.unpack_from(table, 72 + 64 * i)[0] for i in range(2)]
        self.assertEqual(offsets, [0x1000, 0x2000])

    def test_encode_table_leaves_out_data_and_unproven_encodings(self):
        code = (bytes(0x10) + RSQRTPS_MEM + NOP2 + b'\xc3'
                + bytes(0x40 - 0x16) + RSQRTPS_MEM + NOP2 + bytes(0x40))
        frame = eh_frame([(0x10, 6)], len(code))
        image = code + frame
        data = boot_linked([(image, len(image), 5)], unwind=(len(code), 0, len(frame)))
        sites = isa_rewrite.scan_segment(code, 0, isa_rewrite.function_ranges(data))
        table = isa_rewrite.encode_table(image, sites)
        magic, size, sha, count, unsupported, seen, datacount, unproven = isa_rewrite.HEADER.unpack_from(table, 0)
        self.assertEqual((count, seen, datacount, unproven), (1, 2, 0, 1))
        self.assertEqual(len(table), 72 + 64)

    def test_summary_line(self):
        code = BLSR_ECX + MOVBE_STORE + NOP + bytes.fromhex('c4e2791310') + RET
        sites = isa_rewrite.scan_segment(code, 0, function(code))
        self.assertEqual(isa_rewrite.summary(sites),
                         'ISA: 3 sites (MOVBE 1, BMI1 1, LZCNT 0, F16C 1, FPEXACT 0); 1 relocated, 0 int3, '
                         '1 unsupported, 0 chained, 0 data')

    def test_main_writes_table_for_executable_segments_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            boot_file = Path(tmp) / 'boot-linked.bin'
            boot_file.write_bytes(boot_linked([(BLSR_ECX + RET, 0x1000, 5), (b'', 0x1000, 5), (BLSR_ECX, 0x1000, 6)]))
            code, out = run_main([str(boot_file), '--out', tmp])
            self.assertEqual(code, 0)
            self.assertEqual(out, 'ISA: 1 sites (MOVBE 0, BMI1 1, LZCNT 0, F16C 0, FPEXACT 0); 0 relocated, '
                                  '0 int3, 0 unsupported, 0 chained, 0 data\n'
                                  'ISA: proof: 0 RCP/RSQRT encodings = 0 code + 0 data + 0 unproven; 0 FDEs '
                                  'cover 0 of 8192 executable bytes; 0 DT_FINI/PLT bounds end at none\n')
            table = (Path(tmp) / 'isa-rewrite.bin').read_bytes()
            image = isa_rewrite.read_boot_linked(boot_file.read_bytes())[1]
            self.assertEqual(table, isa_rewrite.encode_table(image, isa_rewrite.scan_segment(BLSR_ECX + RET, 0)))

    def test_main_reports_unavailable_input(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad, short = Path(tmp) / 'bad.bin', Path(tmp) / 'short.bin'
            bad.write_bytes(b'G3PROBE4' + bytes(64))
            short.write_bytes(boot_linked([(RET, 0x1000, 5)])[:-1])
            for path, reason in ((Path(tmp) / 'missing.bin', ''), (bad, "unknown linked-image version 'G3PROBE4'"), (short, 'truncated')):
                code, out = run_main([str(path), '--out', tmp])
                self.assertEqual(code, 1, path.name)
                self.assertTrue(out.startswith('ISA: rewrite table unavailable ('), out)
                self.assertIn(reason, out)
            self.assertFalse((Path(tmp) / 'isa-rewrite.bin').exists())


def fixture_image():
    """The G3PROBE7 image behind tests/data/isa_fixture.bin: the fixture code is one function and
    the image has no DT_FINI (an unwind-only proof, as before)."""
    code = isa_rewrite.fixture_code()
    frame = eh_frame([(0, len(code))], len(code))
    image = code + frame
    data = boot_linked([(image, len(image), 5)], unwind=(len(code), 0, len(frame)), dt_fini=0)
    return data, image


@unittest.skipUnless(isa_rewrite.iced_x86, 'pip install iced-x86')
class FixtureTests(unittest.TestCase):
    def test_fixture_file_is_current(self):
        data, image = fixture_image()
        classified = isa_rewrite.scan_segment(image[:len(isa_rewrite.fixture_code())], 0,
                                              isa_rewrite.function_ranges(data))
        expected = isa_rewrite.encode_table(image, classified)
        self.assertEqual((ROOT / 'tests/data/isa_fixture.bin').read_bytes(), expected)
        self.assertEqual(len(classified), 13)
        self.assertEqual((classified[0].kind, classified[1].mode, classified[5].mode),
                         (isa_rewrite.KIND_BLSR, isa_rewrite.MODE_JMP_RELOCATE, isa_rewrite.MODE_INT3))
        self.assertEqual([s.kind for s in classified[6:]],
                         [isa_rewrite.KIND_RCPSS, isa_rewrite.KIND_RSQRTSS, isa_rewrite.KIND_RCPPS,
                          isa_rewrite.KIND_RSQRTPS, isa_rewrite.KIND_RCPSS, isa_rewrite.KIND_RCPSS,
                          isa_rewrite.KIND_RSQRTSS])
        self.assertNotIn(isa_rewrite.MODE_UNSUPPORTED, [s.mode for s in classified])
        # The last one relocates a widened short branch: 2 bytes, displacement at byte 1. The C
        # loader used to reject that record, and with it the whole table (R3 pass-3).
        self.assertEqual((classified[10].reloc_kind, classified[10].reloc_disp_at, len(classified[10].relocated)),
                         (isa_rewrite.RELOC_JCC8, 1, 2))
        # ... and the chained pair whose STUB_ONLY partner used to keep that relocation.
        self.assertEqual((classified[11].mode, classified[12].mode), (isa_rewrite.MODE_JMP_CHAIN, isa_rewrite.MODE_STUB_ONLY))
        self.assertEqual((classified[12].reloc_kind, classified[12].relocated), (isa_rewrite.RELOC_VERBATIM, b''))


BUILT = ROOT / 'out' / 'isa-stub-test'


def run_loader(*tables):
    """`isa-stub-test --loads <table>...`: the C loader must accept every table (skipped without it)."""
    if not BUILT.is_file():
        print(f'SKIP: the loader check did not run: no {BUILT.relative_to(ROOT)} (run build.sh --test)')
        raise unittest.SkipTest(f'no {BUILT.relative_to(ROOT)} (run build.sh --test)')
    done = subprocess.run([str(BUILT), '--loads', *map(str, tables)], capture_output=True, text=True)
    return done


@unittest.skipUnless(isa_rewrite.iced_x86, 'pip install iced-x86')
class LoaderAcceptsEveryScannerRecordTests(unittest.TestCase):
    """Finding 2: the loader refused exactly the records the scanners wrote, so every table the
    scanner can produce must load. The records come from scan_segment itself, not from a fixture."""

    def scenarios(self):
        """(bytes, why) for every record shape the scanner can emit."""
        out = []
        long_forms = {
            'movbe load': bytes.fromhex('0f38f048f8'), 'movbe store': bytes.fromhex('0f38f108'),
            'lzcnt': bytes.fromhex('f3480fbdc1'), 'lzcnt16': LZCNT_AX, 'tzcnt': TZCNT_RAX,
            'andn': bytes.fromhex('c4e2e0f2449108'), 'bextr': bytes.fromhex('c4e270f7c2'),
            'blsi': bytes.fromhex('c4e270f3db'), 'blsmsk': bytes.fromhex('c4e270f3d3'),
            'blsr': BLSR_ECX, 'vcvtph2ps': bytes.fromhex('c4e2791310'),
            'vcvtps2ph': bytes.fromhex('c4e3791dd100'),
            'rcpps': bytes.fromhex('0f53c1'), 'rsqrtps': bytes.fromhex('0f52c1'),
            'rcpss': RCPSS_XMM0_XMM1, 'rsqrtss': bytes.fromhex('f30f52c1'),
            'vrcpps': bytes.fromhex('c5f853c2'), 'vrsqrtps': VRSQRTPS_YMM,
            'vrcpss': bytes.fromhex('c5fa53c2'), 'vrsqrtss': VRSQRTSS,
            'rcpps sib': VRCPPS_SIB, 'rsqrtps mem': RSQRTPS_MEM,
            'movbe rip': bytes.fromhex('0f38f10500000000'),
            'andn rip': bytes.fromhex('c4e270f70500000000'),
        }
        for why, code in long_forms.items():
            out.append((code + NOP2 + RET, why))
        # Every successor a short FP site can move into a stub: verbatim, RIP-relative, short
        # branch (widened), wide branch (rel32), another site (chain), and the two refusals.
        for why, site in (('rcpss', RCPSS_XMM0_XMM1), ('rsqrtps', RSQRTPS_MEM),
                          ('vrcpss', bytes.fromhex('c5fa53c2')), ('vrsqrtss', VRSQRTSS)):
            for successor, name in ((NOP2, 'verbatim'), (MOV_RIP, 'rip'), (JCC8, 'jcc8'),
                                    (JMP8, 'jmp8'), (REL32, 'rel32'), (NOP, 'one byte')):
                out.append((site + successor + RET, f'{why} {name}'))
            out.append((site + VRSQRTSS + JCC8 + RET, f'{why} chain'))
            out.append((site + VRSQRTSS + REL32 + RET, f'{why} chain rel32'))
            out.append((bytes.fromhex('eb04') + site + NOP2 + RET, f'{why} successor is a branch target'))
            out.append((bytes.fromhex('64') + site + NOP2 + RET, f'{why} segment prefix'))
        # General kinds: short sites whose next instruction is not plain, prefixes and an address
        # size the stub cannot express.
        for why, code in (('movbe int3 at end', MOVBE_STORE), ('movbe int3 before branch', MOVBE_STORE + JMP_SELF),
                          ('lzcnt int3 before rip', bytes.fromhex('f30fbdc1') + MOV_RIP),
                          ('movbe segment prefix', b'\x64' + MOVBE_STORE + NOP2),
                          ('movbe 32-bit address', b'\x67' + MOVBE_STORE + NOP2)):
            out.append((code + RET, why))
        return out

    def test_every_scenario_produces_a_loadable_table(self):
        scenarios = self.scenarios()
        image = bytearray()
        sites = []
        origin = 0x10000
        for code, why in scenarios:
            image += bytes(origin - len(image))
            image += code
            image += bytes(0x40 - len(code))
            sites += isa_rewrite.scan_segment(code, origin, function(code, origin))
            origin += 0x40
        kinds = {s.kind for s in sites}
        modes = {s.mode for s in sites}
        relocs = {s.reloc_kind for s in sites}
        widths = {s.width for s in sites}
        self.assertEqual(kinds, set(range(1, 16)))          # every kind 1..15
        self.assertEqual(modes, {isa_rewrite.MODE_JMP, isa_rewrite.MODE_JMP_RELOCATE, isa_rewrite.MODE_INT3,
                                 isa_rewrite.MODE_UNSUPPORTED, isa_rewrite.MODE_JMP_CHAIN, isa_rewrite.MODE_STUB_ONLY})
        self.assertEqual(relocs, {isa_rewrite.RELOC_VERBATIM, isa_rewrite.RELOC_IPREL, isa_rewrite.RELOC_JCC8,
                                  isa_rewrite.RELOC_JMP8, isa_rewrite.RELOC_REL32})
        self.assertEqual(widths, {0, 1, 4, 8, 16, 32, 64})
        self.assertEqual({s.mem_slot for s in sites}, {isa_rewrite.MEM_NONE, isa_rewrite.MEM_DST, isa_rewrite.MEM_SRC})
        self.assertTrue(any(s.mem_flags & 1 for s in sites))
        self.assertTrue(any(s.index != isa_rewrite.NO_REG and s.scale == 4 for s in sites))
        # A STUB_ONLY partner never carries a relocation: the loader refuses that record.
        for site in sites:
            if site.mode == isa_rewrite.MODE_STUB_ONLY:
                self.assertEqual((site.reloc_kind, site.relocated), (isa_rewrite.RELOC_VERBATIM, b''))
        with tempfile.TemporaryDirectory() as tmp:
            table = Path(tmp) / 'shapes.bin'
            table.write_bytes(isa_rewrite.encode_table(bytes(image), sites))
            done = run_loader(table)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertIn(f'{len(sites)} records', done.stdout)


@unittest.skipUnless(isa_rewrite.iced_x86, 'pip install iced-x86')
class RealTableTests(unittest.TestCase):
    """The table for the player's own dump: regenerated at test time, never committed.

    The repository may not carry game bytes (CONTRIBUTING), so the real image's 261,952-byte table
    is not in tests/data: it is written here from out/boot-linked.bin and handed to the C loader.
    Without the dump (or without the built loader) both halves skip with a message that says so."""

    def test_the_real_dump_table_loads_in_the_loader(self):
        # The player's dump when the environment names it (the gate passes EXMBO_BOOT_LINKED to
        # the steps that build one), otherwise the main tree's own out/. A skip is printed as
        # "SKIP:" so the gate log shows that this test did NOT run: a skip is exit 0, so the log
        # is the only place it can be seen (review 5, finding 7).
        named = os.environ.get('EXMBO_BOOT_LINKED')
        dump = Path(named) if named else ROOT / 'out/boot-linked.bin'
        if not dump.is_file():
            print(f'SKIP: the real-dump table test did not run: no {dump} '
                  f'(the player\'s own dump; set EXMBO_BOOT_LINKED or run a game start)')
            self.skipTest(f'SKIP: no {dump} (the player\'s own dump); the real table was not built')
        data = dump.read_bytes()
        segments, image = isa_rewrite.read_boot_linked(data)
        ranges = isa_rewrite.function_ranges(data)
        bounds = isa_rewrite.code_bounds(data)
        sites = [site for address, size, flags in segments if flags & 1
                 for site in isa_rewrite.scan_segment(isa_rewrite.span(image, address, size), address, ranges, bounds)]
        table = isa_rewrite.encode_table(image, sites)
        magic, size, sha, count, unsupported, seen, data_count, unproven = isa_rewrite.HEADER.unpack_from(table, 0)
        self.assertEqual(magic, b'G3ISA4\0\0')
        # The census the loader enforces: every encoding the sweep saw is a live site, an
        # unsupported one, data or unproven (kind at +9, mode at +11 of each record).
        records = [isa_rewrite.RECORD.unpack_from(table, 72 + 64 * i) for i in range(count)]
        fp = [r for r in records if r[2] in isa_rewrite.FP_KINDS]
        self.assertEqual(seen, len([s for s in sites if s.kind in isa_rewrite.FP_KINDS]))
        self.assertEqual(len(fp) + data_count + unproven, seen)
        if isa_rewrite.boot_linked.read_layout(data).version >= 7:
            # G3PROBE7: the DT_FINI/PLT proof turns every outside-FDE encoding into data.
            self.assertEqual((data_count, unproven), (20, 0))
        else:
            print('ISA: the dump predates G3PROBE7, so the DT_FINI proof did not run: '
                  f'{unproven} unproven (run a game start to regenerate out/boot-linked.bin)')
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'real.bin'
            path.write_bytes(table)
            done = run_loader(path)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertIn(f'{count} records', done.stdout)
            self.assertIn(f'{data_count} data, {unproven} unproven', done.stdout)
        # The proof census of this image, printed for the record (never a committed golden: any
        # other dump or release is expected to differ).
        print(isa_rewrite.summary(sites))
        print(isa_rewrite.proof_line(sites, ranges, segments, bounds))


if __name__ == '__main__':
    unittest.main()
