#!/usr/bin/env python3
"""Download the CED sound model that audio_detect can run, and check it.

  fetch_ced.py [mini|tiny] [--dest DIR]

CED names 527 kinds of sound, such as a scream, breaking glass or a dog. mini is the
better one (49.0 mAP on AudioSet), tiny the faster (48.1). The files are the authors' own,
from https://huggingface.co/mispeech, under the Apache-2.0 licence. zm-next ships neither.
pipelines/sound_alert.template.json in the source tree shows the settings.
"""

import argparse
import hashlib
import pathlib
import sys
import urllib.request

MODELS = {  # size: (revision, sha256)
    "mini": ("26c3ebcae85d4330f4fc26763f029539a3afcda0",
             "2a86374dbe1fa03e96b0acf6a02618ac71852d12aa3d72a030b062ff1e5c5434"),
    "tiny": ("ace276d29dd0bb3f3517b0fa8cf300738c409019",
             "3890f227660be71886ff48633d11a731993e0206db8a486781412c28a0873435"),
}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("size", nargs="?", choices=MODELS, default="mini")
    ap.add_argument("--dest", type=pathlib.Path, default=pathlib.Path("."))
    args = ap.parse_args()

    revision, want = MODELS[args.size]
    path = args.dest / f"ced-{args.size}.onnx"
    if path.exists() and hashlib.sha256(path.read_bytes()).hexdigest() == want:
        print(f"{path} is already here")
        return 0
    with urllib.request.urlopen(f"https://huggingface.co/mispeech/ced-{args.size}/resolve/{revision}/model.onnx") as r:
        data = r.read()
    got = hashlib.sha256(data).hexdigest()
    if got != want:
        print(f"wrong sha256 {got}, wanted {want}; nothing written", file=sys.stderr)
        return 1
    args.dest.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    print(path.resolve())
    return 0


if __name__ == "__main__":
    sys.exit(main())
