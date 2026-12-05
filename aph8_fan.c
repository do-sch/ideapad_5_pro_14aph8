// SPDX-License-Identifier: GPL-2.0-only
/*
 * aph8_fan - quieter fan control for the Lenovo IdeaPad Pro 5 14APH8 (83AM)
 *
 * Copyright (C) 2026 Dominik Schütz <do.sch.dev@gmail.com>
 *
 * Supported firmware: BIOS MKCN39WW with embedded EC firmware 1.39 only.
 * All EC addresses below were found by disassembling that EC firmware; they
 * are almost certainly different in any other version, so the module refuses
 * to load anywhere else (see aph8_selftest() and the DMI table).
 *
 * Background
 * ----------
 * The fans are controlled by the embedded controller (ITE IT5571, 8051 core),
 * not by the BIOS or the OS. The EC picks a fan level from two tables:
 *
 *   table A: input SEN1, a slow board sensor averaged over 16 samples.
 *            Level 1 (2300 rpm) at 38 degC, off again below 36 degC.
 *   table B: input TCPU, the CPU temperature. Only active in the
 *            "performance" profile; in balanced/low-power its thresholds are
 *            150 degC, i.e. effectively disabled.
 *
 * The level actually used is max(A, B), capped per profile:
 *   performance 9 (5400 rpm), balanced 5 (3600 rpm), low-power 3 (3000 rpm).
 *
 * Because SEN1 idles at 35-36 degC, only 2-3 degC below the switch-on point,
 * the fan starts at the slightest load and keeps running for minutes after
 * the load has ended.
 *
 * What this module does
 * ---------------------
 * The EC firmware contains override variables: when they are non-zero the EC
 * uses them instead of its own inputs. This module uses them in three modes:
 *
 *   auto    Write nothing. Lenovo's regulation, exactly as without the module.
 *
 *   quiet   (default) Replace the table A input with a "virtual temperature"
 *
 *             T_v = max(SEN1 - sen1_offset, TCPU_smoothed - cpu_offset)
 *
 *           With the defaults (8 / 25) the fan starts at SEN1 >= 46 degC or a
 *           smoothed TCPU >= 63 degC instead of SEN1 >= 38 degC. Lenovo's rpm
 *           steps, hysteresis and table B are left untouched, so under load
 *           the fan reaches the same speed as before.
 *
 *           Failsafe: in balanced and low-power Lenovo caps the fan at
 *           3600/3000 rpm and ignores the CPU temperature. If TCPU or SEN1
 *           reach cpu_failsafe/sen1_failsafe the module sets a fixed speed of
 *           boost_rpm (never less than Lenovo's own level) until both have
 *           dropped failsafe_hyst degC below their thresholds.
 *
 *           Optional load curve (load_curve=1, performance profile only):
 *           from curve_start to curve_end degC smoothed TCPU the fixed speed
 *           rises linearly from curve_min_rpm to curve_max_rpm. Measured gain
 *           with 6400 rpm: about +1.8 % multi-core throughput, at the cost of
 *           a much louder fan, so it is off by default.
 *
 *   manual  Fixed speed manual_rpm for both fans (0 = fans off), still
 *           raised to boost_rpm by the failsafe.
 *
 * Accessing the EC
 * ----------------
 * The EC exposes parts of its RAM through a memory window at 0xFE0B0300
 * (ACPI "ERAM", XRAM 0x8300-0x83FF) but the fan variables are outside the
 * window, and the ACPI mailbox has no write command in this firmware.
 * The module therefore uses ITE's I2EC interface: the EC answers as a
 * SuperIO device at I/O ports 0x4E/0x4F (chip ID 0x5571) and enables I2EC
 * read/write access at boot. Two quirks, both verified on hardware:
 *
 *   - The SuperIO is at 0x4E, not at the more common 0x2E.
 *   - The firmware sees its variables at XRAM 0x8000-0x8FFF, but I2EC reaches
 *     the same bytes at 0x0000-0x0FFF. I2EC address = XRAM address - 0x8000.
 *     I2EC addresses 0x8xxx point to something else and must never be
 *     written (enforced by i2ec_addr()).
 *
 * Before writing anything the module checks the SuperIO chip ID and compares
 * EC version, TCPU and SEN1 read via I2EC with the same values in the memory
 * window. Any mismatch aborts loading.
 *
 * Safety
 * ------
 * All overrides are cleared (= Lenovo's regulation) on module removal,
 * suspend, shutdown and after three consecutive failed EC accesses.
 * Overrides are rewritten every interval; if the kernel hangs, the last
 * values stay in effect until the EC is reset (power off).
 */
#include <linux/module.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/dmi.h>
#include <linux/platform_device.h>
#include <linux/hwmon.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>
#include <linux/kstrtox.h>
#include <linux/minmax.h>

#define DRVNAME "aph8_fan"

/* ---------- module parameters ---------- */

/* The IT5571 answers at 0x4E/0x4F (chip ID 0x5571), not at 0x2E. */
static ushort sio_base = 0x4E;
module_param(sio_base, ushort, 0444);
MODULE_PARM_DESC(sio_base, "SuperIO index port of the EC (default 0x4E)");

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Skip the model, BIOS and EC version checks (dangerous)");

static bool load_curve;
module_param(load_curve, bool, 0444);
MODULE_PARM_DESC(load_curve, "Enable the load curve in the performance profile at load time (default off)");

static char *start_mode = "quiet";
module_param(start_mode, charp, 0444);
MODULE_PARM_DESC(start_mode, "Mode after loading: auto, quiet or manual (default quiet)");

/* ---------- hardware constants ---------- */

/* SuperIO index/data ports and the ITE "depth 2" I2EC registers */
#define SIO_INDEX	(sio_base)
#define SIO_DATA	(sio_base + 1)
#define SIO_CHIPID_HI	0x20
#define SIO_CHIPID_LO	0x21
#define SIO_D2_INDEX	0x2E	/* selects a depth-2 register ... */
#define SIO_D2_DATA	0x2F	/* ... accessed through this one */
#define D2_ADDR_LO	0x10	/* I2EC address, low byte */
#define D2_ADDR_HI	0x11	/* I2EC address, high byte */
#define D2_DATA		0x12	/* I2EC data at that address */

/* Memory-mapped EC RAM window (ACPI ERAM, XRAM 0x8300-0x83FF), used only for the self-test */
#define H2RAM_BASE	0xFE0B0300
#define H2RAM_SIZE	0x100

/* EC XRAM addresses, EC firmware 1.39 */
#define EC_VER_MAJ	0x8300	/* EC version, 0x01 */
#define EC_VER_MIN	0x8301	/* 0x27 = 39 -> "1.39" */
#define EC_TCPU		0x8307	/* CPU temperature, degC (table B input) */
#define EC_SEN1		0x8309	/* board sensor, degC (table A input) */
#define EC_MODE		0x8111	/* table set: 1 = performance, 3 = balanced, 5 = low-power */
#define EC_OVR_TA1	0x8720	/* fan 1: table A temperature override, 0 = off */
#define EC_OVR_TA2	0x8730	/* fan 2: same */
#define EC_MAN_RPM1	0x880C	/* fan 1: fixed rpm / 100, see ec_set_rpm() */
#define EC_MAN_RPM2	0x880D	/* fan 2: same */
#define EC_RPM1		0x8800	/* fan 1: measured rpm, 16 bit big endian */
#define EC_RPM2		0x8802	/* fan 2: same */
#define EC_TGT1		0x8804	/* fan 1: target rpm / 100 */
#define EC_TGT2		0x8805	/* fan 2: same */
#define EC_LVL1		0x8959	/* fan 1: current level 0..11 */
#define EC_LVL2		0x895C	/* fan 2: same */

#define EC_MODE_PERFORMANCE	1

/* ---------- driver state ---------- */

enum fan_mode { MODE_AUTO, MODE_QUIET, MODE_MANUAL };
static const char * const mode_names[] = { "auto", "quiet", "manual" };

struct aph8 {
	struct device *dev;
	struct mutex lock;		/* serialises EC access, settings and state */
	struct delayed_work work;
	void __iomem *h2ram;

	/* settings, all exposed in sysfs */
	enum fan_mode mode;
	int sen1_offset;		/* degC subtracted from SEN1 */
	int cpu_offset;			/* degC subtracted from smoothed TCPU */
	int cpu_failsafe;		/* degC TCPU: failsafe on */
	int sen1_failsafe;		/* degC SEN1: failsafe on */
	int failsafe_hyst;		/* degC: failsafe off this far below both thresholds */
	int boost_rpm;			/* fixed speed during failsafe */
	int manual_rpm;			/* speed in manual mode: 0 (off) or 1500..7500 */
	int load_curve;			/* 0/1: load curve in performance profile */
	int curve_start;		/* degC smoothed TCPU: curve starts at curve_min_rpm */
	int curve_end;			/* degC: curve reaches curve_max_rpm */
	int curve_min_rpm;
	int curve_max_rpm;
	unsigned int interval_ms;

	/* runtime state */
	int tcpu_ema_m;			/* smoothed TCPU, millidegC, 0 = not initialised */
	int sen1_ema_m;			/* smoothed SEN1, millidegC */
	int vtemp;			/* virtual temperature last written, 0 = none */
	bool failsafe_active;
	bool boosting;			/* a fixed speed is set in quiet mode */
	int forced_rpm;			/* fixed speed last set, 0 = none */
	int errors;			/* consecutive failed control cycles */
	bool stopped;			/* no more work may be scheduled */
};

static struct platform_device *aph8_pdev;

/* ---------- I2EC access ---------- */

static inline void sio_write(u8 reg, u8 val)
{
	outb(reg, SIO_INDEX);
	outb(val, SIO_DATA);
}

static inline u8 sio_read(u8 reg)
{
	outb(reg, SIO_INDEX);
	return inb(SIO_DATA);
}

static inline void d2_write(u8 reg, u8 val)
{
	sio_write(SIO_D2_INDEX, reg);
	sio_write(SIO_D2_DATA, val);
}

static inline u8 d2_read(u8 reg)
{
	sio_write(SIO_D2_INDEX, reg);
	return sio_read(SIO_D2_DATA);
}

/*
 * Translate an XRAM address as used by the EC firmware into an I2EC address.
 * The firmware sees its variables at 0x8000-0x8FFF, I2EC reaches the same
 * memory at 0x0000-0x0FFF (measured with tools/research/i2ec_probe.py).
 * Anything outside 0x8000-0x8FFF is rejected so that I2EC 0x8xxx, which is a
 * different memory area, can never be written by mistake.
 */
static inline int i2ec_addr(u16 xram)
{
	if (WARN_ON_ONCE(xram < 0x8000 || xram > 0x8FFF))
		return -EINVAL;
	return xram - 0x8000;
}

/*
 * Read one byte of EC XRAM. Caller holds d->lock. The SuperIO ports are
 * claimed with request_muxed_region() for each access because other drivers
 * (e.g. hwmon SuperIO drivers probing 0x4E) may share them.
 */
static int ec_read(u16 xram, u8 *val)
{
	int addr = i2ec_addr(xram);

	if (addr < 0)
		return addr;
	if (!request_muxed_region(SIO_INDEX, 2, DRVNAME))
		return -EBUSY;
	d2_write(D2_ADDR_HI, addr >> 8);
	d2_write(D2_ADDR_LO, addr & 0xff);
	*val = d2_read(D2_DATA);
	release_region(SIO_INDEX, 2);
	return 0;
}

/* Write one byte of EC XRAM and read it back. Caller holds d->lock. */
static int ec_write(u16 xram, u8 val)
{
	int addr = i2ec_addr(xram);
	u8 rb;
	int ret;

	if (addr < 0)
		return addr;
	if (!request_muxed_region(SIO_INDEX, 2, DRVNAME))
		return -EBUSY;
	d2_write(D2_ADDR_HI, addr >> 8);
	d2_write(D2_ADDR_LO, addr & 0xff);
	d2_write(D2_DATA, val);
	release_region(SIO_INDEX, 2);

	ret = ec_read(xram, &rb);
	if (ret)
		return ret;
	return rb == val ? 0 : -EIO;
}

/* Read a 16-bit big-endian value (fan tachometers). Caller holds d->lock. */
static int ec_read16(u16 addr, u16 *val)
{
	u8 hi, lo;
	int ret;

	ret = ec_read(addr, &hi);
	if (!ret)
		ret = ec_read(addr + 1, &lo);
	if (!ret)
		*val = (hi << 8) | lo;
	return ret;
}

/*
 * Clear all overrides so the EC falls back to Lenovo's regulation.
 * Best effort: errors are ignored, there is nothing better to fall back to.
 * Caller holds d->lock.
 */
static void ec_release(struct aph8 *d)
{
	ec_write(EC_OVR_TA1, 0);
	ec_write(EC_OVR_TA2, 0);
	ec_write(EC_MAN_RPM1, 0);
	ec_write(EC_MAN_RPM2, 0);
	d->vtemp = 0;
	d->boosting = false;
	d->forced_rpm = 0;
}

/*
 * Set a fixed speed for both fans, in rpm. Caller holds d->lock.
 * The EC stores rpm / 100 and interprets the value as
 *   0       no override (Lenovo's regulation)
 *   1..14   fan off
 *   15..75  1500..7500 rpm
 */
static int ec_set_rpm(int rpm)
{
	int ret = ec_write(EC_MAN_RPM1, rpm / 100);

	if (!ret)
		ret = ec_write(EC_MAN_RPM2, rpm / 100);
	return ret;
}

/*
 * Speed (rpm) of Lenovo's table A for the level the EC currently selects.
 * The EC keeps computing its level while a fixed speed is set, so this is
 * what Lenovo's regulation would do right now. Values per level from the
 * EC firmware 1.39 fan table (fan 2 differs slightly at levels 9-11).
 */
static const u8 lenovo_rpm1[] = { 0, 23, 27, 30, 33, 36, 41, 45, 49, 54, 58, 64 };
static const u8 lenovo_rpm2[] = { 0, 23, 27, 30, 33, 36, 41, 45, 49, 53, 57, 63 };

static int lenovo_rpm(void)
{
	u8 l1 = 0, l2 = 0;

	ec_read(EC_LVL1, &l1);
	ec_read(EC_LVL2, &l2);
	l1 = min_t(u8, l1, ARRAY_SIZE(lenovo_rpm1) - 1);
	l2 = min_t(u8, l2, ARRAY_SIZE(lenovo_rpm2) - 1);
	return max(lenovo_rpm1[l1], lenovo_rpm2[l2]) * 100;
}

/* Load curve: 0 below curve_start, then linear up to curve_max_rpm at curve_end. */
static int curve_rpm(struct aph8 *d)
{
	int t = d->tcpu_ema_m / 1000;

	if (t < d->curve_start)
		return 0;
	if (t >= d->curve_end || d->curve_end <= d->curve_start)
		return d->curve_max_rpm;
	return d->curve_min_rpm + (d->curve_max_rpm - d->curve_min_rpm) *
	       (t - d->curve_start) / (d->curve_end - d->curve_start);
}

/* ---------- control loop ---------- */

/* One control cycle. Called every interval_ms and after every setting change. Caller holds d->lock. */
static void aph8_apply(struct aph8 *d)
{
	u8 tcpu, sen1;
	int ret, tv, rpm;

	ret = ec_read(EC_TCPU, &tcpu);
	if (!ret)
		ret = ec_read(EC_SEN1, &sen1);
	if (ret)
		goto fail;

	/* 0 or > 120 degC means we are not reading what we think we are reading */
	if (!tcpu || tcpu > 120 || !sen1 || sen1 > 120) {
		ret = -ERANGE;
		goto fail;
	}

	/*
	 * Exponential moving average with alpha = 1/4 (time constant about four
	 * intervals), so that short turbo spikes of TCPU do not start the fan.
	 */
	if (!d->tcpu_ema_m)
		d->tcpu_ema_m = tcpu * 1000;
	if (!d->sen1_ema_m)
		d->sen1_ema_m = sen1 * 1000;
	d->tcpu_ema_m += (tcpu * 1000 - d->tcpu_ema_m) / 4;
	d->sen1_ema_m += (sen1 * 1000 - d->sen1_ema_m) / 4;

	/*
	 * Failsafe, with hysteresis, on the raw (unsmoothed) temperatures.
	 * Not evaluated in auto mode: there the module must not change anything.
	 */
	if (d->mode == MODE_AUTO) {
		d->failsafe_active = false;
	} else if (tcpu >= d->cpu_failsafe || sen1 >= d->sen1_failsafe) {
		if (!d->failsafe_active)
			dev_info(d->dev, "failsafe on: TCPU=%u SEN1=%u degC, %d rpm\n",
				 tcpu, sen1, d->boost_rpm);
		d->failsafe_active = true;
	} else if (d->failsafe_active && tcpu < d->cpu_failsafe - d->failsafe_hyst &&
		   sen1 < d->sen1_failsafe - d->failsafe_hyst) {
		d->failsafe_active = false;
		dev_info(d->dev, "failsafe off: TCPU=%u SEN1=%u degC\n", tcpu, sen1);
	}

	switch (d->mode) {
	case MODE_AUTO:
		return;

	case MODE_MANUAL:
		if (d->failsafe_active)
			rpm = max(d->manual_rpm, d->boost_rpm);
		else
			rpm = d->manual_rpm ? d->manual_rpm : 100;	/* 100 -> 1 = fan off */
		ret = ec_set_rpm(rpm);
		if (ret)
			goto fail;
		d->forced_rpm = rpm >= 1500 ? rpm : 0;
		break;

	case MODE_QUIET:
		/* virtual temperature for table A; during failsafe never below raw SEN1 */
		tv = max(d->sen1_ema_m / 1000 - d->sen1_offset,
			 d->tcpu_ema_m / 1000 - d->cpu_offset);
		if (d->failsafe_active)
			tv = max_t(int, tv, sen1);
		tv = clamp(tv, 1, 110);		/* 0 would mean "no override" */
		ret = ec_write(EC_OVR_TA1, tv);
		if (!ret)
			ret = ec_write(EC_OVR_TA2, tv);
		if (ret)
			goto fail;
		d->vtemp = tv;

		/* fixed speed: failsafe (all profiles) and load curve (performance only) */
		rpm = d->failsafe_active ? d->boost_rpm : 0;
		if (d->load_curve) {
			u8 ecm = 0;

			ec_read(EC_MODE, &ecm);
			if (ecm == EC_MODE_PERFORMANCE)
				rpm = max(rpm, curve_rpm(d));
		}
		/* a fixed speed must never be slower than Lenovo's own level */
		if (rpm)
			rpm = max(rpm, lenovo_rpm());
		rpm = rounddown(rpm, 100);
		if (rpm) {
			/* rewritten every cycle: the EC clears overrides on some events */
			ret = ec_set_rpm(rpm);
			if (ret)
				goto fail;
			d->boosting = true;
			d->forced_rpm = rpm;
		} else if (d->boosting) {
			ret = ec_set_rpm(0);
			if (ret)
				goto fail;
			d->boosting = false;
			d->forced_rpm = 0;
		}
		break;
	}
	d->errors = 0;
	return;

fail:
	if (++d->errors >= 3) {
		dev_err(d->dev, "EC access failed (%d), falling back to Lenovo's regulation\n", ret);
		ec_release(d);
		d->mode = MODE_AUTO;
	}
}

static void aph8_work(struct work_struct *w)
{
	struct aph8 *d = container_of(to_delayed_work(w), struct aph8, work);

	mutex_lock(&d->lock);
	if (!d->stopped) {
		aph8_apply(d);
		schedule_delayed_work(&d->work, msecs_to_jiffies(d->interval_ms));
	}
	mutex_unlock(&d->lock);
}

/* Caller holds d->lock. Leaving a mode always clears its overrides first. */
static void aph8_set_mode(struct aph8 *d, enum fan_mode m)
{
	if (d->mode != m)
		ec_release(d);
	d->mode = m;
	d->errors = 0;
}

/* ---------- sysfs: /sys/devices/platform/aph8_fan/ ---------- */

static ssize_t mode_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct aph8 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", mode_names[d->mode]);
}

static ssize_t mode_store(struct device *dev, struct device_attribute *a,
			  const char *buf, size_t n)
{
	struct aph8 *d = dev_get_drvdata(dev);
	int m = sysfs_match_string(mode_names, buf);

	if (m < 0)
		return m;
	mutex_lock(&d->lock);
	aph8_set_mode(d, m);
	aph8_apply(d);
	mutex_unlock(&d->lock);
	return n;
}
static DEVICE_ATTR_RW(mode);

/* Read/write integer setting with range check; a change takes effect immediately. */
#define APH8_INT_ATTR(name, lo, hi)						\
static ssize_t name##_show(struct device *dev, struct device_attribute *a,	\
			   char *buf)						\
{										\
	struct aph8 *d = dev_get_drvdata(dev);					\
	return sysfs_emit(buf, "%d\n", d->name);				\
}										\
static ssize_t name##_store(struct device *dev, struct device_attribute *a,	\
			    const char *buf, size_t n)				\
{										\
	struct aph8 *d = dev_get_drvdata(dev);					\
	int v, ret = kstrtoint(buf, 10, &v);					\
	if (ret)								\
		return ret;							\
	if (v < (lo) || v > (hi))						\
		return -EINVAL;							\
	mutex_lock(&d->lock);							\
	d->name = v;								\
	aph8_apply(d);								\
	mutex_unlock(&d->lock);							\
	return n;								\
}										\
static DEVICE_ATTR_RW(name)

APH8_INT_ATTR(sen1_offset, -10, 30);
APH8_INT_ATTR(cpu_offset, 0, 60);
APH8_INT_ATTR(cpu_failsafe, 60, 98);
APH8_INT_ATTR(sen1_failsafe, 40, 80);
APH8_INT_ATTR(failsafe_hyst, 3, 30);
APH8_INT_ATTR(boost_rpm, 2300, 7500);
APH8_INT_ATTR(load_curve, 0, 1);
APH8_INT_ATTR(curve_start, 50, 95);
APH8_INT_ATTR(curve_end, 55, 100);
APH8_INT_ATTR(curve_min_rpm, 1500, 7500);
APH8_INT_ATTR(curve_max_rpm, 1500, 7500);

static ssize_t manual_rpm_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct aph8 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", d->manual_rpm);
}

static ssize_t manual_rpm_store(struct device *dev, struct device_attribute *a,
				const char *buf, size_t n)
{
	struct aph8 *d = dev_get_drvdata(dev);
	int v, ret = kstrtoint(buf, 10, &v);

	if (ret)
		return ret;
	if (v != 0 && (v < 1500 || v > 7500))
		return -EINVAL;		/* 0 = fans off, otherwise 1500..7500 rpm */
	mutex_lock(&d->lock);
	d->manual_rpm = v;
	if (d->mode == MODE_MANUAL)
		aph8_apply(d);
	mutex_unlock(&d->lock);
	return n;
}
static DEVICE_ATTR_RW(manual_rpm);

static ssize_t forced_rpm_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct aph8 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", d->forced_rpm);
}
static DEVICE_ATTR_RO(forced_rpm);

static ssize_t virtual_temp_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct aph8 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", d->vtemp);
}
static DEVICE_ATTR_RO(virtual_temp);

static ssize_t failsafe_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct aph8 *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", d->failsafe_active);
}
static DEVICE_ATTR_RO(failsafe);

/* Raw EC view for debugging: table set, current level and target speed per fan. */
static ssize_t ec_state_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct aph8 *d = dev_get_drvdata(dev);
	u8 m = 0, l1 = 0, l2 = 0, t1 = 0, t2 = 0;

	mutex_lock(&d->lock);
	ec_read(EC_MODE, &m);
	ec_read(EC_LVL1, &l1);
	ec_read(EC_LVL2, &l2);
	ec_read(EC_TGT1, &t1);
	ec_read(EC_TGT2, &t2);
	mutex_unlock(&d->lock);
	return sysfs_emit(buf, "ec_mode=%u level=%u/%u target_rpm=%u/%u\n",
			  m, l1, l2, t1 * 100, t2 * 100);
}
static DEVICE_ATTR_RO(ec_state);

static struct attribute *aph8_attrs[] = {
	&dev_attr_mode.attr,
	&dev_attr_sen1_offset.attr,
	&dev_attr_cpu_offset.attr,
	&dev_attr_cpu_failsafe.attr,
	&dev_attr_sen1_failsafe.attr,
	&dev_attr_failsafe_hyst.attr,
	&dev_attr_boost_rpm.attr,
	&dev_attr_load_curve.attr,
	&dev_attr_curve_start.attr,
	&dev_attr_curve_end.attr,
	&dev_attr_curve_min_rpm.attr,
	&dev_attr_curve_max_rpm.attr,
	&dev_attr_manual_rpm.attr,
	&dev_attr_forced_rpm.attr,
	&dev_attr_virtual_temp.attr,
	&dev_attr_failsafe.attr,
	&dev_attr_ec_state.attr,
	NULL
};
ATTRIBUTE_GROUPS(aph8);

/* ---------- hwmon: temp1 TCPU, temp2 SEN1, fan1/fan2 measured and target speed ---------- */

static int aph8_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			   u32 attr, int ch, long *val)
{
	struct aph8 *d = dev_get_drvdata(dev);
	int ret = -EOPNOTSUPP;
	u16 rpm;
	u8 v;

	mutex_lock(&d->lock);
	if (type == hwmon_temp && attr == hwmon_temp_input) {
		ret = ec_read(ch == 0 ? EC_TCPU : EC_SEN1, &v);
		*val = v * 1000;
	} else if (type == hwmon_fan && attr == hwmon_fan_input) {
		ret = ec_read16(ch == 0 ? EC_RPM1 : EC_RPM2, &rpm);
		*val = rpm;
	} else if (type == hwmon_fan && attr == hwmon_fan_target) {
		ret = ec_read(ch == 0 ? EC_TGT1 : EC_TGT2, &v);
		*val = v * 100;
	}
	mutex_unlock(&d->lock);
	return ret;
}

static int aph8_hwmon_read_string(struct device *dev, enum hwmon_sensor_types type,
				  u32 attr, int ch, const char **str)
{
	static const char * const temps[] = { "TCPU", "SEN1" };
	static const char * const fans[] = { "Fan 1", "Fan 2" };

	*str = type == hwmon_temp ? temps[ch] : fans[ch];
	return 0;
}

static umode_t aph8_hwmon_visible(const void *data, enum hwmon_sensor_types type,
				  u32 attr, int ch)
{
	return 0444;
}

static const struct hwmon_channel_info * const aph8_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL),
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT | HWMON_F_TARGET | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_TARGET | HWMON_F_LABEL),
	NULL
};

static const struct hwmon_ops aph8_hwmon_ops = {
	.is_visible = aph8_hwmon_visible,
	.read = aph8_hwmon_read,
	.read_string = aph8_hwmon_read_string,
};

static const struct hwmon_chip_info aph8_chip = {
	.ops = &aph8_hwmon_ops,
	.info = aph8_hwmon_info,
};

/* ---------- self-test, runs before anything is written ---------- */

/*
 * 1. The memory window must show EC version 1.39 (bytes 01 27).
 * 2. The SuperIO at sio_base must report an ITE chip ID (0x55xx).
 * 3. EC version, TCPU and SEN1 read through I2EC must match the window.
 *    This proves both the port and the address translation are right.
 */
static int aph8_selftest(struct aph8 *d)
{
	u8 maj, min, t_i2ec, s_i2ec, t_win, s_win;
	u16 chip;
	int ret;

	d->h2ram = devm_ioremap(d->dev, H2RAM_BASE, H2RAM_SIZE);
	if (!d->h2ram)
		return -ENOMEM;

	if (readb(d->h2ram + 0) != 0x01 || readb(d->h2ram + 1) != 0x27) {
		dev_err(d->dev, "EC version %02x.%02x instead of 01.27 (1.39)\n",
			readb(d->h2ram), readb(d->h2ram + 1));
		if (!force)
			return -ENODEV;
	}

	if (!request_muxed_region(SIO_INDEX, 2, DRVNAME))
		return -EBUSY;
	chip = sio_read(SIO_CHIPID_HI) << 8 | sio_read(SIO_CHIPID_LO);
	release_region(SIO_INDEX, 2);
	if ((chip & 0xff00) != 0x5500) {
		dev_err(d->dev, "no ITE EC at 0x%x (chip ID 0x%04x)\n", sio_base, chip);
		return -ENODEV;
	}

	mutex_lock(&d->lock);
	ret = ec_read(EC_VER_MAJ, &maj);
	if (!ret)
		ret = ec_read(EC_VER_MIN, &min);
	if (!ret)
		ret = ec_read(EC_TCPU, &t_i2ec);
	if (!ret)
		ret = ec_read(EC_SEN1, &s_i2ec);
	mutex_unlock(&d->lock);
	if (ret)
		return ret;

	t_win = readb(d->h2ram + (EC_TCPU & 0xff));
	s_win = readb(d->h2ram + (EC_SEN1 & 0xff));

	/* temperatures may change by 1 degC between the two reads */
	if (maj != readb(d->h2ram) || min != readb(d->h2ram + 1) ||
	    abs(t_i2ec - t_win) > 1 || abs(s_i2ec - s_win) > 1) {
		dev_err(d->dev,
			"I2EC and memory window disagree (version %02x.%02x, TCPU %u/%u, SEN1 %u/%u), I2EC not usable\n",
			maj, min, t_i2ec, t_win, s_i2ec, s_win);
		return -ENODEV;
	}
	dev_info(d->dev, "I2EC OK (IT%04x at 0x%x): EC 1.39, TCPU=%u SEN1=%u degC\n",
		 chip, sio_base, t_i2ec, s_i2ec);
	return 0;
}

/* ---------- platform driver ---------- */

static int aph8_probe(struct platform_device *pdev)
{
	struct aph8 *d;
	struct device *hw;
	int ret, m;

	d = devm_kzalloc(&pdev->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->dev = &pdev->dev;
	mutex_init(&d->lock);
	platform_set_drvdata(pdev, d);

	/* defaults, see README.md for the reasoning behind them */
	d->sen1_offset = 8;
	d->cpu_offset = 25;
	d->cpu_failsafe = 88;
	d->sen1_failsafe = 60;
	d->failsafe_hyst = 10;
	d->boost_rpm = 4500;
	d->load_curve = load_curve;
	d->curve_start = 75;
	d->curve_end = 90;
	d->curve_min_rpm = 3600;
	d->curve_max_rpm = 6400;
	d->manual_rpm = 2300;
	d->interval_ms = 1000;
	d->mode = MODE_AUTO;

	ret = aph8_selftest(d);
	if (ret)
		return ret;

	hw = devm_hwmon_device_register_with_info(&pdev->dev, DRVNAME, d,
						  &aph8_chip, NULL);
	if (IS_ERR(hw))
		return PTR_ERR(hw);

	m = sysfs_match_string(mode_names, start_mode);
	mutex_lock(&d->lock);
	aph8_set_mode(d, m < 0 ? MODE_QUIET : m);
	mutex_unlock(&d->lock);

	INIT_DELAYED_WORK(&d->work, aph8_work);
	schedule_delayed_work(&d->work, 0);
	return 0;
}

/* Stop the control loop and hand the fans back to the EC. */
static void aph8_stop(struct aph8 *d)
{
	mutex_lock(&d->lock);
	d->stopped = true;
	mutex_unlock(&d->lock);
	cancel_delayed_work_sync(&d->work);
	mutex_lock(&d->lock);
	ec_release(d);
	mutex_unlock(&d->lock);
}

static void aph8_remove(struct platform_device *pdev)
{
	aph8_stop(platform_get_drvdata(pdev));
}

static void aph8_shutdown(struct platform_device *pdev)
{
	aph8_stop(platform_get_drvdata(pdev));
}

static int aph8_suspend(struct device *dev)
{
	aph8_stop(dev_get_drvdata(dev));
	return 0;
}

static int aph8_resume(struct device *dev)
{
	struct aph8 *d = dev_get_drvdata(dev);

	mutex_lock(&d->lock);
	d->stopped = false;
	d->tcpu_ema_m = 0;
	d->sen1_ema_m = 0;
	mutex_unlock(&d->lock);
	/* give the EC some time after wake-up before taking over again */
	schedule_delayed_work(&d->work, msecs_to_jiffies(3000));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(aph8_pm, aph8_suspend, aph8_resume);

static struct platform_driver aph8_driver = {
	.driver = {
		.name = DRVNAME,
		.dev_groups = aph8_groups,
		.pm = pm_sleep_ptr(&aph8_pm),
	},
	.probe = aph8_probe,
	.remove = aph8_remove,
	.shutdown = aph8_shutdown,
};

/* Exact match only: the EC addresses are specific to this BIOS/EC version. */
static const struct dmi_system_id aph8_dmi[] __initconst = {
	{
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_MATCH(DMI_PRODUCT_NAME, "83AM"),
			DMI_MATCH(DMI_BIOS_VERSION, "MKCN39WW"),
		},
	},
	{ }
};

static int __init aph8_init(void)
{
	int ret;

	if (!dmi_check_system(aph8_dmi) && !force) {
		pr_err(DRVNAME ": only for IdeaPad Pro 5 14APH8 (83AM) with BIOS MKCN39WW\n");
		return -ENODEV;
	}

	ret = platform_driver_register(&aph8_driver);
	if (ret)
		return ret;

	aph8_pdev = platform_device_register_simple(DRVNAME, PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(aph8_pdev)) {
		platform_driver_unregister(&aph8_driver);
		return PTR_ERR(aph8_pdev);
	}
	if (!platform_get_drvdata(aph8_pdev)) {	/* probe failed */
		platform_device_unregister(aph8_pdev);
		platform_driver_unregister(&aph8_driver);
		return -ENODEV;
	}
	return 0;
}

static void __exit aph8_exit(void)
{
	platform_device_unregister(aph8_pdev);
	platform_driver_unregister(&aph8_driver);
}

module_init(aph8_init);
module_exit(aph8_exit);

MODULE_AUTHOR("Dominik Schütz <do.sch.dev@gmail.com>");
MODULE_DESCRIPTION("Quieter fan control for Lenovo IdeaPad Pro 5 14APH8 (EC 1.39)");
MODULE_VERSION("1.0");
MODULE_LICENSE("GPL");
