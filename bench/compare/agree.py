#!/usr/bin/env python3
"""agree: score zm-next's motion gate against zmc from a run_motion_agreement.sh run.

Both sides are reduced to the wall-clock seconds in which they saw motion: zmc
from its alarm frames (Frames.Type = 'Alarm'), zm-next from the motion events
each worker published. Per clip and per zm-next variant it prints:

  zmc s / zmn s   seconds with motion on each side
  recall          share of zmc's motion seconds that zm-next also has (within --slack s)
  precision       share of zm-next's motion seconds that zmc also has (within --slack s)
  same            share of all seconds where the two agree exactly
  episodes        zmc's motion episodes (seconds joined across gaps up to --gap s),
                  how many zm-next overlapped, and zm-next episodes zmc never had

  bench/compare/agree.py ~/bench-agree/run-20261206-1010
"""

import argparse
import glob
import json
import os


def episodes(seconds, gap):
    out = []
    for s in sorted(seconds):
        if out and s - out[-1][1] <= gap + 1:
            out[-1][1] = s
        else:
            out.append([s, s])
    return out


def near(s, other, slack):
    return any(s + d in other for d in range(-slack, slack + 1))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run")
    ap.add_argument("--slack", type=int, default=1)
    ap.add_argument("--gap", type=int, default=5)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()

    t0 = float(open(os.path.join(a.run, "t0")).read())
    clips = []
    for line in open(os.path.join(a.run, "clips.tsv")):
        name, off, dur = line.rstrip("\n").split("\t")
        clips.append((name, int(t0 + float(off)) + 1, int(t0 + float(off) + float(dur))))
    zmc = {int(float(l.split("\t")[0])) for l in open(os.path.join(a.run, "zmc_alarm.tsv")) if l.strip()}

    rows = []
    for path in sorted(glob.glob(os.path.join(a.run, "ev", "*.jsonl"))):
        variant = os.path.splitext(os.path.basename(path))[0]
        zmn = set()
        for line in open(path):
            ev = json.loads(line)
            if isinstance(ev.get("detail"), dict) and ev["detail"].get("type") == "motion":
                zmn.add(int(ev["t"]))
        for name, start, end in clips + [("all", clips[0][1], clips[-1][2])]:
            span = range(start, end)
            z = {s for s in span if s in zmc}
            n = {s for s in span if s in zmn}
            ze, ne = episodes(z, a.gap), episodes(n, a.gap)
            hit = sum(1 for b, e in ze if any(nb <= e + a.slack and ne_ >= b - a.slack for nb, ne_ in ne))
            extra = sum(1 for b, e in ne if not any(zb <= e + a.slack and ze_ >= b - a.slack for zb, ze_ in ze))
            rows.append({
                "variant": variant, "clip": name, "seconds": len(span), "zmc_s": len(z), "zmn_s": len(n),
                "recall": sum(near(s, n, a.slack) for s in z) / len(z) if z else None,
                "precision": sum(near(s, z, a.slack) for s in n) / len(n) if n else None,
                "same": sum((s in z) == (s in n) for s in span) / len(span),
                "zmc_episodes": len(ze), "zmc_episodes_hit": hit, "zmn_episodes": len(ne), "zmn_extra": extra,
            })
    if a.json:
        print(json.dumps(rows, indent=1))
        return
    pct = lambda v: "   -" if v is None else f"{100 * v:4.0f}"
    print(f"{'variant':10} {'clip':9} {'zmc s':>6} {'zmn s':>6} {'recall':>6} {'prec':>5} {'same':>5} "
          f"{'zmc ep':>7} {'hit':>4} {'zmn ep':>7} {'extra':>6}")
    for r in rows:
        print(f"{r['variant']:10} {r['clip']:9} {r['zmc_s']:6} {r['zmn_s']:6} {pct(r['recall']):>6} "
              f"{pct(r['precision']):>5} {pct(r['same']):>5} {r['zmc_episodes']:7} {r['zmc_episodes_hit']:4} "
              f"{r['zmn_episodes']:7} {r['zmn_extra']:6}")


if __name__ == "__main__":
    main()
