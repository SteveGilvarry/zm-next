#!/usr/bin/env python3
"""Scores detectors on pictures nobody has labelled, against what larger ones agree on.

    detect_bench --model large1.onnx --conf 0.05 --images list.txt --out l1.tsv    (and l2, l3 ...)
    detect_bench --model small.onnx --conf 0.05 --images list.txt --out small.tsv
    score_agreement.py --reference l1.tsv,l2.tsv,l3.tsv,l4.tsv --need 3 small.tsv [more.tsv ...]

An object is real when --need of the references see it with confidence 0.5 or more,
and not there when none of them sees anything with 0.2 or more. Whatever lies between
counts neither for nor against a detector. People and road vehicles are scored; a car
one model calls a truck is still a match.

Prints one Markdown row per file: for people and for vehicles the average precision at
IoU 0.5, and the confidence that gives the best balance (F1) with its precision and recall.
With --at, the precision and recall at that confidence instead of the best one.
"""
import argparse
import collections
import os

GROUPS = {"People": {0}, "Vehicles": {1, 2, 3, 5, 7}}


def read(path):
    found = collections.defaultdict(list)
    with open(path) as f:
        for line in f:
            name, cls, conf, x, y, w, h = line.rstrip("\n").split("\t")
            found[name].append((float(conf), int(cls), (float(x), float(y), float(w), float(h))))
    return found


def iou(a, b):
    w = min(a[0] + a[2], b[0] + b[2]) - max(a[0], b[0])
    h = min(a[1] + a[3], b[1] + b[3]) - max(a[1], b[1])
    if w <= 0 or h <= 0:
        return 0.0
    return w * h / (a[2] * a[3] + b[2] * b[3] - w * h)


def one_per_place(boxes):
    """Boxes are (confidence, box), best first. Drops a second one on the same object."""
    kept = []
    for conf, box in sorted(boxes, reverse=True):
        if all(iou(box, k) < 0.7 for _, k in kept):
            kept.append((conf, box))
    return kept


def agreed(references, name, classes, need):
    """The boxes `need` references agree on, and all the others any of them suggests."""
    per_model = [one_per_place([(c, b) for c, k, b in r.get(name, ()) if k in classes and c >= 0.2]) for r in references]
    real, unsure = [], []
    for boxes in per_model:
        for conf, box in boxes:
            sure = sum(any(c >= 0.5 and iou(box, b) >= 0.5 for c, b in other) for other in per_model)
            if conf >= 0.5 and sure >= need:
                if all(iou(box, r) < 0.5 for r in real):
                    real.append(box)
            else:
                unsure.append(box)
    return real, unsure


def score(found, truth, classes, at=None):
    hits, total = [], 0
    for name, (real, unsure) in truth.items():
        total += len(real)
        taken = set()
        for conf, box in one_per_place([(c, b) for c, k, b in found.get(name, ()) if k in classes]):
            best = max(((iou(box, r), k) for k, r in enumerate(real) if k not in taken), default=(0, -1))
            if best[0] >= 0.5:
                taken.add(best[1])
                hits.append((conf, 1))
            elif not any(iou(box, b) >= 0.3 for b in unsure + real):
                hits.append((conf, 0))
    hits.sort(reverse=True)
    right, curve = 0, []
    for n, (conf, ok) in enumerate(hits, 1):
        right += ok
        curve.append((right / n, right / max(total, 1), conf))
    ap, top = 0.0, 0.0
    last = curve[-1][1] if curve else 0.0
    for precision, recall, _ in reversed(curve):   # area under the precision envelope
        ap += (last - recall) * top
        top, last = max(top, precision), recall
    ap += last * top
    if at is not None:
        curve = [c for c in curve if c[2] >= at][-1:]
    best = max(curve, key=lambda c: 2 * c[0] * c[1] / (c[0] + c[1]) if c[0] + c[1] else 0, default=(0, 0, 0))
    return total, ap, best


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--reference", required=True)
    ap.add_argument("--need", type=int, default=3)
    ap.add_argument("--only", default="", help="score only pictures whose name contains this")
    ap.add_argument("--at", type=float, help="the conf_threshold to give precision and recall for")
    ap.add_argument("found", nargs="+")
    args = ap.parse_args()
    references = [read(p) for p in args.reference.split(",")]
    found = {p: read(p) for p in args.found}
    names = sorted({n for r in [*references, *found.values()] for n in r if args.only in os.path.basename(n)})
    truths = {g: {n: agreed(references, n, classes, args.need) for n in names} for g, classes in GROUPS.items()}
    print("| Detections | " + " | ".join(f"{g} ({sum(len(t[0]) for t in truths[g].values())}) AP50 | confidence | precision | recall" for g in GROUPS) + " |")
    print("|---|" + "---|" * 4 * len(GROUPS))
    for path, f in found.items():
        cells = []
        for g, classes in GROUPS.items():
            _, average, (precision, recall, conf) = score(f, truths[g], classes, args.at)
            cells += [f"{100 * average:.1f}", f"{conf:.2f}", f"{100 * precision:.0f}%", f"{100 * recall:.0f}%"]
        print(f"| {os.path.splitext(os.path.basename(path))[0]} | " + " | ".join(cells) + " |", flush=True)


if __name__ == "__main__":
    main()
