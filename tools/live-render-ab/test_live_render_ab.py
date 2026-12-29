"""Synthetic checks for the live render A/B tools (no game, no GPU): the log analyser reads the events the core
writes and classifies the cases it should; the crop metrics move the way haze and blur move them."""
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np
from PIL import Image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import analyze_live_log as A  # noqa: E402
import compare_crops as C  # noqa: E402
import stage_arms as S  # noqa: E402


def j(**e):
    return '[native upscaler] ' + json.dumps(e)


def probe(gen, w, h, armed, hlx, wait_size=0, wait_helper=0, trans=0, verdict='ok', mx=(0.48, 0.49)):
    return j(event='gta_image_probe', why='window', generation=gen, render=[w, h], seconds=20.0, level=15,
             routes={'armed': armed, 'hlx': hlx, 'lost': max(armed - hlx, 0), 'wait_size': wait_size, 'wait_helper': wait_helper,
                     'live_transition': trans}, hlx_share=0.0, jitter={'n': 256, 'max_abs': list(mx), 'verdict': verdict},
             exposure={'reads': 20, 'failed': 0, 'format': 77, 'size': [1, 1], 'tile': 0, 'meta': 0, 'last': [0.9, 1.0, 0.0, 1.0],
                       'min': [0.8, 1, 0, 1], 'max': [1.1, 1, 0, 1]})


def sw(phase, mono, h=720, render=(1920, 1080), level=15):
    return j(event='live_switch', phase=phase, target=2, render_h=h, render=list(render), level=level, eop=0, mono=mono, device=2,
             backend=1, good=100)


def probe32(gen, w, h, period=32, distinct=32, mean=(0.0, 0.01), phases='ok'):
    e = json.loads(probe(gen, w, h, 600, 600)[len('[native upscaler] '):])
    e['jitter'].update(period=period, distinct=distinct, mean=list(mean), observed=600, gaps=0, phases=phases)
    return j(**e)


def bindings(gen, w, h, inv=600, pingpong=599, mask_same=599, mask_prev=0):
    return j(event='gta_taa_bindings', generation=gen, render=[w, h], invocations=inv, history_read_is_previous_write=pingpong,
             history_read_is_this_write=0, mask_same_as_previous=mask_same, mask_is_previous_write=mask_prev, mask_aliases_other=0,
             bindings={'history_read': {'reads': inv, 'fmt': 71, 'size': [w, h], 'tile': 27, 'meta': 0, 'distinct_images': 2},
                       'mask': {'reads': inv, 'fmt': 1, 'size': [w, h], 'tile': 27, 'meta': 0, 'distinct_images': 1}})


def pssr(mode, action='none', linear=0, temporal=0, seq=1):
    return j(event='pssr_packet', mode=mode, seq=seq, version=2, source=3, ring='gfx', render=[1920, 1080], rect=[0, 0], flags=1,
             title_flags=1, present=512, issues=0, jitter=[0.1, -0.2], motion_scale=[1, 1], pre_exposure=1, depth_range=[0, 1],
             motion_offset=[0, 0], motion_gamma=0, sharpness=0, particle_bits=0, encoding=0, color_space=0, context=[3840, 2160],
             output={'fmt': 36}, color={'fmt': 71}, depth={'fmt': 22}, motion={'fmt': 29}, exposure='null', previous_depth='null',
             particle_mask='null', linear_refusals=linear, temporal_refusals=temporal, action=action, counts={'linear': 0, 'refused': 0})


class LogTest(unittest.TestCase):
    def run_lines(self, lines):
        with tempfile.NamedTemporaryFile('w', suffix='.log', delete=False) as f:
            f.write('\n'.join(lines) + '\n')
        try:
            return A.summarise(A.events([f.name]))
        finally:
            os.unlink(f.name)

    def test_jitter_phases(self):
        s = self.run_lines([probe32(1, 1920, 1080), bindings(1, 1920, 1080)])
        self.assertEqual(s['reasons'], [])
        self.assertEqual(s['per_size'][0]['jitter']['period'], 32)
        s = self.run_lines([probe32(1, 1920, 1080, period=8, distinct=8)])
        self.assertEqual(s['reasons'][0][0], 'jitter_phases')
        s = self.run_lines([probe32(1, 1920, 1080, mean=(0.5, 0.5), phases='off_centre')])
        self.assertEqual(s['reasons'][0][0], 'jitter_phases')
        # --jitter-period 0 skips the check (a run without KYTY_GTA_JITTER32)
        with tempfile.NamedTemporaryFile('w', suffix='.log', delete=False) as f:
            f.write(probe32(1, 1920, 1080, period=8, distinct=8) + '\n')
        try:
            self.assertEqual(A.summarise(A.events([f.name]), False, 0)['reasons'], [])
        finally:
            os.unlink(f.name)

    def test_taa_bindings(self):
        s = self.run_lines([probe32(1, 1920, 1080), bindings(1, 1920, 1080, pingpong=10)])
        self.assertEqual([r[0] for r in s['reasons']], ['history_not_pingpong'])
        b = s['taa_bindings'][0]
        self.assertEqual(b['bindings']['mask']['distinct_images'], 1)
        self.assertIn('TAA binding identities', A.markdown(s))

    def test_pssr_packets(self):
        s = self.run_lines([j(event='pssr_packet', mode='off', seq=1, action='none', note='output not written natively')])
        self.assertEqual([r[0] for r in s['reasons']], ['pssr_output_unwritten'])
        s = self.run_lines([pssr('linear', 'linear'), pssr('linear', 'none', linear=(1 << 7) | (1 << 13), temporal=1 << 8, seq=2)])
        self.assertEqual(s['reasons'], [('pssr_linear_refused', ['output_compressed', 'render_too_large'])])
        self.assertEqual(s['pssr']['actions'], {'linear': 1, 'none': 1})
        self.assertEqual(s['pssr']['temporal_refusals'], ['optional_unused'])
        self.assertIn('PSSR packets', A.markdown(s))
        seq = {'n': 300, 'max_abs': [0.49, 0.48], 'range': 'ok', 'period': 32, 'distinct': 32, 'mean': [0.0, 0.0], 'phases': 'ok'}
        ok = json.loads(pssr('probe')[len('[native upscaler] '):])
        ok['jitter_seq'] = seq
        self.assertEqual(self.run_lines([j(**ok)])['reasons'], [])
        ok['jitter_seq'] = dict(seq, period=8, distinct=8)
        self.assertEqual([r[0] for r in self.run_lines([j(**ok)])['reasons']], ['pssr_jitter'])

    def test_inplace_success(self):
        s = self.run_lines([
            probe(1, 1920, 1080, 600, 600),
            j(event='live_inplace', phase='decide', verdict='ok', **{'from': [1920, 1080]}, to=[1280, 720]),
            sw('title_resize_inplace', 10.0), sw('title_resized', 13.0), sw('inplace_applied', 14.0, render=(1280, 720), level=20),
            j(event='render_generation', generation=2, why='live_inplace', level=20, output_h=0),
            j(event='live_inplace', phase='first_frame', ok=1, render=[1280, 720], output=[3840, 2160], reset=1, ms=812.0),
            j(event='menu_resolution', render=[1280, 720], output=[3840, 2160]),
            sw('inplace_active', 14.6, render=(1280, 720), level=20),
            probe(2, 1280, 720, 600, 600),
        ])
        t = s['transactions'][0]
        self.assertTrue(t['in_place'] and t['ok'] and not t['restart'])
        self.assertAlmostEqual(t['seconds'], 4.6)
        self.assertEqual(s['reasons'], [])
        self.assertEqual([a['hlx_share'] for a in s['per_size']], [1.0, 1.0])

    def test_upstream_style_fallback_is_named(self):
        # A size change HLX never takes (the composite route waits): the step "works" but shows the title's TAA.
        s = self.run_lines([
            sw('title_resize', 10.0, h=720), sw('title_resized', 12.0, h=720), sw('render_confirmed', 13.0, h=720),
            probe(1, 1280, 720, 0, 0, wait_size=600),
        ])
        names = [r[0] for r in s['reasons']]
        self.assertIn('fallback_taa', names)
        self.assertIn('no_hlx_at_new_size', names)

    def test_lost_frames_and_jitter(self):
        s = self.run_lines([
            sw('title_resize_inplace', 1.0, h=1296, render=(2560, 1440)), sw('inplace_applied', 2.0, h=1296),
            j(event='menu_resolution', render=[2304, 1296], output=[3840, 2160]), sw('inplace_active', 3.0, h=1296),
            probe(3, 2304, 1296, 600, 590, verdict='too_large', mx=(0.64, 0.66)),
        ])
        names = [r[0] for r in s['reasons']]
        self.assertIn('unresolved_frames', names)
        self.assertIn('jitter_scale', names)

    def test_layout_flags(self):
        comp = j(event='hlx_composite', invocation=1, render=[1920, 1080], output=[3840, 2160], scene_va='0x1', sampled_va='0x2', user_data=2)
        bad = self.run_lines([j(event='hlx_connected', flags='0x79'), comp])
        self.assertIn('hdr_flags_on_sdr', [r[0] for r in bad['reasons']])
        good = self.run_lines([j(event='hlx_connected', flags='0x58'), comp])
        self.assertNotIn('hdr_flags_on_sdr', [r[0] for r in good['reasons']])
        with tempfile.NamedTemporaryFile('w', suffix='.log', delete=False) as f:
            f.write(j(event='hlx_connected', flags='0x79') + '\n' + comp + '\n')
        try:
            hdr = A.summarise(A.events([f.name]), hdr_run=True)
        finally:
            os.unlink(f.name)
        self.assertNotIn('hdr_flags_on_sdr', [r[0] for r in hdr['reasons']], '0x79 is right for an HDR run')

    def test_stderr_transition_lines(self):
        s = self.run_lines(['[live transition] drain_old target=2 height=720 render=1920x1080 mono=5.000 fg=0',
                            '[live transition] network_active target=2 height=720 render=1280x720 mono=19.500 fg=0'])
        self.assertEqual(s['transactions'][0]['seconds'], 14.5)
        self.assertIn('no gta_image_probe', s['notes'][0])


class CropTest(unittest.TestCase):
    def scene(self, seed=1):
        rng = np.random.default_rng(seed)
        y, x = np.mgrid[0:256, 0:256]
        img = 0.5 + 0.35 * np.sin(x / 5.0) * np.cos(y / 7.0)
        img = np.stack([img, img * 0.8, img * 0.6], axis=2) + rng.normal(0, 0.02, (256, 256, 3))
        return np.clip(img, 0, 1).astype(np.float32)

    def test_haze_and_blur_move_the_proxies(self):
        a = self.scene()
        hazy = 0.7 * a + 0.3 * 0.75  # veiling light
        blur = (a + np.roll(a, 1, 0) + np.roll(a, -1, 0) + np.roll(a, 1, 1) + np.roll(a, -1, 1)) / 5
        ma, mh, mb = C.metrics(a), C.metrics(hazy.astype(np.float32)), C.metrics(blur.astype(np.float32))
        self.assertGreater(mh['dark_channel'], ma['dark_channel'])
        self.assertGreater(mh['p01'], ma['p01'])
        self.assertLess(mh['rms_contrast'], ma['rms_contrast'])
        self.assertLess(mb['gradient'], ma['gradient'])
        self.assertLess(mb['laplacian_var'], ma['laplacian_var'])
        self.assertEqual(C.pair(a, a)['psnr'], 99.0)

    def test_cli_on_files(self):
        with tempfile.TemporaryDirectory() as d:
            a = self.scene()
            Image.fromarray((a * 255).astype(np.uint8)).save(f'{d}/a.png')
            Image.fromarray(((0.7 * a + 0.225) * 255).astype(np.uint8)).save(f'{d}/b.png')
            out = subprocess.run([sys.executable, '-I', str(HERE / 'compare_crops.py'), '--a', f'{d}/a.png', '--b', f'{d}/b.png',
                                  '--crop', '0,0,128,128', '--json', f'{d}/r.json'], capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stderr)
            r = json.loads(Path(f'{d}/r.json').read_text())
            self.assertGreater(r[0]['b']['dark_channel'], r[0]['a']['dark_channel'])

    def test_temporal(self):
        a = self.scene()
        steady = C.temporal([a, a, a])
        shimmer = C.temporal([a, np.clip(a + 0.05, 0, 1), a])
        self.assertLess(steady['temporal_std'], 1e-6)
        self.assertGreater(shimmer['frame_change'], steady['frame_change'])


if __name__ == '__main__':
    unittest.main()


class StageTest(unittest.TestCase):
    def test_arm_sets(self):
        self.assertEqual(len(S.arms()), 44)  # the helix-image stage, unchanged
        base = S.arms('pssr-inputs')
        self.assertEqual(len(base), 12)
        self.assertFalse(any(n.startswith('pro-') for n in base))
        self.assertTrue(all(a['env']['KYTY_FRAMEGEN'] == 'off' for a in base.values()))
        self.assertEqual(base['taa-dlss-1080-jitter-base']['env']['KYTY_GTA_JITTER32'], '0')
        self.assertEqual(base['taa-fsr4-1440-inplace']['env']['KYTY_UPSCALE_PRESET'], 'quality')
        pro = S.arms('pssr-inputs', '00' * 13)
        self.assertEqual(sorted(n for n in pro if n.startswith('pro-')), ['pro-linear-1080', 'pro-probe-1080'])
        for n in ('pro-linear-1080', 'pro-probe-1080'):
            a = pro[n]
            self.assertEqual(a['args'], ['--trinity'])
            self.assertEqual(a['env']['KYTY_UPSCALER'], 'game')  # no HLX composite next to the PSSR route
            m = a['patch_mods'][0]['memory'][0]
            self.assertEqual(len(bytes.fromhex(m['on'])), S.PRO_PIN['bytes'])
            self.assertEqual(len(bytes.fromhex(m['off'])), S.PRO_PIN['bytes'])
        # jmp rel8 lands on the store of the height: 0x62e6bc5 + 13 + 0x50
        self.assertEqual(int(S.PRO_PIN['offset'], 16) + 13 + 0x50, 0x62e6c22)

    def test_selective_mod(self):
        mods = [{'name': S.SELECTIVE_SOURCE, 'enabled': False,
                 'memory': [{'offset': '0xf3447', 'off': '00', 'on': '01'}, {'offset': '0x62e6c98', 'off': '00', 'on': '01'},
                            {'offset': '0x8b6eab8', 'off': '00', 'on': '01'}]}]
        m = S.selective_mod(mods)
        self.assertEqual([e['offset'] for e in m['memory']], ['0xf3447', '0x8b6eab8'])  # the upscaler path keeps the Pro flag
        self.assertTrue(m['enabled'] and m['name'].startswith('Kyty test only'))
        self.assertIsNone(S.selective_mod([]))
        self.assertIsNone(S.selective_mod([{'name': S.SELECTIVE_SOURCE, 'memory': [{'offset': '0x100', 'off': '0', 'on': '1'}]}]))
        pro = S.arms('pssr-inputs', '00' * 13, m)
        self.assertEqual(len(pro['pro-selective-probe-1080']['patch_mods']), 2)
        self.assertNotIn('pro-selective-probe-1080', S.arms('pssr-inputs', '00' * 13))
