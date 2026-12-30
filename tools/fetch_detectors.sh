#!/usr/bin/env bash
# Downloads object detectors that zm-next can use and exports them to ONNX.
#
#   tools/fetch_detectors.sh <output folder> [model ...]      (default: all of them)
#
#   Model           input_size   Licence of the code and the weights file
#   d_fine_n        640          Apache-2.0   D-FINE N, trained on COCO
#   d_fine_s        640          Apache-2.0   D-FINE S, trained on COCO
#   rf_detr_nano    384          Apache-2.0   RF-DETR Nano
#   rf_detr_small   512          Apache-2.0   RF-DETR Small
#   yolox_tiny      416          Apache-2.0   YOLOX Tiny, trained on COCO
#   yolox_s         640          Apache-2.0   YOLOX S, trained on COCO
#
# Use d_fine_s on a GPU and yolox_s on a CPU. Set input_size to match in detect_onnx or
# decode_detect, and conf_threshold to 0.5 for D-FINE and YOLOX Tiny, 0.4 for RF-DETR. The measurements
# are under "Detector models" in docs/Performance.md. The D-FINE and RF-DETR exports take any
# number of pictures at a time; the YOLOX files are the ones the project publishes and
# take one, which is zm-infer's default.
#
# YOLOX is only a download. The others need git, python3 (3.10 or newer) and about
# 3 GB for PyTorch in a folder this script makes and removes; set WORK=<folder> to
# keep it for the next run.
set -euo pipefail

DFINE_COMMIT=c09540b2475cc6eff45b1e1322bbb28eea19bb26   # D-FINE has no releases with code
DFINE_WEIGHTS=https://github.com/Peterande/storage/releases/download/dfinev1.0
YOLOX_WEIGHTS=https://github.com/Megvii-BaseDetection/YOLOX/releases/download/0.1.1rc0
ALL=(d_fine_n d_fine_s rf_detr_nano rf_detr_small yolox_tiny yolox_s)

[ $# -ge 1 ] && [[ $1 != -* ]] || { sed -n '2,25s/^# \{0,1\}//p' "$0"; exit 64; }
mkdir -p "$1"
OUT=$(cd "$1" && pwd)
shift
[ $# -gt 0 ] || set -- "${ALL[@]}"
for model in "$@"; do
    [[ " ${ALL[*]} " == *" $model "* ]] || { echo "unknown model $model; use one of ${ALL[*]}" >&2; exit 64; }
done

if [ -n "${WORK:-}" ]; then
    mkdir -p "$WORK"
    WORK=$(cd "$WORK" && pwd)
else
    WORK=$(mktemp -d)
    trap 'rm -rf "$WORK"' EXIT
fi

fetch() {   # url file sha256
    if [ ! -f "$2" ]; then
        curl -fL --retry 3 -o "$2.part" "$1"
        mv "$2.part" "$2"
    fi
    local sum
    sum=$( (sha256sum "$2" 2>/dev/null || shasum -a 256 "$2") | cut -d' ' -f1)
    [ "$sum" = "$3" ] || { echo "$2 has checksum $sum, expected $3" >&2; rm -f "$2"; exit 1; }
}

need_python() {   # package ...
    if [ ! -x "$WORK/venv/bin/python" ]; then
        python3 -m venv "$WORK/venv"
    fi
    local cpu=()
    [ "$(uname)" = Linux ] && cpu=(--index-url https://download.pytorch.org/whl/cpu)
    "$WORK/venv/bin/python" -m pip install -q ${cpu[@]+"${cpu[@]}"} torch==2.16.0 torchvision==0.29.2
    "$WORK/venv/bin/python" -m pip install -q "$@"
}

d_fine() {   # size sha256
    need_python onnx==1.24.0 onnxsim==0.9.0 onnxruntime==1.32.0 onnxscript PyYAML scipy faster-coco-eval calflops transformers tensorboard loguru
    if [ ! -d "$WORK/D-FINE" ]; then
        git init -q "$WORK/D-FINE"
        git -C "$WORK/D-FINE" fetch -q --depth 1 https://github.com/Peterande/D-FINE "$DFINE_COMMIT"
        git -C "$WORK/D-FINE" checkout -q FETCH_HEAD
    fi
    fetch "$DFINE_WEIGHTS/dfine_$1_coco.pth" "$WORK/dfine_$1_coco.pth" "$2"
    # One size per process: D-FINE's configuration is global to it.
    (cd "$WORK/D-FINE" && "$WORK/venv/bin/python" - "$1" "$WORK/dfine_$1_coco.pth" "$OUT/d_fine_$1.onnx") <<'PY'
import sys

import onnx
import onnxsim
import torch

sys.path.insert(0, ".")
from src.core import YAMLConfig

size, weights, out = sys.argv[1:]
cfg = YAMLConfig(f"configs/dfine/dfine_hgnetv2_{size}_coco.yml", resume=None)
cfg.yaml_cfg["HGNetv2"]["pretrained"] = False   # the checkpoint has the whole model
state = torch.load(weights, map_location="cpu", weights_only=True)
cfg.model.load_state_dict(state["ema"]["module"] if "ema" in state else state["model"])


class Detector(torch.nn.Module):
    def __init__(self):
        super().__init__()
        self.model = cfg.model.deploy()
        self.postprocessor = cfg.postprocessor.deploy()

    def forward(self, images, sizes):
        return self.postprocessor(self.model(images), sizes)


names_in, names_out = ["images", "orig_target_sizes"], ["labels", "boxes", "scores"]
example = (torch.rand(2, 3, 640, 640), torch.tensor([[640, 640]] * 2))
model = Detector().eval()
model(*example)
torch.onnx.export(model, example, out, input_names=names_in, output_names=names_out, opset_version=17,
                  dynamic_axes={name: {0: "N"} for name in names_in + names_out}, dynamo=False)
small, ok = onnxsim.simplify(onnx.load(out))
assert ok, "onnxsim could not simplify the model"
onnx.save(small, out)
PY
}

rf_detr() {   # size class
    need_python "rfdetr[onnx]==1.14.2"
    # The package downloads the weights itself and checks them.
    (cd "$WORK" && RF_HOME="$WORK/rf-detr" "$WORK/venv/bin/python" - "$2" "$WORK/export-$1") <<'PY'
import sys

import rfdetr

getattr(rfdetr, sys.argv[1])().export(output_dir=sys.argv[2], dynamic_batch=True, verbose=False)
PY
    mv "$WORK/export-$1/"*.onnx "$OUT/rf_detr_$1.onnx"
}

for model in "$@"; do
    echo "== $model"
    case $model in
        d_fine_n) d_fine n 41973938d2784d38a9836990d805b8392855ebf611aba55f0f7add90e110744c ;;
        d_fine_s) d_fine s 48a6c8cc43eb57186843f752e2e8461ddd3326e0d3c575e71e6e960844683e89 ;;
        rf_detr_nano) rf_detr nano RFDETRNano ;;
        rf_detr_small) rf_detr small RFDETRSmall ;;
        yolox_tiny) fetch "$YOLOX_WEIGHTS/yolox_tiny.onnx" "$OUT/yolox_tiny.onnx" 427cc366d34e27ff7a03e2899b5e3671425c262ea2291f88bb942bc1cc70b0f7 ;;
        yolox_s) fetch "$YOLOX_WEIGHTS/yolox_s.onnx" "$OUT/yolox_s.onnx" c5c2d13e59ae883e6af3b45daea64af4833a4951c92d116ec270d9ddbe998063 ;;
    esac
done
ls -l "$OUT"/*.onnx
