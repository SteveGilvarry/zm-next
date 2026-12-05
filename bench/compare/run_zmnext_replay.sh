#!/usr/bin/env bash
# zm-next side of the identical-input comparison: one zm-core worker per replayed
# camera (bench/compare/mediamtx-replay.yml), run directly from a build dir, with
# every ZoneMinder monitor's capture switched off for the run (restored on exit).
# Runs on the server with sudo.
#
#   TIER=capture     capture only (demux, no decode)                 ~ zmc capture, analysis off
#   TIER=record      capture + store, continuous 10-minute segments  ~ zmc Recording=Always, Decoding=None
#   TIER=cpu-motion  + FFmpeg software decode + motion_gate (CPU)    ~ zmc motion
#   TIER=nvdec-motion  NVDEC decode, frames downloaded + motion_gate (CPU)
#   TIER=cuda-detect decode_detect: NVDEC + GPU motion gate + YOLO on moving regions
#
#   TIER=cpu-motion BUILD=~/code/zm-next/build bench/compare/run_zmnext_replay.sh
set -euo pipefail
TIER="${TIER:-capture}"
BUILD="${BUILD:-$HOME/code/zm-next/build}"
MODEL="${MODEL:-$HOME/code/zm-next/bench/models/yolo26n.onnx}"
REC_ROOT="${REC_ROOT:-/home/steve/bench/zmn-rec}"   # TIER=record output; delete afterwards
SERVICE="${SERVICE:-zm-api}"
SETTLE="${SETTLE:-60}"
SAMPLE="${SAMPLE:-300}"
LABEL="${LABEL:-replay-zmnext-$TIER}"
OUT="${OUT:-$HOME/bench/results}"
DIR="$(cd "$(dirname "$0")" && pwd)"
WORK="$(mktemp -d /tmp/zmn-bench.XXXXXX)"
mkdir -p "$OUT"
SAVED="$OUT/$LABEL.monitor-settings.tsv"
export LD_LIBRARY_PATH="$HOME/vcpkg/installed/x64-linux-dynamic/lib:$HOME/onnxruntime-gpu/lib:/usr/local/cuda/lib64"

# id  width height (the recorded clips)
CAMERAS="101 3840 2160
102 1280 720
104 2688 1520"

sql() { sudo -n mariadb -N -B zm -e "$1"; }
PIDS=()
cleanup() {
  for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  echo "restoring monitor capture settings from $SAVED"
  while IFS=$'\t' read -r id capturing; do
    sql "UPDATE Monitors SET Capturing='$capturing' WHERE Id=$id"
  done < "$SAVED"
  sudo -n systemctl restart "$SERVICE"
  rm -rf "$WORK"
}
sql "SELECT Id, Capturing FROM Monitors" > "$SAVED"
trap cleanup EXIT
sql "UPDATE Monitors SET Capturing='None'"
sudo -n systemctl restart "$SERVICE"

pipeline() {  # id width height -> pipeline JSON
  local id=$1 w=$2 h=$3 child
  local motion="{\"id\":\"motion\",\"kind\":\"motion_gate\",\"cfg\":{\"frame_width\":$w,\"frame_height\":$h,\"downscale\":4,\"pixel_threshold\":20,\"min_changed_pixels\":80,\"cooldown_frames\":15,\"gate\":false},\"queue_depth\":4}"
  case "$TIER" in
    capture)      child="" ;;
    record)       child="{\"id\":\"store\",\"kind\":\"store\",\"cfg\":{\"mode\":\"continuous\",\"root\":\"$REC_ROOT\",\"monitor_id\":$id,\"max_secs\":600},\"queue_depth\":120}" ;;
    cpu-motion)   child="{\"id\":\"decode\",\"kind\":\"decode_ffmpeg\",\"cfg\":{\"output_format\":\"yuv420p\"},\"queue_depth\":8,\"children\":[$motion]}" ;;
    nvdec-motion) child="{\"id\":\"decode\",\"kind\":\"decode_ffmpeg\",\"cfg\":{\"output_format\":\"yuv420p\",\"hwaccel\":\"cuda\"},\"queue_depth\":8,\"children\":[$motion]}" ;;
    cuda-detect)  child="{\"id\":\"detect\",\"kind\":\"decode_detect\",\"cfg\":{\"model_path\":\"$MODEL\",\"hw\":\"cuda\",\"roi_motion\":true,\"conf_threshold\":0.35},\"queue_depth\":8}" ;;
    *) echo "unknown TIER $TIER" >&2; exit 2 ;;
  esac
  printf '{"plugins":[{"id":"capture","kind":"capture_rtsp_multi","cfg":{"streams":[{"stream_id":0,"url":"rtsp://127.0.0.1:8554/replay%s","transport":"tcp","max_retry_attempts":-1,"forward_audio":false}]},"queue_depth":32,"children":[%s]}]}' \
    "${id#10}" "$child"
}

SOCKS=()
cd "$BUILD"
while read -r id w h; do
  pipeline "$id" "$w" "$h" > "$WORK/$id.json"
  ./zm-core --pipeline "$WORK/$id.json" --socket "$WORK/$id.sock" --monitor-id "$id" > "$WORK/$id.log" 2>&1 &
  PIDS+=($!)
  SOCKS+=("$WORK/$id.sock")
done <<< "$CAMERAS"
echo "$LABEL: ${#PIDS[@]} workers; settling ${SETTLE}s"
sleep "$SETTLE"
for p in "${PIDS[@]}"; do kill -0 "$p" || { echo "a worker died during settle"; tail -20 "$WORK"/*.log; exit 1; }; done

nvidia-smi --query-gpu=utilization.gpu,utilization.decoder,memory.used --format=csv,noheader,nounits -l 5 \
  > "$OUT/$LABEL.gpu.csv" 2>/dev/null &
GPUPID=$!
python3 "$DIR/evcount.py" --duration "$SAMPLE" "${SOCKS[@]}" > "$OUT/$LABEL.events.jsonl" &
EVPID=$!
sudo -n python3 "$DIR/sample.py" --interval 5 --duration "$SAMPLE" --label "$LABEL" --out "$OUT"
wait "$EVPID" || true
kill "$GPUPID" 2>/dev/null || true
echo
echo "events per worker:"; cat "$OUT/$LABEL.events.jsonl"
echo "GPU (median util %, decoder %, memory MiB):"
python3 - "$OUT/$LABEL.gpu.csv" <<'PY'
import sys, statistics
rows = [[float(x) for x in l.split(",")] for l in open(sys.argv[1]) if l.strip()]
print(" ".join(str(statistics.median(c)) for c in zip(*rows)) if rows else "no samples")
PY
grep -h "stats (" "$WORK"/*.log | tail -3 || true
