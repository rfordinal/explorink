#!/bin/bash
# Repeat one BLE push until killed, one log block per attempt.
# T-2154 bench: runs beside loopgap_bench.py, which holds the serial port.
#   TOOLS=<parent repo>/tools pushloop.sh <BLE address from a scan> <file> <log>
# Kill it by PID when the bench ends; the push in flight finishes or is
# abandoned when the map screen closes.
ADDR=$1; FILE=$2; LOG=$3
: "${TOOLS:?set TOOLS to the parent repo's tools/ directory}"
i=0
while true; do
  i=$((i+1))
  echo "=== push $i $(date +%s.%N)" >> "$LOG"
  python3 "$TOOLS/blepush.py" --address "$ADDR" --chunk 244 "$FILE" t2154/push.bin >> "$LOG" 2>&1
  echo "=== exit $? $(date +%s.%N)" >> "$LOG"
  sleep 2
done
