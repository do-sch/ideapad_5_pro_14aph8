#!/usr/bin/env python3
"""Find out how I2EC on the IT5571 (SuperIO 0x4E) is addressed. Read-only.

Compares the first 16 bytes of the ACPI ERAM window (0xFE0B0300 = XRAM 0x8300)
with I2EC reads at several base addresses and register orders. Only the
address/index registers are written; the old I2EC address is restored at the end.

Result on EC 1.39: depth-2 0x11 = address high, 0x10 = address low, 0x12 = data,
and the I2EC address is the XRAM address minus 0x8000 (16/16 matches at 0x0300).
I2EC 0x8300 returns unrelated data.

Needs root and a kernel without lockdown, i.e. Secure Boot off.
  sudo python3 -I i2ec_probe.py
"""
import mmap
import os
import sys

if os.geteuid() != 0:
    sys.exit("please run with sudo")
BASE = 0x4E
pfd = os.open("/dev/port", os.O_RDWR)


def outb(p, v): os.pwrite(pfd, bytes([v]), p)
def inb(p): return os.pread(pfd, 1, p)[0]
def sio_w(r, v): outb(BASE, r); outb(BASE + 1, v)
def sio_r(r): outb(BASE, r); return inb(BASE + 1)
def d2_w(r, v): sio_w(0x2E, r); sio_w(0x2F, v)
def d2_r(r): sio_w(0x2E, r); return sio_r(0x2F)


fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
win = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ, offset=0xFE0B0000)
ref = bytes(win[0x300:0x310])
print("window 0x8300:", ref.hex(" "))
print("chip ID:", hex(sio_r(0x20) << 8 | sio_r(0x21)))

old = {r: d2_r(r) for r in (0x10, 0x11, 0x12)}
print("depth-2 before:", " ".join(f"{r:02x}={v:02x}" for r, v in old.items()))


def read(addr, hi_reg, lo_reg, hi_first=True):
    out = []
    for a in range(addr, addr + 16):
        if hi_first:
            d2_w(hi_reg, a >> 8); d2_w(lo_reg, a & 0xFF)
        else:
            d2_w(lo_reg, a & 0xFF); d2_w(hi_reg, a >> 8)
        out.append(d2_r(0x12))
    return bytes(out)


# latch test: read back a written address
d2_w(0x11, 0x83); d2_w(0x10, 0x07)
print("latch test (0x11<-83, 0x10<-07) -> read 0x10/0x11:", f"{d2_r(0x10):02x} {d2_r(0x11):02x}")

tests = []
for addr in (0x8300, 0x0300, 0xC300):
    for hi, lo, name in ((0x11, 0x10, "hi=0x11 lo=0x10"), (0x10, 0x11, "hi=0x10 lo=0x11")):
        for hf in (True, False):
            tests.append((addr, hi, lo, hf, f"{addr:04X} {name} {'hi first' if hf else 'lo first'}"))
for addr, hi, lo, hf, name in tests:
    r = read(addr, hi, lo, hf)
    same = sum(1 for a, b in zip(r, ref) if abs(a - b) <= 1)
    print(f"{name:32s}: {r.hex(' ')}   matches {same}/16")

for r, v in old.items():
    if r in (0x10, 0x11):
        d2_w(r, v)
print("I2EC address restored.")
