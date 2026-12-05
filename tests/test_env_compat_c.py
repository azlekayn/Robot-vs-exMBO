# SPDX-License-Identifier: GPL-2.0-or-later
"""The C rename helper (src/env_compat.c): fixed list, no environ mutation, same rules."""
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CC = shutil.which('cc') or shutil.which('gcc')

HARNESS = '''\
#include "env_compat.h"
#include <stdio.h>
#include <stdlib.h>
int main(void) {
    exmbo_env_compat();
    const char *keys[] = {"EXMBO_DATA_DIR", "EXMBO_LAN", "EXMBO_UPNP", "EXMBO_MODS_DIR",
                          "EXMBO_ANISOTROPY", "EXMBO_USER_NAME", "EXMBO_SHADNET_PASSWORD",
                          "EXMBO_INTERNAL_WIDTH", "EXMBO_LEGACY_UNKNOWN"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        const char *value = getenv(keys[i]);
        printf("%s=%s\\n", keys[i], value ? value : "");
    }
    return 0;
}
'''


@unittest.skipUnless(CC, 'no C compiler')
class EnvCompatCTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        folder = Path(cls.temp.name)
        (folder / 'harness.c').write_text(HARNESS, encoding='utf-8')
        cls.binary = folder / 'env-compat-test'
        subprocess.run(
            [
                CC,
                '-std=c11',
                '-Wall',
                '-Wextra',
                '-Werror',
                f'-I{ROOT / "src"}',
                str(ROOT / 'src/env_compat.c'),
                str(folder / 'harness.c'),
                '-o',
                str(cls.binary),
            ],
            check=True,
            capture_output=True,
            text=True,
        )

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_helper(self, environ):
        env = dict(os.environ)
        for key in list(env):
            if key.startswith(('SANCTUARY_', 'EXMBO_')):
                env.pop(key)
        env.update(environ)
        return subprocess.run([str(self.binary)], env=env, capture_output=True, text=True)

    @staticmethod
    def values(result):
        return dict(line.split('=', 1) for line in result.stdout.splitlines() if '=' in line)

    def test_empty_new_value_falls_back_to_legacy(self):
        result = self.run_helper({'SANCTUARY_DATA_DIR': '/games', 'EXMBO_DATA_DIR': ''})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.values(result)['EXMBO_DATA_DIR'], '/games')

    def test_lan_and_upnp_keep_the_restrictive_value(self):
        result = self.run_helper({
            'SANCTUARY_LAN': '0', 'EXMBO_LAN': '1',
            'SANCTUARY_UPNP': '1', 'EXMBO_UPNP': '0',
        })
        values = self.values(result)
        self.assertEqual(values['EXMBO_LAN'], '0')
        self.assertEqual(values['EXMBO_UPNP'], '0')
        values = self.values(self.run_helper({'SANCTUARY_UPNP': 'maybe'}))
        self.assertEqual(values['EXMBO_UPNP'], '1')
        # An unset pair has no opinion; the caller's default (on) applies.
        values = self.values(self.run_helper({}))
        self.assertEqual(values['EXMBO_UPNP'], '')

    def test_two_different_security_paths_are_refused_without_printing_values(self):
        result = self.run_helper({
            'SANCTUARY_MODS_DIR': 's3cr3t-old', 'EXMBO_MODS_DIR': 's3cr3t-new',
        })
        self.assertEqual(result.returncode, 2)
        self.assertIn('EXMBO_MODS_DIR', result.stderr)
        self.assertIn('SANCTUARY_MODS_DIR', result.stderr)
        self.assertIn('refusing to choose one', result.stderr)
        self.assertNotIn('s3cr3t', result.stderr)

    def test_helper_read_names_reach_the_new_name(self):
        result = self.run_helper({
            'SANCTUARY_ANISOTROPY': '8',
            'SANCTUARY_USER_NAME': 'Alice',
            'SANCTUARY_SHADNET_PASSWORD': 's3cr3t',
        })
        self.assertEqual(result.returncode, 0, result.stderr)
        values = self.values(result)
        self.assertEqual(values['EXMBO_ANISOTROPY'], '8')
        self.assertEqual(values['EXMBO_USER_NAME'], 'Alice')
        self.assertEqual(values['EXMBO_SHADNET_PASSWORD'], 's3cr3t')
        self.assertNotIn('s3cr3t', result.stderr)

    def test_the_fixed_list_does_not_copy_an_unknown_name(self):
        result = self.run_helper({'SANCTUARY_LEGACY_UNKNOWN': 'value'})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.values(result)['EXMBO_LEGACY_UNKNOWN'], '')

    def test_every_known_name_is_copied_without_mutating_environ_during_iteration(self):
        names = re.findall(
            r'X\((EXMBO_[A-Z0-9_]+)\)',
            (ROOT / 'src/env_compat_names.h').read_text(encoding='utf-8'),
        )
        self.assertGreater(len(names), 150)
        environ = {
            'SANCTUARY_' + name[len('EXMBO_'):]: 'value-' + name
            for name in names
        }
        result = self.run_helper(environ)
        self.assertEqual(result.returncode, 0, result.stderr)
        values = self.values(result)
        self.assertEqual(values['EXMBO_DATA_DIR'], 'value-EXMBO_DATA_DIR')
        self.assertIn('SANCTUARY_* environment variables are deprecated', result.stderr)


if __name__ == '__main__':
    unittest.main()
