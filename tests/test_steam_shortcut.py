from paths import ROOT  # noqa: F401  (puts scripts/ on the path)
import binascii
import shutil
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

import steam_shortcut as steam

try:
    from PIL import Image
except ImportError:  # the pictures need Pillow
    Image = None


class VdfTests(unittest.TestCase):
    def test_round_trip_keeps_strings_numbers_and_nested_maps(self):
        tree = {'shortcuts': {'0': {'appid': 0x80000001, 'AppName': 'A', 'tags': {'0': 'favorite'}, 'IsHidden': 0}}}
        data = steam.dump_vdf(tree)
        self.assertEqual(steam.parse_vdf(data), tree)
        self.assertEqual(steam.dump_vdf(steam.parse_vdf(data)), data)

    def test_empty_file_of_steam(self):
        # What Steam writes when there are no shortcuts.
        self.assertEqual(steam.parse_vdf(b'\x00shortcuts\x00\x08\x08'), {'shortcuts': {}})
        self.assertEqual(steam.dump_vdf({'shortcuts': {}}), b'\x00shortcuts\x00\x08\x08')

    def test_app_id_is_the_crc_of_exe_and_name_with_the_top_bit(self):
        exe = '"' + str(Path(tempfile.gettempdir()) / 'Robot vs exMBO.AppImage') + '"'
        expected = binascii.crc32((exe + steam.APP_NAME).encode()) | 0x80000000
        self.assertEqual(steam.shortcut_appid(exe, steam.APP_NAME), expected)
        self.assertGreaterEqual(expected, 0x80000000)


class PlatformTests(unittest.TestCase):
    def test_windows_looks_in_the_registry_folder_then_the_usual_ones(self):
        class Key:
            def __enter__(self): return self
            def __exit__(self, *a): return False
        registry = types.SimpleNamespace(HKEY_CURRENT_USER=1, OpenKey=lambda *a: Key(),
                                         QueryValueEx=lambda key, name: ('D:/Games/Steam', 1))
        with mock.patch.object(steam, 'WINDOWS', True), mock.patch.dict(sys.modules, {'winreg': registry}):
            roots = steam.steam_roots()
        self.assertEqual(roots[0], Path('D:/Games/Steam'))
        self.assertIn(Path('C:/Program Files (x86)/Steam'), roots)

    def test_steam_is_running_by_the_process_list(self):
        windows = mock.Mock(stdout='steam.exe   1234 Console   1   150,000 K')
        with mock.patch.object(steam, 'WINDOWS', True), mock.patch.object(steam.subprocess, 'run', return_value=windows):
            self.assertTrue(steam.steam_running())
        nothing = mock.Mock(stdout='INFO: No tasks are running which match the specified criteria.')
        with mock.patch.object(steam, 'WINDOWS', True), mock.patch.object(steam.subprocess, 'run', return_value=nothing):
            self.assertFalse(steam.steam_running())
        with mock.patch.object(steam, 'WINDOWS', False), \
                mock.patch.object(steam.subprocess, 'run', return_value=mock.Mock(returncode=0)) as run:
            self.assertTrue(steam.steam_running())
        self.assertEqual(run.call_args.args[0][0], 'pgrep')


@unittest.skipIf(Image is None, 'Pillow is needed for the pictures')
class LogoTests(unittest.TestCase):
    def test_only_a_large_icon_with_a_transparent_background_is_an_emblem(self):
        self.assertTrue(steam.usable_emblem(Image.new('RGBA', (256, 256), (0, 0, 0, 0))))
        self.assertFalse(steam.usable_emblem(Image.new('RGBA', (128, 128), (0, 0, 0, 0))))
        self.assertFalse(steam.usable_emblem(Image.new('RGB', (512, 512), (200, 200, 200))))

    def test_the_logo_without_an_emblem_is_just_the_title_lines(self):
        emblem = Image.new('RGBA', (256, 256), (230, 180, 40, 255))
        with_mark, text_only = steam.make_logo(emblem, 600), steam.make_logo(None, 600)
        self.assertEqual(with_mark.width, text_only.width)
        self.assertLess(text_only.height, with_mark.height)
        self.assertGreater(text_only.getbbox()[3], 0)


@unittest.skipIf(Image is None, 'Pillow is needed for the pictures')
class AddToSteamTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.root, True)
        self.game = self.root / 'game'
        (self.game / 'sce_sys').mkdir(parents=True)
        Image.new('RGB', (1920, 1080), (90, 20, 20)).save(self.game / 'sce_sys' / 'pic1.png')
        self.icon = self.root / 'icon.png'
        Image.new('RGBA', (256, 256), (230, 180, 40, 255)).save(self.icon)
        self.steam = self.root / 'steam'
        for account in ('1111', '2222'):
            (self.steam / 'userdata' / account / 'config').mkdir(parents=True)
        (self.steam / 'userdata' / '0').mkdir()  # the anonymous account is skipped
        other = {'shortcuts': {'0': {'appid': 5, 'AppName': 'Other', 'Exe': '"/x"', 'tags': {'0': 'keep'}}}}
        (self.steam / 'userdata' / '2222' / 'config' / 'shortcuts.vdf').write_bytes(steam.dump_vdf(other))
        self.command = (str(self.root / 'sanctuary.AppImage'), '--play', str(self.root))

    def add(self, **kwargs):
        return steam.add_to_steam(self.game, self.command, self.icon, steam_root=self.steam, running=False, **kwargs)

    def shortcuts(self, account):
        return steam.parse_vdf((self.steam / 'userdata' / account / 'config' / 'shortcuts.vdf').read_bytes())['shortcuts']

    def test_every_account_gets_the_shortcut_and_the_five_pictures(self):
        result = self.add()
        self.assertEqual((result['accounts'], result['updated']), (2, False))
        app_id = result['app_id']
        entry = next(iter(self.shortcuts('1111').values()))
        self.assertEqual((entry['AppName'], entry['Exe'], entry['LaunchOptions']),
                         (steam.APP_NAME, '"' + self.command[0] + '"', '--play'))
        self.assertEqual(entry['appid'], app_id)
        grid = self.steam / 'userdata' / '1111' / 'config' / 'grid'
        sizes = {f'{app_id}p.png': steam.CAPSULE, f'{app_id}.png': steam.WIDE, f'{app_id}_hero.png': steam.HERO}
        for name, size in sizes.items():
            with Image.open(grid / name) as picture:
                self.assertEqual(picture.size, size, name)
        with Image.open(grid / f"{app_id}_logo.png") as logo:
            self.assertEqual(logo.mode, "RGBA")
        self.assertTrue((grid / f'{app_id}.json').is_file())
        self.assertEqual(entry['icon'], str(grid / f'{app_id}_icon.png'))

    def test_other_shortcuts_stay_and_a_backup_is_made(self):
        self.add()
        shortcuts = self.shortcuts('2222')
        self.assertEqual(shortcuts['0']['AppName'], 'Other')
        self.assertEqual(shortcuts['0']['tags'], {'0': 'keep'})
        self.assertEqual(shortcuts['1']['AppName'], steam.APP_NAME)
        self.assertTrue((self.steam / 'userdata' / '2222' / 'config' / 'shortcuts.vdf.sanctuary-backup').is_file())

    def test_adding_again_updates_the_same_shortcut(self):
        self.add()
        self.command = (str(self.root / 'sanctuary.AppImage'), '--play', str(self.root))
        result = self.add()
        self.assertTrue(result['updated'])
        self.assertEqual(len([v for v in self.shortcuts('2222').values() if v['AppName'] == steam.APP_NAME]), 1)

    def test_a_shortcut_named_after_the_old_title_keeps_its_appid_and_art(self):
        config = self.steam / 'userdata' / '1111' / 'config'
        grid = config / 'grid'
        grid.mkdir(parents=True, exist_ok=True)
        (grid / '7_hero.png').write_bytes(b'custom hero')
        icon = grid / '7_custom_icon.png'
        icon.write_bytes(b'custom icon')
        controller = config / 'controller_configs' / '7' / 'config.vdf'
        controller.parent.mkdir(parents=True)
        controller.write_bytes(b'controller config')
        tree = {'shortcuts': {'0': {'appid': 7, 'AppName': 'SanctuaryPort', 'Exe': '"/old"',
                                    'icon': str(icon), 'tags': {'0': 'keep'}, 'LastPlayTime': 12}}}
        (config / 'shortcuts.vdf').write_bytes(steam.dump_vdf(tree))
        new_appid = steam.shortcut_appid('"' + self.command[0] + '"', steam.APP_NAME)
        self.assertNotEqual(new_appid, 7)
        result = self.add()
        self.assertTrue(result['updated'])
        self.assertEqual(result['app_id'], 7)
        entry = self.shortcuts('1111')['0']
        self.assertEqual(entry['AppName'], steam.APP_NAME)
        self.assertEqual(entry['appid'], 7)
        self.assertEqual(entry['icon'], str(icon))
        self.assertEqual(entry['tags'], {'0': 'keep'})
        self.assertEqual(entry['LastPlayTime'], 12)
        # The old app id owns the custom art and the controller config; neither is regenerated.
        self.assertEqual((grid / '7_hero.png').read_bytes(), b'custom hero')
        self.assertEqual(controller.read_bytes(), b'controller config')
        self.assertFalse((grid / f'{new_appid}_hero.png').exists())

    def test_the_old_full_title_and_sanctuaryport_do_not_make_a_duplicate(self):
        tree = {'shortcuts': {
            '0': {'appid': 7, 'AppName': 'SanctuaryPort', 'Exe': '"/old"'},
            '1': {'appid': 8, 'AppName': steam.LEGACY_APP_NAMES[0], 'Exe': '"/older"'},
        }}
        config = self.steam / 'userdata' / '1111' / 'config'
        config.mkdir(parents=True, exist_ok=True)
        (config / 'shortcuts.vdf').write_bytes(steam.dump_vdf(tree))
        result = self.add()
        self.assertTrue(result['updated'])
        shortcuts = self.shortcuts('1111')
        ours = [v for v in shortcuts.values() if v['AppName'] == steam.APP_NAME]
        self.assertEqual(len(ours), 1)
        self.assertEqual(ours[0]['appid'], 7)

    def test_steam_open_and_steam_missing_are_refused(self):
        with self.assertRaises(steam.SteamError) as caught:
            steam.add_to_steam(self.game, self.command, self.icon, steam_root=self.steam, running=True)
        self.assertEqual(caught.exception.code, 'running')
        with self.assertRaises(steam.SteamError) as caught:
            steam.add_to_steam(self.game, self.command, self.icon, steam_root=self.root / 'none', running=False)
        self.assertEqual(caught.exception.code, 'no_steam')
        self.assertFalse((self.steam / 'userdata' / '1111' / 'config' / 'shortcuts.vdf').exists())

    def test_a_game_folder_without_the_background_is_refused(self):
        (self.game / 'sce_sys' / 'pic1.png').unlink()
        with self.assertRaises(steam.SteamError) as caught:
            self.add()
        self.assertEqual(caught.exception.code, 'no_art')


if __name__ == '__main__':
    unittest.main()
