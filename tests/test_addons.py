from pathlib import Path
import json
import tempfile

import paths  # noqa: F401  (puts scripts/ on sys.path)
import unittest

import addons


class DiscoveryTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.port = self.root / 'port'
        self.port.mkdir()
        self.cwd = self.root / 'cwd'
        self.cwd.mkdir()
        self.home = self.root / 'home'
        self.home.mkdir()
        self.game = self.root / 'games' / 'CUSA18758'
        (self.game / 'sce_sys').mkdir(parents=True)

    def addon(self, addcont, title, label):
        folder = addcont / title / label
        (folder / 'sce_sys').mkdir(parents=True)
        (folder / 'sce_sys' / 'param.sfo').write_bytes(b'fixture')
        return folder

    def beside_the_game(self):
        return self.game.parent / 'addcont'

    def discover(self, title='CUSA18758', extra=()):
        return addons.discover(self.game, title, self.port, home=self.home, cwd=self.cwd,
                               extra=extra)

    def settings(self, install_dir):
        data = self.root / 'data'
        data.mkdir()
        (data / 'settings.json').write_text(json.dumps({'install_dir': install_dir}),
                                            encoding='utf-8')
        return data

    def test_configured_install_folder_is_searched(self):
        games = self.root / 'custom-games'
        folder = self.addon(games / 'addcont', 'CUSA18758', 'ABCDEFGHIJKLMNOP')
        data = self.settings(str(games))
        self.assertEqual(addons.settings_root(data), folder.parent.parent)
        self.assertEqual(self.discover(extra=[addons.settings_root(data)]), [folder.parent])

    def test_a_configured_install_folder_without_addcont_is_skipped(self):
        games = self.root / 'custom-games'
        games.mkdir()
        self.assertIsNone(addons.settings_root(self.settings(str(games))))

    def test_no_readable_setting_means_no_configured_root(self):
        self.assertIsNone(addons.settings_root(self.root / 'missing'))
        data = self.root / 'data'
        data.mkdir()
        for text in ('{not json', '{"install_dir": 7}', '[]'):
            (data / 'settings.json').write_text(text, encoding='utf-8')
            self.assertIsNone(addons.settings_root(data))

    def test_add_on_beside_the_game(self):
        folder = self.addon(self.beside_the_game(), 'CUSA18758', 'ABCDEFGHIJKLMNOP')
        self.assertEqual(self.discover(), [folder.parent])

    def test_other_region_release_is_found_after_the_game_s_own(self):
        own = self.addon(self.beside_the_game(), 'CUSA18758', 'ABCDEFGHIJKLMNOP')
        pal = self.addon(self.beside_the_game(), 'CUSA18683', 'QPONMLKJIHGFEDCB')
        self.assertEqual(self.discover(), [own.parent, pal.parent])

    def test_launcher_home_games_folder(self):
        folder = self.addon(self.home / 'Games' / 'PS4' / 'addcont', 'CUSA18758', 'ABCDEFGHIJKLMNOP')
        self.assertEqual(self.discover(), [folder.parent])

    def test_nothing_installed_and_where_it_goes(self):
        self.assertEqual(self.discover(), [])
        self.assertEqual(addons.expected(self.game, 'CUSA18758'),
                         str(self.beside_the_game() / 'CUSA18758'))
        self.assertTrue(addons.expected(self.game, None).endswith('addcont/<TITLE_ID>'))

    def test_folders_that_are_not_title_ids_are_ignored(self):
        addcont = self.beside_the_game()
        (addcont / 'readme').mkdir(parents=True)
        (addcont / 'CUSA18758.txt').mkdir(parents=True)
        self.assertEqual(self.discover(), [])

    def test_roots_are_unique_and_existing_only(self):
        addcont = self.beside_the_game()
        (addcont / 'CUSA18758').mkdir(parents=True)
        found = addons.roots(self.game, self.port, home=self.home, cwd=self.cwd)
        self.assertEqual(found, [addcont])


if __name__ == '__main__':
    unittest.main()
