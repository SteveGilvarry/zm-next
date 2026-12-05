#!/usr/bin/env bash
# Classic ZoneMinder motion analysis: server cost and events produced, no viewers.
# Runs on the server (needs sudo for the DB, zoneminder restart and sample.py).
#
# For the duration of the run every monitor is set to Decoding=Always (analysis
# needs decoded frames; "Ondemand" only decodes for viewers), Analysing=Always,
# Recording=OnMotion with its existing zones; the previous values are saved first
# and restored at the end (also on Ctrl+C).
#
# Reports alarms (zmc "Gone into alarm state" log lines) per monitor: with
# OnMotion one event spans many alarms until the section length, so event
# counts say little over a few minutes.
#
#   bench/compare/run_classic_motion.sh            # SETTLE=60 SAMPLE=300
#   SERVICE=zm-api LABEL=zmapi-motion-fullres bench/compare/run_classic_motion.sh   # under zm-api takeover
set -euo pipefail
SETTLE="${SETTLE:-60}"
SAMPLE="${SAMPLE:-300}"
SERVICE="${SERVICE:-zoneminder}"   # the unit that supervises zmc
LABEL="${LABEL:-classic-motion-fullres}"
OUT="${OUT:-$HOME/bench/results}"
DIR="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$OUT"
SAVED="$OUT/$LABEL.monitor-settings.tsv"

sql() { sudo -n mariadb -N -B zm -e "$1"; }

sql "SELECT Id, Decoding, Analysing, Recording FROM Monitors" > "$SAVED"
restore() {
  echo "restoring monitor settings from $SAVED"
  while IFS=$'\t' read -r id decoding analysing recording; do
    sql "UPDATE Monitors SET Decoding='$decoding', Analysing='$analysing', Recording='$recording' WHERE Id=$id"
  done < "$SAVED"
  sudo -n systemctl restart "$SERVICE"
}
trap restore EXIT

sql "UPDATE Monitors SET Decoding='Always', Analysing='Always', Recording='OnMotion'"
sudo -n systemctl restart "$SERVICE"
echo "motion on; settling ${SETTLE}s"
sleep "$SETTLE"

START="$(sql "SELECT NOW()")"
declare -A LOGLINES
for log in /var/log/zm/zmc_m*.log; do LOGLINES[$log]=$(wc -l < "$log"); done
sudo -n python3 "$DIR/sample.py" --interval 5 --duration "$SAMPLE" --label "$LABEL" --out "$OUT"
END="$(sql "SELECT NOW()")"

echo
echo "events started during the sample window ($START .. $END):"
sql "SELECT MonitorId, COUNT(*) AS events, ROUND(SUM(Length)) AS seconds, ROUND(AVG(AlarmFrames),1) AS avg_alarm_frames
     FROM Events WHERE StartDateTime >= '$START' AND StartDateTime < '$END' GROUP BY MonitorId" \
  | tee "$OUT/$LABEL.events.tsv"
sql "SELECT MonitorId, Status, CaptureFPS, AnalysisFPS FROM Monitor_Status" | tee "$OUT/$LABEL.status.tsv"
echo
echo "alarms during the sample window (monitor, alarms, log lines showing analysis fps > 0):"
for log in /var/log/zm/zmc_m*.log; do
  new=$(tail -n +"$((${LOGLINES[$log]:-0} + 1))" "$log")
  printf "%s\t%s\t%s\n" "$(basename "$log" .log)" "$(grep -c "Gone into alarm state" <<<"$new")" \
    "$(grep -cE "Analysing at [1-9]" <<<"$new")"
done | tee "$OUT/$LABEL.alarms.tsv"
