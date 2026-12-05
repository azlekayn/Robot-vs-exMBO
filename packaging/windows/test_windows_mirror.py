#!/usr/bin/env python3
"""Tests for the project-local approved-bytes mirror.

Run from the repository root:

    python3 -m unittest discover -s packaging/windows -p 'test_*.py' -v

They use a temporary mirror and a synthetic manifest; the tracked
approved-downloads.json is only read (never written) by the module itself.
"""
import hashlib
import json
import os
import sys
import tempfile
import time
import unittest
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / 'scripts'))

import fetch_python  # noqa: E402
import msys2_fetch  # noqa: E402
import windows_mirror  # noqa: E402

EMBED_URL = ('https://www.python.org/ftp/python/3.12.10/'
             'python-3.12.10-embed-amd64.zip')
PILLOW_URL = ('https://files.pythonhosted.org/packages/ff/cd/73a79ecdc822076002eb24b5e1e4a530b0bb5310fcb6d239abbec877110b/'
              'pillow-13.0.0-cp312-cp312-win_amd64.whl')
ICED_URL = ('https://files.pythonhosted.org/packages/04/9e/ab21c70472b605bbcaca5a181cfda56b0750b061f4a946192888142ec37c/'
            'iced_x86-1.21.0-cp38-abi3-win_amd64.whl')
PACKAGE = 'mingw-w64-clang-x86_64-zlib-1.4-2-any.pkg.tar.zst'


def sha(data):
    return hashlib.sha256(data).hexdigest()


class MirrorTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.mirror = self.root / 'mirror'
        self.msys2 = self.root / 'msys2'
        self.python = self.root / 'python'
        self.msys2.mkdir()
        self.python.mkdir()

        # A tiny but valid embed ZIP is enough for the manifest/wheel checks here.
        embed = self.root / 'embed.zip'
        with zipfile.ZipFile(embed, 'w') as archive:
            archive.writestr('python.exe', b'MZ')
        (self.msys2 / 'clang64.db').write_bytes(b'not really a database')
        (self.msys2 / PACKAGE).write_bytes(b'package bytes')
        (self.python / 'python-3.12.10-embed-amd64.zip').write_bytes(embed.read_bytes())
        (self.python / 'pillow-13.0.0-cp312-cp312-win_amd64.whl').write_bytes(b'pillow')
        (self.python / 'iced_x86-1.21.0-cp38-abi3-win_amd64.whl').write_bytes(b'iced')

        approved = {
            'clang64.db': sha(b'not really a database'),
            PACKAGE: sha(b'package bytes'),
            EMBED_URL: sha(embed.read_bytes()),
            PILLOW_URL: sha(b'pillow'),
            ICED_URL: sha(b'iced'),
        }
        self.manifest = self.root / 'approved-downloads.json'
        self.manifest.write_text(json.dumps({'schema': 1, 'approved': approved}),
                                 encoding='utf-8')
        self.manifest_digest = sha(self.manifest.read_bytes())
        windows_mirror.populate(self.mirror, self.msys2, self.python, self.manifest)

    def tearDown(self):
        self.tmp.cleanup()

    def test_populate_and_verify(self):
        windows_mirror.verify(self.mirror, self.manifest, quiet=True)
        metadata = json.loads((self.mirror / 'MIRROR.json').read_text())
        self.assertEqual(metadata['schema'], windows_mirror.SCHEMA)
        self.assertEqual(metadata['manifest_sha256'], self.manifest_digest)
        self.assertEqual(len(metadata['files']), 5)
        self.assertEqual(sha(self.manifest.read_bytes()), self.manifest_digest,
                         'populate must never edit the tracked manifest')

    def test_mirror_hit(self):
        path = windows_mirror.require(
            {'clang64.db': sha(b'not really a database')}, 'clang64.db', self.mirror)
        self.assertEqual(path.read_bytes(), b'not really a database')

    def test_tampered_file_refused(self):
        target = self.mirror / 'files' / PACKAGE
        target.write_bytes(b'tampered')
        with self.assertRaises(windows_mirror.MirrorError) as raised:
            windows_mirror.require({PACKAGE: sha(b'package bytes')}, PACKAGE, self.mirror)
        self.assertIn('does not match the approved SHA-256', str(raised.exception))

    def test_missing_file_refused(self):
        (self.mirror / 'files' / PACKAGE).unlink()
        with self.assertRaises(windows_mirror.MirrorError) as raised:
            windows_mirror.require({PACKAGE: sha(b'package bytes')}, PACKAGE, self.mirror)
        self.assertRegex(str(raised.exception).lower(), 'missing|no such file')

    def test_incomplete_source_refused_without_writing(self):
        (self.msys2 / PACKAGE).unlink()
        fresh = self.root / 'fresh-mirror'
        with self.assertRaises(windows_mirror.MirrorError):
            windows_mirror.populate(fresh, self.msys2, self.python, self.manifest)
        self.assertFalse((fresh / 'MIRROR.json').exists())

    def test_python_mirror_mode_uses_no_network(self):
        def fail(*_args, **_kwargs):
            raise AssertionError('network access attempted in mirror mode')

        original_json, original_url = fetch_python.fetch_json, fetch_python.open_url
        fetch_python.fetch_json = fail
        fetch_python.open_url = fail
        try:
            fetch_python.check_manifest(self.manifest, self.mirror)
            embed, wheels = fetch_python.required_downloads(
                fetch_python.load_approved(self.manifest), self.manifest, self.mirror)
            self.assertEqual(len(wheels), 2)
            with windows_mirror.verified_copy(
                    fetch_python.load_approved(self.manifest), embed,
                    self.mirror) as path:
                self.assertTrue(path.read_bytes().startswith(b'PK'))
            self.assertFalse((self.root / 'cache' / 'embed.zip').exists(),
                             'mirror mode must not populate the download cache')
        finally:
            fetch_python.fetch_json, fetch_python.open_url = original_json, original_url

    def test_msys2_mirror_mode_refuses_network(self):
        original = msys2_fetch._MIRROR_MODE
        msys2_fetch._MIRROR_MODE = True
        try:
            with self.assertRaises(msys2_fetch.DownloadError):
                msys2_fetch.open_url('https://repo.msys2.org/mingw/clang64/clang64.db')
        finally:
            msys2_fetch._MIRROR_MODE = original

    def test_msys2_wrong_database_digest_refused(self):
        wrong = self.root / 'clang64.db'
        wrong.write_bytes(b'other bytes')
        with self.assertRaises(msys2_fetch.DownloadError):
            msys2_fetch.main(['--mirror', str(self.mirror), str(wrong),
                              str(self.root / 'cache'), str(self.root / 'root'),
                              'zlib'], self.manifest)

    def test_named_mirror_must_exist(self):
        with self.assertRaises(windows_mirror.MirrorError):
            windows_mirror.select_mirror(str(self.root / 'absent'))

    def test_verified_copy_is_immune_to_a_later_swap(self):
        approved = {PACKAGE: sha(b'package bytes')}
        with windows_mirror.verified_copy(approved, PACKAGE, self.mirror) as copy:
            (self.mirror / 'files' / PACKAGE).write_bytes(b'malicious')
            self.assertEqual(copy.read_bytes(), b'package bytes',
                             'extraction must read the private verified copy')
        self.assertFalse(copy.exists(), 'the private copy is removed afterwards')

    def test_verified_copy_file_of_live_cache_is_a_private_snapshot(self):
        source = self.root / 'downloaded.pkg.tar.zst'
        source.write_bytes(b'approved download')
        expected = sha(b'approved download')
        with windows_mirror.verified_copy_file(source, expected, 'download') as copy:
            source.write_bytes(b'swapped after the check')
            self.assertEqual(copy.read_bytes(), b'approved download')

    @unittest.skipUnless(hasattr(os, 'mkfifo'), 'needs POSIX FIFOs')
    def test_fifo_refused_without_blocking(self):
        target = self.mirror / 'files' / PACKAGE
        target.unlink()
        os.mkfifo(target)
        started = time.monotonic()
        with self.assertRaises(windows_mirror.MirrorError):
            windows_mirror.require({PACKAGE: sha(b'package bytes')}, PACKAGE,
                                   self.mirror)
        with self.assertRaises(windows_mirror.MirrorError):
            with windows_mirror.verified_copy(
                    {PACKAGE: sha(b'package bytes')}, PACKAGE, self.mirror):
                pass
        elapsed = time.monotonic() - started
        self.assertLess(elapsed, 1.0, f'FIFO handling blocked for {elapsed:.2f}s')

    def test_directory_refused_without_traceback(self):
        target = self.mirror / 'files' / PACKAGE
        target.unlink()
        target.mkdir()
        with self.assertRaises(windows_mirror.MirrorError) as raised:
            windows_mirror.require({PACKAGE: sha(b'package bytes')}, PACKAGE,
                                   self.mirror)
        self.assertIn('not a regular file', str(raised.exception))

    def test_symlinked_mirror_file_refused(self):
        target = self.mirror / 'files' / PACKAGE
        target.unlink()
        target.symlink_to(self.mirror / 'files' /
                          'pillow-13.0.0-cp312-cp312-win_amd64.whl')
        with self.assertRaises(windows_mirror.MirrorError):
            with windows_mirror.verified_copy(
                    {PACKAGE: sha(b'package bytes')}, PACKAGE, self.mirror):
                pass


if __name__ == '__main__':
    unittest.main()
