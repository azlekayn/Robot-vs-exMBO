#!/usr/bin/env python3
"""Safety tests for `refresh_candidate.py`'s work-directory handling.

The candidate flow deletes its `--work` directory, so it must only ever remove a
directory this tool created under `.agent-work`. Run from the repository root:

    python3 -m unittest discover -s packaging/windows -p 'test_*.py' -v
"""
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parents[1] / 'scripts'))

import refresh_candidate  # noqa: E402


class WorkDirectoryTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / '.agent-work').mkdir()
        self.out = self.root / '.agent-work' / 'windows-downloads' / 'candidate.json'
        self.agent = (self.root / '.agent-work').resolve()

    def tearDown(self):
        self.tmp.cleanup()

    def test_default_work_is_a_fresh_marked_mkdtemp(self):
        work = refresh_candidate.prepare_work(None, self.out, root=self.root)
        self.assertTrue(work.is_dir())
        self.assertTrue(work.is_relative_to(self.out.parent.resolve()))
        self.assertTrue((work / refresh_candidate.WORK_MARKER).is_file())

    def test_explicit_dir_is_created_then_safely_replaced(self):
        work = self.root / '.agent-work' / 'work-1'
        created = refresh_candidate.prepare_work(work, self.out, root=self.root)
        self.assertEqual(created, work)
        self.assertTrue((work / refresh_candidate.WORK_MARKER).is_file())
        (work / 'stale').write_text('x')
        again = refresh_candidate.prepare_work(work, self.out, root=self.root)
        self.assertEqual(again, work)
        self.assertFalse((work / 'stale').exists(), 'a marked work dir is replaced')

    def test_existing_dir_without_marker_is_not_deleted(self):
        work = self.root / '.agent-work' / 'precious'
        work.mkdir()
        (work / 'data').write_text('keep me')
        with self.assertRaises(refresh_candidate.CandidateError):
            refresh_candidate.prepare_work(work, self.out, root=self.root)
        self.assertTrue((work / 'data').exists())

    def test_wrong_marker_is_not_deleted(self):
        work = self.root / '.agent-work' / 'precious'
        work.mkdir()
        (work / refresh_candidate.WORK_MARKER).write_text('something else')
        with self.assertRaises(refresh_candidate.CandidateError):
            refresh_candidate.prepare_work(work, self.out, root=self.root)
        self.assertTrue(work.exists())

    def test_dotdot_work_path_is_normalized(self):
        work = self.root / '.agent-work' / 'work-1'
        refresh_candidate.prepare_work(work, self.out, root=self.root)
        dotdot = Path(str(work) + '/../work-1')
        again = refresh_candidate.prepare_work(dotdot, self.out, root=self.root)
        self.assertEqual(again, work.resolve())
        self.assertTrue((again / refresh_candidate.WORK_MARKER).is_file())

    def test_symlink_is_refused(self):
        real = self.root / '.agent-work' / 'real'
        real.mkdir()
        link = self.root / '.agent-work' / 'link'
        link.symlink_to(real)
        with self.assertRaises(refresh_candidate.CandidateError):
            refresh_candidate.prepare_work(link, self.out, root=self.root)

    def test_protected_directories_are_refused(self):
        for path in (Path('/'), Path.home(), self.root, self.agent):
            with self.assertRaises(refresh_candidate.CandidateError,
                                   msg=f'{path} must be refused'):
                refresh_candidate.prepare_work(path, self.out, root=self.root)

    def test_directory_outside_agent_work_is_refused(self):
        outside = self.root / 'outside'
        outside.mkdir()
        with self.assertRaises(refresh_candidate.CandidateError):
            refresh_candidate.prepare_work(outside, self.out, root=self.root)
        self.assertTrue(outside.exists())

    def test_work_containing_the_output_is_refused(self):
        work = self.root / '.agent-work' / 'work-1'
        work.mkdir()
        out = work / 'candidate.json'
        with self.assertRaises(refresh_candidate.CandidateError):
            refresh_candidate.prepare_work(work, out, root=self.root)

    def test_candidate_never_writes_tracked_manifest(self):
        with self.assertRaises(refresh_candidate.CandidateError):
            refresh_candidate.main(
                ['--out', str(HERE / 'approved-downloads.json')])


if __name__ == '__main__':
    unittest.main()
