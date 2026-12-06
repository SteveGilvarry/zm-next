#!/usr/bin/env bash
# Try several zmc motion settings on the same footage at once, to tune zmc
# against a reference (bench/compare/gate_sim.py --zmc-sweep scores the result
# against the moving-object seconds from a ZM_GATE_DUMP).
#
# The clips are joined and replayed once in real time through mediamtx. Each
# monitor named in SETS watches that stream with one full-frame Active zone and
# its own settings. Runs on the server with sudo; every monitor and zone it
# touches is saved first and restored on exit.
#
#   SETS="101:thr=40 102:blob=0.2,alarm=0.2 104:blend=12" \
#     bench/compare/run_zmc_sweep.sh ~/clips/frontgate/fg_*.mp4
#
# Keys (unset = the default shown):
#   thr     MinPixelThreshold                       25
#   alarm   MinAlarmPixels, % of the zone           0.05
#   filter  MinFilterPixels, % of the zone          0.05
#   blob    MinBlobPixels, % of the zone            0.05
#   fx      FilterX and FilterY                     3
#   blend   RefBlendPerc and AlarmRefBlendPerc      6
#   frames  AlarmFrameCount                         1
set -euo pipefail
[ $# -ge 1 ] || { echo "usage: SETS=\"mon:key=val,... ...\" $0 clip.mp4 [clip.mp4 ...]" >&2; exit 2; }
SETS="${SETS:?SETS is required, e.g. \"101:thr=40 102:blob=0.2\"}"
REPLAY="${REPLAY:-replay1}"
PORT="${PORT:-8654}"
URL="rtsp://127.0.0.1:$PORT/$REPLAY"
SERVICE="${SERVICE:-zm-api}"
MEDIAMTX="${MEDIAMTX:-$HOME/bench/mediamtx/mediamtx}"
LEAD="${LEAD:-60}"
WORK="${WORK:-$HOME/bench-agree/sweep-$(date +%Y%m%d-%H%M)}"
mkdir -p "$WORK"

sql() { sudo -n mariadb -N -B zm -e "$1"; }
dur() { ffprobe -v error -show_entries format=duration -of csv=p=0 "$1"; }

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

printf 'logLevel: warn\nrtspAddress: 127.0.0.1:%s\nrtspTransports: [tcp]\nrtmp: no\nhls: no\nwebrtc: no\nsrt: no\napi: no\npaths:\n  %s:\n' \
  "$PORT" "$REPLAY" > "$WORK/mediamtx.yml"

MONS="$(for s in $SETS; do echo -n "${s%%:*},"; done)"; MONS="${MONS%,}"
MCOLS="Capturing, Decoding, Analysing, Recording, Width, Height, RefBlendPerc, AlarmRefBlendPerc, AlarmFrameCount, Path"
ZCOLS="Type, Units, NumCoords, Area, MinPixelThreshold, MinAlarmPixels, MinFilterPixels, MinBlobPixels, FilterX, FilterY, Coords"
sql "SELECT Id, $MCOLS FROM Monitors WHERE Id IN ($MONS)" > "$WORK/monitors.saved.tsv"
sql "SELECT Id, $ZCOLS FROM Zones WHERE MonitorId IN ($MONS)" > "$WORK/zones.saved.tsv"
[ "$(wc -l < "$WORK/monitors.saved.tsv")" = "$(wc -w <<< "$SETS")" ] || { echo "a monitor in SETS does not exist" >&2; exit 1; }

PIDS=()
cleanup() {
  for p in "${PIDS[@]:-}"; do kill "$p" 2>/dev/null || true; done
  wait 2>/dev/null || true
  echo "restoring monitors $MONS and their zones"
  while IFS=$'\t' read -r id cap dec ana rec w h blend ablend frames path; do
    sql "UPDATE Monitors SET Capturing='$cap', Decoding='$dec', Analysing='$ana', Recording='$rec', Width=$w, Height=$h,
         RefBlendPerc=$blend, AlarmRefBlendPerc=$ablend, AlarmFrameCount=$frames, Path='$path' WHERE Id=$id"
  done < "$WORK/monitors.saved.tsv"
  while IFS=$'\t' read -r id type units n area thr alarm filter blob fx fy coords; do
    sql "UPDATE Zones SET Type='$type', Units='$units', NumCoords=$n, Area=$area, MinPixelThreshold=$thr,
         MinAlarmPixels=$alarm, MinFilterPixels=$filter, MinBlobPixels=$blob, FilterX=$fx, FilterY=$fy,
         Coords='$coords' WHERE Id=$id"
  done < "$WORK/zones.saved.tsv"
  sudo -n systemctl restart "$SERVICE"
}
trap cleanup EXIT

"$MEDIAMTX" "$WORK/mediamtx.yml" > "$WORK/mediamtx.log" 2>&1 &
PIDS+=($!)
sleep 1
kill -0 "${PIDS[0]}" || { echo "mediamtx did not start:"; cat "$WORK/mediamtx.log"; exit 1; }

: > "$WORK/sets.tsv"
for s in $SETS; do
  mon="${s%%:*}"
  thr=25 alarm=0.05 filter=0.05 blob=0.05 fx=3 blend=6 frames=1
  IFS=, read -ra kv <<< "${s#*:}"
  for pair in "${kv[@]}"; do
    case "${pair%%=*}" in
      thr|alarm|filter|blob|fx|blend|frames) printf -v "${pair%%=*}" '%s' "${pair#*=}" ;;
      *) echo "unknown key in SETS: $pair" >&2; exit 2 ;;
    esac
  done
  zone="$(sql "SELECT MIN(Id) FROM Zones WHERE MonitorId=$mon")"
  [ "$zone" != NULL ] || { echo "monitor $mon has no zone" >&2; exit 1; }
  sql "UPDATE Zones SET Type='Inactive' WHERE MonitorId=$mon AND Id<>$zone"
  sql "UPDATE Zones SET Type='Active', Units='Percent', NumCoords=4, Area=10000,
       Coords='0.00,0.00 100.00,0.00 100.00,100.00 0.00,100.00', MinPixelThreshold=$thr, MinAlarmPixels=$alarm,
       MinFilterPixels=$filter, MinBlobPixels=$blob, FilterX=$fx, FilterY=$fx WHERE Id=$zone"
  sql "UPDATE Monitors SET Capturing='Always', Decoding='Always', Analysing='Always', Recording='OnMotion',
       Width=$W, Height=$H, RefBlendPerc=$blend, AlarmRefBlendPerc=$blend, AlarmFrameCount=$frames, Path='$URL' WHERE Id=$mon"
  printf "%s\tthr=%s alarm=%s filter=%s blob=%s fx=%s blend=%s frames=%s\n" \
    "$mon" "$thr" "$alarm" "$filter" "$blob" "$fx" "$blend" "$frames" >> "$WORK/sets.tsv"
done
sudo -n systemctl restart "$SERVICE"
sleep 15

date +%s.%N > "$WORK/t0"
echo "replaying $(dur "$WORK/all.mp4") s from $(date)"
ffmpeg -nostdin -v error -re -i "$WORK/all.mp4" -c copy -an -f rtsp -rtsp_transport tcp "$URL" &
FFPID=$!
( while kill -0 "$FFPID" 2>/dev/null; do
    sleep 60
    sql "SELECT UNIX_TIMESTAMP(), MonitorId, CaptureFPS, AnalysisFPS FROM Monitor_Status WHERE MonitorId IN ($MONS)" >> "$WORK/status.tsv"
  done ) &
wait "$FFPID" || echo "ffmpeg exited with an error"
sleep 15   # let zmc close its last events

T0="$(cut -d. -f1 "$WORK/t0")"
for mon in ${MONS//,/ }; do
  sql "SELECT UNIX_TIMESTAMP(f.TimeStamp), f.EventId, f.FrameId, f.Score FROM Frames f JOIN Events e ON e.Id=f.EventId
       WHERE e.MonitorId=$mon AND f.Type='Alarm' AND f.TimeStamp >= FROM_UNIXTIME($T0) ORDER BY f.TimeStamp, f.FrameId" > "$WORK/zmc_alarm.$mon.tsv"
  echo "monitor $mon: $(wc -l < "$WORK/zmc_alarm.$mon.tsv") alarm frames"
done
echo "results in $WORK"
