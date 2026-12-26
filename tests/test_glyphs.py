# SPDX-License-Identifier: GPL-2.0-or-later
"""The port's own Xbox glyph overlay: the titles it is offered to, and the atlas it draws.

The icons are not game art. `assets/glyphs/mbon_xbox.spg` is drawn from scratch by
`tools/brand/make_mbon_glyphs.py` and the GPU core writes its cells over the game's 512x192
R8G8B8A8 button atlas after each upload of it (`texture_cache.cpp` `PatchGlyphs`), and only when
the guest bytes' CRC32 is the one the header names. `run.py` decides per title (`GLYPH_FILES`), so
an added title must be backed by the same file; Asia (CUSA15006) is one of them and stays listed
(rc13 ASIA-BUTTONS-ASSESSMENT §3: the Asia 1.15 dump is expected to share that atlas, and a
different CRC would need its own header rather than a game file change).
"""
import contextlib
import io
import struct
import sys
import unittest
from pathlib import Path

from paths import ROOT

sys.path.insert(0, str(ROOT))
import run  # noqa: E402

ATLAS = ROOT / 'assets' / 'glyphs' / 'mbon_xbox.spg'
# The header texture_cache.cpp compares an uploaded image against: width, height, vk::Format
# (37 = eR8G8B8A8Unorm), the guest bytes' zlib CRC32, and the cell count.
WIDTH, HEIGHT, RGBA8, GUEST_CRC32, CELLS = 512, 192, 37, 0x331d140a, 21
REGIONS = {'CUSA18683': 'EU', 'CUSA18758': 'US', 'CUSA15006': 'Asia'}


class GlyphTitlesTest(unittest.TestCase):
    def test_every_region_of_the_game_is_offered_the_same_file(self):
        self.assertEqual(set(run.GLYPH_FILES), set(REGIONS))
        for title, files in run.GLYPH_FILES.items():
            self.assertEqual(files, ['mbon_xbox.spg'], REGIONS[title])

    def test_the_atlas_header_is_what_the_gpu_core_matches_on(self):
        data = ATLAS.read_bytes()
        magic, width, height, fmt, crc, cells = struct.unpack_from('<4sIIIQI', data, 0)
        self.assertEqual(magic, b'SPG2')  # the CRC32 form ("SPG1" is XXH3)
        self.assertEqual((width, height, fmt), (WIDTH, HEIGHT, RGBA8))
        self.assertEqual(crc, GUEST_CRC32)
        self.assertEqual(cells, CELLS)
        # Every cell fits the texture and the file holds exactly its cells: a header that does not
        # fit would mean the overlay draws shifted texels.
        at = 28  # "SPG2" + u32 width, height, format + u64 guest hash + u32 cells
        for _ in range(cells):
            mip, x, y, w, h = struct.unpack_from('<5I', data, at)
            at += 20
            self.assertEqual(mip, 0)
            self.assertLessEqual(x + w, width)
            self.assertLessEqual(y + h, height)
            at += w * h * 4
        self.assertEqual(at, len(data))

    def test_an_xbox_style_exports_the_file_and_any_other_leaves_the_game_icons(self):
        env = {'EXMBO_GLYPH_STYLE': 'xbox'}
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(run.glyph_atlas(env, None, 'CUSA15006'), 'xbox')
        self.assertEqual(Path(env['EXMBO_GLYPH_ATLAS']), ATLAS)

        off = {'EXMBO_GLYPH_STYLE': 'off'}
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertIsNone(run.glyph_atlas(off, None, 'CUSA15006'))
        self.assertNotIn('EXMBO_GLYPH_ATLAS', off)

    def test_a_title_outside_the_list_keeps_its_own_icons(self):
        for title in ('CUSA00000', '', None):
            env = {'EXMBO_GLYPH_STYLE': 'xbox'}
            self.assertIsNone(run.glyph_atlas(env, None, title))
            self.assertNotIn('EXMBO_GLYPH_ATLAS', env)


if __name__ == '__main__':
    unittest.main()
