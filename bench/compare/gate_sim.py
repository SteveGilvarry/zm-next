#!/usr/bin/env python3
"""gate_sim: replay decode_detect's gate decisions offline from a ZM_GATE_DUMP file.

A dump has one JSON line per frame: the gate's |luma diff| histogram and every
detection of a full-frame inference. From that, any threshold / min-cells
setting, fixed or adaptive, can be scored in seconds instead of re-running
the clip.

Two references, both per second of clip time:
  zmc     seconds zmc had an alarm frame (run_motion_agreement.sh output)
  moving  seconds the detector saw an object that was not in the same place a
          second earlier (parked cars and other fixtures do not count)

  bench/compare/gate_sim.py --run ~/bench-agree/full1 --dump ~/bench-agree/dump
"""

import argparse
import json
import os

FPS_GUESS = 25


def load_dump(path):
    frames = []
    for line in open(path):
        try:
            frames.append(json.loads(line))
        except ValueError:
            pass  # a line cut short when the worker was stopped
    return frames


def iou(a, b):
    ax, ay, aw, ah = a
    bx, by, bw, bh = b
    ix = max(0, min(ax + aw, bx + bw) - max(ax, bx))
    iy = max(0, min(ay + ah, by + bh) - max(ay, by))
    inter = ix * iy
    union = aw * ah + bw * bh - inter
    return inter / union if union > 0 else 0.0


def moving_flags(frames, lag=FPS_GUESS, still_iou=0.8, min_conf=50):
    """Per frame: does it hold a detection with no same-class twin `lag` frames earlier?"""
    out = []
    for i, f in enumerate(frames):
        if i < lag:
            out.append(False)
            continue
        old = frames[i - lag]["dets"]
        moved = False
        for d in f["dets"]:
            if d[1] < min_conf:
                continue
            if not any(o[0] == d[0] and iou(o[2:], d[2:]) >= still_iou for o in old):
                moved = True
                break
        out.append(moved)
    return out


def count_over(hist, thr):
    """Cells whose |diff| is over thr (the kernel's test is d > thr)."""
    return sum(hist[thr + 1:])


def percentile(hist, q):
    total = sum(hist)
    if not total:
        return 0.0
    want, run = q * total, 0
    for d, n in enumerate(hist):
        if run + n >= want:
            return d + (want - run) / n if n else float(d)
        run += n
    return float(len(hist) - 1)


class Fixed:
    def __init__(self, thr, cells):
        self.thr, self.cells = thr, cells
        self.name = f"fixed thr={thr} cells={cells}"

    def fire(self, f, moving):
        return count_over(f["hist"], self.thr) >= self.cells


class NoiseRelative:
    """Option 1: threshold = k x a running noise estimate, clamped."""

    def __init__(self, k, cells, q=0.5, lo=6, hi=60, alpha=0.02):
        self.k, self.cells, self.q, self.lo, self.hi, self.alpha = k, cells, q, lo, hi, alpha
        self.noise = None
        self.name = f"noise k={k} cells={cells} q={q}"
        self.thr_log = []

    def thr(self):
        if self.noise is None:
            return 25
        return int(min(self.hi, max(self.lo, round(self.k * self.noise))))

    def fire(self, f, moving):
        thr = self.thr()
        fired = count_over(f["hist"], thr) >= self.cells
        n = percentile(f["hist"], self.q)
        self.noise = n if self.noise is None else self.noise + self.alpha * (n - self.noise)
        self.thr_log.append(thr)
        return fired


def seconds(frames, flags):
    return {int(f["pts"] // 1_000_000) for f, on in zip(frames, flags) if on}


def score(got, ref, span, slack=1):
    near = lambda s, other: any(s + d in other for d in range(-slack, slack + 1))
    return {
        "s": len(got),
        "recall": sum(near(s, got) for s in ref) / len(ref) if ref else None,
        "precision": sum(near(s, ref) for s in got) / len(got) if got else None,
        "same": sum((s in got) == (s in ref) for s in span) / len(span),
    }


def zmc_seconds(run):
    """zmc alarm seconds per clip, in clip time."""
    t0 = float(open(os.path.join(run, "t0")).read())
    alarms = {int(float(l.split("\t")[0])) for l in open(os.path.join(run, "zmc_alarm.tsv")) if l.strip()}
    out = {}
    for line in open(os.path.join(run, "clips.tsv")):
        name, off, dur = line.rstrip("\n").split("\t")
        start = t0 + float(off)
        out[name] = (start, float(dur), alarms)
    return out


def live_seconds(run, variant, start, dur):
    out = set()
    for line in open(os.path.join(run, "ev", variant + ".jsonl")):
        if '"motion"' not in line:
            continue
        t = json.loads(line)["t"] - start
        if 0 <= t < dur:
            out.add(int(t))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", required=True, help="run_motion_agreement.sh output directory")
    ap.add_argument("--dump", required=True, help="directory of <clip>.gate.jsonl files")
    ap.add_argument("--explore", action="store_true", help="print noise statistics per clip")
    a = ap.parse_args()

    ref = zmc_seconds(a.run)
    pct = lambda v: "  -" if v is None else f"{100 * v:3.0f}"
    for clip, (start, dur, alarms) in ref.items():
        path = os.path.join(a.dump, clip + ".gate.jsonl")
        if not os.path.exists(path):
            continue
        frames = load_dump(path)
        span = range(1, int(dur) - 1)
        moving = moving_flags(frames)
        mov_s = seconds(frames, moving) & set(span)

        # Line the dump up with the live run: the default gate fired in both.
        base = seconds(frames, [count_over(f["hist"], 25) >= 324 for f in frames])
        live = live_seconds(a.run, "default", start, dur)
        shift = max(range(-4, 5), key=lambda k: sum(((s + k) in live) == (s in base) for s in span))
        zmc = {int(t - start) - shift for t in alarms if 0 <= t - start < dur} & set(span)

        print(f"\n{clip}: {len(frames)} frames, shift {shift:+d}s, zmc {len(zmc)}s, moving objects {len(mov_s)}s, "
              f"zmc vs moving: recall {pct(score(zmc, mov_s, span)['recall'])} precision {pct(score(zmc, mov_s, span)['precision'])}")
        if a.explore:
            for q in (0.5, 0.75, 0.9, 0.99):
                v = sorted(percentile(f["hist"], q) for f in frames)
                print(f"  |diff| p{int(q * 100)} per frame: median {v[len(v) // 2]:.2f}  p10 {v[len(v) // 10]:.2f}  p90 {v[len(v) * 9 // 10]:.2f}")
        tuners = [Fixed(25, 324), Fixed(25, 65), Fixed(40, 650)]
        for k in (3, 4, 6, 8):
            for cells in (65, 324, 650):
                tuners.append(NoiseRelative(k, cells, q=0.9))
        print(f"  {'gate':30} {'s':>4} | zmc rec prec same | moving rec prec same | thr")
        for t in tuners:
            flags = [t.fire(f, m) for f, m in zip(frames, moving)]
            got = seconds(frames, flags) & set(span)
            z, m = score(got, zmc, span), score(got, mov_s, span)
            thr = ""
            if getattr(t, "thr_log", None):
                v = sorted(t.thr_log)
                thr = f"{v[len(v) // 10]}-{v[len(v) // 2]}-{v[len(v) * 9 // 10]}"
            print(f"  {t.name:30} {len(got):4} | {pct(z['recall']):>7} {pct(z['precision']):>4} {pct(z['same']):>4} "
                  f"| {pct(m['recall']):>10} {pct(m['precision']):>4} {pct(m['same']):>4} | {thr}")


if __name__ == "__main__":
    main()
