#!/usr/bin/env python3
"""Offline unit & integration tests for beta/packaging/updater.py."""
from __future__ import annotations

import hashlib
import http.server
import json
import os
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import updater  # noqa: E402


def make_fake_dlss_dll(include_vulkan: bool = True, pad_size: int = 21_000_000) -> bytes:
    """Build a valid synthetic helixsr.dll with MZ header, HXSRKPAK, optional hx_vk_pak, and HXSRNET1 footer."""
    base = b'MZ' + b'\x00' * 126
    weights = b'W' * 1024
    entries = [('px_u4', b'DXIL' * 8), ('px_u5', b'DXIL' * 8)]
    if include_vulkan:
        entries.append(('hx_vk_pak', b'VKPK' * 16))
    # Pad first blob so total size meets >= 20 MB check
    if pad_size > 0:
        entries[0] = ('px_u4', b'D' * pad_size)
    table = bytearray()
    pos = 16 + len(entries) * 40
    body = bytearray()
    for name, blob in entries:
        table.extend(struct.pack('<32sII', name.encode('ascii'), pos, len(blob)))
        body.extend(blob)
        pos += len(blob)
    pak = updater.HELIX_PAK_MAGIC + struct.pack('<II', 2, len(entries)) + bytes(table) + bytes(body)
    footer = updater.HELIX_EMBED_MAGIC + struct.pack('<QQQ', len(weights), len(pak), 1)
    return base + weights + pak + footer


def make_fake_helix_zip(dest: Path, version: str = '3.5.0', setup_builds_vulkan: bool = True) -> str:
    root = f'HelixSR-{version}'
    mock_setup = f'''#!/usr/bin/env python3
import os, struct, sys
from pathlib import Path

args = sys.argv[1:]
rel = Path(args[0])
want_vk = '--vulkan' in args
print('[helixsr-setup] downloading nvngx_dlss.dll from NVIDIA', flush=True)
print('[helixsr-setup] [####----------------]   20%  0:01  shaders 80/398', flush=True)
print('[helixsr-setup] [################----]   80%  0:04  Vulkan shaders 180/225', flush=True)
print('[helixsr-setup] Vulkan: 225 shaders', flush=True)

base = b'MZ' + b'\\x00' * 126
weights = b'W' * 1024
entries = [('px_u4', b'D' * 20_500_000), ('px_u5', b'DXIL' * 8)]
if want_vk and {setup_builds_vulkan!r}:
    entries.append(('hx_vk_pak', b'VKPK' * 16))
table = bytearray()
pos = 16 + len(entries) * 40
body = bytearray()
for name, blob in entries:
    table.extend(struct.pack('<32sII', name.encode('ascii'), pos, len(blob)))
    body.extend(blob)
    pos += len(blob)
pak = b'HXSRKPAK' + struct.pack('<II', 2, len(entries)) + bytes(table) + bytes(body)
footer = b'HXSRNET1' + struct.pack('<QQQ', len(weights), len(pak), 1)
(rel / 'HelixSR' / 'helixsr.dll').write_bytes(base + weights + pak + footer)
print('[helixsr-setup] done: built mock helixsr.dll', flush=True)
'''
    with zipfile.ZipFile(dest, 'w', compression=zipfile.ZIP_STORED) as zf:
        zf.writestr(f'{root}/HLX-FSR4/amd_fidelityfx_upscaler_dx12.dll', b'MZ_FSR4_DX12_' + version.encode())
        zf.writestr(
            f'{root}/helixsr-scaler/OptiScaler/custom/HLX FSR 4/ffx_vk/amd_fidelityfx_upscaler_vk.dll',
            b'MZ_FSR4_VK_' + version.encode(),
        )
        zf.writestr(f'{root}/HLX-FSR4/HLX-FSR4-built.txt', f'HLX FSR 4 {version}\n')
        zf.writestr(f'{root}/LICENSE', 'HelixSR Freeware License\n')
        zf.writestr(f'{root}/SOURCE.md', f'HelixSR {version} source notices\n')
        zf.writestr(f'{root}/THIRD_PARTY_NOTICES.md', 'Third party notices\n')
        zf.writestr(f'{root}/HelixSR/helixsr.dll', b'MZ_STUB_UNBUILT')
        zf.writestr(f'{root}/HelixSR/helixsr.ini', '[Upscaling]\nInt8 = auto\n')
        zf.writestr(f'{root}/setup/helixsr_setup.py', mock_setup)
    return updater.sha256_file(dest)


class MockGitHubServer:
    def __init__(self, routes: dict[str, tuple[int, str, bytes]]):
        self.routes = routes
        server_ref = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                path = self.path.split('?', 1)[0]
                if path not in server_ref.routes:
                    self.send_response(404)
                    self.end_headers()
                    return
                code, ctype, payload = server_ref.routes[path]
                self.send_response(code)
                self.send_header('Content-Type', ctype)
                self.send_header('Content-Length', str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, format, *args):
                pass

        self.httpd = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.port = self.httpd.server_address[1]
        self.base_url = f'http://127.0.0.1:{self.port}'
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *exc):
        self.httpd.shutdown()
        self.httpd.server_close()


class UpdaterTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='kyty-updater-test-')
        self.root = Path(self.tmp.name)
        self.orig_env = os.environ.copy()
        self.bundle = self.root / 'bundle'
        self.bundle.mkdir()
        (self.bundle / 'VERSION').write_text('0.1.1\n', encoding='utf-8')
        os.environ['KYTYPS5_BUNDLE_ROOT'] = str(self.bundle)
        os.environ['KYTYPS5_DATA_ROOT'] = str(self.root / 'data')
        os.environ['KYTYPS5_CACHE_ROOT'] = str(self.root / 'cache')
        os.environ['KYTYPS5_STATE_ROOT'] = str(self.root / 'state')
        os.environ['XDG_DATA_HOME'] = str(self.root / 'xdg-data')
        os.environ['XDG_CACHE_HOME'] = str(self.root / 'xdg-cache')
        os.environ['KYTYPS5_UPDATE_REPO'] = 'test/kyty'
        os.environ['KYTYPS5_HELIX_REPO'] = 'test/helix'
        os.environ.pop('APPIMAGE', None)
        os.environ.pop('KYTY_HLX_PROTON', None)
        os.environ.pop('KYTYPS5_CURRENT_VERSION', None)

    def tearDown(self):
        os.environ.clear()
        os.environ.update(self.orig_env)
        self.tmp.cleanup()

    def test_version_comparison_semver_and_legacy_dates(self):
        self.assertTrue(updater.is_newer_version('0.1.2', '0.1.1'))
        self.assertTrue(updater.is_newer_version('v0.2.0', '0.1.9'))
        self.assertFalse(updater.is_newer_version('0.1.1', '0.1.1'))
        self.assertFalse(updater.is_newer_version('2026.12.03-beta12', '0.1.0'))
        self.assertTrue(updater.is_newer_version('0.1.0', '2026.12.03-beta12'))
        self.assertTrue(updater.is_newer_version('0.1.2', '0.1.2-rc1'))
        self.assertTrue(updater.is_newer_version('0.1.2-rc2', '0.1.2-rc1'))
        self.assertTrue(updater.is_newer_version('3.5.0', '3.4.1'))

    def test_inspect_helix_dlss_dll(self):
        vk_dll = self.root / 'vk.dll'
        vk_dll.write_bytes(make_fake_dlss_dll(include_vulkan=True, pad_size=1024))
        info_vk = updater.inspect_helix_dlss_dll(vk_dll)
        self.assertTrue(info_vk['installed'])
        self.assertTrue(info_vk['valid_network'])
        self.assertTrue(info_vk['vulkan'])
        self.assertEqual(info_vk['shaders'], 3)

        dx_dll = self.root / 'dx.dll'
        dx_dll.write_bytes(make_fake_dlss_dll(include_vulkan=False, pad_size=1024))
        info_dx = updater.inspect_helix_dlss_dll(dx_dll)
        self.assertTrue(info_dx['installed'])
        self.assertFalse(info_dx['vulkan'])
        self.assertEqual(info_dx['shaders'], 2)

        bad_dll = self.root / 'bad.dll'
        bad_dll.write_bytes(b'MZ' + b'\x00' * 1000)
        self.assertFalse(updater.inspect_helix_dlss_dll(bad_dll)['valid_network'])

    def test_check_update_and_rollback_regular_appimage_and_symlink(self):
        new_appimage = b'\x7fELF' + b'KYTY_0_1_2_PAYLOAD' * 64
        new_sha = hashlib.sha256(new_appimage).hexdigest()
        helix_zip_file = self.root / 'served-helix.zip'
        helix_sha = make_fake_helix_zip(helix_zip_file, version='3.5.0')

        routes: dict[str, tuple[int, str, bytes]] = {}
        with MockGitHubServer(routes) as srv:
            os.environ['KYTYPS5_UPDATE_API_BASE'] = srv.base_url
            routes['/dl/kyty-0.1.2.AppImage'] = (200, 'application/octet-stream', new_appimage)
            routes['/dl/SHA256SUMS'] = (
                200,
                'text/plain',
                f'{new_sha}  KytyPS5-Native-BC-250-0.1.2-x86_64.AppImage\n'.encode(),
            )
            routes['/dl/HelixSR-3.5.0.zip'] = (200, 'application/zip', helix_zip_file.read_bytes())
            routes['/repos/test/kyty/releases'] = (
                200,
                'application/json',
                json.dumps([
                    {
                        'tag_name': '2026.12.03-beta12',
                        'name': 'Old Beta 12',
                        'prerelease': False,
                        'published_at': '2026-12-03T00:00:00Z',
                        'assets': [{
                            'name': 'KytyPS5-BC250-2026.12.03-beta12-x86_64.AppImage',
                            'size': 100,
                            'browser_download_url': srv.base_url + '/dl/old',
                        }],
                    },
                    {
                        'tag_name': 'v0.1.2-rc1',
                        'name': 'RC 1',
                        'prerelease': True,
                        'published_at': '2026-12-07T12:00:00Z',
                        'assets': [{
                            'name': 'KytyPS5-Native-BC-250-0.1.2-rc1-x86_64.AppImage',
                            'size': len(new_appimage),
                            'browser_download_url': srv.base_url + '/dl/kyty-0.1.2.AppImage',
                            'digest': 'sha256:' + new_sha,
                        }],
                    },
                    {
                        'tag_name': 'v0.1.2',
                        'name': 'KytyPS5 Native BC-250 0.1.2',
                        'prerelease': False,
                        'published_at': '2026-12-07T15:00:00Z',
                        'body': '## Highlights\n- Auto-updater GUI\n',
                        'assets': [
                            {
                                'name': 'KytyPS5-Native-BC-250-0.1.2-x86_64.AppImage',
                                'size': len(new_appimage),
                                'browser_download_url': srv.base_url + '/dl/kyty-0.1.2.AppImage',
                            },
                            {
                                'name': 'SHA256SUMS',
                                'size': 100,
                                'browser_download_url': srv.base_url + '/dl/SHA256SUMS',
                            },
                        ],
                    },
                ]).encode(),
            )
            routes['/repos/test/helix/releases'] = (
                200,
                'application/json',
                json.dumps([
                    {
                        'tag_name': 'v3.5.0',
                        'name': 'HelixSR 3.5.0',
                        'prerelease': False,
                        'published_at': '2026-12-07T14:00:00Z',
                        'body': 'Faster BC-250 kernels.',
                        'assets': [{
                            'name': 'HelixSR-3.5.0.zip',
                            'size': helix_zip_file.stat().st_size,
                            'browser_download_url': srv.base_url + '/dl/HelixSR-3.5.0.zip',
                            'digest': 'sha256:' + helix_sha,
                        }],
                    }
                ]).encode(),
            )

            # 1. Check updates
            chk = updater.check_updates(include_prereleases=False)
            self.assertTrue(chk['kyty']['update_available'])
            self.assertEqual(chk['kyty']['latest_version'], '0.1.2')
            self.assertEqual(chk['kyty']['asset_sha256'], new_sha)
            self.assertTrue(chk['helix']['update_available'])
            self.assertEqual(chk['helix']['latest_version'], '3.5.0')
            self.assertEqual(chk['helix']['asset_sha256'], helix_sha)

            # 2. Regular AppImage self-update + rollback
            apps = self.root / 'apps'
            apps.mkdir()
            cur_ai = apps / 'KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage'
            old_bytes = b'\x7fELF_OLD_0_1_1'
            cur_ai.write_bytes(old_bytes)
            cur_ai.chmod(0o755)
            os.environ['APPIMAGE'] = str(cur_ai)

            upd = updater.update_kyty()
            self.assertTrue(upd['updated'])
            self.assertEqual(upd['mode'], 'appimage')
            self.assertEqual(cur_ai.read_bytes(), new_appimage)
            self.assertEqual(cur_ai.with_name(cur_ai.name + '.previous').read_bytes(), old_bytes)
            self.assertTrue(updater.build_status()['kyty']['rollback_available'])

            rb = updater.rollback_kyty()
            self.assertTrue(rb['rolled_back'])
            self.assertEqual(cur_ai.read_bytes(), old_bytes)

            # 3. Symlink AppImage self-update + rollback
            sym_dir = self.root / 'symapps'
            sym_dir.mkdir()
            v1_target = sym_dir / 'KytyPS5-Native-BC-250-0.1.1-x86_64.AppImage'
            v1_target.write_bytes(old_bytes)
            v1_target.chmod(0o755)
            sym_link = sym_dir / 'KytyPS5-current.AppImage'
            sym_link.symlink_to(v1_target.name)
            os.environ['APPIMAGE'] = str(sym_link)

            upd_sym = updater.update_kyty()
            self.assertEqual(upd_sym['mode'], 'appimage_symlink')
            self.assertEqual(sym_link.resolve().name, 'KytyPS5-Native-BC-250-0.1.2-x86_64.AppImage')
            self.assertEqual(sym_link.read_bytes(), new_appimage)
            self.assertEqual(v1_target.read_bytes(), old_bytes)

            rb_sym = updater.rollback_kyty()
            self.assertTrue(rb_sym['rolled_back'])
            self.assertEqual(sym_link.resolve(), v1_target.resolve())

            # 4. SHA-256 mismatch must fail cleanly without overwriting AppImage
            routes['/dl/SHA256SUMS'] = (
                200,
                'text/plain',
                f'{"0" * 64}  KytyPS5-Native-BC-250-0.1.2-x86_64.AppImage\n'.encode(),
            )
            with self.assertRaises(updater.UpdaterError) as ctx:
                updater.update_kyty()
            self.assertIn('SHA-256', str(ctx.exception))
            self.assertEqual(sym_link.resolve(), v1_target.resolve())

    def test_helix_fsr4_update_dlss_consent_build_and_rollback(self):
        helix_zip_file = self.root / 'HelixSR-3.5.0.zip'
        helix_sha = make_fake_helix_zip(helix_zip_file, version='3.5.0')

        # Register fake Proton 11
        proton_dir = self.root / 'proton11/files'
        (proton_dir / 'bin').mkdir(parents=True)
        fake_wine = proton_dir / 'bin/wine'
        fake_wine.write_text('#!/usr/bin/env bash\necho "wine-11.0-cachyos"\n', encoding='utf-8')
        fake_wine.chmod(0o755)
        reg = updater.register_proton(proton_dir)
        self.assertTrue(reg['registered'])
        self.assertTrue(reg['version'].startswith('wine-11.'))

        # Pre-populate cached Windows DXC & fake python+numpy wrapper (no external download in unit test)
        hdata = Path(os.environ['XDG_DATA_HOME']) / 'HelixSR'
        (hdata / 'dxc-win/bin/x64').mkdir(parents=True)
        (hdata / 'dxc-win/bin/x64/dxc.exe').write_bytes(b'MZ_FAKE_DXC')
        (hdata / 'python/bin').mkdir(parents=True)
        fake_py = hdata / 'python/bin/python3'
        # Delegate to host python3 but report import numpy as ok for the probe
        fake_py.write_text(
            '#!/usr/bin/env bash\n'
            'if [[ "${1:-}" == "-c" && "${2:-}" == *"import numpy"* ]]; then exit 0; fi\n'
            f'exec {sys.executable} "$@"\n',
            encoding='utf-8',
        )
        fake_py.chmod(0o755)

        # Pre-existing customized helixsr.ini must be preserved across build!
        dlss_dir = Path(os.environ['KYTYPS5_DATA_ROOT']) / 'upscalers/dlls/hlx-dlss'
        dlss_dir.mkdir(parents=True)
        custom_ini = '; user custom ini\nDeepReuse = exact\n'
        (dlss_dir / 'helixsr.ini').write_text(custom_ini, encoding='utf-8')
        old_dlss = make_fake_dlss_dll(include_vulkan=False, pad_size=20_200_000)
        (dlss_dir / 'helixsr.dll').write_bytes(old_dlss)

        # Refuses DLSS build without explicit consent or --dlss-dll
        with self.assertRaises(updater.UpdaterError) as ctx:
            updater.update_helix(zip_path=helix_zip_file, build_dlss=True, consent_nvidia=False)
        self.assertIn('consent', str(ctx.exception).lower())

        # Full update + DLSS Vulkan build from mock GitHub server
        routes = {
            '/repos/test/helix/releases': (
                200,
                'application/json',
                json.dumps([
                    {
                        'tag_name': 'v3.5.0',
                        'name': 'HelixSR 3.5.0',
                        'prerelease': False,
                        'published_at': '2026-12-07T14:00:00Z',
                        'assets': [{
                            'name': 'HelixSR-3.5.0.zip',
                            'size': helix_zip_file.stat().st_size,
                            'browser_download_url': '',  # filled below
                            'digest': 'sha256:' + helix_sha,
                        }],
                    }
                ]).encode(),
            ),
            '/dl/HelixSR-3.5.0.zip': (200, 'application/zip', helix_zip_file.read_bytes()),
        }
        with MockGitHubServer(routes) as srv:
            os.environ['KYTYPS5_UPDATE_API_BASE'] = srv.base_url
            rel_obj = json.loads(routes['/repos/test/helix/releases'][2].decode())
            rel_obj[0]['assets'][0]['browser_download_url'] = srv.base_url + '/dl/HelixSR-3.5.0.zip'
            routes['/repos/test/helix/releases'] = (200, 'application/json', json.dumps(rel_obj).encode())

            # Run via CLI --json to verify JSON-Lines progress stream
            proc = subprocess.run(
                [sys.executable, str(Path(__file__).with_name('updater.py')), '--json',
                 'update-helix', '--build-dlss', '--consent-nvidia'],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            events = [json.loads(line) for line in proc.stdout.splitlines() if line.strip()]
            self.assertTrue(any(e.get('event') == 'progress' and e.get('stage') == 'building' for e in events))
            final = [e for e in events if e.get('event') == 'result'][-1]
            self.assertTrue(final['ok'])
            self.assertEqual(final['data']['version'], '3.5.0')
            self.assertTrue(final['data']['dlss']['vulkan'])
            self.assertEqual(final['data']['dlss']['shaders'], 3)

        # Verify FSR 4 installed, user helixsr.ini preserved, backup saved, and status accurate
        up = Path(os.environ['KYTYPS5_DATA_ROOT']) / 'upscalers'
        self.assertEqual((up / 'dlls/hlx/amd_fidelityfx_upscaler_dx12.dll').read_bytes(), b'MZ_FSR4_DX12_3.5.0')
        self.assertEqual((up / 'dlls/hlx/amd_fidelityfx_upscaler_vk.dll').read_bytes(), b'MZ_FSR4_VK_3.5.0')
        self.assertEqual((dlss_dir / 'helixsr.ini').read_text(encoding='utf-8'), custom_ini)
        self.assertTrue((dlss_dir / 'helixsr.ini.default').is_file())
        self.assertEqual((dlss_dir / 'helixsr.dll.previous').read_bytes(), old_dlss)

        st = updater.build_status()
        self.assertEqual(st['helix']['installed_version'], '3.5.0')
        self.assertTrue(st['helix']['fsr4_installed'])
        self.assertTrue(st['helix']['dlss_installed'])
        self.assertTrue(st['helix']['dlss_vulkan'])
        self.assertTrue(st['helix']['dlss_rollback_available'])

        # Rollback HLX DLSS
        rb = updater.rollback_helix_dlss()
        self.assertTrue(rb['rolled_back'])
        self.assertFalse(rb['dlss']['vulkan'])
        self.assertEqual((dlss_dir / 'helixsr.dll').read_bytes(), old_dlss)

    def test_qssr_import_status_and_remove(self):
        self.assertFalse(updater.build_status()['qssr']['installed'])

        bad = self.root / 'not_a_prx.prx'
        bad.write_bytes(b'garbage')
        with self.assertRaises(updater.UpdaterError):
            updater.import_qssr(bad)

        good = self.root / 'libScePsmlMfsr2b.prx'
        payload = (
            b'\x54\x14\xf5\xee'
            + b'\x00' * 128
            + b'libScePsmlMfsr2b\x00sce::Psml::Mfsr2b::dispatch: \x00sce::Psml::Mfsr2b::createContext: \x00r44_eoie_3d_2p_171\x00'
        )
        good.write_bytes(payload)

        res = updater.import_qssr(good)
        self.assertTrue(res['imported'])
        self.assertTrue(res['qssr']['installed'])
        self.assertEqual(res['qssr']['default_weight_set'], 'r44_eoie_3d_2p_171')

        st = updater.build_status()
        self.assertTrue(st['qssr']['installed'])
        self.assertEqual(st['qssr']['size'], len(payload))

        rem = updater.remove_qssr()
        self.assertTrue(rem['removed'])
        self.assertFalse(updater.build_status()['qssr']['installed'])


if __name__ == '__main__':
    unittest.main(verbosity=2)
