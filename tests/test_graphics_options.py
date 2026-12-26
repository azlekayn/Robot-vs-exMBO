import json
import re
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

import paths  # noqa: F401 (puts scripts/ on sys.path)
import game_profiles
import graphics_options as g


class GraphicsOptionsTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.ini = Path(self.temp.name) / 'exmbo.ini'
        self.state = Path(self.temp.name) / 'state.json'

    def tearDown(self):
        self.temp.cleanup()

    def test_defaults_and_invalid_values(self):
        self.ini.write_text(
            'render_resolution=8K\nengine_fps=90\nstale_readback=yes\n',
            encoding='utf-8',
        )
        options, reverted = g.prepare(self.ini, self.state)
        self.assertFalse(reverted)
        self.assertEqual(
            options,
            {
                'render_resolution': 'native',
                'engine_fps': '120',
                'deferred_readback': '1',
                'stale_readback': '1',
                'async_shaders': '1',
            },
        )

    def test_corrupt_state_file_preserves_current_settings(self):
        self.ini.write_text(
            'render_resolution=1440p\nengine_fps=240\n',
            encoding='utf-8',
        )
        self.state.write_text('{invalid json', encoding='utf-8')

        options, reverted = g.prepare(self.ini, self.state)

        self.assertFalse(reverted)
        self.assertEqual(options['render_resolution'], '1440p')
        self.assertEqual(options['engine_fps'], '240')

    def test_corrupt_state_file_preserves_current_settings(self):
        self.ini.write_text('render_resolution=1440p\nengine_fps=240\n', encoding='utf-8')
        self.state.write_text('{invalid json', encoding='utf-8')

        options, reverted = g.prepare(self.ini, self.state)

        self.assertFalse(reverted)
        self.assertEqual(options['render_resolution'], '1440p')
        self.assertEqual(options['engine_fps'], '240')

    def test_write_keys_keeps_other_lines(self):
        self.ini.write_text(
            '# comment\nshow_fps=1\nengine_fps=60\n',
            encoding='utf-8',
        )
        g.write_keys(self.ini, {'engine_fps': '240', 'vsync': '0'})
        self.assertEqual(
            self.ini.read_text(encoding='utf-8'),
            '# comment\nshow_fps=1\nengine_fps=240\nvsync=0\n',
        )

    def test_write_keys_refuses_a_symlinked_settings_file(self):
        outside = Path(self.temp.name) / 'outside.ini'
        outside.write_text('keep=1\n', encoding='utf-8')
        self.ini.symlink_to(outside)
        with self.assertRaises(OSError):
            g.write_keys(self.ini, {'engine_fps': '240'})
        self.assertEqual(outside.read_text(encoding='utf-8'), 'keep=1\n')

    def test_unconfirmed_restart_is_tried_once_then_reverted(self):
        self.ini.write_text(
            'render_resolution=1440p\nengine_fps=120\n',
            encoding='utf-8',
        )
        good, _ = g.prepare(self.ini, self.state)
        g.write_keys(
            self.ini,
            {
                'render_resolution': '4K',
                'engine_fps': '240',
                'restart_unconfirmed': '1',
            },
        )

        tried, reverted = g.prepare(self.ini, self.state)
        self.assertFalse(reverted)
        self.assertEqual(
            (tried['render_resolution'], tried['engine_fps']),
            ('4K', '240'),
        )

        back, reverted = g.prepare(self.ini, self.state)
        self.assertTrue(reverted)
        self.assertEqual(back, good)

        ini = g.read_ini(self.ini)
        self.assertEqual(
            (ini['render_resolution'], ini['restart_unconfirmed']),
            ('1440p', '0'),
        )

    def test_confirmed_restart_becomes_the_last_good(self):
        g.prepare(self.ini, self.state)
        g.write_keys(
            self.ini,
            {'engine_fps': '240', 'restart_unconfirmed': '1'},
        )
        g.prepare(self.ini, self.state)
        g.write_keys(self.ini, {'restart_unconfirmed': '0'})
        g.prepare(self.ini, self.state)

        self.assertEqual(
            json.loads(self.state.read_text())['last_good']['engine_fps'],
            '240',
        )

    def test_patch_names(self):
        launcher = [
            'Bug Fix - Texture Corruption Fix',
            'Frame Rate Patch - 120 FPS',
            'Skip Any Video With X Button',
        ]
        options = g.startup_options(
            {'render_resolution': '1440p', 'engine_fps': '240'}
        )
        self.assertEqual(
            g.patch_names(launcher, options),
            [
                'Skip Any Video With X Button',
                'Resolution Patch - 1440p',
                'Frame Rate Patch - 240 FPS',
            ],
        )

        native = g.startup_options({'engine_fps': '60'})
        self.assertEqual(
            g.patch_names(
                ['Resolution Patch - 4K', 'Skip Any Video With X Button'],
                native,
            ),
            ['Skip Any Video With X Button'],  # native: no resolution patch, no texture fix added
        )

    def test_resolution_labels_show_the_size_and_aspect_ratio(self):
        self.assertEqual(g.resolution_label('native'), 'Native · 1920 × 1080 · 16:9')
        self.assertEqual(g.resolution_label('480p'), '480p · 854 × 480 · 16:9')
        self.assertEqual(g.resolution_label('900p'), '900p · 1600 × 900 · 16:9')
        self.assertEqual(g.resolution_label('3440x1440'), '3440 × 1440 · 21:9 (beta)')
        self.assertEqual(g.resolution_label('5120x1440'), '5120 × 1440 · 32:9 (beta)')
        self.assertEqual(g.resolution_label('2560x1600'), '2560 × 1600 · 16:10 (beta)')
        self.assertEqual(g.resolution_label('1280x800'), '1280 × 800 · 16:10')  # the Steam Deck's screen, tested
        self.assertEqual(g.resolution_label('1280x960'), '1280 × 960 · 4:3')
        self.assertEqual(g.resolution_label('1920x1440'), '1920 × 1440 · 4:3 (beta)')
        self.assertEqual(g.resolution_label('3840x1080'), '3840 × 1080 · 32:9')  # a mod's size, not beta
        self.assertEqual(g.resolution_label('1600x1200'), '1600 × 1200 · 4:3')
        self.assertEqual(g.resolution_label('custom'), 'custom')
        # Every ultrawide and 16:10 size is beta; the 16:9 ones are not.
        self.assertEqual([r for r in g.RESOLUTIONS if g.resolution_label(r).endswith('(beta)')],
                         list(g.BETA_RESOLUTIONS))

    def test_resolutions_of_enabled_mods(self):
        # A mod's "Resolution Patch - <size>" is a render resolution only while its mod is on.
        self.assertEqual(g.resolutions(), g.RESOLUTIONS)
        self.assertEqual(g.resolutions(['3840x1080', '4K']), g.RESOLUTIONS + ('3840x1080',))
        ini = {'render_resolution': '3840x1080', 'engine_fps': '60'}
        self.assertEqual(g.startup_options(ini)['render_resolution'], 'native')
        options = g.startup_options(ini, ['3840x1080'])
        self.assertEqual(options['render_resolution'], '3840x1080')
        self.assertEqual(g.patch_names(['Bug Fix - Texture Corruption Fix'], options), ['Resolution Patch - 3840x1080'])

    def test_a_confirmed_mod_resolution_is_restored_while_its_mod_is_on(self):
        with tempfile.TemporaryDirectory() as folder:
            ini, state = Path(folder) / 'exmbo.ini', Path(folder) / 'state.json'
            g.write_keys(ini, {'render_resolution': '3840x1080', 'engine_fps': '60'})
            tried, _ = g.prepare(ini, state, ['3840x1080'])
            self.assertEqual(tried['render_resolution'], '3840x1080')
            g.write_keys(ini, {'render_resolution': '4K', 'restart_unconfirmed': '1'})
            self.assertEqual(g.prepare(ini, state, ['3840x1080'])[0]['render_resolution'], '4K')  # attempt
            options, reverted = g.prepare(ini, state, ['3840x1080'])  # the restart never confirmed
            self.assertTrue(reverted)
            self.assertEqual(options['render_resolution'], '3840x1080')

    def test_engine_rate_100_for_100hz_displays(self):
        self.assertIn(100, g.ENGINE_FPS)
        options = g.startup_options({'render_resolution': 'native', 'engine_fps': '100'})
        self.assertEqual(options['engine_fps'], '100')
        self.assertEqual(g.patch_names(['Bug Fix - Texture Corruption Fix'], options),
                         ['Bug Fix - Texture Corruption Fix', 'Frame Rate Patch - 100 FPS'])
        self.assertEqual(g.startup_options({'engine_fps': '90'})['engine_fps'], '120')  # not a choice: the default

    def test_applied_engine_fps(self):
        self.assertEqual(
            g.applied_engine_fps(
                ['Skip Any Video With X Button', 'Frame Rate Patch - 240 FPS']
            ),
            240,
        )
        self.assertEqual(
            g.applied_engine_fps(['Frame Rate Patch - 120 FPS']),
            120,
        )
        self.assertEqual(
            g.applied_engine_fps(['Frame Rate Patch - 100 FPS']),
            100,
        )
        self.assertEqual(
            g.applied_engine_fps(['Bug Fix - Texture Corruption Fix']),
            60,
        )
        self.assertEqual(g.applied_engine_fps([]), 60)

    def test_environment(self):
        env = g.environment(
            g.startup_options({'stale_readback': '0'})
        )
        self.assertEqual(
            env,
            {
                'EXMBO_DEFERRED_READBACK': '1',
                'EXMBO_STALE_READBACK': '0',
                'EXMBO_ASYNC_SHADERS': '1',
            },
        )

    def test_startup_environment_is_read_from_the_ini(self):
        # Unset: V-Sync off (the launcher's default), MSAA left to the driver.
        self.assertEqual(g.startup_environment({}), {'EXMBO_VSYNC': '0'})
        ini = {'vertical_sync': '1', 'vsync': '0', 'no_msaa': '0'}
        self.assertEqual(
            g.startup_environment(ini),
            {'EXMBO_VSYNC': '1', 'EXMBO_NO_MSAA': '0'},
        )
        # An explicit value in the caller's environment is an A/B test: it wins and is not ours.
        self.assertEqual(
            g.startup_environment(ini, {'EXMBO_NO_MSAA'}),
            {'EXMBO_VSYNC': '1'},
        )
        # Empty or unknown is "Automatic": never exported (the driver decides).
        self.assertEqual(g.startup_environment({'no_msaa': ''}), {'EXMBO_VSYNC': '0'})
        self.assertEqual(g.startup_environment({'no_msaa': 'bogus'}), {'EXMBO_VSYNC': '0'})
        # The in-game menu's key alone is not the launcher's key: the menu now writes both.
        self.assertEqual(g.startup_environment({'vsync': '1'}), {'EXMBO_VSYNC': '0'})

    def test_menu_confirmation_is_read_from_the_ini(self):
        """Controls' Menu confirmation reaches the runtime as EXMBO_MENU_CONFIRM_SWAP.

        The runtime answers the game's sceSystemServiceParamGetInt(1000) with it (1 = cross,
        0 = circle), which is the console-wide layout a real Asia PS4 reports as circle. Cross is
        the answer before the option was wired, so the default ("0", or a missing key) exports
        nothing and a US/EU install behaves as it always did; only the swap is exported."""
        cross = {'EXMBO_VSYNC': '0'}
        self.assertEqual(g.startup_environment({'menu_confirm_swap': '0'}), cross)
        self.assertEqual(g.startup_environment({}), cross)
        self.assertEqual(
            g.startup_environment({'menu_confirm_swap': '1'}),
            {'EXMBO_VSYNC': '0', 'EXMBO_MENU_CONFIRM_SWAP': '1'},
        )
        # An explicit value in the caller's environment is an A/B test: it wins and is not ours.
        self.assertEqual(
            g.startup_environment({'menu_confirm_swap': '1'}, {'EXMBO_MENU_CONFIRM_SWAP'}),
            cross,
        )

    def test_menu_confirmation_accepts_the_launcher_ini_spellings(self):
        """The ini means the same to both readers (launcher-rust/src/core/ini.rs).

        A hand-edited ini, or `--set menu_confirm_swap=circle`, writes text the launcher's own
        reader maps to 1/0; the game must not keep cross just because the Python side only knew
        "1". The older `menu_confirm` alias counts when the primary key is absent."""
        swapped = {'EXMBO_VSYNC': '0', 'EXMBO_MENU_CONFIRM_SWAP': '1'}
        for text in ('1', 'circle', 'Circle', 'swapped', 'true', 'yes', 'on', ' 1 '):
            self.assertEqual(g.startup_environment({'menu_confirm_swap': text}), swapped, text)
        for text in ('0', 'cross', 'false', 'no', 'off', '', 'bogus'):
            self.assertEqual(g.startup_environment({'menu_confirm_swap': text}), {'EXMBO_VSYNC': '0'}, text)
        self.assertEqual(g.startup_environment({'menu_confirm': 'circle'}), swapped)
        self.assertEqual(g.startup_environment({'menu_confirm': 'cross'}), {'EXMBO_VSYNC': '0'})
        # The primary key wins over the alias, whatever the order in the file.
        self.assertEqual(
            g.startup_environment({'menu_confirm_swap': '0', 'menu_confirm': 'circle'}),
            {'EXMBO_VSYNC': '0'},
        )

    def test_the_launcher_sends_no_menu_confirmation(self):
        """Review F1: exmbo.ini is the one source for the confirm button.

        The launcher writes Controls' Menu confirmation to exmbo.ini and exports nothing
        (launcher-rust/src/core/env.rs), because run.py treats a caller value as the player's own
        A/B test: a settings.json copy would then shadow the saved ini choice (#2: the launcher
        showed Circle while the game still answered Cross). A value an older launcher left in the
        restarting process's environment is derived, so "Apply and restart" drops it and the ini
        decides."""
        # No caller value: the ini's swap is what the game gets, and the start records it so a
        # later restart re-derives it rather than keeping it.
        derived = g.startup_environment({'menu_confirm_swap': '1'}, set())
        self.assertEqual(derived, {'EXMBO_VSYNC': '0', 'EXMBO_MENU_CONFIRM_SWAP': '1'})
        # The old launcher's export is inherited by the restart; the ini now says cross.
        environ = {'EXMBO_MENU_CONFIRM_SWAP': '1', 'EXMBO_DERIVED': 'EXMBO_MENU_CONFIRM_SWAP'}
        g.drop_derived(environ)
        self.assertEqual(g.startup_environment({'menu_confirm_swap': '0'}, environ), {'EXMBO_VSYNC': '0'})
        self.assertNotIn('EXMBO_MENU_CONFIRM_SWAP', environ)

    def test_a_restart_derives_the_startup_names_again(self):
        # Launch A derives MSAA off / V-Sync on and passes them to the game as EXMBO_DERIVED.
        first = g.startup_environment({'no_msaa': '1', 'vertical_sync': '1'})
        environ = dict(first, EXMBO_DERIVED=','.join(first))
        # "Apply and restart" inherits that environment; the ini now says MSAA on / V-Sync off.
        g.drop_derived(environ)
        second = g.startup_environment({'no_msaa': '0', 'vertical_sync': '0'}, environ)
        self.assertEqual(second, {'EXMBO_VSYNC': '0', 'EXMBO_NO_MSAA': '0'})
        self.assertNotIn('EXMBO_NO_MSAA', environ)  # dropped, not inherited by the new launch

    def test_a_swapped_confirm_button_is_derived_again_after_a_restart(self):
        # Launch A exported the swap; "Apply and restart" inherits that environment, and the ini
        # now says cross, so the new launch must not keep the old answer (#2).
        first = g.startup_environment({'menu_confirm_swap': '1'})
        self.assertIn('EXMBO_MENU_CONFIRM_SWAP', first)
        environ = dict(first, EXMBO_DERIVED=','.join(first))
        g.drop_derived(environ)
        self.assertEqual(g.startup_environment({'menu_confirm_swap': '0'}, environ), {'EXMBO_VSYNC': '0'})
        self.assertNotIn('EXMBO_MENU_CONFIRM_SWAP', environ)

    def test_an_explicit_environment_value_survives_a_restart(self):
        # A value the caller set itself is not in EXMBO_DERIVED, so it is not dropped.
        environ = {'EXMBO_STALE_READBACK': '0', 'EXMBO_DERIVED': 'EXMBO_VSYNC'}
        g.drop_derived(environ)
        self.assertEqual(environ, {'EXMBO_STALE_READBACK': '0'})


class WindowSizeTest(unittest.TestCase):
    def test_the_game_knows_the_launcher_sizes(self):
        """gpu/shim/sanctuary_graphics.h ResolutionSizes, which sizes the window, matches SIZES."""
        header = (paths.ROOT / 'gpu' / 'shim' / 'sanctuary_graphics.h').read_text(encoding='utf-8')
        found = {name: (int(w), int(h)) for name, w, h in re.findall(r'\{"(\w+)", \{(\d+), (\d+)\}\}', header)}
        self.assertEqual(found, g.SIZES)



class AspectRatioTest(unittest.TestCase):
    """The launcher's Aspect ratio filter: the render resolutions of one aspect ratio."""

    def test_aspect_of_a_resolution(self):
        self.assertEqual([g.aspect_of(r) for r in ('native', '720p', '1360x768', '1280x800', '3440x1440',
                                                   '5120x1440', '1280x960', '5120x2160')],
                         ['16:9', '16:9', '16:9', '16:10', '21:9', '32:9', '4:3', '21:9'])
        self.assertEqual(g.aspect_of('1280x1024'), '5:4')  # a mod's size outside the named ones

    def test_aspects_in_a_fixed_order_with_the_others_last(self):
        self.assertEqual(g.aspects(g.RESOLUTIONS), ['16:9', '16:10', '21:9', '32:9', '4:3'])
        self.assertEqual(g.aspects(g.resolutions(('1280x1024',))), ['16:9', '16:10', '21:9', '32:9', '4:3', '5:4'])

    def test_resolutions_of_an_aspect_smallest_first_native_on_top(self):
        self.assertEqual(g.resolutions_for('16:9', g.RESOLUTIONS),
                         ['native', '480p', '720p', '1360x768', '900p', '1440p', '1800p', '4K'])
        self.assertEqual(g.resolutions_for('16:10', g.RESOLUTIONS), ['1280x800', '1440x900', '1920x1200', '2560x1600'])
        self.assertEqual(g.resolutions_for('4:3', g.RESOLUTIONS),
                         ['1280x960', '1440x1080', '1920x1440', '2048x1536', '2560x1920'])

    def test_switching_aspect_keeps_the_closest_size(self):
        self.assertEqual(g.closest_resolution('16:10', '1440p', g.RESOLUTIONS), '2560x1600')
        self.assertEqual(g.closest_resolution('4:3', 'native', g.RESOLUTIONS), '1440x1080')
        self.assertEqual(g.closest_resolution('16:9', '1280x800', g.RESOLUTIONS), '1360x768')
        self.assertEqual(g.closest_resolution('16:10', '1440x900', g.RESOLUTIONS), '1440x900')  # already of it

    def test_labels_without_the_aspect_ratio_for_the_filtered_list(self):
        self.assertEqual(g.resolution_label('1800p', aspect=False), '1800p · 3200 × 1800')
        self.assertEqual(g.resolution_label('3440x1440', aspect=False), '3440 × 1440 (beta)')
        self.assertEqual(g.resolution_label('1800p'), '1800p · 3200 × 1800 · 16:9')  # elsewhere it stays

if __name__ == '__main__':
    unittest.main()
