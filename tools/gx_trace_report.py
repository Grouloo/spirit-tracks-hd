"""Summarises a gx_trace.txt written with ST_GX_TRACE (runtime/src/gx_stream.cpp, ST-PORT.md).

    python tools/gx_trace_report.py gx_trace.txt

Prints: how many scenes were blended and how many shown as they are (and why); the smoothness of the 60 fps motion
(the change in step between frames of every draw on screen, in pixels: 0 is perfectly even); and the draws that were
off the straight line between two scenes while on screen, by how their matrices were blended.
"""
import collections
import re
import sys

smooth = re.compile(r'smooth (\w+): (\d+) draws, change in step median ([\d.]+) px, p90 ([\d.]+), p99 ([\d.]+), max ([\d.]+); '
                    r'over 0.1 px (\d+), 0.5 px (\d+), 1 px (\d+), 2 px (\d+)')
shown = re.compile(r'vb (\d+): shown as it is: (.*?)( \(gap \d+\))?$')
blend = re.compile(r'vb (\d+)(?: x [\d.]+)?: (blend|between)')
draw = re.compile(r'draw @\d+ tex (\w+) attr \w+: a \(([-\d.]+),([-\d.]+)\) b \(([-\d.]+),([-\d.]+)\) .*? err ([\d.]+) '
                  r'moved ([\d.]+) .*\| chain(.*)')
jerky = re.compile(r'jerky @\d+ tex (\w+) .*?change ([\d.]+) step ([\d.]+).*\| chain(.*)')


def on_screen(x, y):
    return -60 <= x <= 316 and -20 <= y <= 212


def main(path):
    blends = 0
    reasons = collections.Counter()
    draws = collections.Counter()
    over = collections.defaultdict(lambda: [0, 0, 0, 0])
    scene_max = collections.defaultdict(list)
    off = collections.Counter()
    jerks = collections.Counter()
    vb = 0
    for line in open(path, encoding='utf-8', errors='replace'):
        m = blend.match(line)
        if m:
            blends += 1
            vb = int(m.group(1))
            continue
        m = shown.match(line.rstrip())
        if m:
            reasons[m.group(2)] += 1
            continue
        m = smooth.search(line)
        if m:
            kind = m.group(1)
            draws[kind] += int(m.group(2))
            for k in range(4):
                over[kind][k] += int(m.group(7 + k))
            scene_max[kind].append((float(m.group(6)), vb))
            continue
        m = jerky.search(line)
        if m:
            jerks[re.sub(r'@\d+', '', m.group(4)).strip()] += 1
            continue
        m = draw.search(line)
        if m:
            ax, ay, bx, by = map(float, m.group(2, 3, 4, 5))
            chain = m.group(8)
            if on_screen(ax, ay) and on_screen(bx, by) and '[S]' not in chain and '[w]' not in chain:
                off[re.sub(r'@\d+', '', chain).strip()] += 1
    print(f'scenes blended: {blends}')
    for r, n in reasons.most_common():
        print(f'  shown as they are: {n:5d}  {r}')
    for kind in ('world', 'animated'):
        if not draws[kind]:
            continue
        n = draws[kind]
        print(f'\nsmoothness, {kind}: {n} draw-frames measured (on screen, four even frames in a row)')
        for k, lim in enumerate(('0.1', '0.5', '1', '2')):
            print(f'  step changed by more than {lim:>3} px: {over[kind][k]:7d}  ({100.0 * over[kind][k] / n:.3f}%)')
        worst = sorted(scene_max[kind], reverse=True)
        print('  roughest scenes (largest change @ VBlank):', ', '.join(f'{v:.1f} @{b}' for v, b in worst[:10]))
    if jerks:
        print('\ndraws with a change over 1 px, by how they were blended (most common):')
        for c, n in jerks.most_common(10):
            print(f'  {n:5d}  {c}')
    if off:
        print('\non screen and off the straight line by more than 2 px (not snapped), by how they were blended:')
        for c, n in off.most_common(10):
            print(f'  {n:5d}  {c}')


if __name__ == '__main__':
    main(sys.argv[1])
