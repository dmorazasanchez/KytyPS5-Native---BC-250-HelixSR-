#!/usr/bin/env python3
"""PPSA38500 (01.002.001, 01.003.001): startup render-preset patch generator scaled to chosen output resolution.

usage: ppsa38500-render-preset.py PRESET OUTPUT_H OUT_FILE [--jitter32] [--version=01.003.001]
       --version: the executable version the plan is for (default 01.002.001). The addresses in this text are
       01.002.001's; 01.003.001 has the same code elsewhere (VERSIONS below).
       PRESET: dlaa | ultra_quality | quality | balanced | performance | ultra_performance
       OUTPUT_H: 2160 | 1800 | 1440 | 1080

Uses the exact same 128x72 log-scale grid as nativeUpscaler.cpp PresetLevelFor(preset, output_h).
At 0x62eadc0 (18 bytes), base PS5 stores its render scale pair [rdi+0x90]/[rdi+0x94], which
0x62eade0 clamps to [0.2, 1.0] and truncates via vcvttss2si against 3840x2160.
- For the 3 classic 4K presets (quality 2560x1440, balanced 2304x1296, performance 1920x1080),
  emits the original verified rodata vbroadcastss displacement bytes verbatim.
- For all other (preset, output_h) combinations (ultra_quality, ultra_performance, dlaa, and
  1800p / 1440p / 1080p outputs), emits the exact 18-byte immediate store:
    mov eax, <ieee754_f32>      ; b8 <4B>
    mov [rdi+0x90], eax         ; 89 87 90 00 00 00
    mov [rdi+0x94], eax         ; 89 87 94 00 00 00
    ret                         ; c3
  picking the exact IEEE-754 float32 whose truncated products equal (render_w, render_h).
"""
import json
import math
import struct
import sys

RATIOS = {
    'dlaa': 1.0,
    'ultra_quality': 1.3,
    'quality': 1.5,
    'balanced': 1.7,
    'performance': 2.0,
    'ultra_performance': 3.0,
}

# Exact original 18 bytes at 0x62eadc0..0x62eadd1
ORIG_18 = 'c4e2791805230c9903c5f8138790000000c3'

# Verified rodata vbroadcastss bytes for classic 4K presets
STATIC_RODATA = {
    (2560, 1440): 'c4e2791805230c9903c5f8138790000000c3',
    (2304, 1296): 'c4e27918054bf47b03c5f8138790000000c3',
    (1920, 1080): 'c4e279180563de7c03c5f8138790000000c3',
}

JITTER32_MOD = {
    'name': 'Base renderer mode 3 - 32-phase PS5 Pro camera jitter',
    'enabled': True,
    'memory': [
        {
            'offset': '62e809f',
            'off': 'c4e1fa2cc0',
            'on': 'e9e52b0000',
        },
        {
            'offset': '62eac65',
            'off': 'eb3c89c9c4e279180d920f9903c4e1fa2ac1c4e27918c0c4e2719a059b6f7d03c4e3790ad00bc5fa5cd2c5fa16c0c4e3790ad80bc5fa5cc3c4e36921c010',
            'on': 'eb07ffc1e976ffffff83bfb001000003752cc5f858c9c5e857d2c5ea5cd1c5f210caeb4bc4e1fa2cc04183beb0010000037505b820000000e902d4ffff90',
        },
    ],
}


# Per executable version: the setter's address and bytes, the three presets that point its load at one of the game's
# own floats, and the jitter mod. 01.003.001 (2026-12-22): the same instructions, found by the code around them; the
# floats 0.6667, 0.6 and 0.5 are at 0x9bda204, 0x9a088c4 and 0x9a1735c there.
VERSIONS = {
    '01.002.001': {'offset': '62eadc0', 'orig': ORIG_18, 'rodata': STATIC_RODATA, 'jitter32': JITTER32_MOD},
    '01.003.001': {
        'offset': '61f98e0',
        'orig': 'c4e27918051b099e03c5f8138790000000c3',
        'rodata': {
            (2560, 1440): 'c4e27918051b099e03c5f8138790000000c3',
            (2304, 1296): 'c4e2791805dbef8003c5f8138790000000c3',
            (1920, 1080): 'c4e279180573da8103c5f8138790000000c3',
        },
        'jitter32': {
            'name': JITTER32_MOD['name'],
            'enabled': True,
            'memory': [
                {'offset': '61f6bbf', 'off': 'c4e1fa2cc0', 'on': JITTER32_MOD['memory'][0]['on']},
                {'offset': '61f9785',
                 'off': 'eb3c89c9c4e279180d860c9e03c4e1fa2ac1c4e27918c0c4e2719a050b6c8203c4e3790ad00bc5fa5cd2c5fa16c0c4e3790ad80bc5fa5cc3c4e36921c010',
                 'on': JITTER32_MOD['memory'][1]['on']},
            ],
        },
    },
}


def grid_level_for(preset: str, output_h: int) -> tuple[int, int, int]:
    ratio = RATIOS[preset]
    target_h = output_h if output_h in (1080, 1440, 1800, 2160) else 2160
    top = (2160 - target_h) // 72
    best = top
    err = 1e9
    # 0x62eade0 clamps scale >= 0.2f -> minimum 768x432 (level 24)
    for level in range(top, 25):
        h = 2160 - 72 * level
        e = abs(math.log((target_h / h) / ratio))
        if e < err - 1e-9:
            err = e
            best = level
    return best, 3840 - 128 * best, 2160 - 72 * best


def exact_f32_scale(target_w: int, target_h: int) -> float:
    f = struct.unpack('<f', struct.pack('<f', target_h / 2160.0))[0]
    for _ in range(8):
        w = int(struct.unpack('<f', struct.pack('<f', f * 3840.0))[0])
        h = int(struct.unpack('<f', struct.pack('<f', f * 2160.0))[0])
        if w == target_w and h == target_h:
            return f
        if w < target_w or h < target_h:
            f = struct.unpack('<f', struct.pack('<f', math.nextafter(f, 2.0)))[0]
        else:
            f = struct.unpack('<f', struct.pack('<f', math.nextafter(f, 0.0)))[0]
    raise ValueError(f'No exact float32 scale for {target_w}x{target_h}')


def build_plan(preset: str, output_h: int, jitter32: bool, version: str = '01.002.001'):
    v = VERSIONS[version]
    out_h = output_h if output_h in (1080, 1440, 1800, 2160) else 2160
    out_w = out_h * 16 // 9
    level, w, h = grid_level_for(preset, out_h)
    if (w, h) in v['rodata']:
        on_hex = v['rodata'][(w, h)]
    else:
        scale = exact_f32_scale(w, h)
        f32_hex = struct.pack('<f', scale).hex()
        # mov eax, imm32; mov [rdi+0x90], eax; mov [rdi+0x94], eax; ret (18 bytes exact)
        on_hex = 'b8' + f32_hex + '898790000000' + '898794000000' + 'c3'
    assert len(on_hex) == len(v['orig'])
    mods = [{
        'name': f'{preset}: render {w}x{h} (level {level}) -> HLX {out_w}x{out_h}',
        'enabled': True,
        'memory': [{
            'offset': v['offset'],
            'off': v['orig'],
            'on': on_hex,
        }],
    }]
    if jitter32:
        mods.append(v['jitter32'])
    plan = {
        'id': 'PPSA38500',
        'version': version,
        'process': 'eboot.bin',
        'mods': mods,
        'source_base': '0',
        'restart_only': True,
        'render_preset_reference_height': out_h,
        'relocate_console_immediates': False,
    }
    return plan, w, h, out_w, out_h


def main():
    jitter32 = '--jitter32' in sys.argv[1:]
    version = next((a.split('=', 1)[1] for a in sys.argv[1:] if a.startswith('--version=')), '01.002.001')
    pos = [a for a in sys.argv[1:] if a != '--jitter32' and not a.startswith('--version=')]
    if len(pos) != 3 or pos[0] not in RATIOS or version not in VERSIONS:
        raise SystemExit(__doc__)
    preset, output_h, out_file = pos[0], int(pos[1]), pos[2]
    plan, w, h, out_w, out_h = build_plan(preset, output_h, jitter32, version)
    with open(out_file, 'w', encoding='utf-8') as f:
        json.dump(plan, f, indent=2)
    print(f'{w}x{h} {out_w}x{out_h}')


if __name__ == '__main__':
    main()
