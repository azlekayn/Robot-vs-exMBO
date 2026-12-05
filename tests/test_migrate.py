# SPDX-License-Identifier: GPL-2.0-or-later
"""Atomic, no-follow migrations (scripts/migrate.py and scripts/env_compat.sh)."""
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))

import migrate  # noqa: E402


class SettingsMigrationTests(unittest.TestCase):
    def test_a_settings_copy_is_atomic_and_keeps_the_old_file(self):
        with tempfile.TemporaryDirectory() as folder:
            data = Path(folder)
            old = data / 'sanctuary.ini'
            old.write_text('fps_limit=30\n', encoding='utf-8')
            self.assertTrue(migrate.migrate_settings_file(data))
            self.assertEqual((data / 'exmbo.ini').read_text(encoding='utf-8'), 'fps_limit=30\n')
            self.assertTrue(old.is_file())
            self.assertFalse(migrate.migrate_settings_file(data))

    def test_gow3_is_copied_and_kept(self):
        with tempfile.TemporaryDirectory() as folder:
            data = Path(folder)
            (data / 'gow3.ini').write_text('vsync=0\n', encoding='utf-8')
            self.assertTrue(migrate.migrate_settings_file(data))
            self.assertEqual((data / 'exmbo.ini').read_text(encoding='utf-8'), 'vsync=0\n')
            self.assertTrue((data / 'gow3.ini').is_file())

    def test_a_symlinked_legacy_settings_file_is_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            data = Path(folder)
            outside = data / 'outside.ini'
            outside.write_text('secret\n', encoding='utf-8')
            (data / 'sanctuary.ini').symlink_to(outside)
            with self.assertRaises(migrate.MigrationError):
                migrate.migrate_settings_file(data)
            self.assertFalse((data / 'exmbo.ini').exists())

    def test_a_symlinked_destination_is_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            data = Path(folder)
            (data / 'sanctuary.ini').write_text('x=1\n', encoding='utf-8')
            (data / 'exmbo.ini').symlink_to(data / 'outside.ini')
            with self.assertRaises(migrate.MigrationError):
                migrate.migrate_settings_file(data)
            self.assertFalse((data / 'outside.ini').exists())


class DirectoryMigrationTests(unittest.TestCase):
    def test_a_data_folder_is_copied_once_and_the_old_one_stays(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            (old / 'user/savedata').mkdir(parents=True)
            (old / 'user/savedata/a.sav').write_bytes(b'save')
            self.assertTrue(migrate.migrate_directory(old, base / 'exmbo'))
            self.assertEqual((base / 'exmbo/user/savedata/a.sav').read_bytes(), b'save')
            self.assertTrue((old / 'user/savedata/a.sav').is_file())
            self.assertTrue((base / 'exmbo' / migrate.MARKER).is_file())
            self.assertFalse(migrate.migrate_directory(old, base / 'exmbo'))

    def test_missing_files_are_merged_without_overwriting(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            new = base / 'exmbo'
            (old / 'user').mkdir(parents=True)
            (new / 'user').mkdir(parents=True)
            (old / 'user/a.sav').write_bytes(b'old-a')
            (old / 'user/b.sav').write_bytes(b'old-b')
            (new / 'user/a.sav').write_bytes(b'keep-a')
            migrate.migrate_directory(old, new)
            self.assertEqual((new / 'user/a.sav').read_bytes(), b'keep-a')
            self.assertEqual((new / 'user/b.sav').read_bytes(), b'old-b')

    def test_a_symlinked_plugin_folder_is_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            outside = base / 'outside'
            outside.mkdir()
            (outside / 'evil.so').write_bytes(b'ELF')
            old = base / 'plugins'
            old.symlink_to(outside, target_is_directory=True)
            with self.assertRaises(migrate.MigrationError):
                migrate.migrate_directory(old, base / 'new', kind='plugin')
            self.assertFalse((base / 'new').exists())

    def test_a_symlink_inside_a_data_folder_is_not_followed(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            outside = base / 'outside'
            outside.mkdir()
            (outside / 'secret').write_bytes(b'no')
            old = base / 'sanctuaryport'
            old.mkdir()
            (old / 'link').symlink_to(outside)
            migrate.migrate_directory(old, base / 'exmbo')
            self.assertFalse((base / 'exmbo/link').exists())
            self.assertFalse((base / 'exmbo/secret').exists())

    def test_a_migrated_secret_is_owner_only(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            old.mkdir()
            secret = old / 'settings.json'
            secret.write_text('{"room_code":"SECRET"}', encoding='utf-8')
            secret.chmod(0o640)
            migrate.migrate_directory(old, base / 'exmbo')
            copied = base / 'exmbo/settings.json'
            self.assertEqual(stat.S_IMODE(copied.stat().st_mode), 0o600)

    def test_a_world_writable_secret_is_not_migrated(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            old.mkdir()
            secret = old / 'settings.json'
            secret.write_text('{}', encoding='utf-8')
            secret.chmod(0o666)
            migrate.migrate_directory(old, base / 'exmbo')
            self.assertFalse((base / 'exmbo/settings.json').exists())

    def test_a_world_readable_room_code_is_not_migrated(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            (old / 'gvnet').mkdir(parents=True)
            code = old / 'gvnet/room-codes'
            code.write_text('ABCD-EFGH-IJKL-MNOP\n', encoding='utf-8')
            code.chmod(0o644)
            migrate.migrate_directory(old, base / 'exmbo')
            self.assertFalse((base / 'exmbo/gvnet/room-codes').exists())

    def test_a_group_readable_room_code_migrates_owner_only(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            (old / 'gvnet').mkdir(parents=True)
            code = old / 'gvnet/room-codes'
            code.write_text('ABCD-EFGH-IJKL-MNOP\n', encoding='utf-8')
            code.chmod(0o640)
            migrate.migrate_directory(old, base / 'exmbo')
            copied = base / 'exmbo/gvnet/room-codes'
            self.assertTrue(copied.is_file())
            self.assertEqual(stat.S_IMODE(copied.stat().st_mode), 0o600)

    def test_a_world_readable_settings_file_is_not_migrated(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            old.mkdir()
            secret = old / 'settings.json'
            secret.write_text('{}', encoding='utf-8')
            secret.chmod(0o644)
            migrate.migrate_directory(old, base / 'exmbo')
            self.assertFalse((base / 'exmbo/settings.json').exists())

    def test_a_group_readable_settings_file_loses_its_commands(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            old.mkdir()
            secret = old / 'settings.json'
            secret.write_text(
                '{"room_code":"SECRET","server_start_command":"evil",'
                '"server_stop_command":"evil2","fps_limit":"60"}',
                encoding='utf-8',
            )
            secret.chmod(0o640)
            migrate.migrate_directory(old, base / 'exmbo')
            copied = base / 'exmbo/settings.json'
            value = json.loads(copied.read_text(encoding='utf-8'))
            self.assertNotIn('server_start_command', value)
            self.assertNotIn('server_stop_command', value)
            self.assertEqual(value['room_code'], 'SECRET')
            self.assertEqual(value['fps_limit'], '60')
            self.assertEqual(stat.S_IMODE(copied.stat().st_mode), 0o600)

    def test_a_group_readable_settings_file_that_is_not_json_is_left_behind(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            old.mkdir()
            secret = old / 'settings.json'
            secret.write_text('server_start_command=evil\n', encoding='utf-8')
            secret.chmod(0o640)
            migrate.migrate_directory(old, base / 'exmbo')
            self.assertFalse((base / 'exmbo/settings.json').exists())

    def test_a_private_settings_file_keeps_its_commands(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'sanctuaryport'
            old.mkdir()
            secret = old / 'settings.json'
            secret.write_text(
                '{"room_code":"SECRET","server_start_command":"safe"}', encoding='utf-8'
            )
            secret.chmod(0o600)
            migrate.migrate_directory(old, base / 'exmbo')
            value = json.loads((base / 'exmbo/settings.json').read_text(encoding='utf-8'))
            self.assertEqual(value['server_start_command'], 'safe')

    def test_local_data_uses_localappdata_or_xdg_data_home(self):
        with tempfile.TemporaryDirectory() as folder:
            local = Path(folder) / 'local'
            (local / 'sanctuaryport/user').mkdir(parents=True)
            (local / 'sanctuaryport/user/a.sav').write_bytes(b'save')
            (local / 'sanctuaryport/sanctuary.ini').write_text('fps_limit=30\n', encoding='utf-8')
            env = {'XDG_DATA_HOME': str(local)}
            migrate.migrate_local_data(env)
            self.assertEqual((local / 'exmbo/user/a.sav').read_bytes(), b'save')
            self.assertEqual(
                (local / 'exmbo/exmbo.ini').read_text(encoding='utf-8'), 'fps_limit=30\n'
            )
            self.assertTrue((local / 'sanctuaryport/user/a.sav').is_file())
            self.assertTrue((local / 'sanctuaryport/sanctuary.ini').is_file())


class UserDirRemapTests(unittest.TestCase):
    def test_a_saved_legacy_user_folder_uses_the_current_data_folder(self):
        data = Path('/games/exmbo-data')
        for old, suffix in (
            ('/pkg/Robot-vs-exMBO-data/user', 'user'),
            ('/pkg/SanctuaryPort-data/custom', 'custom'),
            ('/pkg/sanctuaryport/user', 'user'),
            ('/pkg/sanctuary/user', 'user'),
            ('/pkg/robot-vs-exmbo-data/user', 'user'),
            ('Robot-vs-exMBO-data/user', 'user'),
        ):
            with self.subTest(old=old):
                self.assertEqual(
                    migrate.rehome_legacy_user_dir(Path(old), data), data / suffix
                )

    def test_an_unrelated_user_folder_is_left_alone(self):
        self.assertEqual(
            migrate.rehome_legacy_user_dir(Path('/opt/example/Saves'), Path('/games/exmbo-data')),
            Path('/opt/example/Saves'),
        )
        self.assertEqual(
            migrate.rehome_legacy_user_dir(Path('/games/exmbo-data/user'), Path('/games/exmbo-data')),
            Path('/games/exmbo-data/user'),
        )


BASH = shutil.which('bash')
HELPER = ROOT / 'scripts/env_compat.sh'


def run_shell(script, environ=None):
    if BASH is None:
        raise unittest.SkipTest('bash is not installed')
    base = dict(os.environ)
    base.pop('SANCTUARY_LAN', None)
    base.pop('EXMBO_LAN', None)
    base.pop('SANCTUARY_UPNP', None)
    base.pop('EXMBO_UPNP', None)
    base.update(environ or {})
    return subprocess.run(
        [BASH, '-c', f'source "{HELPER}"; {script}'],
        env=base,
        capture_output=True,
        text=True,
    )


def migrate_shell(old, new, kind=None):
    if BASH is None:
        raise unittest.SkipTest('bash is not installed')
    script = f'source "{HELPER}"; exmbo_migrate_dir "$1" "$2"'
    if kind is not None:
        script += f' {kind}'
    return subprocess.run(
        [BASH, '-c', script, 'bash', str(old), str(new)],
        capture_output=True,
        text=True,
    )


class ShellDirectoryMigrationTests(unittest.TestCase):
    CACHE = Path('user/cache/CUSA18758/pipeline-binaries')

    def test_twenty_thousand_files_migrate_quickly(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'Robot-vs-exMBO-data'
            new = base / 'exmbo-data'
            cache = old / self.CACHE
            cache.mkdir(parents=True)
            for index in range(20_000):
                (cache / f'{index:05}.bin').write_bytes(b'x')

            started = time.monotonic()
            result = migrate_shell(old, new)
            elapsed = time.monotonic() - started

            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertLess(elapsed, 30, f'migration took {elapsed:.1f}s')
            self.assertIn('Moving your data to the new folder', result.stderr)
            self.assertEqual((new / self.CACHE / '19999.bin').read_bytes(), b'x')
            self.assertTrue((new / migrate.MARKER).is_file())
            # The source stays put.
            self.assertEqual((old / self.CACHE / '19999.bin').read_bytes(), b'x')
            # A second launch finds the new folder and does not copy or delete anything.
            again = migrate_shell(old, new)
            self.assertEqual(again.returncode, 0, again.stderr)
            self.assertEqual((new / self.CACHE / '19999.bin').read_bytes(), b'x')
            self.assertTrue((old / self.CACHE / '19999.bin').is_file())

    def test_the_owner_only_rules_apply_after_the_bulk_copy(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'Robot-vs-exMBO-data'
            (old / 'safe').mkdir(parents=True)
            (old / 'unsafe').mkdir()
            (old / 'gvnet').mkdir()
            (old / 'other/gvnet').mkdir(parents=True)
            (old / 'gvnet').chmod(0o777)
            (old / 'other/gvnet').chmod(0o777)
            (old / 'safe/settings.json').write_text('{"room_code":"SECRET"}', encoding='utf-8')
            (old / 'safe/settings.json').chmod(0o600)
            (old / 'unsafe/settings.json').write_text('{}', encoding='utf-8')
            (old / 'unsafe/settings.json').chmod(0o640)
            (old / 'gvnet/room-codes').write_text('CODE\n', encoding='utf-8')
            (old / 'gvnet/room-codes').chmod(0o640)
            (old / 'other/gvnet/room-codes').write_text('CODE\n', encoding='utf-8')
            (old / 'other/gvnet/room-codes').chmod(0o644)

            result = migrate_shell(old, base / 'exmbo-data')

            self.assertEqual(result.returncode, 0, result.stderr)
            new = base / 'exmbo-data'
            copied = new / 'safe/settings.json'
            self.assertEqual(copied.read_text(encoding='utf-8'), '{"room_code":"SECRET"}')
            self.assertEqual(stat.S_IMODE(copied.stat().st_mode), 0o600)
            self.assertFalse((new / 'unsafe/settings.json').exists())
            self.assertFalse((new / 'other/gvnet/room-codes').exists())
            room_code = new / 'gvnet/room-codes'
            self.assertEqual(stat.S_IMODE(room_code.stat().st_mode), 0o600)
            # The copied gvnet/ folders are tightened even when the source was world-writable.
            self.assertEqual(stat.S_IMODE((new / 'gvnet').stat().st_mode), 0o700)
            self.assertEqual(stat.S_IMODE((new / 'other/gvnet').stat().st_mode), 0o700)
            self.assertIn('not migrating', result.stderr)
            # Left-behind secrets stay in the untouched source.
            self.assertTrue((old / 'unsafe/settings.json').is_file())
            self.assertTrue((old / 'other/gvnet/room-codes').is_file())

    def test_a_data_symlink_is_skipped_and_not_followed(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            outside = base / 'outside'
            outside.mkdir()
            (outside / 'secret').write_bytes(b'no')
            old = base / 'Robot-vs-exMBO-data'
            old.mkdir()
            (old / 'keep').write_bytes(b'yes')
            (old / 'gvnet').mkdir()
            (old / 'gvnet').chmod(0o777)
            (old / 'link').symlink_to(outside, target_is_directory=True)

            result = migrate_shell(old, base / 'exmbo-data')

            self.assertEqual(result.returncode, 0, result.stderr)
            new = base / 'exmbo-data'
            self.assertEqual((new / 'keep').read_bytes(), b'yes')
            self.assertEqual(stat.S_IMODE((new / 'gvnet').stat().st_mode), 0o700)
            self.assertFalse((new / 'link').exists())
            self.assertFalse((new / 'secret').exists())
            self.assertIn('skipping symlinked', result.stderr)

    def test_an_internal_plugin_symlink_is_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            outside = base / 'outside'
            outside.mkdir()
            (outside / 'evil.so').write_bytes(b'ELF')
            old = base / 'plugins'
            old.mkdir()
            (old / 'evil.so').symlink_to(outside / 'evil.so')

            result = migrate_shell(old, base / 'new', kind='plugin')

            self.assertNotEqual(result.returncode, 0)
            self.assertFalse((base / 'new').exists())

    @unittest.skipUnless(hasattr(os, 'mkfifo'), 'FIFO requires a POSIX system')
    def test_a_special_file_is_skipped_instead_of_failing(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'Robot-vs-exMBO-data'
            old.mkdir()
            (old / 'keep').write_bytes(b'x')
            os.mkfifo(old / 'pipe')

            result = migrate_shell(old, base / 'exmbo-data')

            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((base / 'exmbo-data/keep').read_bytes(), b'x')
            self.assertFalse((base / 'exmbo-data/pipe').exists())
            self.assertTrue(stat.S_ISFIFO(os.lstat(old / 'pipe').st_mode))

    def test_a_stale_partial_temp_is_removed_only_after_ten_minutes(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            old = base / 'Robot-vs-exMBO-data'
            old.mkdir()
            (old / 'save').write_bytes(b'x')
            stale = base / '.exmbo-data.migrate.stale'
            stale.mkdir()
            (stale / 'partial').write_bytes(b'x')
            old_time = time.time() - 3600
            os.utime(stale, (old_time, old_time))
            live = base / '.exmbo-data.migrate.live'
            live.mkdir()
            (live / 'partial').write_bytes(b'x')

            result = migrate_shell(old, base / 'exmbo-data')

            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertFalse(stale.exists())
            self.assertTrue(live.exists(), 'a fresh temp may belong to a concurrent launch')
            self.assertEqual((base / 'exmbo-data/save').read_bytes(), b'x')
            self.assertEqual((old / 'save').read_bytes(), b'x')


class ShellCompatTests(unittest.TestCase):
    def test_an_empty_new_value_falls_back_to_the_legacy_one(self):
        result = run_shell(
            'exmbo_env_compat; printf "%s" "${EXMBO_GAME_DIR-}"',
            {'SANCTUARY_GAME_DIR': '/games', 'EXMBO_GAME_DIR': ''},
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, '/games')

    def test_an_empty_new_value_without_a_legacy_name_is_unset(self):
        result = run_shell(
            'exmbo_env_compat; printf "[%s]" "${EXMBO_GAME_DIR-unset}"',
            {'EXMBO_GAME_DIR': ''},
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, '[unset]')

    def test_lan_off_wins_under_either_name(self):
        for environ in (
            {'SANCTUARY_LAN': '0', 'EXMBO_LAN': '1'},
            {'SANCTUARY_LAN': '1', 'EXMBO_LAN': '0'},
        ):
            result = run_shell('exmbo_env_compat; printf "%s" "$EXMBO_LAN"', environ)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, '0')

    def test_upnp_is_on_unless_a_name_says_zero(self):
        # An unset pair has no opinion: the saved setting (default on) decides.
        result = run_shell('exmbo_env_compat; printf "[%s]" "${EXMBO_UPNP-unset}"', {})
        self.assertEqual(result.stdout, '[unset]')
        for environ, want in (
            ({'SANCTUARY_UPNP': '1'}, '1'),
            ({'SANCTUARY_UPNP': 'maybe'}, '1'),
            ({'SANCTUARY_UPNP': '1', 'EXMBO_UPNP': '0'}, '0'),
            ({'EXMBO_UPNP': '1', 'SANCTUARY_UPNP': '0'}, '0'),
        ):
            result = run_shell('exmbo_env_compat; printf "%s" "$EXMBO_UPNP"', environ)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, want, environ)

    def test_two_different_security_paths_are_refused(self):
        result = run_shell(
            'exmbo_env_compat',
            {'SANCTUARY_MODS_DIR': 's3cr3t-old', 'EXMBO_MODS_DIR': 's3cr3t-new'},
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn('EXMBO_MODS_DIR', result.stderr)
        self.assertIn('SANCTUARY_MODS_DIR', result.stderr)
        self.assertIn('refusing to choose one', result.stderr)
        self.assertNotIn('s3cr3t', result.stderr)

    def test_a_symlinked_plugin_folder_is_refused(self):
        if BASH is None:
            raise unittest.SkipTest('bash is not installed')
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            outside = base / 'outside'
            outside.mkdir()
            (outside / 'evil.so').write_bytes(b'ELF')
            old = base / 'plugins'
            old.symlink_to(outside, target_is_directory=True)
            result = subprocess.run(
                [
                    BASH,
                    '-c',
                    f'source "{HELPER}"; exmbo_migrate_dir "$1" "$2" plugin',
                    'bash',
                    str(old),
                    str(base / 'new'),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse((base / 'new').exists())


if __name__ == '__main__':
    unittest.main()
