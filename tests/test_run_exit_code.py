from paths import ROOT
import sys
import unittest

sys.path.insert(0, str(ROOT))
import run


class ExitCodeLabelTests(unittest.TestCase):
    def test_access_violation_is_named_in_hex(self):
        # Python on Windows reports 0xC0000005 as a signed int.
        self.assertEqual(
            run.exit_code_label(-1073741819, windows=True),
            'exit code 0xC0000005 (access violation)',
        )
        self.assertEqual(
            run.exit_code_label(0xC0000005, windows=True),
            'exit code 0xC0000005 (access violation)',
        )

    def test_common_ntstatus_names(self):
        self.assertEqual(
            run.exit_code_label(0xC00000FD, windows=True),
            'exit code 0xC00000FD (stack overflow)',
        )
        self.assertEqual(
            run.exit_code_label(0xC0000135, windows=True),
            'exit code 0xC0000135 (DLL not found)',
        )

    def test_unknown_status_keeps_the_value(self):
        self.assertEqual(
            run.exit_code_label(-1059192831, windows=True),
            'exit code 0xC0DE0001 (-1059192831)',
        )

    def test_the_port_crash_codes_are_named(self):
        self.assertEqual(
            run.exit_code_label(23, windows=True),
            'exit code 0x00000017 (GPU library assertion)',
        )
        self.assertEqual(
            run.exit_code_label(24, windows=True),
            'exit code 0x00000018 (GPU device lost)',
        )

    def test_a_normal_exit_code_is_still_hex_on_windows(self):
        self.assertEqual(run.exit_code_label(3, windows=True), 'exit code 0x00000003')

    def test_linux_keeps_the_plain_number(self):
        self.assertEqual(run.exit_code_label(-11, windows=False), 'exit code -11')


class ReportedExitStatusTests(unittest.TestCase):
    def test_a_windows_crash_becomes_one(self):
        self.assertEqual(run.reported_exit_status(-1073741819, windows=True), 1)
        self.assertEqual(run.reported_exit_status(0xC0000005, windows=True), 1)

    def test_a_deliberate_small_code_is_kept(self):
        for code in (0, 1, 2, 3, 20, 130):
            self.assertEqual(run.reported_exit_status(code, windows=True), code)

    def test_linux_is_unchanged(self):
        self.assertEqual(run.reported_exit_status(-11, windows=False), -11)
        self.assertEqual(run.reported_exit_status(1, windows=False), 1)


class ToolkitDumpTests(unittest.TestCase):
    # GitHub #4: the launcher refuses an incomplete dump before PLAY; run.py must refuse too, and
    # `scripts/game_profiles.py` links modules from sce_module/ or the dump root (shared resolution).
    def test_a_known_game_without_the_toolkit_is_refused(self):
        self.assertTrue(run.dump_without_toolkit(
            {'name': 'Mobile Suit Gundam Extreme VS. Maxi Boost ON',
             'modules': ('libc.prx', 'libSceFios2.prx')}))

    def test_a_complete_dump_is_not_refused(self):
        self.assertFalse(run.dump_without_toolkit(
            {'name': 'Mobile Suit Gundam Extreme VS. Maxi Boost ON',
             'modules': ('libc.prx', 'libSceFios2.prx', 'libSceNpToolkit2.prx')}))

    def test_an_unknown_title_has_no_profile_to_check(self):
        self.assertFalse(run.dump_without_toolkit({'name': '', 'modules': ()}))


if __name__ == '__main__':
    unittest.main()
