"""link_modules.module on a synthetic SELF: reads the file once and reports its hash."""
import hashlib
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from paths import ROOT  # noqa: F401  (sys.path for scripts/)
import boot_linked
import link_modules
from test_link_libc import self_fixture
from test_probe import package


class ModuleTests(unittest.TestCase):
    def test_module_accepts_unpacked_elf_with_the_same_exports(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'libc.prx'
            source = self_fixture()
            path.write_bytes(source)
            expected = link_modules.module(path)
            elf = link_modules.parse_self(source)[0]
            path.write_bytes(elf)
            actual = link_modules.module(path)
        self.assertEqual(actual['symbols'], expected['symbols'])
        self.assertEqual(actual['ph'], expected['ph'])
        self.assertEqual(actual['relocs'], expected['relocs'])
        self.assertEqual(actual['sha256'], hashlib.sha256(elf).hexdigest())

    def test_module_reads_the_file_once_and_reports_its_hash(self):
        data = self_fixture()
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'libc.prx'
            path.write_bytes(data)
            info = link_modules.module(path)
        self.assertEqual(info['sha256'], hashlib.sha256(data).hexdigest())
        self.assertEqual(info['missing'], [])
        self.assertEqual(info['symbols'][0]['identity'], ('bzQExy189ZI', ('libc', 1), ('libc', 1)))



class LinkAddressTests(unittest.TestCase):
    def fixture(self):
        # The main module only needs the identity and the procparam program header; the linked
        # module one load segment. Nothing here is a real game binary.
        main = dict(identity=lambda name: ('fixture', ('libc', 1), ('libc', 1)),
                    ph=[dict(type=0x61000001, vaddr=256)], tags={})
        libc = dict(elf=b'\xc3',
                    ph=[dict(type=1, vaddr=0, memsz=4096, filesz=1, offset=0, flags=5)],
                    tags={}, symbols=[], relocs=[], sha256='fixture')
        return main, libc

    def link_once(self, root, boot_data, libc=None):
        update, base, out = root / 'CUSA18683-UPDATE', root / 'CUSA18683', root / 'out'
        (base / 'sce_module').mkdir(parents=True)
        (base / 'eboot.bin').write_bytes(b'base eboot')
        (base / 'sce_module/libc.prx').write_bytes(b'base libc')
        (update / 'sce_sys').mkdir(parents=True)
        (update / 'sce_sys/param.sfo').write_bytes(b'fixture')
        out.mkdir()
        (out / 'boot.bin').write_bytes(boot_data)
        main, default_libc = self.fixture()
        libc = libc or default_libc
        seen = []

        def fake_module(path):
            seen.append(Path(path))
            return main if len(seen) == 1 else libc

        with patch.object(link_modules, 'module', side_effect=fake_module), \
             patch.dict(os.environ, {'EXMBO_APP0_LOWER': str(base)}):
            link_modules.link(update, out, ['libc.prx'])
        return out, seen

    def test_integer_load_address_is_not_passed_as_lower_path(self):
        # The update has no eboot.bin or sce_module/libc.prx: both come from the base. The
        # module's load address is an int and must reach the image calculation, not a path join.
        with tempfile.TemporaryDirectory() as tmp:
            out, seen = self.link_once(Path(tmp), package(b'\xc3', capabilities=1))
            base = Path(tmp) / 'CUSA18683'
            self.assertEqual(seen, [base / 'eboot.bin', base / 'sce_module/libc.prx'])
            report = json.loads((out / 'link.json').read_text())
            self.assertEqual(report['modules'][0]['base'], '0x10000')

    def test_segments_cover_their_whole_ps4_pages(self):
        with tempfile.TemporaryDirectory() as tmp:
            out, _ = self.link_once(Path(tmp), package(b'\xc3', capabilities=1))
            linked = boot_linked.read_file(out / 'boot-linked.bin')
        self.assertEqual(linked.segments, ((0, 0x4000, 5), (0x10000, 0x4000, 5)))
        self.assertEqual(linked.size, 0x14000)
        self.assertEqual(len(linked.image), 0x14000)
        self.assertEqual(linked.modules[0][1], 4096)

    def test_page_rounding_uses_the_absolute_segment_end(self):
        libc = dict(elf=b'\xc3' * 128,
                    ph=[dict(type=1, vaddr=0x2000, memsz=0x1000, filesz=0x80, offset=0, flags=5)],
                    tags={}, symbols=[], relocs=[], sha256='fixture')
        with tempfile.TemporaryDirectory() as tmp:
            out, _ = self.link_once(Path(tmp), package(b'\xc3', capabilities=1), libc)
            linked = boot_linked.read_file(out / 'boot-linked.bin')
        self.assertEqual(linked.segments, ((0, 0x4000, 5), (0x12000, 0x2000, 5)))
        self.assertEqual(linked.size, 0x14000)
        self.assertEqual(link_modules.page_segment(0x2000, 0x1000, 5), (0x2000, 0x2000, 5))

if __name__ == '__main__':
    unittest.main()
