# Measurements

All on one IdeaPad Pro 5 14APH8 (83AM, Ryzen 7 7840HS), BIOS MKCN39WW / EC 1.39,
Fedora, on the power adapter, room temperature not controlled. Recordings were made
with `tools/log_sysfs.py` (or `tools/research/ec_read.py` before the module existed).
Load was `yes > /dev/null` on all 16 threads unless stated otherwise.

These are single runs on a single machine. Read them as "the module does what
it is supposed to do", not as precise benchmarks.

## 1. Lenovo's regulation (no module)

- Idle: Tctl 37-41 °C, SEN1 35-36 °C, only 2-3 °C below the switch-on point
  of 38 °C. Short activity is enough to start the fan.
- Under load the CPU table (performance only) steps up one level about every 4 s.
  SEN1 reached only 50 °C.
- After the load ended the fan kept running for **about 4 minutes**
  (3 min 47 s in this run), stepping 3 → 2 → 1 → off. It stopped only when
  SEN1 fell below 36 °C; by then Tctl was already down to 34 °C.

## 2. `quiet` mode, idle and after-run

| | Lenovo | `quiet` |
|---|---|---|
| Fan at idle | starts on small bursts of activity | off |
| After-run after load | about 4 min | **53-58 s** (four runs) |

## 3. Failsafe in `balanced`

`balanced` caps the fan at 3600 rpm and ignores the CPU temperature. Last
minute of a sustained load:

| | Fan | Tctl |
|---|---|---|
| without failsafe boost (3600 rpm cap) | 3535 rpm | 90.7 °C |
| failsafe boost at 4500 rpm | 4512 rpm | **86.3 °C** |

Tctl at the start of a load peaks at 93-100 °C within seconds (turbo), long
before any fan can react. This spike triggers the failsafe, so in practice it
switches on at the beginning of most heavy loads.

## 4. Load curve in `performance` (optional, `load_curve=1`)

- With the curve the target speed reached 6400 rpm about 11 s after the load
  started. The fans reached 6360-6417 rpm.
- The EC ramps the fans at roughly 200 rpm per second, so 0 → 6000 rpm takes
  about 30 s. The module cannot speed this up.
- In `performance` the CPU sits at its 100 °C limit regardless of fan speed.
  Better cooling there turns into a higher clock, not a lower temperature.

### Throughput comparison

`tools/bench_compare.sh`: `openssl speed -evp sha256` on 16 processes, 180 s per run,
cooled down before each run, `performance` profile, order auto → curve → auto.

| Run | Throughput | Mean clock | Mean Tctl | Fan mean / max |
|---|---|---|---|---|
| Lenovo (`auto`) | 32.25 GB/s | 4448 MHz | 99.2 °C | 4568 / 5404 rpm |
| `quiet` + load curve | **32.89 GB/s** | **4532 MHz** | 98.9 °C | 5660 / 6398 rpm |
| Lenovo (`auto`) | 32.38 GB/s | 4460 MHz | 99.3 °C | 4369 / 5377 rpm |

- The load curve gave **about +1.8 % throughput** (+80 MHz). The two Lenovo runs
  differ by only 0.4 %.
- The fans reached 5000 rpm 29 s after the start with the curve, and 69-76 s
  after the start with Lenovo's regulation.
- The heatsink, not the fan speed, is the limit. For most users +1.8 % is not
  worth the noise, so the curve is off by default.

Without the load curve, `quiet` in `performance` follows Lenovo's table under
load (the CPU table B is untouched), so the throughput should match `auto`.
That case was not measured separately.
