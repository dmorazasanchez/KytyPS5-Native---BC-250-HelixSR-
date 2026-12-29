#!/usr/bin/env python3
"""Check real, generated and committed mode-5 frames in a traced run."""
import argparse
from collections import Counter
import csv
import json
from math import ceil
from pathlib import Path
import re
from verify_pssr import verify


def timing(sequence):
    a = sorted(sequence)
    if not a:
        return None
    return dict(n=len(a), **{f'p{q}': round(a[ceil(len(a)*q/100)-1], 3) for q in (50, 95, 99, 100)})


def report(root):
    check = verify(root)
    presents, done, hud, consumer, rgb, output, delays = [], {}, set(), set(), set(), set(), []
    with (root/'upscaler-events.jsonl').open() as f:
        for line in f:
            e = json.loads(line)
            event = e['event']
            if event == 'pssr_present':
                presents.append((e['parent'], e['gen'], e['time_ms']))
            elif event == 'temporal_done' and e['route'] == 'pssr':
                done[e['id']] = e
            elif event == 'pssr_hud_eop' and e['reached']:
                hud.add(e['id'])
            elif event == 'pssr_consumer_eop' and e['reached']:
                consumer.add(e['id'])
            elif event == 'pssr_output_eop' and e['reached'] and e['hlx']:
                output.add(e['id'])
            elif event == 'pssr_samples' and e['unpack'] and e['rgb_matches'] == 192 and e['nonzero']:
                rgb.add(e['id'])
            elif event == 'hlx_stopped':
                delays.append(e['ms'])
    phases, pauses = [], []
    with (root/'game.log').open(errors='replace') as f:
        for line in f:
            match = re.search(r'\[pssr-live\] id=(\d+) action=(\w+) target=(\S+).*rollback=(\d+)', line)
            if match:
                start, action, target, rollback = match.groups()
                phases.append((int(start), action, target, int(rollback)))
            if 'processed request=' in line:
                pauses.append(float(re.search(r'after_ms=([\d.]+)', line)[1]))
    with (root/'frames.csv').open() as f:
        flips = [float(x['interval_ms']) for x in csv.DictReader(f) if float(x['flip_t_s']) >= 50]
    generated = [(i, k) for i, (k, gen, _) in enumerate(presents) if gen]
    unpaired = [k for i, k in generated if not k or i+1 == len(presents) or presents[i+1][:2] != (k, 0)]
    proved = hud & consumer & output & rgb
    invalid = [k for _, k in generated if k not in proved or not done.get(k, {}).get('ok')
               or not done[k]['live_cam'] or done[k]['predicted'] or done[k]['reused']]
    # The PS menu redraws the last real image between game flips, even
    # throughout a renderer reset. Only count a real parent once.
    seen = set()
    unique = []
    for k, gen, t in presents:
        if not k or (not gen and k in seen):
            continue
        if not gen:
            seen.add(k)
        unique.append((k, gen, t))

    def intervals(records):
        return timing(b[2]-a[2] for a, b in zip(records, records[1:]))
    windows = []
    for n, (start, action, target, rollback) in enumerate(phases):
        if action != 'commit':
            continue
        end = phases[n+1][0] if n+1 < len(phases) else max(done)+1
        segment = [(k, gen, t) for k, gen, t in unique if start <= k < end]
        real = [p for p in segment if not p[1]]
        network, h, fg = target.split('/')
        valid = {k for k, e in done.items() if start <= k < end and e['ok'] and e['live_cam']
                 and e['render'] == [int(h)*16//9, int(h)] and e['output'] == [3840, 2160]
                 and e['backend'] == int(network == 'dlss')}
        windows.append(dict(commit=start, end=end, target=target, rollback=rollback,
                            confirmed=len(valid & consumer & output & rgb), real=len(real), gen=len(segment)-len(real),
                            present_ms=intervals(segment), real_ms=intervals(real)))
    return dict(use={key: check[key] for key in ('success', 'verified_rgb', 'consumer_eop', 'camera', 'backends',
                'exposure_bound', 'actions', 'min_available', 'max_gtt', 'max_psi')},
                failed=sum(not e['ok'] for e in done.values()), reset=sum(e['reset'] for e in done.values()),
                command_counts=Counter(x[1] for x in phases), helper_stop_ms=delays, title_reset_ms=pauses,
                real_flip_ms_from_50s=timing(flips), presented_real=len(seen), real_with_temporal=sum(k in done and done[k]['ok'] for k in seen),
                menu_repeats=sum(not p[1] for p in presents if p[0])-len(seen),
                generated=len(generated), unpaired=unpaired, no_proof=invalid, hud_eop=len(hud), windows=windows,
                duplicate_gen=len(generated)-len({k for _, k in generated}))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    result = report(parser.parse_args().run)
    print(json.dumps(result, indent=2))
    if result['unpaired'] or result['no_proof'] or result['duplicate_gen']:
        raise SystemExit('unmatched generated frames, see report')
