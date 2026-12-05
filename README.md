# aph8_fan: quieter fans for the Lenovo IdeaPad Pro 5 14APH8

A Linux kernel module for the **Lenovo IdeaPad Pro 5 14APH8 (machine type 83AM)**
with **BIOS MKCN39WW / EC firmware 1.39**. It stops the fans from running at idle and
shortens the after-run after a load. Under load the fans still spin at least as
fast as Lenovo's own regulation.

> **Unofficial and unsupported.** This module writes to the embedded controller (EC)
> of your laptop. It is based on reverse engineering of one specific firmware
> version and has been tested on one machine. It refuses to load on any other
> model or BIOS version. Use it at your own risk. Not affiliated with Lenovo.

## The problem

The EC, not the operating system, controls the fans. It switches the fans on
when a slow board sensor (SEN1) reaches **38 °C** and off when it drops below
**36 °C**. SEN1 idles at 35-36 °C, so:

- the fan starts at the slightest activity, and
- after a load it keeps running for **about 4 minutes**, long after the CPU has cooled down.

The BIOS cannot be patched in practice: the image is signed, and AMD Platform
Secure Boot and SPI write protection are active.

## How it works

The EC firmware has override variables that, when non-zero, replace the
temperature its fan table reads. Every second the module writes a
"virtual temperature" there:

    T_v = max(SEN1 − sen1_offset, TCPU_smoothed − cpu_offset)      (defaults 8 / 25 °C)

With the defaults the fan starts at SEN1 ≥ 46 °C or a smoothed CPU
temperature ≥ 63 °C. Lenovo's speed steps, hysteresis and the CPU-driven table of
the `performance` profile are left as they are.

In addition:

- **Failsafe.** In `balanced` and `low-power` Lenovo caps the fan at 3600 / 3000 rpm
  and ignores the CPU temperature. At TCPU ≥ 88 °C or SEN1 ≥ 60 °C the module sets
  a fixed 4500 rpm until both have dropped 10 °C below their thresholds. A fixed
  speed set by the module is never lower than Lenovo's own level.
- **Optional load curve** for the `performance` profile, off by default.
  Above 75 °C the fixed speed rises linearly up to 6400 rpm at 90 °C, beyond
  Lenovo's limit of 5400 rpm. It gave about +1.8 % multi-core throughput but is much louder.

The EC is reached through ITE's I2EC interface (SuperIO ports 0x4E/0x4F). Before
writing anything the module checks the DMI data, the EC version and the SuperIO
chip ID. It also compares values read through I2EC with the EC's memory-mapped
window. Details: [docs/EC_FIRMWARE.md](docs/EC_FIRMWARE.md).

## Results

| | Lenovo | aph8_fan (`quiet`) |
|---|---|---|
| Fan at idle | starts on small activity | off |
| After-run after a load | about 4 min | about 1 min |
| `balanced`, sustained load | 3600 rpm, Tctl 90.7 °C | 4500 rpm, Tctl 86.3 °C |
| `performance` + load curve | 5400 rpm max, 32.3 GB/s | 6400 rpm, 32.9 GB/s (+1.8 %) |

Full measurements and method: [docs/MEASUREMENTS.md](docs/MEASUREMENTS.md).

## Requirements

- Lenovo IdeaPad Pro 5 14APH8, DMI product name `83AM`, BIOS version `MKCN39WW`
  (`sudo dmidecode -s bios-version`). Other BIOS versions ship other EC firmware with
  different addresses. Do not use `force=1` unless you have verified the addresses yourself.
- Kernel headers for the running kernel, e.g. `kernel-devel` on Fedora or
  `linux-headers-$(uname -r)` on Debian/Ubuntu. Developed on kernel 7.3.
- Secure Boot: see [below](#secure-boot).

## Build and try

```sh
make
sudo insmod aph8_fan.ko start_mode=auto   # self-test only; writes nothing but zeros
sudo dmesg | grep aph8_fan                # expect: "I2EC OK (IT5571 at 0x4e): EC 1.39, ..."
echo quiet | sudo tee /sys/devices/platform/aph8_fan/mode
sensors aph8_fan-isa-0000                 # TCPU, SEN1, both fans
sudo rmmod aph8_fan                       # clears all overrides, Lenovo's regulation again
```

Install permanently with DKMS (rebuilt automatically for every new kernel):

```sh
sudo dnf install dkms kernel-devel          # Debian/Ubuntu: dkms linux-headers-$(uname -r)
sudo install -D -t /usr/src/aph8_fan-1.0 -m 0644 aph8_fan.c Makefile dkms.conf
sudo dkms install aph8_fan/1.0
echo aph8_fan | sudo tee /etc/modules-load.d/aph8_fan.conf
sudo modprobe aph8_fan
```

Without DKMS: `sudo make install`, repeated after every kernel update.

> **Fedora:** `dkms` pulls in `kernel-devel-matched`, which requires the newest kernel.
> If a newer kernel is available but not installed yet, dnf then installs only its
> `kernel-core` without `kernel-modules`, and the next boot lacks e.g. the GPU and WiFi
> drivers. Run `sudo dnf upgrade --refresh kernel` first, or check `rpm -q kernel-modules`
> afterwards and install the missing `kernel`/`kernel-modules` packages of that version.

## Modes

| `mode` | Behaviour |
|---|---|
| `auto` | Module writes nothing; Lenovo's regulation. Use it to compare. |
| `quiet` | Virtual temperature, failsafe, optional load curve (default) |
| `manual` | Fixed speed `manual_rpm` for both fans; failsafe still raises it to `boost_rpm` |

## Module parameters

| Parameter | Default | Meaning |
|---|---|---|
| `start_mode` | `quiet` | mode after loading: `auto`, `quiet` or `manual` |
| `load_curve` | `0` | enable the load curve at load time |
| `sio_base` | `0x4E` | SuperIO index port of the EC |
| `force` | `0` | skip the model, BIOS and EC version checks. **Dangerous.** |

## sysfs: `/sys/devices/platform/aph8_fan/`

All writable values take effect immediately and are reset when the module is reloaded.

| File | Range | Default | Meaning |
|---|---|---|---|
| `mode` | | `quiet` | `auto`, `quiet`, `manual` |
| `sen1_offset` | −10…30 | 8 | °C subtracted from SEN1 |
| `cpu_offset` | 0…60 | 25 | °C subtracted from the smoothed TCPU |
| `cpu_failsafe` | 60…98 | 88 | failsafe on at this TCPU (°C) |
| `sen1_failsafe` | 40…80 | 60 | failsafe on at this SEN1 (°C) |
| `failsafe_hyst` | 3…30 | 10 | failsafe off when TCPU and SEN1 are this far below their thresholds |
| `boost_rpm` | 2300…7500 | 4500 | fixed speed during failsafe |
| `load_curve` | 0, 1 | 0 | load curve in the `performance` profile |
| `curve_start` | 50…95 | 75 | smoothed TCPU (°C) where the curve starts at `curve_min_rpm` |
| `curve_end` | 55…100 | 90 | smoothed TCPU (°C) where it reaches `curve_max_rpm` |
| `curve_min_rpm` | 1500…7500 | 3600 | speed at `curve_start` |
| `curve_max_rpm` | 1500…7500 | 6400 | speed at `curve_end` and above |
| `manual_rpm` | 0, 1500…7500 | 2300 | speed in `manual` mode; 0 = fans off |
| `virtual_temp` | read-only | | temperature last written to the EC (0 = none) |
| `forced_rpm` | read-only | | fixed speed currently set by the module (0 = none) |
| `failsafe` | read-only | | 1 while the failsafe is active |
| `ec_state` | read-only | | EC table set, fan levels, target speeds |

Examples:

```sh
cd /sys/devices/platform/aph8_fan
echo 1 | sudo tee load_curve          # full cooling for a long compile
echo 0 | sudo tee load_curve
echo 12 | sudo tee sen1_offset        # even later start
cat ec_state                          # ec_mode=1 level=9/9 target_rpm=5400/5400
```

`ec_mode` is 1 in `performance`, 3 in `balanced` and 5 in `low-power`. Switch
profiles with `powerprofilesctl` or `/sys/firmware/acpi/platform_profile`.

## hwmon

The module also registers a hwmon device `aph8_fan` (visible in `sensors`):
`temp1` = TCPU, `temp2` = SEN1, `fan1`/`fan2` = measured speed and `fanN_target`.

## Safety

- The module refuses to load unless DMI vendor, product and BIOS version match exactly.
  It also needs EC version 1.39 in the memory window, an ITE chip ID at the SuperIO
  port, and I2EC reads that agree with the memory window.
- The address translation only permits EC addresses 0x8000-0x8FFF. Every write
  is read back and checked.
- Overrides are cleared on `rmmod`, suspend and shutdown. After three
  consecutive failed EC accesses the module also clears them and switches to `auto`.
- Overrides are rewritten every second. If the kernel hangs, the last values stay
  in effect until the EC is reset by powering off. The failsafe does not run
  in that case, but the CPU still protects itself with its own thermal limits.
- Lenovo's CPU table in `performance` keeps working in `quiet` mode, so under
  load the module never cools less than Lenovo.

## Secure Boot

With Secure Boot enabled the kernel is in lockdown mode and loads only modules signed
with a key it trusts. Which keys qualify depends on the distribution:

- **Fedora (and RHEL) kernels** also accept keys from the UEFI `db` (the `.platform`
  keyring) for modules. If you enrolled your own Secure Boot keys, e.g. to sign
  your own unified kernel images, the same db key can sign this module.
  No shim or MOK is needed. Tested on Fedora with direct EFI-stub boot of self-signed UKIs.
- **Other distributions** usually trust only the built-in key and Machine Owner Keys
  (MOK) enrolled through shim: `sudo mokutil --import key.der`, then sign with that key.
  Some kernels (`CONFIG_INTEGRITY_CA_MACHINE_KEYRING_MAX=y`) accept only CA certificates as MOK.

Check whether your key is accepted, even with Secure Boot still disabled:

```sh
sudo /lib/modules/$(uname -r)/build/scripts/sign-file sha512 KEY.pem CERT.pem aph8_fan.ko
sudo insmod aph8_fan.ko && cat /sys/module/aph8_fan/taint   # "O" = signature OK, "OE" = not trusted
```

Let DKMS sign every build with that key:

```sh
sudo tee /etc/dkms/framework.conf.d/signing.conf <<'CONF'
mok_signing_key=/path/to/KEY.pem
mok_certificate=/path/to/CERT.pem
CONF
```

Keep private keys out of the repository (`.gitignore` covers `*.pem`, `*.x509` and `*.der`).
Unsigned, the module loads only with Secure Boot disabled and taints the kernel.

## Repository layout

| Path | Content |
|---|---|
| `aph8_fan.c` | the module, with a detailed description at the top |
| `dkms.conf` | DKMS configuration |
| `docs/EC_FIRMWARE.md` | fan tables, override variables and EC access paths found in EC 1.39 |
| `docs/MEASUREMENTS.md` | measurements before and after |
| `tools/log_sysfs.py` | CSV recorder for module state, temperatures, speeds and clock (no root) |
| `tools/bench_compare.sh` | throughput comparison Lenovo vs. module |
| `tools/research/` | the scripts used to find the access path; need Secure Boot off: `ec_read.py` (read EC RAM via window/mailbox), `espi_diag.py` (find the SuperIO port), `i2ec_probe.py` (find the I2EC address mapping), `d51.py` (minimal 8051 disassembler) |

## Not covered

On a 65 W USB-C power source the laptop reduces CPU power even though 65 W would
be enough. That is a separate issue (AMD PMF / power-source policy), not a fan
issue, and this module does not address it.

## License

GPL-2.0-only, see [LICENSE](LICENSE).
