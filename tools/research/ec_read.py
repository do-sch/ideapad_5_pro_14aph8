#!/usr/bin/env python3
"""Read the fan variables of the ITE EC (IdeaPad Pro 5 14APH8, EC 1.39). Read-only.

Access paths (verified on hardware):
  * physical 0xFE0B0000 + x  <->  EC XRAM 0x0000 + x (alias of 0x8000 + x)
  * only 0x8300-0x83FF (ACPI ERAM) and 0x8A00-0x8A3F (mailbox) are actually mapped
  * everything else through the mailbox, command 0x80 = read (like the ACPI method RDER):
      DAT0(0xA03) = address high (0x0-0xF), DAT1(0xA04) = low, NUMB(0xA02) = count 1..13,
      CMDB(0xA00) = 0x80  ->  EC clears CMDB, STAT(0xA01) = 0x80, data from 0xA03.
    Only the mailbox is written; nothing in the EC changes (read command only).
    The mailbox has no write command in this firmware, which is why the kernel
    module uses I2EC instead.

Needs root and a kernel without lockdown (/dev/mem), i.e. Secure Boot off.

  sudo python3 -I ec_read.py              # show once
  sudo python3 -I ec_read.py -w 1 --csv log.csv
  sudo python3 -I ec_read.py --dump       # hex dump of the mapped ranges
"""
import argparse, glob, mmap, os, sys, time

BASE = 0xFE0B0000
SIZE = 0x1000
MB = 0xA00          # mailbox: CMDB, STAT, NUMB, DAT0..
CMD_READ = 0x80

SENSORS = [  # mapped directly in the window (XRAM 0x83xx)
    (0x8307, "TCPU", "CPU temperature (table B)"),
    (0x8308, "TGPU", "GPU temperature"),
    (0x8309, "SEN1", "board sensor (table A)"),
    (0x830A, "SEN2", "Sensor 2"),
    (0x830C, "SEN3", "Sensor 3"),
    (0x830E, "SEN4", "Sensor 4"),
]
FANS = [  # via mailbox: (address, name, description, factor)
    (0x8111, "MODE",     "table set", 1),
    (0x8114, "MODE_PREV", "mode last applied", 1),
    (0x8721, "T_A",      "SEN1 averaged (16 samples)", 1),
    (0x8725, "T_B",      "TCPU for table B", 1),
    (0x8740, "MAX_A",    "max level A", 1),
    (0x8741, "MAX_B",    "max level B", 1),
    (0x8858, "LEVEL_A",  "level from table A", 1),
    (0x8859, "LEVEL_B",  "level from table B", 1),
    (0x8959, "LEVEL",    "level in use", 1),
    (0x8804, "TGT_RPM",  "target rpm", 100),
    (0x8720, "OVR_T_A",  "override temp A (0=off)", 1),
    (0x8724, "OVR_T_B",  "override temp B (0=off)", 1),
    (0x880C, "OVR_RPM",  "override rpm/100 (0=off)", 100),
    (0x8A26, "FAN_OFF",  "fan off flag", 1),
]
# contiguous read blocks for the mailbox (start, length)
BLOCKS = [(0x8111, 4), (0x8720, 6), (0x8740, 2), (0x8804, 9), (0x8858, 2), (0x8959, 1)]


def sysfs(path, default="?"):
    try:
        return open(path).read().strip()
    except OSError:
        return default


def hwmon_temp(name, label=None):
    for h in glob.glob("/sys/class/hwmon/hwmon*"):
        if sysfs(h + "/name") == name:
            for t in sorted(glob.glob(h + "/temp*_input")):
                lab = sysfs(t.replace("_input", "_label"), "")
                if label is None or lab == label:
                    return int(sysfs(t)) / 1000
    return None


def open_window():
    if os.geteuid() != 0:
        sys.exit("please run with sudo")
    lock = sysfs("/sys/kernel/security/lockdown", "")
    if lock and "[none]" not in lock:
        sys.exit(f"kernel lockdown active ({lock}), /dev/mem is blocked; "
                 "boot once with Secure Boot disabled")
    fd = os.open("/dev/mem", os.O_RDWR | os.O_SYNC)
    try:
        return mmap.mmap(fd, SIZE, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=BASE)
    except OSError as e:
        sys.exit(f"mmap of 0x{BASE:X} failed: {e}")


def win(m, xram):
    return m[xram & 0x0FFF]


def mb_read(m, xram, n):
    """Read n bytes (1..13) from an XRAM address with mailbox read command 0x80."""
    a = xram & 0x0FFF
    assert 1 <= n <= 13
    t = time.monotonic()
    while m[MB] != 0:                      # mailbox busy (e.g. used by ACPI)?
        if time.monotonic() - t > 0.5:
            raise TimeoutError("mailbox busy")
        time.sleep(0.002)
    m[MB + 3] = a >> 8
    m[MB + 4] = a & 0xFF
    m[MB + 2] = n
    m[MB] = CMD_READ
    t = time.monotonic()
    while m[MB] != 0:
        if time.monotonic() - t > 0.5:
            raise TimeoutError("EC does not respond")
        time.sleep(0.002)
    if m[MB + 1] != 0x80:
        raise IOError(f"EC reports error (STAT=0x{m[MB + 1]:02x})")
    return bytes(m[MB + 3:MB + 3 + n])


def read_fans(m):
    mem = {}
    for start, n in BLOCKS:
        for i, b in enumerate(mb_read(m, start, n)):
            mem[start + i] = b
    return mem


def sanity_check(m):
    tz = int(sysfs("/sys/class/thermal/thermal_zone0/temp", "0")) / 1000
    tcpu = win(m, 0x8307)
    if abs(tcpu - tz) > 3:
        sys.exit(f"window check failed: TCPU={tcpu}, acpitz={tz:.0f} degC")
    # mailbox check: TCPU via mailbox must match the window
    mbv = mb_read(m, 0x8307, 1)[0]
    if abs(mbv - win(m, 0x8307)) > 1:
        sys.exit(f"mailbox check failed: TCPU via mailbox={mbv}, window={win(m, 0x8307)}")
    return tcpu, tz


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-w", "--watch", type=float, help="interval in seconds")
    ap.add_argument("--csv", help="also append values to a CSV file")
    ap.add_argument("--dump", action="store_true", help="hex dump of the mapped ranges")
    a = ap.parse_args()

    m = open_window()
    if a.dump:
        for lo, hi in ((0x300, 0x400), (0xA00, 0xA40)):
            for off in range(lo, hi, 16):
                print(f"{0x8000 + off:04X}: " + " ".join(f"{b:02x}" for b in m[off:off + 16]))
        return
    tcpu, tz = sanity_check(m)
    print(f"check OK: TCPU={tcpu} degC = acpitz, mailbox returns the same.\n")

    names = [n for _, n, _ in SENSORS] + [n for _, n, _, _ in FANS]
    csvf = None
    if a.csv:
        new = not os.path.exists(a.csv)
        csvf = open(a.csv, "a")
        if new:
            csvf.write("time," + ",".join(names) + ",Tctl,fan_mode,profile,ac\n")

    while True:
        v = {n: win(m, adr) for adr, n, _ in SENSORS}
        try:
            mem = read_fans(m)
            for adr, n, _, f in FANS:
                v[n] = (mem[adr] if adr in mem else win(m, adr)) * f
        except (TimeoutError, IOError) as e:
            print("mailbox:", e)
            for _, n, _, _ in FANS:
                v[n] = ""
        tctl = hwmon_temp("k10temp", "Tctl")
        fm = sysfs("/sys/bus/platform/devices/VPC2004:00/fan_mode")
        prof = sysfs("/sys/firmware/acpi/platform_profile")
        ac = sysfs("/sys/class/power_supply/ACAD/online")
        if a.watch:
            print("\033[H\033[J", end="")
        print(time.strftime("%H:%M:%S"), f" Tctl={tctl} degC  fan_mode={fm}  profile={prof}  ac={ac}")
        for adr, n, d in SENSORS:
            print(f"  {adr:04X} {n:<9} {v[n]:>6}   {d}")
        for adr, n, d, _ in FANS:
            print(f"  {adr:04X} {n:<9} {v[n]:>6}   {d}")
        if csvf:
            csvf.write(time.strftime("%Y-%m-%d %H:%M:%S") + "," +
                       ",".join(str(v[n]) for n in names) + f",{tctl},{fm},{prof},{ac}\n")
            csvf.flush()
        if not a.watch:
            break
        time.sleep(a.watch)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
