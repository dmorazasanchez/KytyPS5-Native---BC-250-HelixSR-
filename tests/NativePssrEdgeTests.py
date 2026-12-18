#!/usr/bin/env python3
"""Check the packed shader and its coverage equation on controlled SDR patterns."""
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import unittest

SHADERS = Path(__file__).resolve().parents[1] / 'src/graphics/native_gpu/upscaler'


def filter_pixel(display, scene, neighbours):
    def luma(p):
        return p[0] + 2*p[1] + p[2]
    left, right, above, below = map(luma, neighbours)
    slope = min(abs(left-right), abs(above-below))
    w = max(0, min(1, slope*2-.5)) * .15625
    out = [display[i] + w * (sum(p[i] for p in neighbours)-4*scene[i]) for i in range(3)]
    return tuple(max(0, min(1, c)) for c in out) + (display[3],)


class PssrEdge(unittest.TestCase):
    def test_shader_matches_source(self):
        with tempfile.TemporaryDirectory() as d:
            obj, raw = Path(d)/'shader.o', Path(d)/'shader.bin'
            subprocess.run(['llvm-mc', '-triple=amdgcn', '-mcpu=gfx1013', '-mattr=+wavefrontsize64',
                            '-filetype=obj', SHADERS/'pssr_edge.s', '-o', obj], check=True)
            subprocess.run(['llvm-objcopy', '-O', 'binary', '--only-section=.text', obj, raw], check=True)
            body = (SHADERS/'upscalerShaders.h').read_text().split('k_upscaler_pssr_edge[] = {')[1].split('};')[0]
            self.assertEqual(raw.read_bytes(), b''.join(struct.pack('<I', int(s, 16))
                                                      for s in re.findall(r'0x[0-9a-f]+', body)))

    def test_axial_and_low_contrast(self):
        black, white = (0.,)*3, (1.,)*3
        pixel = black + (.5,)
        for neighbours in [[white]*4, [white, black, black, black],
                           [black, black, white, black], [black, (.06,)*3, white, black]]:
            self.assertEqual(filter_pixel(pixel, black, neighbours), pixel)

    def test_stair_preserves_alpha_and_dither(self):
        black, white = (0.,)*3, (1.,)*3
        neighbours = [white, black, white, black]
        dither = 1/512
        for base, sign in ((black, 1), (white, -1)):
            display = (base[0]+sign*dither,)*3 + (.25,)
            self.assertEqual(filter_pixel(display, base, neighbours),
                             (display[0]+sign*5/16,)*3 + (.25,))

    def test_isoluminant_chroma(self):
        r, g = (1., 0., 0.), (0., .5, 0.)
        display = r+(1.,)
        self.assertEqual(filter_pixel(display, r, [r, g, g, r]), display)


if __name__ == '__main__':
    unittest.main()
