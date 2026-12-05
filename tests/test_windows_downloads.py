"""Windows build downloads: approved-digest gating and fail-closed behaviour (S2).

No network: `open_url` is patched, so these tests prove what happens before a fetch and to
downloaded bytes. A missing/malformed/mismatched digest must never write a file.
"""
from paths import ROOT
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock
import zipfile


def _load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / 'packaging/windows' / f'{name}.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


fetch_python = _load('fetch_python')
msys2_fetch = _load('msys2_fetch')


def sha(data):
    return hashlib.sha256(data).hexdigest()


class FetchPythonTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.target = self.root / 'download.zip'
        self.url = 'https://www.python.org/ftp/python/3.12.10/python-3.12.10-embed-amd64.zip'

    def manifest(self, approved):
        path = self.root / 'approved.json'
        path.write_text(json.dumps({'approved': approved}), encoding='utf-8')
        return path

    def test_a_missing_approval_blocks_before_any_fetch(self):
        manifest = self.manifest({})
        with mock.patch.object(fetch_python, 'open_url') as open_url:
            with self.assertRaises(SystemExit):
                fetch_python.download_verified(self.url, self.target, {}, manifest)
            open_url.assert_not_called()
        self.assertFalse(self.target.exists())

    def test_a_malformed_digest_is_refused(self):
        approved = {self.url: 'not-a-digest'}
        manifest = self.manifest(approved)
        with mock.patch.object(fetch_python, 'open_url') as open_url:
            with self.assertRaises(SystemExit):
                fetch_python.download_verified(self.url, self.target, approved, manifest)
            open_url.assert_not_called()

    def test_a_matching_download_is_written(self):
        data = b'approved bytes'
        approved = {self.url: sha(data)}
        manifest = self.manifest(approved)
        with mock.patch.object(fetch_python, 'open_url', return_value=io.BytesIO(data)) as open_url:
            fetch_python.download_verified(self.url, self.target, approved, manifest)
        open_url.assert_called_once()
        self.assertEqual(self.target.read_bytes(), data)

    def test_a_mismatched_download_leaves_no_file(self):
        approved = {self.url: sha(b'expected')}
        manifest = self.manifest(approved)
        with mock.patch.object(fetch_python, 'open_url', return_value=io.BytesIO(b'tampered')):
            with self.assertRaises(SystemExit):
                fetch_python.download_verified(self.url, self.target, approved, manifest)
        self.assertFalse(self.target.exists())
        self.assertFalse((self.root / 'download.zip.part').exists())

    def test_a_slow_download_is_stopped_by_the_total_deadline(self):
        data = b'approved bytes'
        approved = {self.url: sha(data)}
        manifest = self.manifest(approved)
        late = fetch_python.TOTAL_TIMEOUT + 1
        with mock.patch.object(fetch_python.time, 'monotonic', side_effect=[0.0, late]), \
                mock.patch.object(fetch_python, 'open_url', return_value=io.BytesIO(data)):
            with self.assertRaises(SystemExit):
                fetch_python.download_verified(self.url, self.target, approved, manifest)
        self.assertFalse(self.target.exists())
        self.assertEqual(list(self.root.glob('download.zip.*.part')), [])

    def test_a_slow_metadata_fetch_is_stopped_by_the_total_deadline(self):
        late = fetch_python.TOTAL_TIMEOUT + 1
        with mock.patch.object(fetch_python.time, 'monotonic', side_effect=[0.0, late]), \
                mock.patch.object(fetch_python, 'open_url', return_value=io.BytesIO(b'{}')):
            with self.assertRaises(SystemExit):
                fetch_python.fetch_json('https://pypi.org/pypi/pillow/json')

    def test_untrusted_urls_are_refused(self):
        for url in ('http://www.python.org/x.zip',
                    'https://www.python.org:8443/x.zip',
                    'https://evil.example/x.zip',
                    'https://www.python.org@evil.example/x.zip'):
            with self.subTest(url=url), self.assertRaises(SystemExit):
                fetch_python.require_trusted_url(url)

    def test_open_url_sets_a_socket_timeout(self):
        with mock.patch.object(fetch_python._OPENER, 'open') as opened:
            opened.return_value = object()
            fetch_python.open_url(self.url)
        opened.assert_called_once()
        self.assertEqual(
            opened.call_args.kwargs['timeout'], fetch_python.SOCKET_TIMEOUT)

    def test_a_missing_approval_does_not_create_the_cache(self):
        cache, dest = self.root / 'cache', self.root / 'python'
        empty = self.manifest({})
        with mock.patch.object(sys, 'argv', ['fetch_python.py', str(cache), str(dest)]):
            with self.assertRaises(SystemExit):
                fetch_python.main(manifest=empty)
        self.assertFalse(cache.exists())
        self.assertFalse(dest.exists())

    def test_the_manifest_preflight_blocks_before_the_cache(self):
        empty = self.manifest({})
        result = subprocess.run(
            [sys.executable, '-I', str(ROOT / 'packaging/windows/fetch_python.py'),
             '--manifest', str(empty), '--check-manifest'],
            capture_output=True, text=True,
            env={**os.environ, 'TMPDIR': str(ROOT / '.agent-work/tmp')},
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('no approved SHA-256', result.stderr)

    def test_a_missing_wheel_digest_does_not_delete_dest_or_fetch(self):
        approved = {fetch_python.embed_url(): sha(b'embed')}
        cache, dest = self.root / 'partial-cache', self.root / 'partial-dest'
        dest.mkdir()
        (dest / 'keep').write_bytes(b'keep')
        with mock.patch.object(sys, 'argv', ['fetch_python.py', str(cache), str(dest)]), \
                mock.patch.object(fetch_python, 'load_approved', return_value=approved), \
                mock.patch.object(
                    fetch_python, 'wheel_url',
                    return_value=('https://files.pythonhosted.org/x.whl', 'x.whl')), \
                mock.patch.object(fetch_python, 'open_url',
                                  side_effect=AssertionError('network')):
            with self.assertRaises(SystemExit):
                fetch_python.main()
        self.assertFalse(cache.exists())
        self.assertEqual((dest / 'keep').read_bytes(), b'keep')

    def test_check_manifest_rejects_a_missing_wheel(self):
        approved = {fetch_python.embed_url(): sha(b'embed')}
        with mock.patch.object(fetch_python, 'load_approved', return_value=approved), \
                mock.patch.object(
                    fetch_python, 'wheel_url',
                    return_value=('https://files.pythonhosted.org/x.whl', 'x.whl')):
            with self.assertRaises(SystemExit):
                fetch_python.check_manifest()

    def test_a_download_over_the_cap_is_refused(self):
        data = b'12345'
        approved = {self.url: sha(data)}
        manifest = self.manifest(approved)
        with mock.patch.object(fetch_python, 'MAX_DOWNLOAD_BYTES', 4), \
                mock.patch.object(fetch_python, 'open_url', return_value=io.BytesIO(data)):
            with self.assertRaises(SystemExit):
                fetch_python.download_verified(self.url, self.target, approved, manifest)
        self.assertFalse(self.target.exists())

    def test_zip_entry_count_entry_size_and_total_are_capped(self):
        archive = self.root / 'caps.zip'
        with zipfile.ZipFile(archive, 'w') as package:
            package.writestr('a.txt', b'12345')
            package.writestr('b.txt', b'12345')
        with zipfile.ZipFile(archive) as package, \
                mock.patch.object(fetch_python, 'MAX_ENTRIES', 1), \
                self.assertRaises(SystemExit):
            fetch_python.safe_extract(package, self.root / 'cap-entries')
        with zipfile.ZipFile(archive) as package, \
                mock.patch.object(fetch_python, 'MAX_ENTRY_BYTES', 4), \
                self.assertRaises(SystemExit):
            fetch_python.safe_extract(package, self.root / 'cap-entry')
        with zipfile.ZipFile(archive) as package, \
                mock.patch.object(fetch_python, 'MAX_TOTAL_BYTES', 5), \
                self.assertRaises(SystemExit):
            fetch_python.safe_extract(package, self.root / 'cap-total')
        with zipfile.ZipFile(archive) as package, \
                mock.patch.object(fetch_python, 'MAX_ENTRY_BYTES', 3), \
                self.assertRaises(SystemExit):
            fetch_python.safe_extract(package, self.root / 'cap-entry2')

    def test_windows_aliases_are_refused(self):
        aliases = ('CON', 'CONIN$', 'CONOUT$', 'aux.txt', 'COM1.log', 'LPT9', 'NUL.txt',
                   'COM¹', 'COM²', 'COM³', 'LPT¹', 'LPT²', 'LPT³', 'ＣＯＮ', 'file.', 'file ')
        for name in aliases:
            with self.subTest(name=name):
                with self.assertRaises(SystemExit):
                    fetch_python.safe_filename(name)
                archive = self.root / 'alias.zip'
                with zipfile.ZipFile(archive, 'w') as package:
                    package.writestr(name, b'x')
                with zipfile.ZipFile(archive) as package:
                    with self.assertRaises(SystemExit):
                        fetch_python.safe_extract(package, self.root / 'alias-out')

    @unittest.skipUnless(os.name == 'posix', 'needs POSIX symlinks')
    def test_a_planted_partial_symlink_is_not_followed(self):
        outside = self.root / 'outside.bin'
        outside.write_bytes(b'original')
        (self.root / 'download.zip.part').symlink_to(outside)
        data = b'approved bytes'
        approved = {self.url: sha(data)}
        manifest = self.manifest(approved)
        with mock.patch.object(fetch_python, 'open_url', return_value=io.BytesIO(data)):
            fetch_python.download_verified(self.url, self.target, approved, manifest)
        self.assertEqual(outside.read_bytes(), b'original')
        self.assertEqual(self.target.read_bytes(), data)

    def test_zip_extraction_refuses_traversal_and_symlinks(self):
        archive = self.root / 'bad.zip'
        with zipfile.ZipFile(archive, 'w') as package:
            package.writestr('../escape.txt', b'x')
        with zipfile.ZipFile(archive) as package, self.assertRaises(SystemExit):
            fetch_python.safe_extract(package, self.root / 'out')
        self.assertFalse((self.root / 'escape.txt').exists())

        link = self.root / 'link.zip'
        info = zipfile.ZipInfo('link')
        info.external_attr = (0o120777 << 16)
        with zipfile.ZipFile(link, 'w') as package:
            package.writestr(info, '../../etc/passwd')
        with zipfile.ZipFile(link) as package, self.assertRaises(SystemExit):
            fetch_python.safe_extract(package, self.root / 'out2')


class Msys2FetchTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.target = self.root / 'pkg.pkg.tar.zst'

    def manifest(self, approved):
        path = self.root / 'approved.json'
        path.write_text(json.dumps({'approved': approved}), encoding='utf-8')
        return path

    def test_unsafe_database_file_names_are_refused(self):
        for name in ('../x.pkg.tar.zst', 'a/b.pkg.tar.zst', 'C:\\x.pkg.tar.zst', 'x.zip',
                     'CON.pkg.tar.zst', 'aux.pkg.tar.zst', 'COM1.pkg.tar.zst',
                     'CONIN$.pkg.tar.zst', 'COM¹.pkg.tar.zst', 'LPT².pkg.tar.zst'):
            with self.subTest(name=name), self.assertRaises(SystemExit):
                msys2_fetch.package_name(name)

    def test_open_url_sets_a_socket_timeout(self):
        url = 'https://repo.msys2.org/mingw/clang64/fmt-1.pkg.tar.zst'
        with mock.patch.object(msys2_fetch._OPENER, 'open') as opened:
            opened.return_value = object()
            msys2_fetch.open_url(url)
        opened.assert_called_once()
        self.assertEqual(
            opened.call_args.kwargs['timeout'], msys2_fetch.SOCKET_TIMEOUT)

    def test_tar_decompression_has_per_entry_and_total_caps(self):
        def archive(size):
            buffer = io.BytesIO()
            with tarfile.open(fileobj=buffer, mode='w') as tar:
                info = tarfile.TarInfo('member')
                info.size = size
                tar.addfile(info, io.BytesIO(b'x' * size))
            return buffer.getvalue()

        with self.assertRaises(SystemExit):
            msys2_fetch.check_tar_limits(io.BytesIO(archive(5)), 4, 100, 'test')
        with self.assertRaises(SystemExit):
            msys2_fetch.check_tar_limits(io.BytesIO(archive(6)), 10, 5, 'test')
        self.assertEqual(
            msys2_fetch.check_tar_limits(io.BytesIO(archive(4)), 4, 4, 'test'), 4)

    def test_a_missing_package_digest_fails_before_the_cache(self):
        pkgs = {'mingw-w64-clang-x86_64-fmt': {'FILENAME': ['fmt-1.pkg.tar.zst']}}
        with self.assertRaises(SystemExit):
            msys2_fetch.package_downloads(
                pkgs, {}, ['mingw-w64-clang-x86_64-fmt'], {})
        self.assertFalse((self.root / 'cache').exists())

    def test_package_downloads_returns_the_approved_set(self):
        pkgs = {'mingw-w64-clang-x86_64-fmt': {'FILENAME': ['fmt-1.pkg.tar.zst']}}
        approved = {'fmt-1.pkg.tar.zst': sha(b'package')}
        self.assertEqual(
            msys2_fetch.package_downloads(
                pkgs, {}, ['mingw-w64-clang-x86_64-fmt'], approved),
            ['fmt-1.pkg.tar.zst'])

    def test_the_manifest_preflight_blocks_before_the_database(self):
        empty = self.manifest({})
        result = subprocess.run(
            [sys.executable, '-I', str(ROOT / 'packaging/windows/msys2_fetch.py'),
             '--manifest', str(empty), '--check-manifest', 'clang64.db'],
            capture_output=True, text=True,
            env={**os.environ, 'TMPDIR': str(ROOT / '.agent-work/tmp')},
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('no approved SHA-256', result.stderr)

    def test_a_download_over_the_cap_is_refused(self):
        data = b'12345'
        approved = {'fmt-1.pkg.tar.zst': sha(data)}
        manifest = self.manifest(approved)
        with mock.patch.object(msys2_fetch, 'MAX_DOWNLOAD_BYTES', 4), \
                mock.patch.object(msys2_fetch, 'open_url', return_value=io.BytesIO(data)):
            with self.assertRaises(SystemExit):
                msys2_fetch.download_verified('fmt-1.pkg.tar.zst', self.target, approved, manifest)
        self.assertFalse(self.target.exists())

    def test_a_slow_download_is_stopped_by_the_total_deadline(self):
        data = b'package bytes'
        approved = {'fmt-1.pkg.tar.zst': sha(data)}
        manifest = self.manifest(approved)
        late = msys2_fetch.TOTAL_TIMEOUT + 1
        with mock.patch.object(msys2_fetch.time, 'monotonic', side_effect=[0.0, late]), \
                mock.patch.object(msys2_fetch, 'open_url', return_value=io.BytesIO(data)):
            with self.assertRaises(SystemExit):
                msys2_fetch.download_verified('fmt-1.pkg.tar.zst', self.target, approved, manifest)
        self.assertFalse(self.target.exists())
        self.assertEqual(list(self.root.glob('pkg.pkg.tar.zst.*.part')), [])

    @unittest.skipUnless(os.name == 'posix', 'needs POSIX symlinks')
    def test_a_planted_partial_symlink_is_not_followed(self):
        outside = self.root / 'outside.bin'
        outside.write_bytes(b'original')
        (self.root / 'pkg.pkg.tar.zst.part').symlink_to(outside)
        data = b'package bytes'
        approved = {'pkg.pkg.tar.zst': sha(data)}
        manifest = self.manifest(approved)
        with mock.patch.object(msys2_fetch, 'open_url', return_value=io.BytesIO(data)):
            msys2_fetch.download_verified('pkg.pkg.tar.zst', self.target, approved, manifest)
        self.assertEqual(outside.read_bytes(), b'original')
        self.assertEqual(self.target.read_bytes(), data)

    def test_a_missing_approval_blocks_before_any_fetch(self):
        manifest = self.manifest({})
        with mock.patch.object(msys2_fetch, 'open_url') as open_url:
            with self.assertRaises(SystemExit):
                msys2_fetch.download_verified('fmt-1.pkg.tar.zst', self.target, {}, manifest)
            open_url.assert_not_called()
        self.assertFalse(self.target.exists())

    def test_a_cached_file_with_the_approved_digest_is_kept(self):
        data = b'package bytes'
        self.target.write_bytes(data)
        approved = {'fmt-1.pkg.tar.zst': sha(data)}
        manifest = self.manifest(approved)
        with mock.patch.object(msys2_fetch, 'open_url') as open_url:
            msys2_fetch.download_verified('fmt-1.pkg.tar.zst', self.target, approved, manifest)
            open_url.assert_not_called()
        self.assertEqual(self.target.read_bytes(), data)

    def test_a_cached_mismatch_is_refused(self):
        self.target.write_bytes(b'stale')
        approved = {'fmt-1.pkg.tar.zst': sha(b'expected')}
        manifest = self.manifest(approved)
        with mock.patch.object(msys2_fetch, 'open_url', return_value=io.BytesIO(b'tampered')):
            with self.assertRaises(SystemExit):
                msys2_fetch.download_verified('fmt-1.pkg.tar.zst', self.target, approved, manifest)
        self.assertFalse(self.target.exists())

    def test_untrusted_repository_urls_are_refused(self):
        for url in ('http://repo.msys2.org/mingw/clang64/x.pkg.tar.zst',
                    'https://repo.msys2.org:8443/mingw/clang64/x.pkg.tar.zst',
                    'https://evil.example/mingw/clang64/x.pkg.tar.zst',
                    'https://repo.msys2.org.evil.example/mingw/clang64/x.pkg.tar.zst'):
            with self.subTest(url=url), self.assertRaises(SystemExit):
                msys2_fetch.require_trusted_url(url)


class TrackedManifestTests(unittest.TestCase):
    def test_tracked_manifest_shape(self):
        path = ROOT / 'packaging/windows/approved-downloads.json'

        def unique(pairs):
            value = {}
            for key, item in pairs:
                if key in value:
                    raise ValueError(f'duplicate key {key!r}')
                value[key] = item
            return value

        data = json.loads(path.read_text(encoding='utf-8'), object_pairs_hook=unique)
        self.assertEqual(data.get('schema'), 1)
        approved = data.get('approved')
        provenance = data.get('provenance')
        self.assertIsInstance(approved, dict)
        self.assertIsInstance(provenance, dict)
        self.assertGreater(len(approved), 0)
        for key, digest in approved.items():
            self.assertIsInstance(key, str)
            self.assertRegex(digest, r'^[0-9a-f]{64}$')
            self.assertIn(key, provenance)
        self.assertEqual(set(provenance), set(approved))


if __name__ == '__main__':
    unittest.main()
