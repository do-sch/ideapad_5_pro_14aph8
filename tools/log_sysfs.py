#!/usr/bin/env python3
"""Record the state of ideapad_pro5_14aph8 once per second as CSV. No root needed.

  python3 -I tools/log_sysfs.py run.csv [seconds]     (default 900 s)

Columns:
  time        wall clock time
  mode        ideapad_pro5_14aph8 mode (auto / quiet / manual)
  profile     /sys/firmware/acpi/platform_profile
  TCPU, SEN1  EC temperatures, degC
  Tctl        CPU control temperature from k10temp, degC
  vtemp       virtual temperature written by the module (0 = none)
  failsafe    1 while the failsafe is active
  ec_mode     EC table set (1 = performance, 3 = balanced, 5 = low-power)
  lvl1, lvl2  fan level selected by the EC
  target1/2   target speed, rpm
  rpm1, rpm2  measured speed, rpm
  forced      fixed speed set by the module, rpm (0 = none)
  mhz         mean effective clock of all CPU cores, MHz

Waits while the module is not loaded, so it can be reloaded during a recording.
"""
import glob
import re
import sys
import time

D = "/sys/devices/platform/ideapad_pro5_14aph8"


def rd(p):
    try:
        with open(p) as f:
            return f.read().strip()
    except OSError:
        return ""


def find_hwmon(name):
    return next((h for h in glob.glob("/sys/class/hwmon/hwmon*") if rd(h + "/name") == name), None)


def mhz():
    """Mean effective clock of all cores (amd-pstate reports it from APERF/MPERF)."""
    v = [int(rd(p) or 0) for p in glob.glob("/sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_cur_freq")]
    return round(sum(v) / len(v) / 1000) if v else ""


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    duration = float(sys.argv[2]) if len(sys.argv) > 2 else 900
    k10 = find_hwmon("k10temp")

    with open(out, "w") as f:
        f.write("time,mode,profile,TCPU,SEN1,Tctl,vtemp,failsafe,ec_mode,lvl1,lvl2,"
                "target1,target2,rpm1,rpm2,forced,mhz\n")
        t0 = time.time()
        while time.time() - t0 < duration:
            hw = find_hwmon("ideapad_pro5_14aph8")    # may disappear while the module is reloaded
            if not hw:
                time.sleep(1)
                continue
            st = dict(re.findall(r"(\w+)=([\d/]+)", rd(D + "/ec_state")))
            l1, l2 = st.get("level", "/").split("/")
            t1, t2 = st.get("target_rpm", "/").split("/")
            tctl = int(rd(k10 + "/temp1_input") or 0) / 1000 if k10 else ""
            row = (time.strftime("%H:%M:%S"), rd(D + "/mode"), rd("/sys/firmware/acpi/platform_profile"),
                   int(rd(hw + "/temp1_input") or 0) // 1000, int(rd(hw + "/temp2_input") or 0) // 1000,
                   tctl, rd(D + "/virtual_temp"), rd(D + "/failsafe"), st.get("ec_mode", ""),
                   l1, l2, t1, t2, rd(hw + "/fan1_input"), rd(hw + "/fan2_input"),
                   rd(D + "/forced_rpm"), mhz())
            f.write(",".join(str(x) for x in row) + "\n")
            f.flush()
            time.sleep(1)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
