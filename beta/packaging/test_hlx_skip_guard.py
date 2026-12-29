#!/usr/bin/env python3
"""Offline tests for prepare-runtime.py --hlx-skip-guard (HLX FSR 4's HLX_FSR_skip.txt in the packaged launcher's HLX
home). Temp directories only; the running-helper check is stubbed, no helper or game is started."""
import importlib.util
import io
import os
import tempfile
import unittest
from contextlib import redirect_stderr
from pathlib import Path

CUR, OLD, HELPER = 4321, 6533134, 777


def load_prepare_runtime(root):
    os.environ['KYTYPS5_BUNDLE_ROOT'] = str(root / 'bundle')
    os.environ['KYTYPS5_DATA_ROOT'] = str(root / 'data')
    spec = importlib.util.spec_from_file_location('prepare_runtime', Path(__file__).resolve().parent / 'prepare-runtime.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class HlxSkipGuardTests(unittest.TestCase):
    def setUp(self):
        self.saved_env = {k: os.environ.get(k) for k in ('KYTYPS5_BUNDLE_ROOT', 'KYTYPS5_DATA_ROOT', 'KYTY_HLX_SKIP_GUARD')}
        self.td = tempfile.TemporaryDirectory(prefix='kyty-hlxskip-')
        self.root = Path(self.td.name)
        self.pr = load_prepare_runtime(self.root)
        self.pr.hlx_helper_running = lambda: False
        os.environ.pop('KYTY_HLX_SKIP_GUARD', None)
        self.home = self.root / 'data/upscalers'
        self.skip = self.home / 'dlls/hlx/HLX_FSR_skip.txt'
        self.skip.parent.mkdir(parents=True)
        self.prefix_dll = self.home / 'wine-prefix/drive_c/windows/system32/d3d12core.dll'
        self.prefix_dll.parent.mkdir(parents=True)
        self.prefix_dll.write_bytes(b'\0' * CUR)
        self.helper_dll = self.home / 'helper/d3d12core.dll'
        self.helper_dll.parent.mkdir(parents=True)

    def tearDown(self):
        for k, v in self.saved_env.items():
            if v is None: os.environ.pop(k, None)
            else: os.environ[k] = v
        self.td.cleanup()

    def guard(self, guard, now=None):
        err = io.StringIO()
        with redirect_stderr(err):
            bak = self.pr.hlx_skip_guard(self.home, guard=guard, now=now)
        return bak, err.getvalue()

    def lines(self, *lines):
        self.skip.write_text(''.join(l + '\n' for l in lines))
        return self.skip.read_text()

    def backups(self):
        return sorted(p.name for p in self.skip.parent.glob('HLX_FSR_skip.txt.bak-*'))

    def test_vulkan_list_gets_two_more_tries_a_day(self):
        skip = self.skip.with_name('HLX_FSR_vk_skip.txt')
        text = 'tier 0 driver 109064194\ntier 8 driver 109064194\n'
        def go(now):
            err = io.StringIO()
            with redirect_stderr(err): return self.pr.hlx_vk_skip_retry(self.home, now=now), err.getvalue()
        self.assertEqual(go(1000), ([], ''))
        skip.write_text(text)
        self.pr.hlx_helper_running = lambda: True
        self.assertEqual(go(1000)[0], [])
        self.assertEqual(skip.read_text(), text)
        self.pr.hlx_helper_running = lambda: False
        for now in (1000, 2000):
            self.assertEqual(go(now)[0], [0, 8])
            self.assertFalse(skip.exists())
            self.assertEqual(skip.with_name(skip.name + '.bak').read_text(), text)
            skip.write_text(text)
        tiers, err = go(3000)
        self.assertEqual((tiers, skip.read_text()), ([], text))
        self.assertIn('leaves out tier 0, 8', err)
        skip.write_text(text + 'tier 0 driver 5\nsomething else\n')  # a new driver starts again; unknown lines stay
        self.assertEqual(go(3000)[0], [0])
        self.assertEqual(skip.read_text(), text + 'something else\n')
        self.assertEqual(go(1000 + 86400)[0], [0, 8])  # the first try is a day old
        self.assertEqual(skip.read_text(), 'something else\n')

    def test_no_list_nothing(self):
        self.assertEqual(self.guard('1'), (None, ''))
        self.assertEqual(self.backups(), [])

    def test_off_reports_only(self):
        original = self.lines(f'tier 0 d3d12core {OLD}', f'tier 1 d3d12core {CUR}')
        bak, log = self.guard('0')
        self.assertIsNone(bak)
        self.assertEqual(self.skip.read_text(), original)
        self.assertIn(f'skips tier 0, 1 (HLX_FSR_skip.txt; d3d12core {CUR}, {OLD}, this one {CUR}); tier 0 for another', log)

    def test_on_drops_stale_after_backup(self):
        original = self.lines(f'tier 0 d3d12core {OLD}', f'tier 1 d3d12core {CUR}', 'something else')
        bak, log = self.guard('1')
        self.assertEqual(Path(bak).read_text(), original)
        self.assertEqual(self.skip.read_text(), f'tier 1 d3d12core {CUR}\nsomething else\n')
        self.assertIn('tier 0 dropped', log)

    def test_only_stale_removes_file(self):
        original = self.lines(f'tier 0 d3d12core {OLD}', f'tier 8 d3d12core {OLD}')
        bak, _ = self.guard('1')
        self.assertFalse(self.skip.exists())
        self.assertEqual(Path(bak).read_text(), original)

    def test_helper_dll_wins_and_dangling_link_falls_back(self):
        self.helper_dll.write_bytes(b'\0' * HELPER)
        self.lines(f'tier 0 d3d12core {CUR}', f'tier 1 d3d12core {HELPER}')
        self.guard('1')
        self.assertEqual(self.skip.read_text(), f'tier 1 d3d12core {HELPER}\n')
        self.helper_dll.unlink()
        self.helper_dll.symlink_to(self.root / 'missing.dll')
        self.lines(f'tier 0 d3d12core {OLD}', f'tier 1 d3d12core {CUR}')
        self.guard('1')
        self.assertEqual(self.skip.read_text(), f'tier 1 d3d12core {CUR}\n')

    def test_no_dll_nothing_dropped(self):
        self.prefix_dll.unlink()
        original = self.lines(f'tier 0 d3d12core {OLD}')
        bak, log = self.guard('1')
        self.assertIsNone(bak)
        self.assertEqual(self.skip.read_text(), original)
        self.assertIn('this one ?', log)

    def test_running_helper_nothing_changed(self):
        self.pr.hlx_helper_running = lambda: True
        original = self.lines(f'tier 0 d3d12core {OLD}')
        bak, log = self.guard('1')
        self.assertIsNone(bak)
        self.assertEqual(self.skip.read_text(), original)
        self.assertEqual(self.backups(), [])
        self.assertIn('not changed: an HLX helper is running', log)

    def test_every_backup_kept_none_overwritten(self):
        taken = '.bak-20261212-120000'
        (self.skip.parent / ('HLX_FSR_skip.txt' + taken)).write_text('old\n')
        (self.skip.parent / 'HLX_FSR_skip.txt.bak-20261201-000000').write_text('old\n')
        first = self.lines(f'tier 0 d3d12core {OLD}', f'tier 1 d3d12core {CUR}')
        bak1, _ = self.guard('1', now=taken)
        second = self.lines(f'tier 2 d3d12core {OLD}', f'tier 1 d3d12core {CUR}')
        bak2, _ = self.guard('1', now=taken)
        self.assertEqual((Path(bak1).name, Path(bak2).name),
                         ('HLX_FSR_skip.txt' + taken + '-1', 'HLX_FSR_skip.txt' + taken + '-2'))
        self.assertEqual((Path(bak1).read_text(), Path(bak2).read_text()), (first, second))
        self.assertEqual((self.skip.parent / ('HLX_FSR_skip.txt' + taken)).read_text(), 'old\n')
        self.assertEqual(len(self.backups()), 4)

    def test_env_switch(self):
        self.lines(f'tier 0 d3d12core {OLD}')
        os.environ['KYTY_HLX_SKIP_GUARD'] = '1'
        err = io.StringIO()
        with redirect_stderr(err):
            self.pr.hlx_skip_guard(self.home)
        self.assertFalse(self.skip.exists())
        self.assertEqual(len(self.backups()), 1)

    def retry(self, guard='0'):
        err = io.StringIO()
        with redirect_stderr(err):
            bak = self.pr.hlx_skip_guard(self.home, guard=guard, retry='1')
        return bak, err.getvalue()

    def test_retry_once(self):
        original = self.lines(f'tier 0 d3d12core {CUR}', 'other format')
        bak, log = self.retry()
        self.assertEqual(Path(bak).read_text(), original)
        self.assertIn('one more try', log)
        self.assertEqual(self.skip.read_text(), 'other format\n')
        original = self.lines(f'tier 0 d3d12core {CUR}')
        bak, log = self.retry()
        self.assertIsNone(bak)
        self.assertEqual(self.skip.read_text(), original)
        self.assertIn('written again after retry', log)

    def test_retry_and_guard_original_backup(self):
        original = self.lines(f'tier 0 d3d12core {CUR}', f'tier 8 d3d12core {OLD}')
        bak, _ = self.retry('1')
        self.assertFalse(self.skip.exists())
        self.assertEqual(Path(bak).read_text(), original)

    def test_retry_success_without_skip(self):
        self.lines(f'tier 0 d3d12core {CUR}')
        self.retry()
        note = self.skip.with_name('HLX_FSR_skip.kyty')
        self.assertTrue(note.exists())
        self.skip.with_name('HLX_FSR.log').write_text('HLX-FSR-4 loaded\nown runtime active: shader (tier 0)\n')
        self.retry()
        self.assertFalse(note.exists())

    def test_retry_running_no_mutation(self):
        self.pr.hlx_helper_running = lambda: True
        original = self.lines(f'tier 0 d3d12core {CUR}')
        bak, _ = self.retry()
        self.assertIsNone(bak)
        self.assertEqual(self.skip.read_text(), original)
        self.assertFalse(self.skip.with_name('HLX_FSR_skip.kyty').exists())

    def test_retry_cap_keeps_unrecorded_tiers(self):
        self.lines(*(f'tier {t} d3d12core {CUR}' for t in range(34)))
        self.retry()
        self.assertEqual(self.skip.read_text(), f'tier 32 d3d12core {CUR}\ntier 33 d3d12core {CUR}\n')
        self.assertEqual(len(self.skip.with_name('HLX_FSR_skip.kyty').read_text().splitlines()), 32)
        self.assertIsNone(self.retry()[0])


if __name__ == '__main__':
    unittest.main()
