#!/usr/bin/env bash
# Identical-input comparison: recorded clips replayed by mediamtx as local cameras
# (bench/compare/mediamtx-replay.yml), captured by the replay monitors (Id > 100),
# with the real cameras switched off for the run. Runs on the server with sudo.
#
#   ENGINE=zmc   MODE=capture bench/compare/run_replay.sh   # zmc under $SERVICE
#   ENGINE=zmc   MODE=motion  bench/compare/run_replay.sh
#   ENGINE=zmnext MODE=...    bench/compare/run_replay.sh   # UseZmNext=1 on replay monitors
#
# Saves every monitor's Capturing/Decoding/Analysing/Recording/UseZmNext and
# restores them on exit. Reports sample.py medians, events and (zmc) alarms.
set -euo pipefail
ENGINE="${ENGINE:-zmc}"
MODE="${MODE:-capture}"
SERVICE="${SERVICE:-zm-api}"
SETTLE="${SETTLE:-60}"
SAMPLE="${SAMPLE:-300}"
DECODING="${DECODING:-Always}"   # zmc Decoding for the replay monitors (None = record-only capture)
LABEL="${LABEL:-replay-$ENGINE-$MODE}"
OUT="${OUT:-$HOME/bench/results}"
DIR="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$OUT"
SAVED="$OUT/$LABEL.monitor-settings.tsv"

sql() { sudo -n mariadb -N -B zm -e "$1"; }

sql "SELECT Id, Capturing, Decoding, Analysing, Recording, UseZmNext FROM Monitors" > "$SAVED"
restore() {
  echo "restoring monitor settings from $SAVED"
  while IFS=$'\t' read -r id capturing decoding analysing recording usezmnext; do
    sql "UPDATE Monitors SET Capturing='$capturing', Decoding='$decoding', Analysing='$analysing',
         Recording='$recording', UseZmNext=$usezmnext WHERE Id=$id"
  done < "$SAVED"
  sudo -n systemctl restart "$SERVICE"
}
trap restore EXIT

case "$MODE" in
  capture) ANALYSING=None;   RECORDING=None ;;
  motion)  ANALYSING=Always; RECORDING=OnMotion ;;
  record)  ANALYSING=None;   RECORDING=Always ;;
  *) echo "MODE must be capture, motion or record" >&2; exit 2 ;;
esac
USEZMNEXT=0; [ "$ENGINE" = zmnext ] && USEZMNEXT=1

sql "UPDATE Monitors SET Capturing='None' WHERE Id <= 100"
sql "UPDATE Monitors SET Capturing='Always', Decoding='$DECODING', Analysing='$ANALYSING', Recording='$RECORDING',
     UseZmNext=$USEZMNEXT WHERE Id > 100"
sudo -n systemctl restart "$SERVICE"
echo "$LABEL: settling ${SETTLE}s"
sleep "$SETTLE"

START="$(sql "SELECT NOW()")"
declare -A LOGLINES
for log in /var/log/zm/zmc_m1??.log; do [ -f "$log" ] && LOGLINES[$log]=$(wc -l < "$log"); done
GPUPID=""
if command -v nvidia-smi >/dev/null; then
  nvidia-smi --query-gpu=utilization.gpu,utilization.decoder,memory.used --format=csv,noheader,nounits -l 5 \
    > "$OUT/$LABEL.gpu.csv" 2>/dev/null &
  GPUPID=$!
fi
sudo -n python3 "$DIR/sample.py" --interval 5 --duration "$SAMPLE" --label "$LABEL" --out "$OUT"
[ -n "$GPUPID" ] && kill "$GPUPID" 2>/dev/null
END="$(sql "SELECT NOW()")"

echo
echo "events started in the window ($START .. $END): monitor, events, alarm frames"
sql "SELECT MonitorId, COUNT(*), COALESCE(SUM(AlarmFrames),0) FROM Events
     WHERE MonitorId > 100 AND StartDateTime >= '$START' AND StartDateTime < '$END' GROUP BY MonitorId" \
  | tee "$OUT/$LABEL.events.tsv"
sql "SELECT MonitorId, Status, CaptureFPS, AnalysisFPS FROM Monitor_Status WHERE MonitorId > 100" | tee "$OUT/$LABEL.status.tsv"
if [ "$ENGINE" = zmc ]; then
  echo "alarms (zmc log 'Gone into alarm state'):"
  for log in /var/log/zm/zmc_m1??.log; do
    [ -f "$log" ] || continue
    printf "%s\t%s\n" "$(basename "$log" .log)" \
      "$(tail -n +"$((${LOGLINES[$log]:-0} + 1))" "$log" | grep -c "Gone into alarm state" || true)"
  done | tee "$OUT/$LABEL.alarms.tsv"
fi
if [ -s "$OUT/$LABEL.gpu.csv" ]; then
  echo "GPU median (util %, decoder %, memory MiB):"
  python3 -c "import sys,statistics; r=[[float(x) for x in l.split(',')] for l in open(sys.argv[1]) if l.strip()]; print(*[statistics.median(c) for c in zip(*r)])" "$OUT/$LABEL.gpu.csv"
fi
