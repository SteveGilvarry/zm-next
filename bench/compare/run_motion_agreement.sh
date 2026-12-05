#!/usr/bin/env bash
# Motion agreement between zmc and zm-next on identical input. The clips are
# joined into one stream, replayed once in real time through mediamtx, and
# watched at the same moment by zmc (a replay monitor with Analysing=Always and
# one full-frame Active zone) and by one zm-core worker per gate setting
# (decode_detect, motion_events). Both sides are logged against the wall clock,
# so no timestamp alignment is needed. Runs on the server with sudo; takes the
# length of the clips plus about two minutes.
#
#   bench/compare/run_motion_agreement.sh ~/clips/frontgate/fg_*.mp4
#   VARIANTS="default:0:0 zm:25:65" bench/compare/run_motion_agreement.sh clip.mp4
#
# VARIANTS is name:pixel_threshold:min_cells per worker (0 = backend default).
# The monitor's and its zones' settings are saved first and restored on exit.
# Results land in $WORK; bench/compare/agree.py turns them into a table.
set -euo pipefail
[ $# -ge 1 ] || { echo "usage: $0 clip.mp4 [clip.mp4 ...]" >&2; exit 2; }
MON="${MON:-101}"
REPLAY="${REPLAY:-replay1}"
PORT="${PORT:-8654}"            # not 8554: ZoneMinder's zm_rtsp_server may hold that
URL="rtsp://127.0.0.1:$PORT/$REPLAY"
SERVICE="${SERVICE:-zm-api}"
BUILD="${BUILD:-$HOME/code/zm-next/build}"
MODEL="${MODEL:-$HOME/code/zm-next/bench/models/yolo26n.onnx}"
HW="${HW:-cuda}"
MEDIAMTX="${MEDIAMTX:-$HOME/bench/mediamtx/mediamtx}"
VARIANTS="${VARIANTS:-default:0:0 c32:25:32 c65:25:65 c130:25:130 t15c65:15:65 t40c65:40:65}"
LEAD="${LEAD:-60}"          # seconds of lead-in before the first clip, not scored
ZONE_THRESHOLD="${ZONE_THRESHOLD:-25}"
WORK="${WORK:-$HOME/bench-agree/run-$(date +%Y%m%d-%H%M)}"
DIR="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$WORK/ev"
export LD_LIBRARY_PATH="$HOME/vcpkg/installed/x64-linux-dynamic/lib:$HOME/onnxruntime-gpu/lib:/usr/local/cuda/lib64"

sql() { sudo -n mariadb -N -B zm -e "$1"; }
dur() { ffprobe -v error -show_entries format=duration -of csv=p=0 "$1"; }

# One stream: a lead-in cut from the end of the last clip, then every clip.
last="${!#}"
ffmpeg -nostdin -v error -y -ss "$(python3 -c "print(max(0, $(dur "$last") - $LEAD))")" -i "$last" -c copy -an "$WORK/lead.mp4"
: > "$WORK/list.txt"; : > "$WORK/clips.tsv"
echo "file '$WORK/lead.mp4'" >> "$WORK/list.txt"
offset="$(dur "$WORK/lead.mp4")"
for clip in "$@"; do
  clip="$(readlink -f "$clip")"
  echo "file '$clip'" >> "$WORK/list.txt"
  d="$(dur "$clip")"
  printf "%s\t%s\t%s\n" "$(basename "$clip" .mp4)" "$offset" "$d" >> "$WORK/clips.tsv"
  offset="$(python3 -c "print($offset + $d)")"
done
ffmpeg -nostdin -v error -y -f concat -safe 0 -i "$WORK/list.txt" -c copy -an "$WORK/all.mp4"
IFS=x read -r W H < <(ffprobe -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0:s=x "$WORK/all.mp4")

cat > "$WORK/mediamtx.yml" <<YML
logLevel: warn
rtspAddress: 127.0.0.1:$PORT
rtspTransports: [tcp]
rtmp: no
hls: no
webrtc: no
srt: no
api: no
paths:
  $REPLAY:
YML

PIDS=()
sql "SELECT Capturing, Decoding, Analysing, Recording, Width, Height, Path FROM Monitors WHERE Id=$MON" > "$WORK/monitor.saved.tsv"
sql "SELECT Id, Type, Units, NumCoords, Coords, Area, MinPixelThreshold FROM Zones WHERE MonitorId=$MON" > "$WORK/zones.saved.tsv"
cleanup() {
  for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  echo "restoring monitor $MON and its zones"
  IFS=$'\t' read -r capturing decoding analysing recording width height path < "$WORK/monitor.saved.tsv"
  sql "UPDATE Monitors SET Capturing='$capturing', Decoding='$decoding', Analysing='$analysing',
       Recording='$recording', Width=$width, Height=$height, Path='$path' WHERE Id=$MON"
  while IFS=$'\t' read -r id type units n coords area thr; do
    sql "UPDATE Zones SET Type='$type', Units='$units', NumCoords=$n, Coords='$coords', Area=$area,
         MinPixelThreshold=$thr WHERE Id=$id"
  done < "$WORK/zones.saved.tsv"
  sudo -n systemctl restart "$SERVICE"
}
trap cleanup EXIT

"$MEDIAMTX" "$WORK/mediamtx.yml" > "$WORK/mediamtx.log" 2>&1 &
PIDS+=($!)
sleep 1
kill -0 "${PIDS[0]}" || { echo "mediamtx did not start:"; cat "$WORK/mediamtx.log"; exit 1; }

# zmc: the first zone becomes one full-frame Active zone; any others go Inactive
# for the run so they cannot change the result.
first_zone="$(cut -f1 "$WORK/zones.saved.tsv" | head -1)"
[ -n "$first_zone" ] || { echo "monitor $MON has no zone" >&2; exit 1; }
sql "UPDATE Zones SET Type='Inactive' WHERE MonitorId=$MON AND Id<>$first_zone"
sql "UPDATE Zones SET Type='Active', Units='Percent', NumCoords=4,
     Coords='0.00,0.00 100.00,0.00 100.00,100.00 0.00,100.00', Area=10000,
     MinPixelThreshold=$ZONE_THRESHOLD WHERE Id=$first_zone"
sql "UPDATE Monitors SET Capturing='Always', Decoding='Always', Analysing='Always', Recording='OnMotion',
     Width=$W, Height=$H, Path='$URL' WHERE Id=$MON"
sql "SELECT * FROM Zones WHERE MonitorId=$MON\G" > "$WORK/zones.used.txt"
sudo -n systemctl restart "$SERVICE"

# zm-next: one worker per variant on the same stream, same zone.
SOCKS=()
cd "$BUILD"
for v in $VARIANTS; do
  IFS=: read -r name thr cells <<< "$v"
  cat > "$WORK/$name.json" <<JSON
{"plugins":[{"id":"capture","kind":"capture_rtsp_multi","cfg":{"streams":[{"stream_id":0,
 "url":"$URL","transport":"tcp","max_retry_attempts":-1,"forward_audio":false}]},
 "queue_depth":32,"children":[{"id":"detect","kind":"decode_detect","cfg":{"model_path":"$MODEL","hw":"$HW",
 "roi_motion":true,"motion_events":true,"conf_threshold":0.35,
 "motion":{"pixel_threshold":$thr,"min_cells":$cells},
 "zones":[{"name":"All","type":"Active","units":"percent","min_pixel_threshold":$ZONE_THRESHOLD,
           "points":[[0,0],[100,0],[100,100],[0,100]]}]},"queue_depth":8}]}]}
JSON
  ./zm-core --pipeline "$WORK/$name.json" --socket "$WORK/$name.sock" --monitor-id "$MON" > "$WORK/$name.log" 2>&1 &
  PIDS+=($!)
  SOCKS+=("$WORK/$name.sock")
done
sleep 15
python3 "$DIR/evcount.py" --duration 86400 --log "$WORK/ev" "${SOCKS[@]}" > "$WORK/evcount.jsonl" &
EVPID=$!

date +%s.%N > "$WORK/t0"
echo "replaying $(dur "$WORK/all.mp4") s from $(date)"
ffmpeg -nostdin -v error -re -i "$WORK/all.mp4" -c copy -an -f rtsp -rtsp_transport tcp "$URL" &
FFPID=$!
sleep "$LEAD"
sql "SELECT NOW(), Status, CaptureFPS, AnalysisFPS FROM Monitor_Status WHERE MonitorId=$MON" | tee "$WORK/status.start.tsv"
( while kill -0 "$FFPID" 2>/dev/null; do
    sql "SELECT UNIX_TIMESTAMP(), CaptureFPS, AnalysisFPS FROM Monitor_Status WHERE MonitorId=$MON" >> "$WORK/status.tsv"
    sleep 30
  done ) &
wait "$FFPID" || echo "ffmpeg exited with an error"
date +%s.%N > "$WORK/t1"
sleep 15   # let zmc close its last event
kill -TERM "$EVPID" 2>/dev/null || true; wait "$EVPID" 2>/dev/null || true

T0="$(cut -d. -f1 "$WORK/t0")"
sql "SELECT UNIX_TIMESTAMP(f.TimeStamp), f.EventId, f.FrameId, f.Score, f.Delta FROM Frames f JOIN Events e ON e.Id=f.EventId
     WHERE e.MonitorId=$MON AND f.Type='Alarm' AND f.TimeStamp >= FROM_UNIXTIME($T0) ORDER BY f.TimeStamp, f.FrameId" > "$WORK/zmc_alarm.tsv"
sql "SELECT Id, UNIX_TIMESTAMP(StartDateTime), UNIX_TIMESTAMP(EndDateTime), Frames, AlarmFrames, MaxScore, Cause FROM Events
     WHERE MonitorId=$MON AND StartDateTime >= FROM_UNIXTIME($T0)" > "$WORK/zmc_events.tsv"
grep -h "stats (" "$WORK"/*.log | tail -n "$(wc -w <<< "$VARIANTS")" > "$WORK/zmnext_stats.txt" || true
echo "zmc alarm frames: $(wc -l < "$WORK/zmc_alarm.tsv"), events: $(wc -l < "$WORK/zmc_events.tsv")"
echo "results in $WORK"
