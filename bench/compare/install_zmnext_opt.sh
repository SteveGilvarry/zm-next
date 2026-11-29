#!/usr/bin/env bash
# Install a zm-next build self-contained under /opt/zm-next so zm-api (running as
# its own service user, without access to the builder's home) can spawn it:
#   /opt/zm-next/zm-core, plugins/ (with manifest.json and schemas), lib/ (the
#   non-system shared libraries it resolves from the build: vcpkg FFmpeg,
#   ONNX Runtime and its execution providers), models/.
# RUNPATHs are rewritten to $ORIGIN-relative so nothing points back at the build.
# CUDA runtime libraries stay in /usr/local/cuda. Needs sudo and patchelf.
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
(cd "$BUILD/plugins" && find . \( -name '*.so' -o -name '*.json' \) -print0 | cpio -0pdm --quiet "$STAGE/plugins")
cp "$MODEL" "$STAGE/models/"

# Libraries resolved from outside the system library paths.
{
  ldd "$BUILD/zm-core"
  find "$BUILD/plugins" -name '*.so' -exec ldd {} \;
} 2>/dev/null | awk '/=> \// {print $3}' | grep -vE '^/(usr/)?lib|^/usr/local/cuda' | sort -u |
  while read -r lib; do cp -L "$lib" "$STAGE/lib/$(basename "$lib")"; done
# ONNX Runtime loads its execution providers by path next to libonnxruntime.
cp -L "$ORT"/libonnxruntime_providers_*.so "$STAGE/lib/"

patchelf --set-rpath "\$ORIGIN/lib:$CUDA_LIB" "$STAGE/zm-core"
find "$STAGE/plugins" -name '*.so' -exec patchelf --set-rpath "\$ORIGIN/../../lib:$CUDA_LIB" {} \;
for so in "$STAGE"/lib/*.so*; do patchelf --set-rpath "\$ORIGIN:$CUDA_LIB" "$so"; done

sudo -n rm -rf "$DEST.new"
sudo -n cp -a "$STAGE" "$DEST.new"
sudo -n chown -R root:root "$DEST.new" && sudo -n chmod -R a+rX "$DEST.new"
[ -d "$DEST" ] && sudo -n mv "$DEST" "$DEST.old.$(date +%s)"
sudo -n mv "$DEST.new" "$DEST"

missing=$( { ldd "$DEST/zm-core"; find "$DEST/plugins" -name '*.so' -exec ldd {} \; ; } 2>/dev/null | grep -c "not found" || true)
echo "installed to $DEST ($(du -sh "$DEST" | cut -f1)); unresolved libraries: $missing"
