#!/usr/bin/env python3
"""Comprehensive test suite for kyty-zswap-helper, kyty-zswap-lease, and launcher policy resolution."""
import json
import os
import signal
import socket
import stat
import subprocess as sp
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parents[1]
HELPER = ROOT / 'kyty-zswap-helper'
LEASE = ROOT / 'kyty-zswap-lease'


def send_raw(sock_path, msg):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(3.0)
        s.connect(str(sock_path))
        s.sendall(msg.encode())
        data = b''
        while not data.endswith(b'\n'):
            chunk = s.recv(1024)
            if not chunk:
                break
            data += chunk
        return data.decode().strip()


class HelperFixture:
    def __init__(self, tmp: Path, enabled='Y', shrinker='N', create_shrinker=True, reap_ms=80):
        self.tmp = tmp
        self.sysfs_en = tmp / 'enabled'
        self.sysfs_sh = tmp / 'shrinker_enabled'
        self.state_dir = tmp / 'state'
        self.sock = tmp / 'control.sock'
        self.reap_ms = reap_ms
        self.sysfs_en.write_text(enabled + '\n')
        if create_shrinker:
            self.sysfs_sh.write_text(shrinker + '\n')
        self.proc = None

    def start(self):
        cmd = [
            str(HELPER),
            '--socket', str(self.sock),
            '--state-dir', str(self.state_dir),
            '--sysfs-shrinker', str(self.sysfs_sh),
            '--sysfs-enabled', str(self.sysfs_en),
            '--reap-ms', str(self.reap_ms),
        ]
        self.proc = sp.Popen(cmd, stdout=sp.PIPE, stderr=sp.PIPE, text=True)
        for _ in range(50):
            if self.sock.exists():
                try:
                    if send_raw(self.sock, 'STATUS\n').startswith('{'):
                        return
                except OSError:
                    pass
            time.sleep(0.05)
        raise RuntimeError(f'helper failed to start: {self.proc.stderr.read() if self.proc.poll() is not None else "timeout"}')

    def stop(self, sig=signal.SIGTERM):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(sig)
            try:
                self.proc.wait(timeout=3)
            except sp.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.proc = None

    def read_sh(self):
        return self.sysfs_sh.read_text().strip()

    def lease_env(self):
        e = dict(os.environ)
        e['KYTYPS5_ZSWAP_SOCK'] = str(self.sock)
        e['KYTYPS5_ZSWAP_SYSFS_ENABLED'] = str(self.sysfs_en)
        e['KYTYPS5_ZSWAP_SYSFS_SHRINKER'] = str(self.sysfs_sh)
        return e


def wait_for(pred, timeout=3.0, step=0.05):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        time.sleep(step)
    return pred()


def run_tests():
    passed = 0

    def check(cond, name):
        nonlocal passed
        if not cond:
            raise AssertionError(f'FAILED: {name}')
        print(f'PASS: {name}')
        passed += 1

    # 1. Argument validation, protocol hardening, and normal exit restoration
    with tempfile.TemporaryDirectory(prefix='zswap-t1-') as td:
        fx = HelperFixture(Path(td), enabled='Y', shrinker='N')
        fx.start()
        try:
            st = json.loads(send_raw(fx.sock, 'STATUS\n'))
            check(st['ok'] and st['available'] and st['shrinker'] == 'N' and st['active_leases'] == 0,
                  'STATUS reports healthy helper and initial baseline N')

            # Reject bad arguments / commands / injection
            for bad in ('ACQUIRE X\n', 'ACQUIRE 1\n', 'ACQUIRE Y bad;cmd\n', 'ACQUIRE Y ../etc\n',
                        'ACQUIRE Y ' + 'A' * 33 + '\n', 'WRITE Y\n', 'FOO\n', 'A' * 200 + '\n'):
                rep = send_raw(fx.sock, bad)
                check(rep.startswith('ERR EINVAL'), f'Rejected invalid request: {bad.strip()[:24]}')
            check(fx.read_sh() == 'N', 'Rejected requests never mutate sysfs')

            # Duplicate ACQUIRE on same connection -> EALREADY
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.connect(str(fx.sock))
                s.sendall(b'ACQUIRE Y PPSA26344\n')
                r1 = s.recv(256).decode().strip()
                s.sendall(b'ACQUIRE Y PPSA26344\n')
                r2 = s.recv(256).decode().strip()
                check(r1.startswith('OK ACQUIRED value=Y baseline=N changed=1') and r2.startswith('ERR EALREADY'),
                      'Duplicate ACQUIRE on same connection returns EALREADY')
            check(wait_for(lambda: fx.read_sh() == 'N'), 'Disconnect restores baseline N immediately')

            # Normal exit via kyty-zswap-lease: Auto Yotei (N -> Y -> N)
            res = sp.run([str(LEASE), '--policy', 'auto', '--title', 'PPSA26344', '--',
                          '/bin/sh', '-c', f'cat {fx.sysfs_sh}'], env=fx.lease_env(), capture_output=True, text=True)
            check(res.returncode == 0 and res.stdout.strip() == 'Y' and fx.read_sh() == 'N',
                  'Auto Yotei enables shrinker during run and restores N on normal exit')

            # Auto Demon's Souls (provisional): N -> Y -> N
            res = sp.run([str(LEASE), '--policy', 'auto', '--title', 'PPSA01341', '--',
                          '/bin/sh', '-c', f'cat {fx.sysfs_sh}'], env=fx.lease_env(), capture_output=True, text=True)
            check(res.returncode == 0 and res.stdout.strip() == 'Y' and 'provisional' in res.stderr and fx.read_sh() == 'N',
                  "Auto Demon's Souls enables shrinker (provisional) and restores N on exit")

            # Auto GTA VI when baseline is Y: Y -> N -> Y
            fx.sysfs_sh.write_text('Y\n')
            res = sp.run([str(LEASE), '--policy', 'auto', '--title', 'PPSA38500', '--',
                          '/bin/sh', '-c', f'cat {fx.sysfs_sh}'], env=fx.lease_env(), capture_output=True, text=True)
            check(res.returncode == 0 and res.stdout.strip() == 'N' and fx.read_sh() == 'Y',
                  'Auto GTA VI disables shrinker (Y->N) and restores exact baseline Y on exit')

            # Auto other title (ASTRO BOT): leaves host policy unchanged
            res = sp.run([str(LEASE), '--policy', 'auto', '--title', 'PPSA21567', '--',
                          '/bin/sh', '-c', f'cat {fx.sysfs_sh}'], env=fx.lease_env(), capture_output=True, text=True)
            check(res.returncode == 0 and res.stdout.strip() == 'Y' and 'effective=unchanged' in res.stderr and fx.read_sh() == 'Y',
                  'Auto leaves host policy unchanged for other titles')

            # Explicit Disabled overrides Auto for Yotei; explicit Enabled overrides Auto for GTA VI
            res = sp.run([str(LEASE), '--policy', 'disabled', '--title', 'PPSA26344', '--',
                          '/bin/sh', '-c', f'cat {fx.sysfs_sh}'], env=fx.lease_env(), capture_output=True, text=True)
            check(res.returncode == 0 and res.stdout.strip() == 'N' and fx.read_sh() == 'Y',
                  'Explicit Disabled overrides Auto and restores Y')
            fx.sysfs_sh.write_text('N\n')
            res = sp.run([str(LEASE), '--policy', 'enabled', '--title', 'PPSA38500', '--',
                          '/bin/sh', '-c', f'cat {fx.sysfs_sh}'], env=fx.lease_env(), capture_output=True, text=True)
            check(res.returncode == 0 and res.stdout.strip() == 'Y' and fx.read_sh() == 'N',
                  'Explicit Enabled overrides Auto and restores N')

            # 2. Failed launch restoration (nonexistent binary)
            res = sp.run([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                          '/nonexistent/kyty-missing-bin'], env=fx.lease_env(), capture_output=True, text=True)
            check(res.returncode == 127 and fx.read_sh() == 'N',
                  'Failed launch (exec ENOENT) returns 127 and restores baseline N')

            # 3. Child crash (SIGKILL) restoration
            res = sp.run([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                          '/bin/sh', '-c', 'kill -9 $$'], env=fx.lease_env(), capture_output=True, text=True)
            check(res.returncode == 137 and fx.read_sh() == 'N',
                  'Child crash (SIGKILL) propagates 137 and restores baseline N')

            # 4. Supervisor crash (SIGKILL on kyty-zswap-lease itself) restoration
            p = sp.Popen([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                          '/bin/sleep', '30'], env=fx.lease_env(), stdout=sp.PIPE, stderr=sp.PIPE)
            check(wait_for(lambda: fx.read_sh() == 'Y'), 'Lease active before supervisor SIGKILL')
            p.kill()
            p.wait()
            check(wait_for(lambda: fx.read_sh() == 'N'),
                  'Supervisor SIGKILL closes socket and helper restores baseline N immediately')

            # 5. Concurrent games: same policy refcounting + conflicting policy EBUSY
            p1 = sp.Popen([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                           '/bin/sleep', '20'], env=fx.lease_env(), stdout=sp.PIPE, stderr=sp.PIPE)
            check(wait_for(lambda: fx.read_sh() == 'Y'), 'Concurrent Game 1 acquired Y')
            p2 = sp.Popen([str(LEASE), '--policy', 'enabled', '--title', 'PPSA01341', '--',
                           '/bin/sleep', '20'], env=fx.lease_env(), stdout=sp.PIPE, stderr=sp.PIPE)
            check(wait_for(lambda: json.loads(send_raw(fx.sock, 'STATUS\n'))['active_leases'] == 2),
                  'Concurrent Game 2 (same policy) shares lease (active_leases=2)')
            # Conflicting Game 3 (GTA VI wants N while Y is active) -> denied gracefully, launches without clobbering Y
            r3 = sp.run([str(LEASE), '--policy', 'auto', '--title', 'PPSA38500', '--',
                         '/bin/sh', '-c', f'cat {fx.sysfs_sh}'], env=fx.lease_env(), capture_output=True, text=True)
            check(r3.returncode == 0 and r3.stdout.strip() == 'Y' and 'EBUSY' in r3.stderr and fx.read_sh() == 'Y',
                  'Conflicting concurrent game gets EBUSY, launches gracefully, does not clobber active Y')
            p1.terminate(); p1.wait()
            time.sleep(0.15)
            check(fx.read_sh() == 'Y' and json.loads(send_raw(fx.sock, 'STATUS\n'))['active_leases'] == 1,
                  'Exiting Game 1 keeps Y active while Game 2 still holds lease')
            p2.terminate(); p2.wait()
            check(wait_for(lambda: fx.read_sh() == 'N' and json.loads(send_raw(fx.sock, 'STATUS\n'))['active_leases'] == 0),
                  'Exiting last concurrent Game 2 restores baseline N')

            # Parallel storm: 8 concurrent same-policy short runs
            procs = [sp.Popen([str(LEASE), '--policy', 'enabled', '--title', f'GAME{i}', '--',
                               '/bin/sleep', '0.15'], env=fx.lease_env(), stdout=sp.PIPE, stderr=sp.PIPE) for i in range(8)]
            for pr in procs:
                assert pr.wait() == 0
            check(wait_for(lambda: fx.read_sh() == 'N' and json.loads(send_raw(fx.sock, 'STATUS\n'))['active_leases'] == 0),
                  '8-way concurrent lease storm restores baseline N with 0 leaked leases')

            # 6. External policy change preservation (do NOT overwrite admin change)
            p_ext = sp.Popen([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                              '/bin/sleep', '20'], env=fx.lease_env(), stdout=sp.PIPE, stderr=sp.PIPE)
            check(wait_for(lambda: fx.read_sh() == 'Y'), 'Lease acquired Y before external change')
            # Admin changes sysfs back to N externally while game runs; Wait: also test baseline Y -> lease Y -> external N!
            fx.sysfs_sh.write_text('N\n')
            p_ext.terminate(); p_ext.wait()
            check(wait_for(lambda: json.loads(send_raw(fx.sock, 'STATUS\n'))['active_leases'] == 0) and fx.read_sh() == 'N',
                  'External change Y->N during run is preserved on release')
            # Now test the stronger case: baseline Y -> lease Y -> external admin changes to N -> release MUST NOT revert to Y!
            fx.sysfs_sh.write_text('Y\n')
            p_ext2 = sp.Popen([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                               '/bin/sleep', '20'], env=fx.lease_env(), stdout=sp.PIPE, stderr=sp.PIPE)
            check(wait_for(lambda: json.loads(send_raw(fx.sock, 'STATUS\n'))['active_leases'] == 1), 'Lease held on baseline Y')
            fx.sysfs_sh.write_text('N\n')  # External admin disables shrinker
            p_ext2.terminate(); p_ext2.wait()
            check(wait_for(lambda: json.loads(send_raw(fx.sock, 'STATUS\n'))['active_leases'] == 0) and fx.read_sh() == 'N',
                  'External change (baseline Y, lease Y, admin wrote N) is NEVER overwritten back to Y')
            fx.sysfs_sh.write_text('N\n')

            # 7a. Helper restart while game is STILL running -> tracks live PID, restores when game exits
            p_live = sp.Popen([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                               '/bin/sleep', '20'], env=fx.lease_env(), stdout=sp.PIPE, stderr=sp.PIPE)
            check(wait_for(lambda: fx.read_sh() == 'Y'), 'Live game acquired Y before helper restart')
            fx.stop(signal.SIGTERM)
            fx.start()
            st_rec = json.loads(send_raw(fx.sock, 'STATUS\n'))
            check(fx.read_sh() == 'Y' and st_rec['active_leases'] == 1 and st_rec['saved_baseline'] == 'N',
                  'Helper restart preserves active lease while game is still running')
            p_live.terminate(); p_live.wait()
            check(wait_for(lambda: fx.read_sh() == 'N' and json.loads(send_raw(fx.sock, 'STATUS\n'))['active_leases'] == 0),
                  'Restarted helper reaps exited game PID and restores baseline N')

            # 7b. Helper SIGKILLed AND game exits while helper is down -> startup recovery restores N
            p_dead = sp.Popen([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                               '/bin/sleep', '20'], env=fx.lease_env(), stdout=sp.PIPE, stderr=sp.PIPE)
            check(wait_for(lambda: fx.read_sh() == 'Y'), 'Game acquired Y before helper SIGKILL')
            fx.stop(signal.SIGKILL)
            p_dead.kill(); p_dead.wait()
            check(fx.read_sh() == 'Y', 'Sysfs still Y while helper is down')
            fx.start()
            check(wait_for(lambda: fx.read_sh() == 'N' and json.loads(send_raw(fx.sock, 'STATUS\n'))['active_leases'] == 0),
                  'Helper startup recovery prunes dead lease and restores baseline N')
        finally:
            fx.stop()

    # 8. Unavailable zswap / unsupported kernel / permission denied / missing helper
    with tempfile.TemporaryDirectory(prefix='zswap-t2-') as td:
        p = Path(td)
        # 8a. Unsupported kernel (missing shrinker_enabled)
        (p / 'unsup').mkdir(exist_ok=True)
        fx_unsup = HelperFixture(p / 'unsup', enabled='Y', create_shrinker=False)
        fx_unsup.start()
        try:
            st = json.loads(send_raw(fx_unsup.sock, 'STATUS\n'))
            check(not st['available'] and st['reason'] == 'unsupported_kernel',
                  'Unsupported kernel (missing sysfs) reported gracefully')
            r = sp.run([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                        '/bin/echo', 'launched'], env=fx_unsup.lease_env(), capture_output=True, text=True)
            check(r.returncode == 0 and r.stdout.strip() == 'launched' and 'unavailable' in r.stderr,
                  'Unsupported kernel does not block game launch')
        finally:
            fx_unsup.stop()

        # 8b. Host zswap disabled (enabled=N)
        (p / 'dis').mkdir()
        fx_dis = HelperFixture(p / 'dis', enabled='N', shrinker='N')
        fx_dis.start()
        try:
            st = json.loads(send_raw(fx_dis.sock, 'STATUS\n'))
            check(not st['available'] and st['reason'] == 'zswap_disabled',
                  'Disabled zswap (enabled=N) reported gracefully')
            r = sp.run([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                        '/bin/echo', 'launched'], env=fx_dis.lease_env(), capture_output=True, text=True)
            check(r.returncode == 0 and r.stdout.strip() == 'launched' and 'zswap disabled' in r.stderr,
                  'Disabled zswap does not block game launch')
        finally:
            fx_dis.stop()

        # 8c. Missing sysfs write permissions (0444)
        (p / 'ro').mkdir()
        fx_ro = HelperFixture(p / 'ro', enabled='Y', shrinker='N')
        os.chmod(fx_ro.sysfs_sh, 0o444)
        fx_ro.start()
        try:
            st = json.loads(send_raw(fx_ro.sock, 'STATUS\n'))
            check(not st['available'] and st['reason'] == 'permission_denied',
                  'Read-only sysfs reported as permission_denied')
            r = sp.run([str(LEASE), '--policy', 'enabled', '--title', 'PPSA26344', '--',
                        '/bin/echo', 'launched'], env=fx_ro.lease_env(), capture_output=True, text=True)
            check(r.returncode == 0 and r.stdout.strip() == 'launched' and 'EACCES' in r.stderr,
                  'Sysfs permission_denied launches game gracefully')
        finally:
            os.chmod(fx_ro.sysfs_sh, 0o644)
            fx_ro.stop()

        # 8d. Helper not installed (no socket)
        e_nosock = dict(os.environ)
        e_nosock['KYTYPS5_ZSWAP_SOCK'] = str(p / 'nonexistent.sock')
        e_nosock['KYTYPS5_ZSWAP_SYSFS_ENABLED'] = str(fx_dis.sysfs_en)
        fx_dis.sysfs_en.write_text('Y\n')
        e_nosock['KYTYPS5_ZSWAP_SYSFS_SHRINKER'] = str(fx_dis.sysfs_sh)
        st_no = json.loads(sp.check_output([str(LEASE), '--status', '--policy', 'auto', '--title', 'PPSA26344'],
                                           env=e_nosock, text=True))
        check(not st_no['helper_connected'] and st_no['helper_status'] == 'helper_not_installed',
              '--status reports helper_not_installed when socket absent')
        r = sp.run([str(LEASE), '--policy', 'auto', '--title', 'PPSA26344', '--',
                    '/bin/echo', 'launched'], env=e_nosock, capture_output=True, text=True)
        check(r.returncode == 0 and r.stdout.strip() == 'launched' and 'helper_not_installed' in r.stderr,
              'Missing helper logs clear hint and launches game gracefully')

    # 9. Direct/Steam --runtime profile persistence via prepare-runtime.py --zswap-policy
    with tempfile.TemporaryDirectory(prefix='zswap-t3-') as td:
        p = Path(td)
        prof_root = p / 'profiles'
        prof_root.mkdir()
        game_dir = p / 'MyGame'
        game_dir.mkdir()
        eboot = game_dir / 'eboot.bin'
        eboot.write_text('x')
        import hashlib
        tag = hashlib.sha256(str(eboot.resolve()).encode()).hexdigest()[:12]
        (prof_root / 'global.json').write_text(json.dumps({'zswap_shrinker': 'disabled'}))
        (prof_root / f'PPSA26344-{tag}.json').write_text(json.dumps({'zswap_shrinker': 'enabled'}))
        env = dict(os.environ, KYTYPS5_BUNDLE_ROOT=str(REPO / 'beta/packaging'),
                   KYTYPS5_DATA_ROOT=str(p / 'data'), KYTYPS5_PROFILE_ROOT=str(prof_root))
        out1 = sp.check_output([sys.executable, '-I', str(REPO / 'beta/packaging/prepare-runtime.py'),
                                '--zswap-policy', 'PPSA26344', str(eboot)], env=env, text=True).strip()
        out2 = sp.check_output([sys.executable, '-I', str(REPO / 'beta/packaging/prepare-runtime.py'),
                                '--zswap-policy', 'PPSA26344', str(game_dir)], env=env, text=True).strip()
        out3 = sp.check_output([sys.executable, '-I', str(REPO / 'beta/packaging/prepare-runtime.py'),
                                '--zswap-policy', 'PPSA99999', str(p / 'other.zar')], env=env, text=True).strip()
        check(out1 == 'enabled' and out2 == 'enabled' and out3 == 'disabled',
              'prepare-runtime.py --zswap-policy resolves per-game (file/dir) and global settings')

    # 10. Opt-in installer dry-run check
    with tempfile.TemporaryDirectory(prefix='zswap-t4-') as td:
        p = Path(td)
        stage = p / 'stage'
        (stage / 'system').mkdir(parents=True)
        (stage / 'system/kyty-zswap-helper').write_bytes(HELPER.read_bytes())
        out_dir = p / 'out'
        res = sp.check_output([sys.executable, '-I', str(REPO / 'beta/packaging/install-system.py'),
                               '--install-zswap-helper', '--payload', str(stage),
                               '--launcher', str(REPO / 'beta/packaging/AppRun'),
                               '--dry-run', '--output', str(out_dir)], text=True)
        info = json.loads(res)
        unit = (out_dir / 'etc/systemd/system/kyty-zswap-helper.service').read_text()
        check(info['system_changed'] is False and
              '/etc/systemd/system/kyty-zswap-helper.service' in info['files'] and
              '/var/lib/kyty-beta-system/kyty-zswap-helper' in info['files'] and
              'ProtectSystem=strict' in unit and
              'ReadWritePaths=-/sys/module/zswap/parameters/shrinker_enabled' in unit and
              'kyty-lodhw' not in unit,
              'install-system.py --install-zswap-helper --dry-run generates hardened standalone unit')

    print(f'\nALL {passed} ZSWAP HELPER/LIFECYCLE TESTS PASSED.')


if __name__ == '__main__':
    run_tests()
