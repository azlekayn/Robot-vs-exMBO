from pathlib import Path
import json
import os
import struct
import tempfile
import unittest
from unittest import mock

import paths  # noqa: F401  (puts scripts/ on sys.path)

import content_profile
import game_files
import game_profiles
import prepare as prepare_module


def sfo(title):
    keys = b'TITLE_ID\0'
    text = title.encode() + b'\0'
    key_start = 20 + 16
    value_start = key_start + len(keys)
    entry = struct.pack('<HHIII', 0, 0x204, len(text), len(text), 0)
    return (b'\0PSF' + struct.pack('<IIII', 0x101, key_start, value_start, 1)
            + entry + keys + text)


def write(path, content=b'fixture'):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content)


class LayeredFilesTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.update = self.root / 'CUSA18683-UPDATE'
        self.base = self.root / 'CUSA18683'
        self.out = self.root / 'out'
        write(self.base / 'eboot.bin', b'base eboot')
        write(self.base / 'sce_module/libc.prx', b'base libc')
        write(self.base / 'sce_sys/param.sfo', sfo('CUSA18683'))
        write(self.update / 'eboot.bin', b'update eboot')
        write(self.update / 'sce_sys/param.sfo', sfo('CUSA18683'))

    def test_update_wins_and_the_base_fills_the_gaps(self):
        self.assertEqual(game_files.file(self.update, 'eboot.bin', lower=self.base),
                         self.update / 'eboot.bin')
        self.assertEqual(game_files.file(self.update, 'sce_module/libc.prx', lower=self.base),
                         self.base / 'sce_module/libc.prx')
        self.assertEqual(game_files.find(self.update, 'sce_module/libc.prx', lower=self.base),
                         self.base / 'sce_module/libc.prx')
        self.assertIsNone(game_files.find(self.update, 'missing.bin', lower=self.base))

    def test_the_base_reads_once_when_it_names_the_same_folder(self):
        self.assertEqual(game_files.layers(self.update, lower=self.update / '.'),
                         [self.update])
        self.assertEqual(game_files.layers(self.update, lower=self.base),
                         [self.update, self.base])

    def test_app0_lower_is_read_through_env_compat(self):
        with mock.patch.dict(os.environ, {'EXMBO_APP0_LOWER': str(self.base)}):
            self.assertEqual(game_files.layers(self.update), [self.update, self.base])
        # An empty EXMBO_* value is unset, so the legacy spelling still applies.
        with mock.patch.dict(os.environ, {'EXMBO_APP0_LOWER': '',
                                          'SANCTUARY_APP0_LOWER': str(self.base)}):
            self.assertEqual(game_files.layers(self.update), [self.update, self.base])
        with mock.patch.dict(os.environ, {'EXMBO_APP0_LOWER': '',
                                          'SANCTUARY_APP0_LOWER': ''}):
            self.assertEqual(game_files.layers(self.update), [self.update])

    def test_sce_module_lists_both_layers_update_first(self):
        write(self.update / 'sce_module/libSceFios2.prx')
        names = [path.name for path in
                 game_files.iterdir(self.update, 'sce_module', lower=self.base)]
        self.assertEqual(names, ['libSceFios2.prx', 'libc.prx'])

    def test_partial_dvdroot_merges_with_the_base(self):
        write(self.update / 'dvdroot_ps4/new/file.bin', b'new')
        write(self.base / 'dvdroot_ps4/old/file.bin', b'old')
        write(self.base / 'dvdroot_ps4/new/file.bin', b'base copy')
        found = {str(below): path for below, path in
                 game_files.rglob(self.update, 'dvdroot_ps4', lower=self.base)}
        self.assertEqual(found['new/file.bin'], self.update / 'dvdroot_ps4/new/file.bin')
        self.assertEqual(found['old/file.bin'], self.base / 'dvdroot_ps4/old/file.bin')

    def test_prepare_reads_the_base_eboot_when_the_update_has_none(self):
        # The reported case: an update is a partial set and has no eboot.bin (or libc.prx).
        (self.update / 'eboot.bin').unlink()
        seen = []

        def stop(path):
            seen.append(Path(path))
            raise ValueError('stop here')

        with mock.patch.object(prepare_module, 'read_self', stop):
            with self.assertRaisesRegex(ValueError, 'stop here'):
                prepare_module.prepare(self.update, self.out, lower=self.base)
        self.assertEqual(seen, [self.base / 'eboot.bin'])

    def test_content_profile_reads_the_base_param_sfo(self):
        (self.update / 'sce_sys/param.sfo').unlink()
        content_profile.prepare(self.update, self.out, 'full', lower=self.base)
        profile = json.loads((self.out / 'content-profile.json').read_text(encoding='utf-8'))
        self.assertEqual(profile['title_id'], 'CUSA18683')

    def test_the_profile_finds_base_modules_for_cusa18683(self):
        (self.update / 'eboot.bin').unlink()
        write(self.base / 'sce_module/libSceFios2.prx')
        profile = game_profiles.profile(self.update, lower=self.base)
        self.assertEqual(profile['name'], 'Mobile Suit Gundam Extreme VS. Maxi Boost ON')
        self.assertEqual(profile['modules'], ('libc.prx', 'libSceFios2.prx'))
        self.assertEqual(game_profiles.module_path(self.update, 'libc.prx', lower=self.base),
                         self.base / 'sce_module/libc.prx')


if __name__ == '__main__':
    unittest.main()
