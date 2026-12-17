from paths import ROOT
import hashlib
import struct
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

from patches import (compile_patches, external_patches, external_selection, compile_external,
                     game_profile, selected_patches, merge_patch_files,
                     resolution_names, default_enabled, version_error, eboot_image,
                     eboot_segments)
import prepare

BUILTIN = ROOT / 'patches/MBON.xml'
BUILTIN_IDS = {'CUSA18683', 'CUSA18758', 'CUSA15006'}
SEGMENTS = [(0, 0x6000000)]


EXTERNAL = """<?xml version="1.0"?>
<Patch>
  <TitleID><ID>CUSA18683</ID></TitleID>
  <Metadata Title="Mobile Suit Gundam Extreme VS. Maxi Boost ON" Name="On" Author="x" PatchVer="1.0" AppVer="01.47" AppElf="eboot.bin" isEnabled="true">
    <PatchList><Line Type="bytes" Address="0x00401000" Value="9090"/></PatchList>
  </Metadata>
  <Metadata Title="Mobile Suit Gundam Extreme VS. Maxi Boost ON" Name="Off" Author="x" PatchVer="1.0" AppVer="01.47" AppElf="eboot.bin">
    <PatchList><Line Type="bytes32" Address="0x00402000" Value="0x12345678"/></PatchList>
  </Metadata>
  <Metadata Title="Mobile Suit Gundam Extreme VS. Maxi Boost ON" Name="Mask" Author="x" PatchVer="1.0" AppVer="01.47" AppElf="eboot.bin" isEnabled="true">
    <PatchList><Line Type="mask" Value="90 ?? 90" Offset="0"/></PatchList>
  </Metadata>
  <Metadata Title="Mobile Suit Gundam Extreme VS. Maxi Boost ON" Name="Old" Author="x" PatchVer="1.0" AppVer="01.00" AppElf="eboot.bin" isEnabled="true">
    <PatchList><Line Type="bytes" Address="0x00403000" Value="90"/></PatchList>
  </Metadata>
</Patch>"""


class ExternalPatchTests(unittest.TestCase):
    def test_selection_and_unsupported_lines(self):
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            (folder / 'extra.xml').write_text(EXTERNAL)
            (folder / 'other.xml').write_text(EXTERNAL.replace('CUSA18683', 'CUSA99999'))
            (folder / 'broken.xml').write_text('<Patch>')
            found = external_patches(folder, '01.47', BUILTIN, BUILTIN_IDS)
            self.assertEqual([key for key, _, _ in found],
                             ['extra.xml/On', 'extra.xml/Off', 'extra.xml/Mask'])
            # The file's isEnabled; the mask patch is skipped as a whole.
            writes = compile_external(external_selection(found, None), SEGMENTS)
            self.assertEqual(writes, [(0x1000, bytes.fromhex('9090'))])
            config = folder / 'patches.json'
            config.write_text('{"enabled": ["extra.xml/Off"], "disabled": ["extra.xml/On"]}')
            writes = compile_external(external_selection(found, config), SEGMENTS)
            self.assertEqual(writes, [(0x2000, (0x12345678).to_bytes(4, 'little'))])

    def test_built_in_file_is_not_external(self):
        self.assertEqual(external_patches(BUILTIN.parent, '01.47', BUILTIN, BUILTIN_IDS), [])


class GameProfileTests(unittest.TestCase):
    def test_unavailable_frame_rate_patch_falls_back_to_the_highest_lower_one(self):
        from graphics_options import restrict_to_available
        available = {'Bug Fix - Texture Corruption Fix', 'Frame Rate Patch - 120 FPS'}
        self.assertEqual(restrict_to_available(['Bug Fix - Texture Corruption Fix', 'Frame Rate Patch - 240 FPS'],
                                               available),
                         ['Bug Fix - Texture Corruption Fix', 'Frame Rate Patch - 120 FPS'])
        self.assertEqual(restrict_to_available(['Resolution Patch - 8K'], available), [])

class SignatureTests(unittest.TestCase):
    XML = """<?xml version="1.0"?>
<Patch>
  <Metadata Name="Found" AppVer="01.47">
    <PatchList><Line Type="bytes" Address="0x401004" Value="9090" Pattern="11 22 ?? 44 55 66" At="1"/></PatchList>
  </Metadata>
  <Metadata Name="Call" AppVer="01.47">
    <PatchList><Line Type="bytes" Address="0x401010" Value="e8{rel:there:0}" Pattern="aa bb cc dd ee" At="0"/></PatchList>
    <Target Name="there" Address="0x401100" Pattern="e9 ?? ?? ?? ?? 77 88" At="1" Ref="1"/>
  </Metadata>
  <Metadata Name="Missing" AppVer="01.47">
    <PatchList>
      <Line Type="bytes" Address="0x401004" Value="9090" Pattern="11 22 ?? 44 55 66" At="1"/>
      <Line Type="bytes" Address="0x401020" Value="90" Pattern="de ad be ef" At="0"/>
    </PatchList>
  </Metadata>
  <Metadata Name="Base" AppVer="01.47">
    <PatchList><Line Type="bytes" Address="0x401000" Value="9090" Pattern="de ad be ef" At="1"/></PatchList>
    <Target Name="spot" Address="0x401020" Pattern="de ad be ef" At="2"/>
  </Metadata>
  <Metadata Name="Season" AppVer="01.47" Base="Base">
    <PatchList><Line Type="bytes" Address="0x401020" Value="31" Target="spot"/></PatchList>
  </Metadata>
  <Metadata Name="Orphan" AppVer="01.47" Base="Nothing">
    <PatchList><Line Type="bytes" Address="0x401020" Value="31"/></PatchList>
  </Metadata>
  <Metadata Name="Data" AppVer="01.47">
    <PatchList><Line Type="bytes32" Address="0x402000" Target="variable" Value="0x2"/></PatchList>
    <Target Name="variable" Address="0x402000" Pattern="44 89 35 ?? ?? ?? ?? c6" At="3" Ref="1"/>
  </Metadata>
</Patch>"""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.xml = Path(directory.name) / 'test.xml'
        self.xml.write_text(self.XML)
        image = bytearray(0x400)
        image[0x40:0x46] = bytes.fromhex('112233445566')
        image[0x80:0x85] = bytes.fromhex('aabbccddee')
        image[0x200:0x207] = bytes.fromhex('e9') + (0x300 - 0x205).to_bytes(4, 'little', signed=True) + bytes.fromhex('7788')
        # mov [rip+disp], r14d storing to 0x3f0, then the c6 of the next instruction.
        image[0x280:0x288] = bytes.fromhex('448935') + (0x3f0 - 0x287).to_bytes(4, 'little', signed=True) + b'\xc6'
        self.image = bytes(image)

    def test_sites_found_anywhere_and_rel32_recomputed(self):
        skipped = {}
        writes = compile_patches(self.xml, ['Found', 'Call', 'Missing'], None, [(0, 0x400)], self.image, skipped)
        call = (0x300 - (0x80 + 5)).to_bytes(4, 'little', signed=True)
        self.assertEqual(writes, [(0x41, b'\x90\x90'), (0x80, b'\xe8' + call)])
        # One site of the patch is missing: the whole patch is left out, with the reason.
        self.assertEqual(skipped, {'Missing': 'signature not found'})

    def test_a_patch_with_a_base_is_the_base_plus_its_own_lines(self):
        # Season = Base's Lines and Targets, then its own: one set of hooks for many small entries.
        image = bytearray(self.image)
        image[0x300:0x304] = bytes.fromhex('deadbeef')
        writes = compile_patches(self.xml, ['Season'], None, [(0, 0x400)], bytes(image))
        self.assertEqual(writes, [(0x301, b'\x90\x90'), (0x302, b'1')])
        with self.assertRaises(ValueError):
            compile_patches(self.xml, ['Orphan'], None, [(0, 0x400)], bytes(image))

    def test_ambiguous_signature_is_skipped(self):
        image = bytearray(self.image)
        image[0x100:0x106] = image[0x40:0x46]
        skipped = {}
        self.assertEqual(compile_patches(self.xml, ['Found'], None, [(0, 0x400)], bytes(image), skipped), [])
        self.assertEqual(skipped, {'Found': 'signature found more than once'})

    def test_without_the_image_the_reference_addresses_are_used(self):
        writes = compile_patches(self.xml, ['Found', 'Call'], '01.47', [(0, 0x10000)])
        self.assertEqual(writes[0], (0x1004, b'\x90\x90'))
        self.assertEqual(writes[1][0], 0x1010)

    def test_data_line_writes_at_its_target(self):
        # The variable has no bytes of its own to find: the code that stores to it points at it.
        self.assertEqual(compile_patches(self.xml, ['Data'], None, [(0, 0x400)], self.image, {}),
                         [(0x3f0, (2).to_bytes(4, 'little'))])
        self.assertEqual(compile_patches(self.xml, ['Data'], '01.47', [(0, 0x10000)]),
                         [(0x2000, (2).to_bytes(4, 'little'))])
        image = bytearray(self.image)
        image[0x280:0x288] = bytes(8)  # store not found: the whole patch is left out
        skipped = {}
        self.assertEqual(compile_patches(self.xml, ['Data'], None, [(0, 0x400)], bytes(image), skipped), [])
        self.assertEqual(skipped, {'Data': 'signature not found'})


class AnchorTests(unittest.TestCase):
    """Built-in lines anchor by Address/At + SHA-256, never by copied game bytes."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.image = bytearray((i * 37 + 11) & 0xFF for i in range(0x2000))
        digest = hashlib.sha256(self.image[0x1000:0x1008]).hexdigest()
        self.xml = Path(directory.name) / 'anchored.xml'
        self.xml.write_text(
            '<?xml version="1.0"?><Patch>'
            '<Metadata Name="Anchored" AppVer="01.15"><PatchList>'
            f'<Line Type="bytes" Address="0x401004" Value="9090" At="4" '
            f'OrigLen="8" OrigHash="sha256:{digest}"/>'
            '</PatchList></Metadata></Patch>')

    def test_anchor_hash_finds_the_site(self):
        self.assertEqual(
            compile_patches(self.xml, ['Anchored'], None, [(0, 0x2000)], bytes(self.image)),
            [(0x1004, b'\x90\x90')])

    def test_hash_mismatch_refuses_the_patch(self):
        changed = bytearray(self.image)
        changed[0x1005] ^= 0xFF
        skipped = {}
        self.assertEqual(
            compile_patches(self.xml, ['Anchored'], None, [(0, 0x2000)], bytes(changed), skipped),
            [])
        self.assertIn('do not match', skipped['Anchored'])
        self.assertIn('unsupported eboot or version', skipped['Anchored'])

    def test_a_wrong_game_version_is_refused_cleanly(self):
        self.assertIn('game version 01.00', version_error('01.00', '01.15'))
        self.assertIsNone(version_error(None, '01.15'))
        self.assertIsNone(version_error('01.15', '01.15'))
        with self.assertRaises(ValueError) as caught:
            compile_patches(self.xml, ['Anchored'], '01.00', [(0, 0x2000)])
        self.assertIn('not found for app version 01.00', str(caught.exception))


class ModPatchTests(unittest.TestCase):
    MOD = """<?xml version="1.0"?>
<Patch>
  <TitleID><ID>CUSA18683</ID></TitleID>
  <Metadata Name="Resolution Patch - 3440x1440" Note="Requires setting DMEM to 4608 MB or more." AppVer="01.47" AppElf="eboot.bin" isEnabled="false">
    <PatchList><Line Type="bytes" Address="0x00401000" Value="9090"/></PatchList>
  </Metadata>
  <Metadata Name="Resolution Patch - 2560x1080" AppVer="01.47" AppElf="eboot.bin" isEnabled="false">
    <PatchList><Line Type="bytes" Address="0x00401000" Value="9090"/></PatchList>
  </Metadata>
  <Metadata Name="Skip Any Video With X Button" Note="replaced by the mod" AppVer="01.47" AppElf="eboot.bin" isEnabled="true">
    <PatchList><Line Type="bytes" Address="0x00401002" Value="90"/></PatchList>
  </Metadata>
</Patch>"""
    OTHER_GAME = '<Patch><TitleID><ID>CUSA99999</ID></TitleID><Metadata Name="Elsewhere" AppVer="01.47"><PatchList/></Metadata></Patch>'

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.dir = Path(directory.name)
        self.mod = self.dir / 'mod.xml'
        self.mod.write_text(self.MOD)

    def test_resolution_names_of_patch_files_smallest_first(self):
        self.assertEqual(resolution_names([self.mod]), ['2560x1080', '3440x1440'])
        self.assertEqual(resolution_names([self.dir / 'missing.xml']), [])

    def test_default_enabled_patches_of_a_mod(self):
        self.assertEqual(default_enabled([self.mod], '01.47'), ['Skip Any Video With X Button'])
        self.assertEqual(default_enabled([self.mod], '01.00'), [])


class MBONPatchTests(unittest.TestCase):
    """MBON's built-in file: every 1.15 title ID shares it, and its resolution patches are the only
    render sizes the game has."""

    def test_mbon_profile_and_resolution_patches(self):
        for title in ('CUSA18683', 'CUSA18758', 'CUSA15006'):
            self.assertEqual(game_profile(title)[1:3], (BUILTIN, '01.15'), title)
        names = [m.get('Name') for m in ET.parse(BUILTIN).getroot().iter('Metadata')]
        self.assertEqual(names, ['LAN Battle in ONLINE BATTLE', 'Resolution Patch - 720p',
                                 'Resolution Patch - 900p', 'Resolution Patch - 1440p',
                                 'Resolution Patch - 1800p'])
        # Only the LAN Battle rewrite is on by default; a resolution patch is chosen in the launcher.
        self.assertEqual(selected_patches(BUILTIN, '01.15', ''), ['LAN Battle in ONLINE BATTLE'])
        self.assertTrue(compile_patches(BUILTIN, ['Resolution Patch - 720p'], '01.15', SEGMENTS))
        # The shipped file carries no original game bytes: every site is a verified digest.
        for line in ET.parse(BUILTIN).getroot().iter('Line'):
            self.assertIsNone(line.get('Pattern'), line.attrib)
            self.assertTrue(line.get('OrigHash', '').startswith('sha256:'), line.attrib)
            self.assertGreater(int(line.get('OrigLen', '0')), 0, line.attrib)

    def test_unknown_title_has_no_profile(self):
        self.assertIsNone(game_profile('CUSA99999'))


DUMP = ROOT.parent / 'extracted/CUSA18758-UPDATE'


@unittest.skipUnless((DUMP / 'eboot.bin').is_file(), 'needs the local CUSA18758 1.15 dump')
class RealDumpTests(unittest.TestCase):
    """The clean anchor XML produces exactly the bytes the old Pattern XML did on the real dump."""

    def test_anchored_xml_reproduces_the_recorded_patch_output(self):
        source = (DUMP / 'eboot.bin').read_bytes()
        elf, _header, _ph, _segments, _missing = prepare.parse_self(source)
        image = eboot_image(elf)
        segments = eboot_segments(elf)
        names = [m.get('Name') for m in ET.parse(BUILTIN).getroot().iter('Metadata')
                 if m.get('AppVer') == '01.15']
        skipped = {}
        writes = compile_patches(BUILTIN, names, None, segments, image, skipped)
        self.assertEqual(skipped, {})
        self.assertEqual(len(writes), 216)
        patched = bytearray(image)
        for offset, data in writes:
            patched[offset:offset + len(data)] = data
        self.assertEqual(hashlib.sha256(patched).hexdigest(),
                         'e5001cd7cbc8fd2f1253a8526942b956fc007bf72c382a4ea034ade4fe350286')
        blob = struct.pack('<8sQQ', b'G3PATCH2', 0x400000, len(writes))
        for offset, data in writes:
            blob += struct.pack('<QQ', offset, len(data)) + data
        self.assertEqual(hashlib.sha256(blob).hexdigest(),
                         '7ae2d93a1f819fdde729c640870b333cef223afa0db80ad022ba284b3acba5e8')


if __name__ == '__main__':
    unittest.main()
