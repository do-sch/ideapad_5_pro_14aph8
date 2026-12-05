#!/usr/bin/env bash
# Performance comparison in the "performance" profile:
# Lenovo's regulation (mode=auto) against ideapad_pro5_14aph8 (mode=quiet).
#
#   sudo tools/bench_compare.sh [seconds_per_run] [output_file]
#
# Runs auto -> quiet -> auto, so drift (room temperature, battery state) shows
# up as a difference between the two auto runs. Before each run it waits until
# the machine has cooled down. The load is `openssl speed` (SHA-256 on all
# threads); its throughput is the performance figure.
#
# To compare with the load curve, enable it first:
#   echo 1 | sudo tee /sys/devices/platform/ideapad_pro5_14aph8/load_curve
#
# Record temperatures and clocks in parallel with tools/log_sysfs.py.
set -euo pipefail
[[ $EUID -eq 0 ]] || { echo "please run with sudo"; exit 1; }

DURATION="${1:-180}"
OUT="${2:-bench_$(date +%Y%m%d_%H%M).txt}"
D=/sys/devices/platform/ideapad_pro5_14aph8
NPROC=$(nproc)

[[ -d $D ]] || { echo "module ideapad_pro5_14aph8 is not loaded"; exit 1; }
HW=$(dirname "$(grep -l '^ideapad_pro5_14aph8$' /sys/class/hwmon/hwmon*/name)")
AC=$(grep -l '^Mains$' /sys/class/power_supply/*/type | head -1 | xargs dirname)
[[ "$(cat "$AC/online")" == 1 ]] || { echo "please connect the power adapter"; exit 1; }

ORIG_MODE=$(cat $D/mode)
ORIG_PROFILE=$(cat /sys/firmware/acpi/platform_profile)
trap 'echo "$ORIG_MODE" > $D/mode; echo "$ORIG_PROFILE" > /sys/firmware/acpi/platform_profile' EXIT
echo performance > /sys/firmware/acpi/platform_profile

cool_down() {
  echo -n "  waiting for cool-down (TCPU <= 45 degC, SEN1 <= 45 degC, fan < 500 rpm) "
  local t s f
  for _ in $(seq 600); do
    t=$(( $(cat "$HW/temp1_input") / 1000 )); s=$(( $(cat "$HW/temp2_input") / 1000 ))
    f=$(cat "$HW/fan1_input")
    (( t <= 45 && s <= 45 && f < 500 )) && { echo " ok (TCPU $t, SEN1 $s)"; return; }
    echo -n "."; sleep 2
  done
  echo " timeout, starting anyway (TCPU $t, SEN1 $s, fan $f)"
}

run() {  # $1 = ideapad_pro5_14aph8 mode
  echo "== run: mode=$1, $DURATION s, $NPROC processes" | tee -a "$OUT"
  echo auto > $D/mode            # Lenovo's regulation while cooling down
  cool_down
  echo "$1" > $D/mode
  sleep 2
  local start result
  start=$(date +%T)
  result=$(openssl speed -seconds "$DURATION" -bytes 16384 -multi "$NPROC" -evp sha256 2>/dev/null | tail -1)
  echo "   $start-$(date +%T)  $result" | tee -a "$OUT"
}

echo "results in $OUT"
run auto
run quiet
run auto
echo "done."
