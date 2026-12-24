#!/usr/bin/env python3
"""Compare lpr's daily log with a hand-checked list of the vehicles that passed.

  lpr_eval.py --truth truth.csv --passes 2026-12-25.jsonl [--clips 1252,1941]

truth.csv has the columns clip,start_s,end_s,plate: one row per vehicle, plate
empty when a person can't read it. Give each clip its own stream_id in the
pipeline; that number is its name in the clip column. Times are the video's own.

Prints counts and exits 1 when a target is missed. Plates are printed only with
--show. Keep both files out of git: they are other people's plates.
"""
import argparse, csv, json, sys

SLACK = 1.0  # seconds a record may differ from the hand-made times


def norm(plate):
    return "".join(c for c in plate.upper() if c.isalnum())


def clip_name(clip):
    return str(clip).lstrip("0") or "0"


def compare(rows, passes):
    rows = [(clip_name(r["clip"]), float(r["start_s"]), float(r["end_s"]), norm(r["plate"] or "")) for r in rows]
    seen = [(clip_name(p["stream_id"]), p["first_pts_usec"] / 1e6, p["pts_usec"] / 1e6, norm(p.get("plate", "")), p["result"])
            for p in passes]

    def overlap(r, p):
        return min(r[2], p[2]) - max(r[1], p[1]) + SLACK if r[0] == p[0] else 0

    # The same plate at the same time first, then whichever overlap most.
    pairs = sorted(((bool(p[3]) and p[3] == r[3], overlap(r, p), i, j)
                    for i, r in enumerate(rows) for j, p in enumerate(seen) if overlap(r, p) > 0), reverse=True)
    row_of, taken = {}, set()
    for _, _, i, j in pairs:
        if i not in taken and j not in row_of:
            row_of[j] = i
            taken.add(i)

    out = {k: 0 for k in ("confident", "confident_right", "confident_wrong", "confident_unchecked",
                          "doubtful", "doubtful_right", "unreadable")}
    out.update(vehicles=len(rows), readable=sum(bool(r[3]) for r in rows), records=len(seen),
               missed=len(rows) - len(taken), extra=len(seen) - len(row_of), notes=[])
    for j, p in enumerate(seen):
        want = rows[row_of[j]][3] if j in row_of else None
        out[p[4]] += 1
        if p[4] == "confident":
            verdict = "right" if want == p[3] else "unchecked" if want == "" else "wrong"
            out["confident_" + verdict] += 1
        elif p[4] == "doubtful" and want == p[3]:
            out["doubtful_right"] += 1
        if j not in row_of or (p[3] and want != p[3]):
            out["notes"].append((p[0], p[1], p[4], p[3], "no such vehicle" if want is None else want or "not readable by eye"))
    out["notes"] += [(r[0], r[1], "missed", "", r[3]) for i, r in enumerate(rows) if i not in taken]
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--truth", required=True)
    ap.add_argument("--passes", required=True)
    ap.add_argument("--clips", help="only these, comma separated")
    ap.add_argument("--min-confident", type=int, default=44)
    ap.add_argument("--min-read", type=int, default=57, help="confident and doubtful together")
    ap.add_argument("--max-wrong", type=float, default=.05, help="share of confident plates")
    ap.add_argument("--show", action="store_true", help="list the differences, with plates")
    a = ap.parse_args(argv)
    with open(a.truth, newline="") as f:
        rows = list(csv.DictReader(f))
    with open(a.passes) as f:
        passes = [json.loads(line) for line in f if line.strip()]
    if a.clips:
        clips = {clip_name(c) for c in a.clips.split(",")}
        rows = [r for r in rows if clip_name(r["clip"]) in clips]
        passes = [p for p in passes if clip_name(p["stream_id"]) in clips]

    r = compare(rows, passes)
    print(f"vehicles {r['vehicles']} ({r['readable']} readable by eye), records {r['records']}, "
          f"missed {r['missed']}, extra {r['extra']}")
    print(f"confident {r['confident']}: {r['confident_right']} right, {r['confident_wrong']} wrong, "
          f"{r['confident_unchecked']} not readable by eye")
    print(f"doubtful {r['doubtful']}: {r['doubtful_right']} right; unreadable {r['unreadable']}")
    if a.show:
        for clip, at, kind, got, want in sorted(r["notes"]):
            print(f"  {clip} {at:7.1f}s {kind:10} {got or '-':10} {want or '-'}")
    targets = [(f"at least {a.min_confident} confident", r["confident"] >= a.min_confident),
               (f"at most {a.max_wrong:.0%} of them wrong", r["confident_wrong"] <= a.max_wrong * r["confident"]),
               (f"at least {a.min_read} confident or doubtful", r["confident"] + r["doubtful"] >= a.min_read)]
    for text, ok in targets:
        print(("met    " if ok else "MISSED ") + text)
    return 0 if all(ok for _, ok in targets) else 1


if __name__ == "__main__":
    sys.exit(main())
