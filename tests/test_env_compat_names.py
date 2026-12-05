# SPDX-License-Identifier: GPL-2.0-or-later
"""The C alias name list is generated from the C/C++ tree and must stay in sync."""
import re
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GENERATOR = ROOT / 'tools/gen_env_compat_names.py'
HEADER = ROOT / 'src/env_compat_names.h'
DIRS = ('src', 'gpu', 'tools', 'packaging/windows')
SUFFIXES = {'.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp'}
LITERAL = re.compile(r'"((?:EXMBO_)[A-Z0-9_]+)"')
NAME = re.compile(r'X\((EXMBO_[A-Z0-9_]+)\)')

sys.path.insert(0, str(ROOT / 'tools'))
import gen_env_compat_names as generator  # noqa: E402


def literals():
    names = set()
    for directory in DIRS:
        for path in (ROOT / directory).rglob('*'):
            if path.suffix.lower() not in SUFFIXES or not path.is_file():
                continue
            try:
                text = path.read_text(encoding='utf-8')
            except (OSError, UnicodeDecodeError):
                continue
            names.update(LITERAL.findall(text))
    return names


class EnvCompatNamesTests(unittest.TestCase):
    def test_the_generator_reproduces_the_header(self):
        generated = subprocess.run(
            [sys.executable, str(GENERATOR)],
            check=True,
            capture_output=True,
            text=True,
        ).stdout
        self.assertEqual(HEADER.read_text(encoding='utf-8'), generated)

    def test_every_exact_literal_is_in_the_header_or_excluded(self):
        header = set(NAME.findall(HEADER.read_text(encoding='utf-8')))
        self.assertTrue(header)
        self.assertEqual(header | set(generator.EXCLUDED), literals())
        self.assertFalse(header & set(generator.EXCLUDED))

    def test_every_excluded_literal_has_a_reason(self):
        for name, reason in generator.EXCLUDED.items():
            self.assertRegex(name, r'^EXMBO_[A-Z0-9_]+$')
            self.assertTrue(reason.strip(), name)

    def test_the_header_has_no_include_guard(self):
        text = HEADER.read_text(encoding='utf-8')
        self.assertNotIn('#ifndef', text)
        self.assertNotIn('#define EXMBO_ENV_COMPAT_NAMES_H', text)


if __name__ == '__main__':
    unittest.main()
