#!/usr/bin/env python3
"""gate_sim: replay decode_detect's gate decisions offline from a ZM_GATE_DUMP file.

A dump has one JSON line per frame: the gate's |luma diff| histogram and every
detection of a full-frame inference. From that, any threshold / min-cells
setting, fixed or self-tuning, can be scored in seconds instead of re-running
the clip. With --events it scores what real workers published instead.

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


class Tuned:
    """What decode_detect does (plugins/decode_detect/gate_tuner.hpp): the gate
    must fire on `persist` frames in a row, and with teach=True the detector
    scales min_cells up when firing frames hold nothing that moved and down
    when a probe of a quiet frame finds something."""

    def __init__(self, thr=25, cells=324, persist=1, teach=False, probe_s=5.0,
                 lo=0.2, hi=8.0, window=50, floor=0.3, still=0.8, min_conf=50):
        self.thr, self.cells, self.persist, self.teach, self.probe_s = thr, cells, persist, teach, probe_s
        self.lo, self.hi, self.window, self.floor, self.still, self.min_conf = lo, hi, window, floor, still, min_conf
        self.ref_max = max(5.0, 2 * probe_s + 1)
        self.run, self.scale, self.seen = 0, 1.0, []
        self.last_inf, self.gap = -1e18, probe_s
        self.useful = self.useless = self.probes = self.infers = 0
        self.scales = []
        self.name = f"thr={thr} cells={cells} persist={persist}" + (" self_tune" if teach else "")

    def grade(self, t, dets):
        ref = None
        for seen_t, seen in self.seen:
            if 0.4 <= t - seen_t <= self.ref_max:
                ref = seen
        moved = None
        if ref is not None:
            moved = any(d[1] >= self.min_conf and
                        not any(o[0] == d[0] and iou(o[2:], d[2:]) >= self.still for o in ref) for d in dets)
        self.seen.append((t, dets))
        self.seen = [x for x in self.seen if t - x[0] <= self.ref_max + 1]
        self.last_inf = t
        self.infers += 1
        return moved

    def fire(self, f, moving):
        t = f["pts"] / 1e6
        raw = count_over(f["hist"], self.thr) >= max(1, round(self.cells * self.scale))
        self.run = self.run + 1 if raw else 0
        fired = raw and self.run >= self.persist
        if fired:
            moved = self.grade(t, f["dets"])
            self.gap = self.probe_s
            if self.teach and moved is not None:
                if moved:
                    self.useful += 1
                else:
                    self.useless += 1
                if self.useful + self.useless >= self.window:
                    if self.useful / (self.useful + self.useless) < self.floor:
                        self.scale = min(self.hi, self.scale * 1.25)
                    self.useful = self.useless = 0
        elif self.teach and t - self.last_inf >= self.gap:
            self.probes += 1
            moved = self.grade(t, f["dets"])
            if moved is None:
                self.gap = 0.5
            else:
                self.gap = self.probe_s
                if moved:
                    self.scale = max(self.lo, self.scale * 0.7)
                    self.useful = self.useless = 0
        self.scales.append(self.scale)
        return fired


def episodes(secs, gap=5):
    out = []
    for s in sorted(secs):
        if out and s - out[-1][1] <= gap + 1:
            out[-1][1] = s
        else:
            out.append([s, s])
    return out


def episode_hits(got, ref):
    """(reference episodes, how many the gate overlapped, gate episodes with no reference)"""
    r, n = episodes(ref), episodes(got)
    touch = lambda a, b: a[0] <= b[1] + 1 and a[1] >= b[0] - 1
    return len(r), sum(any(touch(x, y) for y in n) for x in r), sum(not any(touch(x, y) for y in r) for x in n)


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
    path = os.path.join(run, "zmc_alarm.tsv")
    alarms = {int(float(l.split("\t")[0])) for l in open(path) if l.strip()} if os.path.exists(path) else set()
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


def event_seconds(path):
    """Seconds (by pts) with a motion event in an evcount.py --log file."""
    out = set()
    for line in open(path):
        if '"motion"' in line:
            out.add(int(json.loads(line)["detail"]["pts_usec"] // 1_000_000))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", required=True, help="run_motion_agreement.sh output directory")
    ap.add_argument("--dump", required=True, help="directory of <clip>.gate.jsonl files")
    ap.add_argument("--zmc-sweep", help="run_zmc_sweep.sh output directory: score each zmc setting it tried "
                                        "in place of the simulated gates")
    ap.add_argument("--events", help="directory of <clip>.<variant>.jsonl logs from real workers (evcount.py --log); "
                                     "scored in place of the simulated gates")
    a = ap.parse_args()

    ref = zmc_seconds(a.run)
    pct = lambda v: "  -" if v is None else f"{100 * v:3.0f}"
    total = {}
    head = (f"  {'gate':44} {'s':>4} | zmc: rec prec same  ep hit extra | moving: rec prec same  ep hit extra"
            f" | infers scale p10/50/90")
    for clip, (start, dur, alarms) in ref.items():
        path = os.path.join(a.dump, clip + ".gate.jsonl")
        if not os.path.exists(path):
            continue
        frames = load_dump(path)
        span = set(range(1, int(dur) - 1))
        mov_s = seconds(frames, moving_flags(frames)) & span
        zmc = {int(t - start) for t in alarms if 0 <= t - start < dur} & span
        zs = score(zmc, mov_s, span)
        print(f"\n{clip}: zmc {len(zmc)} s, moving objects {len(mov_s)} s; zmc against moving objects: "
              f"recall {pct(zs['recall'])} precision {pct(zs['precision'])} same {pct(zs['same'])}")
        print(head)
        rows = []
        if a.zmc_sweep:
            sweep = zmc_seconds(a.zmc_sweep)[clip]
            for line in open(os.path.join(a.zmc_sweep, "sets.tsv")):
                mon, label = line.rstrip("\n").split("\t")
                hits = {int(float(l.split("\t")[0])) for l in open(os.path.join(a.zmc_sweep, f"zmc_alarm.{mon}.tsv")) if l.strip()}
                rows.append(("zmc " + label.replace(" filter=0.05", "").replace(" fx=3", "").replace(" frames=1", ""),
                             {int(t - sweep[0]) for t in hits if 0 <= t - sweep[0] < sweep[1]} & span, None))
        elif a.events:
            for name in sorted(os.listdir(a.events)):
                if name.startswith(clip + ".") and name.endswith(".jsonl"):
                    rows.append((name[len(clip) + 1:-6], event_seconds(os.path.join(a.events, name)) & span, None))
        else:
            for t in (Tuned(), Tuned(cells=65), Tuned(persist=3), Tuned(cells=65, persist=3),
                      Tuned(persist=3, teach=True), Tuned(cells=65, persist=3, teach=True)):
                got = seconds(frames, [t.fire(f, None) for f in frames]) & span
                rows.append((t.name, got, t))
        for name, got, t in rows:
            z, m = score(got, zmc, span), score(got, mov_s, span)
            ze, me = episode_hits(got, zmc), episode_hits(got, mov_s)
            extra = ""
            if t is not None:
                v = sorted(t.scales)
                extra = f"{t.infers:6} {v[len(v) // 10]:.2f}/{v[len(v) // 2]:.2f}/{v[len(v) * 9 // 10]:.2f}"
            print(f"  {name:44} {len(got):4} | {pct(z['recall']):>8} {pct(z['precision']):>4} {pct(z['same']):>4} "
                  f"{ze[0]:3} {ze[1]:3} {ze[2]:5} | {pct(m['recall']):>11} {pct(m['precision']):>4} {pct(m['same']):>4} "
                  f"{me[0]:3} {me[1]:3} {me[2]:5} | {extra}")
            acc = total.setdefault(name, [0] * 12)
            near = lambda s, other: any(s + d in other for d in (-1, 0, 1))
            add = [len(got), len(span),
                   sum(near(s, got) for s in zmc), len(zmc), sum(near(s, zmc) for s in got),
                   sum((s in got) == (s in zmc) for s in span),
                   sum(near(s, got) for s in mov_s), len(mov_s), sum(near(s, mov_s) for s in got),
                   sum((s in got) == (s in mov_s) for s in span), ze[0] - ze[1], me[0] - me[1]]
            total[name] = [x + y for x, y in zip(acc, add)]
    print("\nall clips")
    print(f"  {'gate':44} {'s':>5} | zmc: rec prec same missed-ep | moving: rec prec same missed-ep")
    for name, c in total.items():
        g = max(1, c[0])
        print(f"  {name:44} {c[0]:5} | {100 * c[2] / max(1, c[3]):8.0f} {100 * c[4] / g:4.0f} {100 * c[5] / c[1]:4.0f} {c[10]:9} "
              f"| {100 * c[6] / max(1, c[7]):11.0f} {100 * c[8] / g:4.0f} {100 * c[9] / c[1]:4.0f} {c[11]:9}")


if __name__ == "__main__":
    main()
