"""Summarises a Free-mode pacing log (ST_PACE_TRACE, frontend/src/main.cpp).

    python tools/pace_report.py pace.txt

Each line: emulated frame, when the frame's work began and when its swap returned, its planned moment, the emulated
frame's moment (ms), x, blended (1/0), swap-paced (1/0). Even motion needs the moments shown (frame + x, in emulated
frames) to advance by the same step as the real time between the screen refreshes: this prints both, and how far
apart they drift.
"""
import statistics
import sys


def stats(name, v):
    v = sorted(v)
    if not v:
        return
    pct = lambda q: v[min(len(v) - 1, int(len(v) * q))]
    print(f'  {name}: median {statistics.median(v):.3f}, p5 {pct(0.05):.3f}, p95 {pct(0.95):.3f}, '
          f'min {v[0]:.3f}, max {v[-1]:.3f}, stdev {statistics.pstdev(v):.3f}')


def main(path):
    rows = []
    work = []
    for line in open(path):
        p = line.split()
        if p and p[0] == 'E':
            work.append(float(p[2]))
            continue
        if len(p) >= 8:
            rows.append((int(p[0]), float(p[1]), float(p[2]), float(p[3]), float(p[4]), float(p[5]), int(p[6]), int(p[7])))
    rows = rows[60:]  # (settling)
    frame_ms = 1000 / 59.8261
    print(f'{len(rows)} frames shown; swap-paced: {sum(r[7] for r in rows)}, blended: {sum(r[6] for r in rows)}')
    swap = [b[2] - a[2] for a, b in zip(rows, rows[1:])]
    draw_ms = [r[2] - r[1] for r in rows]
    # The moment shown, in emulated frames: (shown + x * frame) in ms, and its step per frame shown.
    moment = [(r[4] + min(max(r[5], 0), 0.999) * frame_ms) for r in rows]
    step = [b - a for a, b in zip(moment, moment[1:])]
    print('real time between swaps returning (ms):')
    stats('interval', swap)
    print('time from the start of a frame to its swap returning (ms):')
    stats('render + swap', draw_ms)
    print('moment shown, step per frame shown (ms of game time; even motion: the same as the swaps, ~16.7):')
    stats('step', step)
    err = [s - w for s, w in zip(step, swap)]
    print('step of the moment shown minus real time between swaps (ms: 0 is perfect):')
    stats('mismatch', err)
    if work:
        print('emulating one frame (ms; the DS frame is 16.7):')
        stats('work', work[60:])
    print('x per frame shown:')
    stats('x', [r[5] for r in rows])


if __name__ == '__main__':
    main(sys.argv[1])
