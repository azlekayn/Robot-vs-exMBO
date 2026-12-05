"""The one Win32 alias rule used by the updater, PKG extractor and fetchers (F4)."""
import unittest

from paths import ROOT  # noqa: F401 - puts scripts/ on sys.path
from winpath import windows_alias

ALIASES = [
    'CON', 'con', 'PRN', 'AUX', 'NUL',
    'aux.txt', 'COM1.log', 'LPT9', 'NUL.txt',
    'CONIN$', 'conin$', 'CONOUT$', 'conout$',
    'COM¹', 'COM²', 'COM³', 'LPT¹', 'LPT²', 'LPT³',
    'COM¹.log', 'LPT².txt',
    'ＣＯＮ', 'ＬＰＴ²',
    '𝐂𝐎𝐍', 'ⅭON', 'COM①', 'COM⁴', 'COM𝟏',
    'file.', 'file ', '.. ', '...', 'CON .txt',
]

NOT_ALIASES = [
    'CONSOLE', 'COM0', 'COM10', 'LPT0', 'LPT10', 'conin', 'dollar$',
    'file.txt', '..x', 'normal name', 'com1x', 'CONIN', 'CONOUT',
]


class WinPathAliasTests(unittest.TestCase):
    def test_every_listed_alias_is_rejected(self):
        for name in ALIASES:
            with self.subTest(name=name):
                self.assertTrue(windows_alias(name))

    def test_ordinary_names_are_kept(self):
        for name in NOT_ALIASES:
            with self.subTest(name=name):
                self.assertFalse(windows_alias(name))


if __name__ == '__main__':
    unittest.main()
