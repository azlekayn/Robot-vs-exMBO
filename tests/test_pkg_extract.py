"""pkg_extract.extract: valid unpacking plus symlink/traversal refusal (S7).

The real module imports `cryptography` only for PKG keys; these tests exercise the filesystem
writer with a fake Pkg, so a small import stub keeps the test independent of that wheel.
"""
from paths import ROOT
import importlib.util
import os
from pathlib import Path
import sys
import tempfile
import types
import unittest


def _load_pkg_extract():
    # `from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes`
    crypto = types.ModuleType('cryptography')
    hazmat = types.ModuleType('cryptography.hazmat')
    primitives = types.ModuleType('cryptography.hazmat.primitives')
    ciphers = types.ModuleType('cryptography.hazmat.primitives.ciphers')
    ciphers.Cipher = lambda *args, **kwargs: None
    ciphers.algorithms = types.SimpleNamespace(AES=object)
    ciphers.modes = types.SimpleNamespace(CBC=object, XTS=object)
    saved = {name: sys.modules.get(name) for name in (
        'cryptography', 'cryptography.hazmat', 'cryptography.hazmat.primitives',
        'cryptography.hazmat.primitives.ciphers')}
    sys.modules.update({
        'cryptography': crypto,
        'cryptography.hazmat': hazmat,
        'cryptography.hazmat.primitives': primitives,
        'cryptography.hazmat.primitives.ciphers': ciphers,
    })
    try:
        spec = importlib.util.spec_from_file_location('pkg_extract', ROOT / 'scripts/pkg_extract.py')
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module
    finally:
        for name, value in saved.items():
            if value is None:
                sys.modules.pop(name, None)
            else:
                sys.modules[name] = value


pkg_extract = _load_pkg_extract()
PFS_FILE = pkg_extract.PFS_FILE
PFS_DIR = pkg_extract.PFS_DIR


class FakePkg(pkg_extract.Pkg):
    def __init__(self, path, data=b'hello', entries=()):
        self.path = str(path)
        Path(path).write_bytes(data)
        self._data = data
        self.entries = list(entries)
        self.inodes = [dict(flags=0, size=len(data), blocks=1, loc=0)]

    def read_blocks(self, first, count):
        return self._data

    def decrypt_entry(self, entry):
        return b'metadata'


class PkgExtractTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.out = self.root / 'game'
        self.out.mkdir()
        self.pkg = FakePkg(self.root / 'game.pkg', b'executable payload')

    def extract(self, items):
        return pkg_extract.extract(self.pkg, self.out, items=items)

    def test_a_regular_package_extracts(self):
        self.extract([('eboot.bin', 0, PFS_FILE), ('dvdroot_ps4/data/a.wad', 0, PFS_FILE)])
        self.assertEqual((self.out / 'eboot.bin').read_bytes(), b'executable payload')
        self.assertEqual((self.out / 'dvdroot_ps4/data/a.wad').read_bytes(), b'executable payload')
        self.assertTrue((self.out / '.pkg_extracted').is_file())
        self.assertTrue((self.out / 'sce_sys').is_dir())

    def test_a_new_output_folder_is_created(self):
        out = self.root / 'new' / 'CUSA00000'
        pkg_extract.extract(self.pkg, out, items=[('eboot.bin', 0, PFS_FILE)])
        self.assertEqual((out / 'eboot.bin').read_bytes(), b'executable payload')
        self.assertTrue((out / '.pkg_extracted').is_file())

    def test_a_finished_file_is_kept_for_a_resume(self):
        (self.out / 'eboot.bin').write_bytes(b'executable payload')
        self.extract([('eboot.bin', 0, PFS_FILE)])
        self.assertEqual((self.out / 'eboot.bin').read_bytes(), b'executable payload')

    def test_a_path_that_leaves_the_folder_is_refused(self):
        for rel in ('../escape.bin', '/absolute.bin', 'C:\\escape.bin', '..\\escape.bin', 'a/../../x',
                    'CON', 'CONIN$', 'CONOUT$', 'aux.txt', 'COM1.log', 'LPT9', 'NUL.txt',
                    'COM¹', 'COM²', 'COM³', 'LPT¹', 'LPT²', 'LPT³', 'ＣＯＮ', 'file.', 'file '):
            with self.subTest(rel=rel):
                with self.assertRaises(ValueError):
                    self.extract([(rel, 0, PFS_FILE)])
                self.assertFalse((self.root / 'escape.bin').exists())

    def test_a_predictable_stale_partial_is_not_used(self):
        stale = self.out / 'eboot.bin.part'
        stale.write_bytes(b'stale')
        self.extract([('eboot.bin', 0, PFS_FILE)])
        self.assertEqual((self.out / 'eboot.bin').read_bytes(), b'executable payload')
        self.assertEqual(stale.read_bytes(), b'stale')

    def test_a_predictable_directory_partial_does_not_block(self):
        stale = self.out / 'eboot.bin.part'
        stale.mkdir()
        self.extract([('eboot.bin', 0, PFS_FILE)])
        self.assertEqual((self.out / 'eboot.bin').read_bytes(), b'executable payload')
        self.assertTrue(stale.is_dir())

    def test_a_hardlinked_complete_file_is_refused(self):
        outside = self.root / 'outside.bin'
        outside.write_bytes(b'executable payload')
        os.link(outside, self.out / 'eboot.bin')
        with self.assertRaises(ValueError):
            self.extract([('eboot.bin', 0, PFS_FILE)])
        self.assertEqual(outside.read_bytes(), b'executable payload')

    @unittest.skipUnless(os.name == 'posix', 'needs POSIX symlinks')
    def test_a_symlinked_parent_directory_is_refused(self):
        outside = self.root / 'outside'
        outside.mkdir()
        os.symlink(outside, self.out / 'sub')
        with self.assertRaises(ValueError):
            self.extract([('sub/file.bin', 0, PFS_FILE)])
        self.assertFalse((outside / 'file.bin').exists())

    @unittest.skipUnless(os.name == 'posix', 'needs POSIX symlinks')
    def test_a_symlinked_destination_is_refused(self):
        outside = self.root / 'outside.bin'
        outside.write_bytes(b'original')
        os.symlink(outside, self.out / 'eboot.bin')
        with self.assertRaises(ValueError):
            self.extract([('eboot.bin', 0, PFS_FILE)])
        self.assertEqual(outside.read_bytes(), b'original')

    @unittest.skipUnless(os.name == 'posix', 'needs POSIX symlinks')
    def test_a_predictable_symlinked_partial_is_not_followed(self):
        outside = self.root / 'outside.bin'
        outside.write_bytes(b'original')
        os.symlink(outside, self.out / 'eboot.bin.part')
        self.extract([('eboot.bin', 0, PFS_FILE)])
        self.assertEqual(outside.read_bytes(), b'original')
        self.assertEqual((self.out / 'eboot.bin').read_bytes(), b'executable payload')

    @unittest.skipUnless(os.name == 'posix', 'needs POSIX symlinks')
    def test_a_symlinked_metadata_destination_is_refused(self):
        outside = self.root / 'outside.png'
        outside.write_bytes(b'original')
        (self.out / 'sce_sys').mkdir()
        os.symlink(outside, self.out / 'sce_sys/icon0.png')
        self.pkg.entries = [dict(id=0x1200, flags1=0, flags2=0, offset=0, size=0, raw=b'')]
        with self.assertRaises(ValueError):
            self.extract([('eboot.bin', 0, PFS_FILE)])
        self.assertEqual(outside.read_bytes(), b'original')


if __name__ == '__main__':
    unittest.main()
