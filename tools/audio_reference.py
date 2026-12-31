#!/usr/bin/env python3
"""Compare audio_detect with the authors' own code for CED and EfficientAT.

audio_detect computes each model's spectrogram in C++ (plugins/audio_detect/logmel.hpp).
This runs the authors' Python instead, so it can say what the right answer is. It needs
torch, torchaudio, torchvision, transformers, safetensors, onnx, onnxscript, onnxruntime,
soundfile and:

  CED=ced-mini            the files of https://huggingface.co/mispeech/ced-mini (Apache-2.0)
  EFFICIENTAT=EfficientAT a clone of https://github.com/fschmid56/EfficientAT (MIT)

  audio_reference.py vectors > plugins/audio_detect/tests/reference_mel.hpp
      the spectrograms LogMelReference checks against
  audio_reference.py export ced|efficientat MODEL.onnx
      an ONNX file that takes the spectrogram and gives scores from 0 to 1
  audio_reference.py top ced|efficientat CLIP.wav [--window 2 --hop 1 --top 3]
      the authors' best labels for each window of a mono clip, at the model's sample rate
"""

import argparse
import contextlib
import importlib
import json
import math
import os
import pathlib
import sys
import types

import numpy as np
import torch

RATE = {"ced": 16000, "efficientat": 32000}


def ced_module(name):
    """Import a file of the CED snapshot, whose modules import each other relatively."""
    if "ced" not in sys.modules:
        pkg = types.ModuleType("ced")
        pkg.__path__ = [os.path.abspath(os.environ["CED"])]
        sys.modules["ced"] = pkg
    return importlib.import_module(f"ced.{name}")


def front_end(which):
    if which == "ced":
        extract = ced_module("feature_extraction_ced").CedFeatureExtractor()
        return lambda x: extract(x, sampling_rate=16000)["input_values"][0].numpy()
    # inference.py runs from the clone's root and leaves fmax at its default of 15 kHz.
    sys.path.insert(0, os.environ["EFFICIENTAT"])
    mel = importlib.import_module("models.preprocess").AugmentMelSTFT(fmax=15000).eval()
    return lambda x: mel(torch.from_numpy(x)[None])[0].numpy()


class Scores(torch.nn.Module):
    """Spectrogram in, one score from 0 to 1 per class out."""

    def __init__(self, which):
        super().__init__()
        self.which = which
        if which == "ced":
            from safetensors.torch import load_file
            root = pathlib.Path(os.environ["CED"])
            config = ced_module("configuration_ced").CedConfig(**json.loads((root / "config.json").read_text()))
            self.net = ced_module("modeling_ced").CedForAudioClassification(config)
            self.net.load_state_dict(load_file(root / "model.safetensors"))
        else:
            sys.path.insert(0, os.environ["EFFICIENTAT"])
            with contextlib.redirect_stdout(sys.stderr):   # it prints the whole network
                self.net = importlib.import_module("models.mn.model").get_model(width_mult=1.0, pretrained_name="mn10_as")

    def forward(self, mel):
        if self.which == "ced":
            return self.net(mel).logits           # the model applies the sigmoid itself
        return self.net(mel)[0].reshape(-1, 527).sigmoid()


def test_signal(n, rate):
    """Loud noise with a 1 kHz tone, then silence, then quiet noise. tests/test_logmel.cpp makes the same."""
    x, s = np.zeros(n, "float32"), 1
    for i in range(n):
        s = (s * 1103515245 + 12345) & 0x7FFFFFFF
        noise = (s >> 16) / 16384 - 1
        if i < n * 3 // 8:
            x[i] = 0.5 * noise + 0.4 * math.sin(2 * math.pi * 1000 * i / rate)
        elif i >= n * 13 // 16:
            x[i] = 0.01 * noise
    return x


def vectors():
    print("// Written by tools/audio_reference.py vectors. Do not edit.\n"
          "// Rows are mel bands, columns are frames.\n#pragma once\n")
    for which, n in (("ced", 1600), ("efficientat", 3200)):
        mel = front_end(which)(test_signal(n, RATE[which]))
        print(f"constexpr int k_{which}_mels = {mel.shape[0]}, k_{which}_frames = {mel.shape[1]};")
        print(f"constexpr float k_{which}[] = {{")
        for row in mel:
            print("    " + " ".join(f"{v:.4f}f," for v in row))
        print("};\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("vectors")
    for cmd, arg in (("export", "model"), ("top", "clip")):
        p = sub.add_parser(cmd)
        p.add_argument("which", choices=sorted(RATE))
        p.add_argument(arg)
    p.add_argument("--window", type=float, default=2)
    p.add_argument("--hop", type=float, default=1)
    p.add_argument("--top", type=int, default=3)
    a = ap.parse_args()
    if a.cmd == "vectors":
        return vectors()

    net = Scores(a.which).eval()
    fe = front_end(a.which)
    mel = lambda x: torch.from_numpy(fe(x))[(None,) * (1 if a.which == "ced" else 2)]
    if a.cmd == "export":
        example = mel(test_signal(2 * RATE[a.which], RATE[a.which]))
        torch.onnx.export(net, (example,), a.model, input_names=["mel"], output_names=["scores"], opset_version=17,
                          dynamic_axes={"mel": {0: "batch", example.dim() - 1: "frames"}, "scores": {0: "batch"}},
                          dynamo=False)
        return None

    import soundfile
    x, rate = soundfile.read(a.clip, dtype="float32")
    if rate != RATE[a.which] or x.ndim != 1:
        sys.exit(f"{a.clip}: want mono at {RATE[a.which]} Hz")
    names = json.loads((pathlib.Path(os.environ["CED"]) / "config.json").read_text())["id2label"]
    window, hop = int(a.window * rate), int(a.hop * rate)
    with torch.no_grad():
        for start in range(0, len(x) - window + 1, hop):
            scores = net(mel(x[start:start + window]))[0].numpy()
            best = np.argsort(-scores)[:a.top]
            print(json.dumps({"end_sec": (start + window) / rate,
                              "events": [[names[str(i)], round(float(scores[i]), 4)] for i in best]}))
    return None


if __name__ == "__main__":
    main()
