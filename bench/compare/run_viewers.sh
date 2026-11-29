#!/usr/bin/env bash
# Live-view server cost at 0..N viewers of a camera grid, for one streaming mode.
# Run from a LAN machine other than the server. Needs `ssh $HOST` with sudo on the
# server, sample.py copied to ~/bench/compare/ there, and ZM_PASS in the environment.
#   ZM_PASS=... MODE=zms BASE=http://192.168.0.61/zm bench/compare/run_viewers.sh 0 1 4 8
#   ZM_PASS=... MODE=hls BASE=http://192.168.0.61:8080 bench/compare/run_viewers.sh 1 4 8
# TAG names the scenario in labels (e.g. classic, zmapi); SCALE/MAXFPS apply to zms only.
set -euo pipefail
HOST="${HOST:-warlock}"
MODE="${MODE:-zms}"
TAG="${TAG:-classic}"
BASE="${BASE:?e.g. http://192.168.0.61/zm}"
MONITORS="${MONITORS:-1,2,3,4}"
SCALE="${SCALE:-50}"
MAXFPS="${MAXFPS:-10}"
SETTLE="${SETTLE:-20}"
SAMPLE="${SAMPLE:-90}"
OUT="${OUT:-bench-results/$TAG-$MODE-$(date +%Y%m%d-%H%M)}"
: "${ZM_PASS:?set ZM_PASS}"
mkdir -p "$OUT"
DIR="$(cd "$(dirname "$0")" && pwd)"
for V in "$@"; do
  LABEL="$TAG-$MODE-v${V}"
  [ "$MODE" = zms ] && LABEL="$LABEL-s${SCALE}"
  echo "== $LABEL"
  if [ "$V" -gt 0 ]; then
    python3 "$DIR/viewers.py" "$MODE" --base "$BASE" --monitors "$MONITORS" --viewers "$V" \
      --duration $((SETTLE + SAMPLE + 5)) --scale "$SCALE" --maxfps "$MAXFPS" --json > "$OUT/$LABEL.viewers.json" &
    VPID=$!
    sleep "$SETTLE"
  fi
  ssh "$HOST" "sudo -n python3 ~/bench/compare/sample.py --interval 5 --duration $SAMPLE --label $LABEL --out ~/bench/results" \
    | tee "$OUT/$LABEL.sample.txt"
  [ "$V" -gt 0 ] && wait "$VPID" && cat "$OUT/$LABEL.viewers.json"
  scp -q "$HOST:bench/results/$LABEL.csv" "$OUT/"
  sleep 10
done
