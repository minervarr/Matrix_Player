#!/usr/bin/env bash
# HCI-level evidence for a Bluetooth dropout, on the same clock as
# bt_stream_probe / matrix_player.log.
#
#   scripts/linux/bt-capture.sh <MAC> <seconds> [outdir]
#
# Writes <outdir>/btmon.snoop (open in Wireshark or `btmon -r`), and
# <outdir>/link.csv: once a second, RSSI and link quality as the controller
# reports them, stamped with the wall clock. Run it in one terminal and
# bt_stream_probe (or the app) in another; the timestamp of a gap in the probe's
# CSV is where to look in the trace. btmon needs privileges: it will sudo.
#
# Read-only: it listens, it never connects, disconnects or reconfigures.
set -euo pipefail
mac=${1:?usage: bt-capture.sh <MAC> <seconds> [outdir]}
secs=${2:?seconds}
out=${3:-bt-capture-$(date +%Y%m%d-%H%M%S)}
mkdir -p "$out"

echo "capturing $secs s -> $out"
sudo timeout "$secs" btmon -w "$out/btmon.snoop" >/dev/null 2>&1 &
mon=$!

echo "wall_s,rssi,link_quality" > "$out/link.csv"
end=$((SECONDS + secs))
while ((SECONDS < end)); do
    rssi=$(hcitool rssi "$mac" 2>/dev/null | awk '{print $NF}' || true)
    lq=$(hcitool lq "$mac" 2>/dev/null | awk '{print $NF}' || true)
    echo "$(date +%s.%N),${rssi:-},${lq:-}" >> "$out/link.csv"
    sleep 1
done
wait "$mon" 2>/dev/null || true

echo "done. Look for stalls in the controller's own words:"
echo "  btmon -r $out/btmon.snoop | grep -n -i -E 'Number of Completed|flush|disconnect|timeout|retrans'"
