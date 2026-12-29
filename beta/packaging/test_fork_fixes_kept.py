#!/usr/bin/env python3
"""Fixes of this fork in files that upstream merges replace: a merge that takes the other side whole must not drop them.
(2026-12-19: the TSC lock went that way, and Marvel's Wolverine lost its frame pacing until 12-22.)"""
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KEPT = {
    'A compute queue\'s wait and semaphore markers are recognised (header bit 2 clear)': ('src/libs/agc.cpp', 'header bit 2 set (a DCB\'s waits) or clear (an ACB\'s)'),
    'Ghost of Yotei and Wolverine on PSSR in the main core': ('src/loader/pssrUnlock.h', 'AutoExposure()'),
    'Native-motion frame generation': ('src/graphics/picture/framegen/generators.h', 'NativeMotion'),
    'TSC rate locked to the GPU clock (Wolverine, GPU deadlines)': ('src/kernel/pthread.cpp', 'TscFrequencyFromGpuClock(wall)'),
    'Automatic memory reclaim by view count (Wolverine stutters)': ('src/kernel/memory.cpp', 'm_mapped_refs.upper_bound(start)'),
    'GPU spin pacer left out (Wolverine)': ('src/graphics/native_gpu/nativePm4.cpp', 'KYTY_NATIVE_GPU_SPIN_PACER'),
    'Swappc to null is a jump (Wolverine crash)': ('tests/NativeGpuShaderScanTests.cpp', 'TestSwappcToNull'),
    'The TAA core has its own profiles (ASTRO BOT, Demon\'s Souls)': ('beta/packaging/taa-core/title-profiles/PPSA21567-01.018.000-3f6873c9aa02.json', '"framegen_cadence"'),
    'The main core gets the launcher\'s settings in its own names': ('beta/packaging/selector-relocated.sh', 'main-core-env.py" --title'),
    'Stream: 61 empty closes in a row must not lock the gfx ring': ('src/graphics/native_gpu/nativeShadow.cpp', 'AppendStreamHeadProgress(batch,'),
    'PRT net on kernels without explicit sync (PR 20, stock Bazzite)': ('src/graphics/native_gpu/gemBacking.h', 'KYTY_NATIVE_GPU_PRT_NET_UNSYNC'),
    'Kept part of a cut 2 MiB window left to a kernel that writes it (GPU page fault, GTA VI)': ('src/graphics/native_gpu/gemBacking.h', 'KernelKeepsHugeRemainder()'),
    'Selector passes the PRT net setting on': ('beta/packaging/selector-relocated.sh', 'KYTY_NATIVE_GPU_PRT_NET_UNSYNC|KYTY_PSSR_TRACKER_GO'),
    'HelixSR and FG without PSSR start on the core that has their hooks': ('beta/packaging/selector-relocated.sh', 'selected="$bundle_root/emulator/kyty_emulator_taa"'),
    'AMM remap into PRT (nmzik, from MastaG)': ('src/libs/libAmpr.cpp', 'LIB_FUNC("0Xo9g4goDXU", Ampr::AmmCommandBufferRemapIntoPrt)'),
    'Second wait-on-address measure export (nmzik, from MastaG)': ('src/libs/libAmpr.cpp', 'LIB_FUNC("jIlc4p5dSD0"'),
    'Selector turns the pacer skip on': ('beta/packaging/selector-relocated.sh', 'KYTY_NATIVE_GPU_SPIN_PACER="${user_spin_pacer:-skip}"'),
}


class ForkFixesKept(unittest.TestCase):
    def test_kept(self):
        for what, (path, text) in KEPT.items():
            with self.subTest(what):
                self.assertIn(text, (ROOT / path).read_text(encoding='utf-8'))


if __name__ == '__main__':
    unittest.main()
