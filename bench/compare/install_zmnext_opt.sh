#!/usr/bin/env bash
# Install a zm-next build self-contained under /opt/zm-next so zm-api (running as
# its own service user, without access to the builder's home) can spawn it:
#   /opt/zm-next/zm-core, zm-infer (the per-GPU shared inference daemon, in CUDA
#   builds), plugins/ (each folder with its plugin.json and schema), lib/ (the
#   non-system shared libraries it resolves from the build: vcpkg FFmpeg,
#   ONNX Runtime and its execution providers), models/.
# RUNPATHs are rewritten to $ORIGIN-relative so nothing points back at the build.
# CUDA runtime libraries stay in /usr/local/cuda. Needs sudo and patchelf.
# MODEL must be a dynamic-batch export when zm-api's shared inference is on:
# zm-infer refuses a fixed batch size (it batches across cameras).
#
#   BUILD=~/code/zm-next/build MODEL=~/code/zm-next/bench/models/yolo26n.onnx bench/compare/install_zmnext_opt.sh
set -euo pipefail
BUILD="${BUILD:-$HOME/code/zm-next/build}"
MODEL="${MODEL:-$HOME/code/zm-next/bench/models/yolo26n.onnx}"
ORT="${ORT:-$HOME/onnxruntime-gpu/lib}"
DEST="${DEST:-/opt/zm-next}"
CUDA_LIB="${CUDA_LIB:-/usr/local/cuda/targets/x86_64-linux/lib}"
command -v patchelf >/dev/null || { echo "patchelf missing (apt install patchelf)" >&2; exit 1; }

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/lib" "$STAGE/plugins" "$STAGE/models"
cp "$BUILD/zm-core" "$STAGE/"
BINS=("$STAGE/zm-core")
if [ -x "$BUILD/zm-infer" ]; then cp "$BUILD/zm-infer" "$STAGE/"; BINS+=("$STAGE/zm-infer"); fi
(cd "$BUILD/plugins" && find . \( -name '*.so' -o -name '*.json' \) -print0 | cpio -0pdm --quiet "$STAGE/plugins")
cp "$MODEL" "$STAGE/models/"

# Libraries resolved from outside the system library paths.
{
  for b in "${BINS[@]}"; do ldd "$b"; done
  find "$BUILD/plugins" -name '*.so' -exec ldd {} \;
} 2>/dev/null | awk '/=> \// {print $3}' | grep -vE '^/(usr/)?lib|^/usr/local/cuda' | sort -u |
  while read -r lib; do cp -L "$lib" "$STAGE/lib/$(basename "$lib")"; done
# ONNX Runtime loads its execution providers by path next to libonnxruntime.
cp -L "$ORT"/libonnxruntime_providers_*.so "$STAGE/lib/"

for b in "${BINS[@]}"; do patchelf --set-rpath "\$ORIGIN/lib:$CUDA_LIB" "$b"; done
find "$STAGE/plugins" -name '*.so' -exec patchelf --set-rpath "\$ORIGIN/../../lib:$CUDA_LIB" {} \;
for so in "$STAGE"/lib/*.so*; do patchelf --set-rpath "\$ORIGIN:$CUDA_LIB" "$so"; done

sudo -n rm -rf "$DEST.new"
sudo -n cp -a "$STAGE" "$DEST.new"
sudo -n chown -R root:root "$DEST.new" && sudo -n chmod -R a+rX "$DEST.new"
[ -d "$DEST" ] && sudo -n mv "$DEST" "$DEST.old.$(date +%s)"
sudo -n mv "$DEST.new" "$DEST"

missing=$( { for b in "$DEST"/zm-core "$DEST"/zm-infer; do [ -e "$b" ] && ldd "$b"; done; find "$DEST/plugins" -name '*.so' -exec ldd {} \; ; } 2>/dev/null | grep -c "not found" || true)
echo "installed to $DEST ($(du -sh "$DEST" | cut -f1)); unresolved libraries: $missing"
