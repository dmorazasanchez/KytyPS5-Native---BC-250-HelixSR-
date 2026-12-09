#!/usr/bin/env python3
"""Offline read-only tests for doctor.py bc250-fixes 1-6 checks (never modifies host policy)."""
import importlib.util
import os
import tempfile
import unittest
from pathlib import Path

DOCTOR_PATH = Path(__file__).resolve().parent / 'doctor.py'
spec = importlib.util.spec_from_file_location('doctor', DOCTOR_PATH)
doctor = importlib.util.module_from_spec(spec)
spec.loader.exec_module(doctor)


class DoctorBc250FixesTests(unittest.TestCase):
    def test_detects_non_zero_min_ttl_and_compact_unevictable_without_mutating_host(self):
        with tempfile.TemporaryDirectory(prefix='kyty-doctor-test-') as td:
            root = Path(td)
            sys_root = root / 'sys'
            proc_root = root / 'proc'
            etc_root = root / 'etc'
            (sys_root / 'kernel/mm/lru_gen').mkdir(parents=True)
            (proc_root / 'sys/vm').mkdir(parents=True)
            (etc_root / 'cyan-skillfish-governor-smu').mkdir(parents=True)
            (sys_root / 'kernel/mm/lru_gen/min_ttl_ms').write_text('100\n')
            (proc_root / 'sys/vm/compact_unevictable_allowed').write_text('1\n')
            (etc_root / 'cyan-skillfish-governor-smu/config.toml').write_text('[frequency-range]\nmin = 500\nmax = 2230\n')

            old = {k: os.environ.get(k) for k in ('KYTYPS5_DOCTOR_SYS_ROOT', 'KYTYPS5_DOCTOR_PROC_ROOT', 'KYTYPS5_DOCTOR_ETC_ROOT')}
            try:
                os.environ['KYTYPS5_DOCTOR_SYS_ROOT'] = str(sys_root)
                os.environ['KYTYPS5_DOCTOR_PROC_ROOT'] = str(proc_root)
                os.environ['KYTYPS5_DOCTOR_ETC_ROOT'] = str(etc_root)
                rep = doctor.report()
                bf = rep['bc250_fixes']
                self.assertEqual(bf['mglru_min_ttl_ms']['value'], '100')
                self.assertFalse(bf['mglru_min_ttl_ms']['ok'])
                self.assertEqual(bf['compact_unevictable_allowed']['value'], '1')
                self.assertFalse(bf['compact_unevictable_allowed']['ok'])
                self.assertTrue(bf['governor']['config_present'])
                self.assertTrue(any('min_ttl_ms' in w for w in rep['warnings']))
                self.assertTrue(any('compact_unevictable_allowed' in w for w in rep['warnings']))

                # Confirm read-only: files untouched
                self.assertEqual((sys_root / 'kernel/mm/lru_gen/min_ttl_ms').read_text().strip(), '100')
                self.assertEqual((proc_root / 'sys/vm/compact_unevictable_allowed').read_text().strip(), '1')

                # Now set recommended values (0 / 0) and confirm warnings disappear
                (sys_root / 'kernel/mm/lru_gen/min_ttl_ms').write_text('0\n')
                (proc_root / 'sys/vm/compact_unevictable_allowed').write_text('0\n')
                rep2 = doctor.report()
                self.assertTrue(rep2['bc250_fixes']['mglru_min_ttl_ms']['ok'])
                self.assertTrue(rep2['bc250_fixes']['compact_unevictable_allowed']['ok'])
                self.assertFalse(any('min_ttl_ms' in w for w in rep2['warnings']))
                self.assertFalse(any('compact_unevictable_allowed' in w for w in rep2['warnings']))
            finally:
                for k, v in old.items():
                    if v is None:
                        os.environ.pop(k, None)
                    else:
                        os.environ[k] = v


if __name__ == '__main__':
    unittest.main(verbosity=2)
