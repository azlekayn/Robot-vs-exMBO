# SPDX-License-Identifier: GPL-2.0-or-later
"""The EXMBO_* names replaced SANCTUARY_* (scripts/env_compat.py)."""
import contextlib
import io
import os
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))

import env_compat  # noqa: E402


class EnvCompatTests(unittest.TestCase):
    def normalize(self, environ):
        out = io.StringIO()
        with contextlib.redirect_stderr(out):
            count = env_compat.normalize(environ)
        return count, out.getvalue()

    def test_legacy_variables_are_copied(self):
        environ = {'SANCTUARY_GAME_DIR': '/games', 'SANCTUARY_LAN': '0'}
        count, note = self.normalize(environ)
        self.assertEqual(count, 2)
        self.assertEqual(environ['EXMBO_GAME_DIR'], '/games')
        self.assertEqual(environ['EXMBO_LAN'], '0')
        self.assertIn('SANCTUARY_* environment variables are deprecated', note)
        # The old names stay for a wrapper or plugin that still reads them.
        self.assertEqual(environ['SANCTUARY_GAME_DIR'], '/games')

    def test_an_empty_new_value_is_unset_so_the_legacy_value_applies(self):
        environ = {'SANCTUARY_GAME_DIR': '/games', 'EXMBO_GAME_DIR': ''}
        self.normalize(environ)
        self.assertEqual(environ['EXMBO_GAME_DIR'], '/games')
        # With no legacy value either, the empty new name is removed.
        environ = {'EXMBO_GAME_DIR': ''}
        self.normalize(environ)
        self.assertNotIn('EXMBO_GAME_DIR', environ)

    def test_lan_off_wins_under_either_name(self):
        for environ in (
            {'SANCTUARY_LAN': '0', 'EXMBO_LAN': '1'},
            {'SANCTUARY_LAN': '1', 'EXMBO_LAN': '0'},
            {'SANCTUARY_LAN': '0', 'EXMBO_LAN': ''},
        ):
            self.normalize(environ)
            self.assertEqual(environ['EXMBO_LAN'], '0')
        environ = {'SANCTUARY_LAN': '1', 'EXMBO_LAN': '1'}
        self.normalize(environ)
        self.assertEqual(environ['EXMBO_LAN'], '1')

    def test_upnp_is_on_unless_a_spelling_says_zero(self):
        for environ, expected in (
            ({'SANCTUARY_UPNP': '1'}, '1'),
            ({'EXMBO_UPNP': '1'}, '1'),
            ({'SANCTUARY_UPNP': 'maybe'}, '1'),
            ({'EXMBO_UPNP': 'false'}, '1'),
            ({'SANCTUARY_UPNP': '1', 'EXMBO_UPNP': '0'}, '0'),
            ({'SANCTUARY_UPNP': '0', 'EXMBO_UPNP': '1'}, '0'),
            ({}, None),
        ):
            self.normalize(environ)
            self.assertEqual(environ.get('EXMBO_UPNP'), expected)

    def test_two_different_security_paths_are_refused(self):
        for suffix in ('SECRET_DIR', 'ROOM_CODE', 'ROOM_CODES_FILE', 'MODS_DIR', 'PLUGINS_DIR'):
            environ = {
                'EXMBO_' + suffix: 's3cr3t-new',
                'SANCTUARY_' + suffix: 's3cr3t-old',
            }
            with self.assertRaises(env_compat.EnvConflict) as caught:
                self.normalize(environ)
            message = str(caught.exception)
            self.assertIn('EXMBO_' + suffix, message)
            self.assertIn('SANCTUARY_' + suffix, message)
            self.assertNotIn('s3cr3t', message)

    def test_a_same_value_and_an_empty_new_value_are_fine(self):
        environ = {'EXMBO_MODS_DIR': '/mods', 'SANCTUARY_MODS_DIR': '/mods'}
        self.normalize(environ)
        self.assertEqual(environ['EXMBO_MODS_DIR'], '/mods')
        environ = {'EXMBO_MODS_DIR': '', 'SANCTUARY_MODS_DIR': '/mods'}
        self.normalize(environ)
        self.assertEqual(environ['EXMBO_MODS_DIR'], '/mods')

    def test_no_note_without_legacy_names(self):
        count, note = self.normalize({'EXMBO_LAN': '1'})
        self.assertEqual(count, 0)
        self.assertEqual(note, '')

    def test_run_py_normalizes_before_reading_the_environment(self):
        text = (Path(__file__).resolve().parents[1] / 'run.py').read_text(encoding='utf-8')
        self.assertLess(
            text.index('normalize_legacy_environment()'),
            text.index("env.get('EXMBO_DATA_DIR'"),
        )


if __name__ == '__main__':
    unittest.main()
