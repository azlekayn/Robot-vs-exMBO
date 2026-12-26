from paths import ROOT
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(ROOT))
import run


class RunIsaTests(unittest.TestCase):
    def test_parse_cpu_features(self):
        self.assertEqual(run.parse_cpu_features('CPU: missing MOVBE, BMI1, LZCNT\n'), ['MOVBE', 'BMI1', 'LZCNT'])
        self.assertEqual(run.parse_cpu_features('CPU: complete\n'), [])

    def test_rewrite_wanted_on_a_complete_cpu_because_of_the_exact_fp_sites(self):
        # Every host needs the RCP/RSQRT rewrite: Intel and AMD disagree there (#9).
        self.assertTrue(run.isa_rewrite_wanted([], {}))
        self.assertTrue(run.isa_rewrite_wanted([], {'EXMBO_DETERMINISTIC_FP': '1'}))
        self.assertTrue(run.isa_rewrite_wanted([], {'EXMBO_DETERMINISTIC_FP': 'auto'}))

    def test_rewrite_wanted_follows_cpu_when_exact_fp_is_off(self):
        self.assertTrue(run.isa_rewrite_wanted(['MOVBE'], {'EXMBO_DETERMINISTIC_FP': '0'}))
        self.assertFalse(run.isa_rewrite_wanted([], {'EXMBO_DETERMINISTIC_FP': '0'}))
        self.assertFalse(run.isa_rewrite_wanted([], {'EXMBO_DETERMINISTIC_FP': 'off'}))
        self.assertFalse(run.isa_rewrite_wanted([], {'EXMBO_DETERMINISTIC_FP': 'flase'}))

    def test_exact_fp_policy_mirrors_the_loader(self):
        # cpu_deterministic_fp_policy(): unset/empty/1/on/true/auto on, anything else off.
        for value in (None, '', '1', 'on', 'true', 'auto'):
            env = {} if value is None else {'EXMBO_DETERMINISTIC_FP': value}
            self.assertTrue(run.deterministic_fp_wanted(env), value)
        for value in ('0', 'off', 'false', 'ON', 'yes', ' '):
            self.assertFalse(run.deterministic_fp_wanted({'EXMBO_DETERMINISTIC_FP': value}), value)

    def test_rewrite_forced(self):
        self.assertTrue(run.isa_rewrite_wanted([], {'EXMBO_ISA_REWRITE': '1'}))
        self.assertTrue(run.isa_rewrite_wanted([], {'EXMBO_ISA_REWRITE': '1',
                                                   'EXMBO_DETERMINISTIC_FP': '0'}))

    def test_a_table_from_an_older_format_is_rewritten(self):
        # The loader only reads the current magic, so a cached G3ISA2 table (or junk) must not make
        # prepare look up to date: that would leave a Haswell-less host without a usable table.
        with tempfile.TemporaryDirectory() as tmp:
            table = Path(tmp) / 'isa-rewrite.bin'
            self.assertFalse(run.isa_table_is_current(table))
            table.write_bytes(b'G3ISA2\0\0' + bytes(64))
            self.assertFalse(run.isa_table_is_current(table))
            table.write_bytes(b'G3ISA4\0\0' + bytes(64))
            self.assertTrue(run.isa_table_is_current(table))

    def test_rewrite_disabled(self):
        # The loader applies EXMBO_ISA_REWRITE=0 to the exact-FP sites too.
        self.assertFalse(run.isa_rewrite_wanted(['MOVBE', 'BMI1'], {'EXMBO_ISA_REWRITE': '0'}))
        self.assertFalse(run.isa_rewrite_wanted([], {'EXMBO_ISA_REWRITE': '0'}))


if __name__ == '__main__':
    unittest.main()
