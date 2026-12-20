#!/usr/bin/env python3
"""GTA VI startup render-preset patch generator scaled to chosen output resolution.

usage: gta-render-preset.py PRESET OUTPUT_H OUT_FILE [--jitter32] [--build TITLE-VERSION]
       --build: PPSA38500-01.002.001 (default) or PPSA01547-01.003.001 (the EU 1.03 executable: the same setter at
       0x61f98e0, always the immediate store; the same 32-phase jitter mod at 0x61f6bbf/0x61f9785, its own original
       bytes: only the two rip constants the mod overwrites differ)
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


# PPSA38500 allocates a fixed render-target pool at boot (0x3e0fb40: 728 MiB on base PS5, 852 MiB on PS5 Pro) and stops
# (int 0x41 at 0x8530da7) when its render graph needs more. Its own base PS5 size, 2560x1440, fits; 2944x1656 needed
# ~864 MiB on 2026-12-10. Larger plans are refused here; the launcher falls back to Quality.
MAX_RENDER_H = 1440


# Per executable: the setter's address and its exact original 18 bytes (vbroadcastss xmm0,[rip+scale];
# vmovlps [rdi+0x90],xmm0; ret). Only the original build has the verified classic rodata constants and the jitter mod.
JITTER32_MOD_01547 = {
    'name': JITTER32_MOD['name'],
    'enabled': True,
    'memory': [
        {'offset': '61f6bbf', 'off': JITTER32_MOD['memory'][0]['off'], 'on': JITTER32_MOD['memory'][0]['on']},
        {
            'offset': '61f9785',
            'off': 'eb3c89c9c4e279180d860c9e03c4e1fa2ac1c4e27918c0c4e2719a050b6c8203c4e3790ad00bc5fa5cd2c5fa16c0c4e3790ad80bc5fa5cc3c4e36921c010',
            'on': JITTER32_MOD['memory'][1]['on'],
        },
    ],
}
BUILDS = {
    'PPSA38500-01.002.001': {'offset': '62eadc0', 'orig': ORIG_18, 'rodata': True, 'jitter32': JITTER32_MOD},
    'PPSA01547-01.003.001': {'offset': '61f98e0', 'orig': 'c4e27918051b099e03c5f8138790000000c3', 'rodata': False,
                             'jitter32': JITTER32_MOD_01547},
}


def build_plan(preset: str, output_h: int, jitter32: bool, build: str = 'PPSA38500-01.002.001'):
    if build not in BUILDS:
        raise ValueError(f'unknown build {build}')
    target = BUILDS[build]
    if jitter32 and not target['jitter32']:
        raise ValueError(f'no 32-phase jitter mod for {build}')
    out_h = output_h if output_h in (1080, 1440, 1800, 2160) else 2160
    out_w = out_h * 16 // 9
    level, w, h = grid_level_for(preset, out_h)
    if h > MAX_RENDER_H:
        raise ValueError(f'{preset} at {out_h}p renders {w}x{h}, above the {MAX_RENDER_H}p PPSA38500 render-target pool limit')
    if target['rodata'] and (w, h) in STATIC_RODATA:
        on_hex = STATIC_RODATA[(w, h)]
    else:
        scale = exact_f32_scale(w, h)
        f32_hex = struct.pack('<f', scale).hex()
        # mov eax, imm32; mov [rdi+0x90], eax; mov [rdi+0x94], eax; ret (18 bytes exact)
        on_hex = 'b8' + f32_hex + '898790000000' + '898794000000' + 'c3'
    assert len(on_hex) == len(target['orig']) == len(ORIG_18)
    mods = [{
        'name': f'{preset}: render {w}x{h} (level {level}) -> HLX {out_w}x{out_h}',
        'enabled': True,
        'memory': [{
            'offset': target['offset'],
            'off': target['orig'],
            'on': on_hex,
        }],
    }]
    if jitter32:
        mods.append(target['jitter32'])
    plan = {
        'id': build.split('-')[0],
        'version': build.split('-')[1],
        'process': 'eboot.bin',
        'mods': mods,
        'source_base': '0',
        'restart_only': True,
        'render_preset_reference_height': out_h,
        'relocate_console_immediates': False,
    }
    return plan, w, h, out_w, out_h


def main():
    args = sys.argv[1:]
    build = 'PPSA38500-01.002.001'
    if '--build' in args:
        at = args.index('--build')
        if at + 1 >= len(args):
            raise SystemExit(__doc__)
        build = args[at + 1]
        del args[at:at + 2]
    jitter32 = '--jitter32' in args
    pos = [a for a in args if a != '--jitter32']
    if len(pos) != 3 or pos[0] not in RATIOS:
        raise SystemExit(__doc__)
    preset, output_h, out_file = pos[0], int(pos[1]), pos[2]
    try:
        plan, w, h, out_w, out_h = build_plan(preset, output_h, jitter32, build)
    except ValueError as error:
        print(f'gta-render-preset: {error}', file=sys.stderr)
        raise SystemExit(2)
    with open(out_file, 'w', encoding='utf-8') as f:
        json.dump(plan, f, indent=2)
    print(f'{w}x{h} {out_w}x{out_h}')


if __name__ == '__main__':
    main()
