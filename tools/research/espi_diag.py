#!/usr/bin/env python3
"""Does the AMD eSPI controller forward the SuperIO ports to the EC, and where is the EC?

Read-only, apart from writing register numbers into the SuperIO index ports:
  * eSPI decode register 0xFEC20040 and the I/O range registers 0x44-0x4F
  * SuperIO chip ID (registers 0x20/0x21) at 0x2E/0x2F and at 0x4E/0x4F
  * the ITE I2EC registers (depth-2 0x10-0x12) at both ports, without changing them

On the IdeaPad Pro 5 14APH8 this showed: decode 0x001e3306 (0x4E enabled),
chip ID 0x5571 (IT5571) at 0x4E, nothing at 0x2E.

Needs root and a kernel without lockdown (/dev/mem, /dev/port), i.e. Secure Boot off.
  sudo python3 -I espi_diag.py
"""
import mmap
import os
import struct
import sys

if os.geteuid() != 0:
    sys.exit("please run with sudo")

fd = os.open("/dev/mem", os.O_RDONLY | os.O_SYNC)
m = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ, offset=0xFEC20000)


def rd32(off):
    return struct.unpack("<I", m[off:off + 4])[0]


dec = rd32(0x40)
print(f"eSPI 0x00 (version/ID)  : 0x{rd32(0x00):08x}")
print(f"eSPI 0x40 (decode)      : 0x{dec:08x}")
print(f"   bit0 IO 0x2E/0x2F    : {'on' if dec & 1 else 'OFF'}")
print(f"   bit1 IO 0x60/0x64    : {'on' if dec & 2 else 'off'}")
print(f"   bit2 IO 0x80         : {'on' if dec & 4 else 'off'}")
print(f"   bit3 IO 0x4E/0x4F    : {'on' if dec & 8 else 'off'}")
print(f"   bits 8-11 IO ranges  : {(dec >> 8) & 0xF:04b}")
print(f"   bits 12-15 MMIO ranges: {(dec >> 12) & 0xF:04b}")
for off in (0x44, 0x48):
    v = rd32(off)
    print(f"eSPI 0x{off:02X} IO base      : 0x{v & 0xFFFF:04x} / 0x{v >> 16:04x}")
print(f"eSPI 0x4C IO sizes      : {rd32(0x4C):08x}")

pfd = os.open("/dev/port", os.O_RDWR)


def outb(port, val):
    os.pwrite(pfd, bytes([val]), port)


def inb(port):
    return os.pread(pfd, 1, port)[0]


for base in (0x2E, 0x4E):
    print(f"\nraw inb(0x{base:X}) = 0x{inb(base):02x}, inb(0x{base + 1:X}) = 0x{inb(base + 1):02x}")
    outb(base, 0x20); id1 = inb(base + 1)
    outb(base, 0x21); id2 = inb(base + 1)
    outb(base, 0x22); ver = inb(base + 1)
    print(f"SuperIO at 0x{base:X}: chip ID 0x{id1:02x}{id2:02x}, version 0x{ver:02x}")
    d2 = []
    for reg in (0x10, 0x11, 0x12):
        outb(base, 0x2E); outb(base + 1, reg)
        outb(base, 0x2F); d2.append(inb(base + 1))
    print("   depth-2 0x10/0x11/0x12 = " + " ".join(f"{x:02x}" for x in d2))
