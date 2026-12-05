#!/usr/bin/env bash
# Memory: ZoneMinder zmc vs zm-next zm-core on the same camera, same job.
#
# Linux only (reads /proc/<pid>/smaps_rollup). Runs on a box with ZoneMinder
# installed from packages and a zm-next build. It:
#   1. serves one looping 1080p H.264 clip as an RTSP camera (mediamtx + ffmpeg),
#   2. adds a temporary ZoneMinder monitor on that camera (capture always,
#      motion analysis always, record on motion, one full-frame Active zone),
#      runs zmc for it, samples memory, counts the events it made, removes it,
#   3. runs zm-core on the same camera doing the same job (record on motion:
#      capture -> store(event) + decode -> motion_gate), at full resolution and
#      at 720p, and optionally with YOLO on top,
#   4. prints one table.
#
# ZoneMinder must be stopped first (systemctl stop zoneminder) so zmdc doesn't
# start its own zmc for the test monitor. Run as root (or a user that can read
# zm.conf, reach the DB and sudo -u the web user).
#
# Env (all optional):
#   DURATION=180        seconds sampled per run, after WARMUP
#   WARMUP=30           seconds before sampling starts
#   CLIP=path.mp4       1080p25 H.264 clip; default generates a moving test pattern
#   ZMNEXT_BUILD=...    zm-next build dir (default: <repo>/build)
#   ZM_CONF=/etc/zm/zm.conf
#   ZM_WEB_USER=www-data
#   MODEL=yolo26n.onnx  also run a detect variant
#   ASSERT=1            exit 1 if zm-core (1080p parity) median PSS > zmc median PSS
#
# Metrics, per sample: Pss (proportional share of every page, the fairest single
# number), USS (Private_Clean + Private_Dirty: what killing the process frees),
# Rss, and the process's shared-memory segment size in /dev/shm (zmc's
# zm.mmap.<id>; zm-core has none), reported separately because Pss only
# counts the pages actually touched.

set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
DURATION="${DURATION:-180}"
WARMUP="${WARMUP:-30}"
ZMNEXT_BUILD="${ZMNEXT_BUILD:-$REPO/build}"
ZM_CONF="${ZM_CONF:-/etc/zm/zm.conf}"
ZM_WEB_USER="${ZM_WEB_USER:-www-data}"
MODEL="${MODEL:-}"
ASSERT="${ASSERT:-0}"
WORK="$(mktemp -d /tmp/zm-membench.XXXXXX)"
RTSP_URL="rtsp://127.0.0.1:8554/cam"
RESULTS="$WORK/results.tsv"
MONITOR_ID=""

die() { echo "error: $*" >&2; exit 1; }
log() { echo "[$(date +%H:%M:%S)] $*" >&2; }

[ "$(uname -s)" = Linux ] || die "Linux only (needs /proc/<pid>/smaps_rollup)"
for bin in ffmpeg mediamtx mysql; do command -v "$bin" >/dev/null || die "missing $bin"; done
ZMC="$(command -v zmc || true)"; [ -n "$ZMC" ] || ZMC=/usr/bin/zmc
[ -x "$ZMC" ] || die "zmc not found"
[ -x "$ZMNEXT_BUILD/zm-core" ] || die "zm-core not found in $ZMNEXT_BUILD"
pgrep -f 'zmdc\.pl' >/dev/null && die "ZoneMinder is running; stop it first (systemctl stop zoneminder)"

# --- DB credentials from zm.conf (+ conf.d overrides) -------------------------
zmconf() {
    local key="$1" val=""
    for f in "$ZM_CONF" "$(dirname "$ZM_CONF")"/conf.d/*.conf; do
        [ -f "$f" ] || continue
        local v; v="$(grep -E "^${key}=" "$f" | tail -1 | cut -d= -f2- || true)"
        [ -n "$v" ] && val="$v"
    done
    echo "$val"
}
DB_HOST="$(zmconf ZM_DB_HOST)"; DB_NAME="$(zmconf ZM_DB_NAME)"
DB_USER="$(zmconf ZM_DB_USER)"; DB_PASS="$(zmconf ZM_DB_PASS)"
SQL() { mysql -h"${DB_HOST:-localhost}" -u"$DB_USER" -p"$DB_PASS" -N -B "$DB_NAME" -e "$1"; }
SQL "SELECT 1" >/dev/null || die "cannot reach the ZoneMinder database"

cleanup() {
    set +e
    [ -n "${ZMC_PID:-}" ] && kill "$ZMC_PID" 2>/dev/null
    [ -n "${CORE_PID:-}" ] && kill -INT "$CORE_PID" 2>/dev/null
    [ -n "${PUSH_PID:-}" ] && kill "$PUSH_PID" 2>/dev/null
    [ -n "${MTX_PID:-}" ] && kill "$MTX_PID" 2>/dev/null
    if [ -n "$MONITOR_ID" ]; then
        # StorageId 0 is the default storage, which lives at ZM_DIR_EVENTS.
        local evdir; evdir="$(zmconf ZM_DIR_EVENTS)"
        SQL "DELETE FROM Events WHERE MonitorId=$MONITOR_ID; DELETE FROM Zones WHERE MonitorId=$MONITOR_ID; DELETE FROM Monitor_Status WHERE MonitorId=$MONITOR_ID; DELETE FROM Monitors WHERE Id=$MONITOR_ID;"
        [ -n "$evdir" ] && rm -rf "${evdir:?}/$MONITOR_ID"
        rm -f /dev/shm/zm.mmap."$MONITOR_ID"
        log "removed test monitor $MONITOR_ID"
    fi
    log "logs and samples kept in $WORK"
}
trap cleanup EXIT

# --- camera -----------------------------------------------------------------
if [ -z "${CLIP:-}" ]; then
    CLIP="$WORK/cam1080.mp4"
    log "generating a 60 s 1080p25 moving test pattern"
    ffmpeg -v error -y -f lavfi -i "testsrc2=size=1920x1080:rate=25,drawbox=x='mod(t*300,1920)':y=400:w=240:h=240:color=white@1:t=fill" \
        -t 60 -c:v libx264 -preset veryfast -g 50 -bf 0 -pix_fmt yuv420p "$CLIP"
fi
cat > "$WORK/mediamtx.yml" <<EOF
logLevel: warn
rtspAddress: :8554
rtmp: no
hls: no
webrtc: no
srt: no
paths:
  cam:
EOF
mediamtx "$WORK/mediamtx.yml" > "$WORK/mediamtx.log" 2>&1 & MTX_PID=$!
sleep 2
ffmpeg -v error -re -stream_loop -1 -i "$CLIP" -c copy -f rtsp -rtsp_transport tcp "$RTSP_URL" > "$WORK/pusher.log" 2>&1 & PUSH_PID=$!
sleep 4
ffprobe -v error -rtsp_transport tcp -show_entries stream=width,height -of csv=p=0 "$RTSP_URL" >/dev/null || die "RTSP camera did not come up"

# --- sampling -----------------------------------------------------------------
# sample <label> <pid> <shm-glob>  -> appends one TSV row per sample
sample() {
    local label="$1" pid="$2" shmglob="$3" end=$((SECONDS + DURATION))
    sleep "$WARMUP"
    while [ $SECONDS -lt $end ] && kill -0 "$pid" 2>/dev/null; do
        # Sum the process and its children (zm-core is one process; zmc too).
        local rss pss priv shm cpu
        read -r rss pss priv < <(awk '/^Rss:/{r=$2} /^Pss:/{p=$2} /^Private_(Clean|Dirty):/{u+=$2} END{print r, p, u}' "/proc/$pid/smaps_rollup")
        # shellcheck disable=SC2086
        shm=$(du -kc $shmglob 2>/dev/null | tail -1 | cut -f1); shm=${shm:-0}
        cpu=$(ps -o %cpu= -p "$pid" | tr -d ' ')
        printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$label" "$rss" "$pss" "$priv" "$shm" "$cpu" >> "$RESULTS"
        sleep 5
    done
    kill -0 "$pid" 2>/dev/null || die "$label exited during sampling; see $WORK"
}

# --- 1. zmc -------------------------------------------------------------------
log "adding test monitor"
SQL "INSERT INTO Monitors (Name, Type, \`Function\`, Capturing, Analysing, Recording, Decoding, Enabled,
        Method, Path, Width, Height, Colours, ImageBufferCount, PreEventCount, PostEventCount, StorageId)
     VALUES ('zm-membench', 'Ffmpeg', 'Modect', 'Always', 'Always', 'OnMotion', 'Always', 1,
        'TCP', '$RTSP_URL', 1920, 1080, 4, 3, 10, 10, 0)"
MONITOR_ID="$(SQL "SELECT MAX(Id) FROM Monitors WHERE Name='zm-membench'")"
SQL "INSERT INTO Zones (MonitorId, Name, Type, Units, NumCoords, Coords, Area, AlarmRGB, CheckMethod,
        MinPixelThreshold, MinAlarmPixels, MaxAlarmPixels, FilterX, FilterY, MinFilterPixels, MaxFilterPixels,
        MinBlobPixels, MaxBlobPixels, MinBlobs, MaxBlobs)
     VALUES ($MONITOR_ID, 'All', 'Active', 'Pixels', 4, '0,0 1919,0 1919,1079 0,1079', 2073600, 16711680, 'Blobs',
        25, 62208, 1555200, 3, 3, 51840, 1555200, 20736, 1555200, 1, 0)"
log "running zmc -m $MONITOR_ID as $ZM_WEB_USER"
sudo -u "$ZM_WEB_USER" "$ZMC" -m "$MONITOR_ID" > "$WORK/zmc.log" 2>&1 & ZMC_PID=$!
sleep 3
ZMC_PID="$(pgrep -f "zmc -m $MONITOR_ID" | head -1)"
[ -n "$ZMC_PID" ] || die "zmc did not start; see $WORK/zmc.log"
sample "zmc (1080p, Modect, record on motion)" "$ZMC_PID" "/dev/shm/zm.mmap.$MONITOR_ID"
ZMA_RUNNING="$(pgrep -fc "zma -m $MONITOR_ID" || true)"
ZMC_EVENTS="$(SQL "SELECT COUNT(*) FROM Events WHERE MonitorId=$MONITOR_ID")"
kill "$ZMC_PID"; wait 2>/dev/null || true; ZMC_PID=""

# --- 2. zm-core ----------------------------------------------------------------
# write_pipeline <file> <decode-scale> <with-detect>
write_pipeline() {
    local out="$1" scale="$2" detect="$3" w=1920 h=1080 fmt=gray
    [ "$scale" = 720p ] && { w=1280; h=720; }
    [ "$detect" = 1 ] && fmt=rgb24
    local detect_node=""
    if [ "$detect" = 1 ]; then
        detect_node=", \"children\": [ { \"id\": \"detect\", \"kind\": \"detect_onnx\", \"queue_depth\": 2,
            \"cfg\": { \"model_path\": \"$MODEL\", \"input_size\": 640, \"conf_threshold\": 0.3,
                       \"frame_width\": $w, \"frame_height\": $h, \"ep\": \"cpu\" } } ]"
    fi
    cat > "$out" <<EOF
{ "name": "membench", "root": true,
  "plugins": [
    { "id": "capture", "kind": "capture_rtsp_multi", "queue_depth": 32,
      "cfg": { "streams": [ { "stream_id": 0, "url": "$RTSP_URL", "transport": "tcp", "max_retry_attempts": -1 } ] },
      "children": [
        { "id": "record", "kind": "store", "queue_depth": 120,
          "cfg": { "mode": "event", "root": "$WORK/clips", "monitor_id": 90, "trigger_types": ["motion"],
                   "pre_roll_sec": 2, "post_roll_sec": 5 } },
        { "id": "decode", "kind": "decode_ffmpeg", "queue_depth": 4,
          "cfg": { "output_format": "$fmt", "scale": "$scale" },
          "children": [
            { "id": "motion", "kind": "motion_gate", "queue_depth": 4,
              "cfg": { "frame_width": $w, "frame_height": $h, "gate": $([ "$detect" = 1 ] && echo true || echo false) }
              $detect_node }
          ] }
      ] }
  ] }
EOF
}

run_core() {
    local label="$1" scale="$2" detect="$3" id="$4"
    local pl="$WORK/pipeline_$id.json"
    write_pipeline "$pl" "$scale" "$detect"
    rm -rf "$WORK/clips"; mkdir -p "$WORK/clips"
    log "running zm-core: $label"
    ( cd "$ZMNEXT_BUILD" && exec ./zm-core --pipeline "$pl" --socket "$WORK/core_$id.sock" --monitor-id "9$id" ) \
        > "$WORK/core_$id.log" 2>&1 & CORE_PID=$!
    sleep 3
    sample "$label" "$CORE_PID" ""
    kill -INT "$CORE_PID"; wait "$CORE_PID" 2>/dev/null || true; CORE_PID=""
    find "$WORK/clips" -type f -name '*.mp4' | wc -l | tr -d ' ' > "$WORK/work_$id.txt"
}

run_core "zm-core (1080p, motion gate, record on motion)" orig 0 1
run_core "zm-core (720p, motion gate, record on motion)" 720p 0 2
[ -n "$MODEL" ] && run_core "zm-core (720p, motion gate + YOLO CPU, record on motion)" 720p 1 3

# --- report -------------------------------------------------------------------
median() { sort -n | awk '{a[NR]=$1} END{ if (NR==0) print 0; else if (NR%2) print a[(NR+1)/2]; else print int((a[NR/2]+a[NR/2+1])/2) }'; }
report_row() {
    local label="$1" extra="$2"
    local rows; rows="$(awk -F'\t' -v l="$label" '$1==l' "$RESULTS")"
    local pss uss rss shm cpu maxpss
    pss=$(echo "$rows" | cut -f3 | median); maxpss=$(echo "$rows" | cut -f3 | sort -n | tail -1)
    uss=$(echo "$rows" | cut -f4 | median); rss=$(echo "$rows" | cut -f2 | median)
    shm=$(echo "$rows" | cut -f5 | median); cpu=$(echo "$rows" | cut -f6 | awk '{s+=$1} END{printf "%.0f", (NR?s/NR:0)}')
    printf '| %s | %d | %d | %d | %d | %d | %s%% | %s |\n' "$label" $((pss/1024)) $((maxpss/1024)) $((uss/1024)) $((rss/1024)) $((shm/1024)) "$cpu" "$extra"
}

echo
echo "Memory over ${DURATION}s after ${WARMUP}s warm-up, MiB. Same RTSP camera: $(ffprobe -v error -rtsp_transport tcp -show_entries stream=width,height,r_frame_rate -of csv=p=0 "$RTSP_URL" 2>/dev/null | head -1)"
echo "ZoneMinder: $("$ZMC" --version 2>/dev/null | head -1)  zm-next: $(git -C "$REPO" rev-parse --short HEAD 2>/dev/null)  kernel: $(uname -r)"
echo
echo "| Process | PSS median | PSS max | USS median | RSS median | /dev/shm segment | CPU avg | Work done |"
echo "|---|---|---|---|---|---|---|---|"
report_row "zmc (1080p, Modect, record on motion)" "$ZMC_EVENTS events; zma processes: $ZMA_RUNNING"
for id in 1 2 3; do
    [ -f "$WORK/work_$id.txt" ] || continue
    read -r clips < "$WORK/work_$id.txt"
    label="$(awk -F'\t' -v n="$id" 'BEGIN{split("zm-core (1080p, motion gate, record on motion)|zm-core (720p, motion gate, record on motion)|zm-core (720p, motion gate + YOLO CPU, record on motion)", L, "|"); print L[n]}')"
    report_row "$label" "$clips clips"
done
echo
echo "Raw samples: $RESULTS"

if [ "$ASSERT" = 1 ]; then
    zmc_pss=$(awk -F'\t' '$1 ~ /^zmc/' "$RESULTS" | cut -f3 | median)
    core_pss=$(awk -F'\t' '$1 ~ /^zm-core \(1080p/' "$RESULTS" | cut -f3 | median)
    if [ "$core_pss" -gt "$zmc_pss" ]; then
        echo "FAIL: zm-core 1080p median PSS ${core_pss} KiB > zmc ${zmc_pss} KiB" >&2
        exit 1
    fi
    echo "PASS: zm-core 1080p median PSS ${core_pss} KiB <= zmc ${zmc_pss} KiB"
fi
