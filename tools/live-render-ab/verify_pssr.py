#!/usr/bin/env python3
"""Join a selective mfsr2 run by source ID and gate ID, never by log proximity."""
import argparse
from collections import Counter, defaultdict
import csv
import json
from math import isclose, ceil
from pathlib import Path
import statistics


def summary(values):
    seq = sorted(values)
    if not seq:
        return None
    return dict(n=len(seq), median=round(statistics.median(seq), 5),
                p95=round(seq[ceil(.95 * len(seq)) - 1], 5), max=round(seq[-1], 5))


def close(a, b):
    return len(a) == len(b) and all(isclose(x, y, rel_tol=1e-5, abs_tol=6e-6) for x, y in zip(a, b))


def verify(root, save=None):
    records = defaultdict(dict)
    counts = Counter()
    helper_logs = set()

    def index(kind, key, event):
        if key in records[kind]:
            raise ValueError(f'duplicate {kind} {key}')
        records[kind][key] = event

    helper_info = dict(routes=[], queues=[], dlss_inits=[], dlss_creates=[], dlss_frames=0, dlss_errors=0)
    trainer_info = dict(install=None, bindings=None, actions=[])
    with (root / 'game.log').open(errors='replace') as f:
        for line in f:
            if line.startswith('{"event":"mfsr2_dispatch"'):
                src = json.loads(line)
                index('mfsr2_dispatch', src['source'], src)
            elif 'Kerosene probe: runtime identity checks ' in line:
                trainer_info['bindings'] = line.strip()
            elif 'Kerosene probe: install result ' in line:
                trainer_info['install'] = line.strip()
            elif 'Offline trainer action ' in line:
                trainer_info['actions'].append(line.strip())
    with (root / 'upscaler-events.jsonl').open() as f:
        for line in f:
            e = json.loads(line)
            kind = e['event']
            counts[kind] += 1
            if kind == 'hlx_spawn':
                # Live helpers append to the same PID log. Read each file once,
                # retaining the strict duplicate-ID check within and across files.
                path = root / 'data/upscalers/logs' / Path(e['log']).name
                if path in helper_logs:
                    continue
                helper_logs.add(path)
                with path.open(errors='replace') as log:
                    for s in log:
                        if s.startswith('HLX_FFX id='):
                            data = dict(x.split('=', 1) for x in s.split()[1:] if '=' in x)
                            index('api', int(data['id']), data)
                        elif s.startswith('HLX_SERVER DLSS E route:'):
                            helper_info['routes'].append(s.strip())
                        elif s.startswith('HLX_SERVER queue '):
                            helper_info['queues'].append(s.strip())
                        elif s.startswith(('HLX_DLSS init ', 'HLX_DLSS_VK init ')):
                            helper_info['dlss_inits'].append(s.strip())
                        elif s.startswith(('HLX_DLSS create ', 'HLX_DLSS_VK create ')):
                            helper_info['dlss_creates'].append(s.strip())
                        elif s.startswith('HLX_SERVER frame ') and 'backend=dlss_e_' in s:
                            data = dict(x.split('=', 1) for x in s.split()[2:] if '=' in x)
                            if data.get('status') == '0' and data.get('dispatch') == '0':
                                helper_info['dlss_frames'] += 1
                            else:
                                helper_info['dlss_errors'] += 1
            if kind == 'temporal_done' and e['route'] != 'pssr':
                raise ValueError('mixed temporal routes')
            if kind == 'pssr_packet':
                index(kind, e['dispatch'], e)
            elif kind in ('pssr_boundary', 'pssr_projection', 'pssr_views'):
                index(kind, e['source'], e)
            elif kind.startswith('pssr_') and 'id' in e or kind == 'temporal_done':
                index(kind, e['id'], e)
    if counts['taa_capture'] or counts['composite_route']:
        raise ValueError('TAA/composite during mfsr2')
    rows, completed, written, consumed, cameras = [], [], [], [], []
    ids = set()
    for src, h in sorted(records['mfsr2_dispatch'].items()):
        p = records['pssr_packet'].get(src)
        b = records['pssr_boundary'].get(src)
        if p:
            if not (p['version'] == 2 and p['source'] == 3 and p['ring'] == 'gfx'
                    and p['generation'] == h['generation'] and p['title_flags'] == h['flags']
                    and p['rect'] + p['render'] == h['rect'] and close(h['jitter'], p['jitter'])
                    and close(h['range'], p['depth_range']) and close(h['mv'], p['motion_scale'])
                    and h['offset'] == p['motion_offset'] and h['pre'] == p['pre_exposure']
                    and not p['issues'] and not p['previous_depth'] and not p['particle_mask']):
                raise ValueError(f'packet differs from title at {src}')
            for field in ('color', 'depth', 'motion', 'output', 'exposure'):
                t = p[field]
                shape = t['size'] + [t['fmt'], t['tile'], t['meta'], t['dst']]
                if shape != h['out' if field == 'output' else field]:
                    raise ValueError(f'{field} changed at {src}')
        row = dict(source=src, title=h, packet=p, boundary=b)
        rows.append(row)
        if not b:
            continue
        i = b['id']
        if i in ids or not p or bool(b['hlx']) != (p['action'] == 'hlx'):
            raise ValueError(f'bad boundary {i}')
        ids.add(i)
        for k in ('pssr_views', 'pssr_projection'):
            row[k] = records[k].get(src)
        for k in ('pssr_pack_eop', 'temporal_done', 'api', 'pssr_output_eop', 'pssr_samples', 'pssr_cost',
                  'pssr_consumer', 'pssr_consumer_eop'):
            row[k] = records[k].get(i)
        d, pack, api = row['temporal_done'], row['pssr_pack_eop'], row['api']
        if not d or not d['ok']:
            continue
        if not (pack and pack['source'] == d['source'] == src and pack['formats'] == [71, 22, 29]
                and d['render'] == p['render'] and d['output'] == p['context'] and close(d['jitter'], h['jitter'])
                and d['mv'] == h['mv'] and d['pre'] == h['pre'] and (not h['reset'] or d['reset'])
                and not (d['mask'] or d['early_release'] or d['predicted'] or d['reused'])):
            raise ValueError(f'bad helper association {i}')
        if pack['exposure_bound']:
            if not (api and api['status'] == '0' and api['reactive'] == '0'
                    and all(api[k] == '1' for k in ('color', 'depth', 'motion', 'exposure', 'output'))
                    and close([float(x) for x in api['jitter'].split(',')], h['jitter'])
                    and close([float(x) for x in api['mv'].split(',')], h['mv'])
                    and int(api['reset']) == d['reset'] and float(api['pre']) == h['pre']
                    and close([float(api[k]) for k in ('near', 'far', 'fov')], d['camera'])):
                raise ValueError(f'missing or mismatched FSR dispatch {i}')
        completed.append(row)
        if d['live_cam']:
            proj = row['pssr_projection']
            if not (proj and proj['matched'] and close(proj['jitter'], h['jitter'])
                    and close(d['camera'], [*reversed(h['range']), proj['fov']])):
                raise ValueError(f'camera mismatch {i}')
            cameras.append(row)
        o, x = row['pssr_output_eop'], row['pssr_samples']
        if not (o and o['reached'] and o['hlx'] and x and x['unpack'] and x['rgb_matches'] == 192 and x['nonzero']):
            continue
        written.append(row)
        c, end = row['pssr_consumer'], row['pssr_consumer_eop']
        if (c and end and end['reached'] and c['output'] == b['output'] and c['hash'] == '0xd4ef2e03d45f2260'
                and c['grid'] == [60, 34, 1] and c['ud'] == 2 and c['word'] == 8):
            consumed.append(row)
    if save:
        with save.open('w') as f:
            for row in rows:
                print(json.dumps(row, separators=(',', ':'), allow_nan=False), file=f)
    costs = list(records['pssr_cost'].values())
    with (root / 'watch.csv').open() as f:
        watch = list(csv.DictReader(f))
    out = dict(title=len(rows), packets=counts['pssr_packet'], success=len(completed), verified_rgb=len(written),
               camera=len(cameras), consumer_eop=len(consumed), api=len(records['api']),
               backends=Counter(row['temporal_done']['backend'] for row in completed),
               exposure_bound=sum(1 for row in completed if row['pssr_pack_eop']['exposure_bound']),
               exposure_unbound=sum(1 for row in completed if not row['pssr_pack_eop']['exposure_bound']),
               auto_exposure=sum(1 for row in completed if row['pssr_pack_eop'].get('auto_exposure')),
               helper=helper_info,
               trainer=trainer_info,
               first_last_use=[consumed[k]['source'] for k in (0, -1)] if consumed else [],
               actions=Counter(p['reason'] for p in records['pssr_packet'].values()),
               min_available=min(int(x['available_MiB']) for x in watch), max_gtt=max(int(x['gtt_MiB']) for x in watch),
               max_psi=max(float(x['psi_full']) for x in watch), timing={})
    for key in ('gpu_ms', 'rt_ms'):
        out['timing'][key] = summary(row['temporal_done'][key] for row in completed)
    for k in ('pack_ms', 'gate_ms', 'unpack_ms'):
        out['timing'][k] = summary(x[k] for x in costs)
    out['timing']['boundary_ms'] = summary(sum(x[k] for k in ('pack_ms', 'gate_ms', 'unpack_ms')) for x in costs)
    return out


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    parser.add_argument('--joined', type=Path)
    parser.add_argument('--require-use', action='store_true')
    parser.add_argument('--require-backend', choices=('fsr4', 'dlss'))
    args = parser.parse_args()
    report = verify(args.run, args.joined)
    print(json.dumps(report, indent=2))
    if args.require_use and not report['consumer_eop']:
        raise SystemExit('No matching GPU-completed title consumer')
    if args.require_backend == 'dlss':
        if not report['backends'].get(1) or report['backends'].get(0):
            raise SystemExit(f"Expected DLSS backend only, got {dict(report['backends'])}")
        if not report['helper']['dlss_creates'] or not report['helper']['dlss_frames'] or report['helper']['dlss_errors']:
            raise SystemExit(f"Missing or failed DLSS helper confirmation: {report['helper']}")
    elif args.require_backend == 'fsr4':
        if not report['backends'].get(0) or report['backends'].get(1):
            raise SystemExit(f"Expected FSR4 backend only, got {dict(report['backends'])}")
