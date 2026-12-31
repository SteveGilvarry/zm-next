#!/usr/bin/env python3
"""Scores what detect_bench found in COCO pictures (needs `pip install pycocotools`).

    ls val2017/*.jpg > list.txt
    detect_bench --model M.onnx --size 640 --ep cuda --conf 0.001 --images list.txt --out m.tsv
    score_coco.py annotations/instances_val2017.json list.txt m.tsv [more.tsv ...]

Prints one Markdown row per file: AP (COCO's own, IoU 0.50 to 0.95), AP50, AP for
small, medium and large objects, and AP for people and for cars.
"""
import contextlib
import io
import os
import sys

from pycocotools.coco import COCO
from pycocotools.cocoeval import COCOeval


def score(truth, images, found, category_of):
    results = []
    with open(found) as f:
        for line in f:
            name, cls, conf, x, y, w, h = line.rstrip("\n").split("\t")
            results.append({
                "image_id": int(os.path.splitext(os.path.basename(name))[0]),
                "category_id": category_of[int(cls)],
                "bbox": [float(x), float(y), float(w), float(h)],
                "score": float(conf),
            })

    def evaluate(categories=None):
        with contextlib.redirect_stdout(io.StringIO()):
            e = COCOeval(truth, truth.loadRes(results), "bbox")
            e.params.imgIds = images
            if categories:
                e.params.catIds = categories
            e.evaluate()
            e.accumulate()
            e.summarize()
        return e.stats

    names = {c["name"]: c["id"] for c in truth.loadCats(truth.getCatIds())}
    s = evaluate()
    return [s[0], s[1], s[3], s[4], s[5], evaluate([names["person"]])[0], evaluate([names["car"]])[0]]


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    with contextlib.redirect_stdout(io.StringIO()):
        truth = COCO(sys.argv[1])
    with open(sys.argv[2]) as f:
        images = [int(os.path.splitext(os.path.basename(line.strip()))[0]) for line in f if line.strip()]
    category_of = sorted(truth.getCatIds())   # zm-next counts the classes 0 to 79 in this order
    print(f"{len(images)} pictures\n")
    print("| Detections | AP | AP50 | Small | Medium | Large | Person AP | Car AP |")
    print("|---|---|---|---|---|---|---|---|")
    for found in sys.argv[3:]:
        row = " | ".join(f"{100 * v:.1f}" for v in score(truth, images, found, category_of))
        print(f"| {os.path.splitext(os.path.basename(found))[0]} | {row} |", flush=True)


if __name__ == "__main__":
    main()
