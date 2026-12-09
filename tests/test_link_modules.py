"""link_modules.module on a synthetic SELF: reads the file once and reports its hash."""
import hashlib
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from paths import ROOT  # noqa: F401  (sys.path for scripts/)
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
                    ph=[dict(type=0x61000001, vaddr=256)])
        libc = dict(elf=b'\xc3',
                    ph=[dict(type=1, vaddr=0, memsz=4096, filesz=1, offset=0, flags=5)],
                    tags={}, symbols=[], relocs=[], sha256='fixture')
        return main, libc

    def test_integer_load_address_is_not_passed_as_lower_path(self):
        # The update has no eboot.bin or sce_module/libc.prx: both come from the base. The
        # module's load address is an int and must reach the image calculation, not a path join.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            update, base, out = root / 'CUSA18683-UPDATE', root / 'CUSA18683', root / 'out'
            (base / 'sce_module').mkdir(parents=True)
            (base / 'eboot.bin').write_bytes(b'base eboot')
            (base / 'sce_module/libc.prx').write_bytes(b'base libc')
            (update / 'sce_sys').mkdir(parents=True)
            (update / 'sce_sys/param.sfo').write_bytes(b'fixture')
            out.mkdir()
            (out / 'boot.bin').write_bytes(package(b'\xc3', capabilities=1))
            main, libc = self.fixture()
            seen = []

            def fake_module(path):
                seen.append(Path(path))
                return main if len(seen) == 1 else libc

            with patch.object(link_modules, 'module', side_effect=fake_module), \
                 patch.dict(os.environ, {'EXMBO_APP0_LOWER': str(base)}):
                link_modules.link(update, out, ['libc.prx'])
            self.assertEqual(seen, [base / 'eboot.bin', base / 'sce_module/libc.prx'])
            report = json.loads((out / 'link.json').read_text())
            self.assertEqual(report['modules'][0]['base'], '0x10000')


if __name__ == '__main__':
    unittest.main()
