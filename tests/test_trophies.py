"""The launcher's cached trophy extraction becomes the runtime's on-screen list."""
import json
import sys
import tempfile
import unittest
from pathlib import Path

from paths import ROOT

sys.path.insert(0, str(ROOT))
import run  # noqa: E402


class TrophyCacheTests(unittest.TestCase):
    def test_cache_becomes_the_runtime_tsv(self):
        with tempfile.TemporaryDirectory() as directory:
            data = Path(directory)
            (data / 'trophies').mkdir()
            (data / 'trophies' / 'CUSA18683.json').write_text(json.dumps({
                'groups': [],
                'trophies': [
                    {'id': 0, 'tier': 'platinum', 'group': 0, 'name': 'Trophy 0', 'description': ''},
                    {'id': 12, 'tier': 'bronze', 'group': 0, 'name': 'Trophy 12', 'description': ''},
                ],
            }), encoding='utf-8')
            out = data / 'out'
            out.mkdir()
            env = {'EXMBO_DATA_DIR': str(data)}
            run.trophies(env, out, 'CUSA18683')
            self.assertEqual(env['EXMBO_TROPHY_LIST'], str(out / 'trophies.tsv'))
            rows = (out / 'trophies.tsv').read_text(encoding='utf-8').splitlines()
            self.assertEqual(rows, ['0\tplatinum\t0\tTrophy 0', '12\tbronze\t0\tTrophy 12'])

    def test_cached_names_reach_the_runtime_tsv(self):
        with tempfile.TemporaryDirectory() as directory:
            data = Path(directory)
            (data / 'trophies').mkdir()
            (data / 'trophies' / 'CUSA18683.json').write_text(json.dumps({
                'version': 3,
                'lang': 'en',
                'groups': [{'id': 0, 'name': 'Synthetic Set'}],
                'trophies': [
                    {'id': 0, 'tier': 'platinum', 'group': 0, 'name': 'Alpha',
                     'description': 'First invented trophy.'},
                ],
            }), encoding='utf-8')
            out = data / 'out'
            out.mkdir()
            env = {'EXMBO_DATA_DIR': str(data)}
            run.trophies(env, out, 'CUSA18683')
            self.assertEqual(
                (out / 'trophies.tsv').read_text(encoding='utf-8').splitlines(),
                ['0\tplatinum\t0\tAlpha'],
            )

    def test_a_missing_cache_leaves_the_runtime_fallback(self):
        with tempfile.TemporaryDirectory() as directory:
            data = Path(directory)
            out = data / 'out'
            out.mkdir()
            env = {'EXMBO_DATA_DIR': str(data)}
            run.trophies(env, out, 'CUSA18683')
            self.assertNotIn('EXMBO_TROPHY_LIST', env)
            self.assertFalse((out / 'trophies.tsv').exists())

    def test_a_noncanonical_title_cannot_choose_a_path(self):
        with tempfile.TemporaryDirectory() as directory:
            data = Path(directory)
            out = data / 'out'
            out.mkdir()
            env = {'EXMBO_DATA_DIR': str(data)}
            for title in ('../x', '/tmp/x', 'CUSA/18683', 'CUSA1868\0', 'CUSA1868',
                          'cusa18683', ''):
                run.trophies(env, out, title)
                self.assertNotIn('EXMBO_TROPHY_LIST', env, title)
                self.assertFalse((out / 'trophies.tsv').exists(), title)


if __name__ == '__main__':
    unittest.main()
