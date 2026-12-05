# EC firmware notes: IdeaPad Pro 5 14APH8, EC 1.39

These are the reverse-engineering notes the kernel module is based on. Everything
here applies to **EC firmware 1.39 as shipped in BIOS MKCN39WW**. No firmware
was patched or flashed; the module only uses variables the firmware already has.

## Where the EC firmware comes from

- Lenovo's BIOS installer `mkcn39ww.exe` is a 7-Zip self-extracting archive.
  `7z x mkcn39ww.exe` yields `WinMKCN39WW.fd`, an Insyde H2O capsule signed by Lenovo.
- The EC firmware (ITE, 8051 core, 256 KiB) starts at file offset `0x268370`
  of that `.fd`. The BIOS image itself starts at `0x1E7370`, so the EC sits at
  flash offset `0x81000`. It contains the version string `ECVer:0x01.0x27`.

  ```sh
  dd if=WinMKCN39WW.fd of=ec_1.39.bin bs=1 skip=$((0x268370)) count=$((0x40000))
  ```

- Code banking: file offset `0x0000-0x7FFF` is common code; `0x8000-0xFFFF` is
  bank 1, `0x10000-0x17FFF` bank 2 and so on, each mapped at code address `0x8000`.
- `tools/research/d51.py` is the minimal 8051 disassembler used to read it.

The firmware binary is Lenovo's and is not part of this repository.

## Fan tables

Location: code space `0x5619-0x57DB`. Records of 5 bytes:

    [level, T_up, T_down, rpm/100 fan 1, rpm/100 fan 2]

Level 0 is `00 00 00 00 00`; a table ends at the next all-zero record.

Each mode has two tables. The mode is selected by XRAM `0x8111` (code from `0xCB4D`):

- **Table A** (pointer in XRAM `0x9081`): input **SEN1** (ERAM offset 0x09, XRAM
  `0x8309`), a moving average over 16 samples. Sets the speed.
- **Table B** (pointer in XRAM `0x9084`): input **TCPU** (ERAM offset 0x07, XRAM `0x8307`).
- The level in use is `max(level A, level B)`, changed one step at a time (XRAM `0x8959`).

| Mode (`0x8111`) | Max level | Table A | Table B | Used by |
|---|---|---|---|---|
| 7 | 11 (6400 rpm) | 0x5619 | 0x56FA | none of the platform profiles |
| 1 | 9 (5400 rpm) | 0x5655 | 0x5736 | `performance` |
| 2 | 8 | 0x5687 | 0x5768 | |
| 3, 0, 6, other | 5 (3600 rpm) | 0x56C8 | 0x57A9 | `balanced` |
| 4 | 3 | 0x56B4 | 0x5795 | |
| 5 | 3 (3000 rpm) | 0x56E6 | 0x57C7 | `low-power` |

The mapping to `/sys/firmware/acpi/platform_profile` was measured. The
`fan_mode` attribute of `ideapad_acpi` does not change the mode. Directly
after boot the EC runs `balanced` with the mode 1 tables; it loads the mode 3
tables only after the first profile change.

Table A, identical in all modes, only cut off at the mode's max level:

| Level | Up at | Down below | rpm fan 1 | rpm fan 2 |
|---|---|---|---|---|
| 1 | 38 °C | 36 °C | 2300 | 2300 |
| 2 | 41 | 38 | 2700 | 2700 |
| 3 | 44 | 41 | 3000 | 3000 |
| 4 | 48 | 44 | 3300 | 3300 |
| 5 | 54 | 48 | 3600 | 3600 |
| 6 | 60 | 54 | 4100 | 4100 |
| 7 | 66 | 60 | 4500 | 4500 |
| 8 | 71 | 66 | 4900 | 4900 |
| 9 | 74 | 71 | 5400 | 5300 |
| 10 | 77 | 74 | 5800 | 5700 |
| 11 | 80 | 77 | 6400 | 6300 |

Table B: modes 7/1/2 step through levels 1-8 at 70/67 °C, then 74/70, 78/74,
82/78 °C. Modes 3/4/5/default use 150/120 °C, so the CPU temperature is
effectively ignored in `balanced` and `low-power`.

File offsets of level 1 in table A (`26 24` = 38/36 °C):
0x561F, 0x565B, 0x568D, 0x56B9 (mode 4), 0x56CD (mode 3), 0x56EB (mode 5).

### Hysteresis (routine `0xCD47`)

- Step up: input ≥ `T_up` of the next level for 3 cycles (table B: 4).
- Step down: input < `T_down` of the current level for 3 cycles (table B: 4).
- So the fan starts at SEN1 ≥ 38 °C and stops at SEN1 < 36 °C. Because SEN1
  is averaged over 16 samples, it reacts slowly.

## Override variables

Found in the regulation code. Each is ignored while it is 0.

| XRAM | Fan | Meaning |
|---|---|---|
| `0x8720` | 1 | replaces the table A input temperature |
| `0x8724` | 1 | replaces TCPU for table B |
| `0x8730` | 2 | replaces the table A input temperature |
| `0x8737` | 2 | replaces TCPU for table B |
| `0x880C` | 1 | fixed speed in rpm/100: 1-14 = off, 15-75 = 1500-7500 rpm |
| `0x880D` | 2 | same |
| `0x8A26` | both | target speed 0 |

Other fan variables:

| XRAM | Meaning |
|---|---|
| `0x8800/01`, `0x8802/03` | measured speed fan 1 / fan 2, 16 bit big endian |
| `0x8804`, `0x8805` | target speed fan 1 / fan 2, rpm/100 |
| `0x8858`, `0x8859` | fan 1 level from table A / table B |
| `0x885A`, `0x885B` | fan 2 level from table A / table B |
| `0x8959`, `0x895C` | level in use, fan 1 / fan 2 |
| `0x8721`, `0x8725` | table A / table B input as used (after override) |
| `0x8740`, `0x8741` | max level of table A / B in the current mode |

## Getting at the EC RAM from the host

1. **Memory window.** ACPI declares `ERAM` as SystemMemory `0xFE0B0300`,
   which is XRAM `0x8300`. In general `0xFE0B0000 + x` corresponds to XRAM
   `0x8000 + x`, but only `0x8300-0x83FF` and `0x8A00-0x8A3F` are actually
   mapped. The fan variables are not.
2. **ACPI mailbox** at `0xFE0B0A00` (methods `RDER` / `WTER` in the DSDT).
   Read command `0x80` works and is used by `tools/research/ec_read.py`. The
   command dispatcher in EC 1.39 has **no write command**: it handles
   0x20-0x34, 0x50, 0x60, 0x80, 0x85 and 0x86. `WTER` is dead code.
3. **ITE I2EC** via the SuperIO interface. The EC enables I2EC read/write
   access at boot (SPCTRL1 `0x200D |= 0xC8`). This is what the module uses.
   - The SuperIO answers at **0x4E/0x4F** (chip ID `0x5571`), not at 0x2E
     (`tools/research/espi_diag.py`).
   - Depth-2 registers: `0x11` = address high, `0x10` = address low, `0x12` = data.
   - **I2EC address = XRAM address − 0x8000** (`tools/research/i2ec_probe.py`).
     I2EC `0x8xxx` is a different memory area and must not be written.

All three paths need `/dev/mem` or `/dev/port` from user space, which kernel
lockdown blocks under Secure Boot. A kernel module needs neither.
