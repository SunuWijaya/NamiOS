/*
 * redfin (Pixel 5) vibration motor: TI DRV2624 (LRA, open loop) at I2C 0x5a on GENI SE9
 * (QUPv3 wrapper 1 SE3, 0x0098c000), enable/reset line PM7250B GPIO1.
 *
 * Sources: lito-redfin-haptics.dtsi and drivers/input/misc/drv2624.c (redbull kernel), the
 * live DT (i2c@98c000, pins gpio46/47 "qup13" = TLMM WEST, function 1), gcc-lito.c
 * (wrap1 s3 RCG 0x183a0 / CBCR 0x1839c, vote 0x52008 bits 18-21 + 25). The GENI I2C FIFO
 * code is sweet_touch.c's (sunfish SE7) with this SE's addresses.
 *
 * Boot-arg sweethaptic=1: bring it up (once, on its own thread, 8 s after start);
 * sweethaptic=2: also one 80 ms buzz when it is ready. sweet_haptic_buzz(ms, strength)
 * (strength 1..127, open-loop RTP level) is the kernel API; the poke/command line
 * "v MS [STRENGTH]" calls it (tools/flame-cmd.py 'v 200').
 *
 * 0912: for iOS, sysctl kern.sweet_haptic (write-only, any user) queues one pulse for the
 * driver's thread, which stays up after bring-up and plays requests in order, newest
 * winning: value = ms | strength << 16 (ms 1..2000, strength 1..127; 0 = defaults). The
 * caller never waits on I2C. SweetHaptics.dylib (phone/haptics) maps UIKit's feedback
 * generators and AudioServicesPlaySystemSound(kSystemSoundID_Vibrate) onto it.
 *
 * 0914: the worker follows a level instead of playing fixed pulses: sweet_haptic_drive(strength,
 * ms) keeps the motor on at that RTP level for at least ms more (a newer level replaces it at
 * once), then stops it. /dev/redwood-haptic (bsd/dev/sweet_audio.c) drives it from the waveform
 * iOS plays on its "Actuator" audio device, as on an iPhone X. At most HAP_MAX_ON_MS on without a
 * break, then it rests as long.
 *
 * Writes outside the SE and the motor: GCC branch votes and the SE9 RCG (XO), the two TLMM
 * pin configs, and three PM7250B GPIO1 registers (output high = motor enabled).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_pmic.h"
#include "nami_kpi.h"

extern kern_return_t thread_terminate(thread_t);
extern void thread_deallocate(thread_t);
void sweet_haptic_init(void);
int sweet_haptic_buzz(unsigned ms, unsigned strength);
int sweet_haptic_request(unsigned ms, unsigned strength);
int sweet_haptic_drive(unsigned ms, unsigned strength);

/* DRV2624 */
#define DRV_ID          0x00
#define DRV_STATUS      0x01
#define DRV_INT_EN      0x02
#define DRV_MODE        0x07
#define DRV_CONTROL1    0x08
#define DRV_GO          0x0c
#define DRV_CONTROL2    0x0d
#define DRV_RTP         0x0e
#define DRV_RATED       0x1f
#define DRV_OD_CLAMP    0x20
#define DRV_CAL_COMP    0x21
#define DRV_CAL_BEMF    0x22
#define DRV_LOOP        0x23
#define DRV_DRIVE_TIME  0x27
#define DRV_BLK_IDISS   0x28
#define DRV_ZC_OD       0x29
#define DRV_LRA_OL_CTRL 0x2c
#define DRV_OL_PERIOD_H 0x2e
#define DRV_OL_PERIOD_L 0x2f

static struct {
	nami_i2c_bus_t *bus;
	uint64_t se_pa;
	uint8_t  addr;
	bool     has_rst;
	bool     rst_is_pmic;
	unsigned rst_sid;
	unsigned rst_base;      /* PMIC GPIO peripheral base (e.g. 0xc000) */
	unsigned rst_pin;       /* TLMM GPIO pin when !rst_is_pmic */
	uint32_t bus_khz;
	/* DRV2624 LRA tuning parameters from FDT (with safe defaults) */
	uint32_t rated_v;
	uint32_t odclamp_v;
	uint32_t lra_freq;
	uint32_t ol_lra_freq;
	uint32_t bemf_factor;
	uint32_t bemf_gain;
	uint32_t loop_gain;
	uint32_t voltage_comp;
	uint32_t blanking_time;
	uint32_t idiss_time;
	uint32_t zc_det_time;
	uint32_t wave_shape;
	uint32_t wave_interval;
	uint32_t fb_brake_factor;
	bool ready, dead;
} hp;
static uint32_t hap_se9_khz = 400;      /* SYS-08: 400 kHz Fast Mode (fallback: 100 via se9khz=100 or kern.sweet_se9_khz) */
static bool hap_drv_rtp;                /* SYS-08: DRV_MODE[1:0] already 0 (RTP); skip redundant read-modify-write per tap */
static LCK_GRP_DECLARE(sweet_haptic_grp, "sweet_haptic");
static LCK_MTX_DECLARE(sweet_haptic_lock, &sweet_haptic_grp);
static int hap_sleep_chan;
static int hap_req_chan;
static volatile uint32_t hap_req;       /* pending: ms | strength << 16; 0 = none */
static volatile uint32_t hap_reqs;
#define HAP_MAX_ON_MS   1500u

static void
hap_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&hap_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static bool
hap_fdt_pmic_sid(nami_fdt_node_t node, unsigned *out_sid)
{
	for (nami_fdt_node_t cur = nami_fdt_parent(node); cur >= 0; cur = nami_fdt_parent(cur)) {
		if (nami_fdt_node_is_compatible(cur, "qcom,spmi-pmic")) {
			uint32_t sid = 0;
			if (nami_fdt_get_u32_index(cur, "reg", 0, &sid) && sid <= 15u) {
				*out_sid = sid;
				return true;
			}
		}
	}
	return false;
}

static bool
hap_probe_fdt(void)
{
	if (!nami_fdt_available()) {
		printf("SWEET HAPTIC: no live FDT, skipping\n");
		return false;
	}
	nami_fdt_node_t node = NAMI_FDT_NODE_INVALID;
	nami_fdt_node_t parent = NAMI_FDT_NODE_INVALID;
	while ((node = nami_fdt_next_node(node, NULL)) != NAMI_FDT_NODE_INVALID) {
		if (!nami_fdt_node_enabled(node) || !nami_fdt_node_is_compatible(node, "ti,drv2624")) {
			continue;
		}
		parent = nami_fdt_parent(node);
		if (parent != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(parent)) {
			break;
		}
	}
	if (node == NAMI_FDT_NODE_INVALID) {
		printf("SWEET HAPTIC: no ti,drv2624 in FDT, skipping\n");
		return false;
	}
	uint64_t se_pa = 0;
	uint32_t addr = 0;
	if (!nami_fdt_get_reg(parent, 0, &se_pa, NULL) || se_pa == 0 ||
	    !nami_fdt_get_u32_index(node, "reg", 0, &addr) || addr == 0 || addr > 0x7fu) {
		printf("SWEET HAPTIC: ti,drv2624 invalid FDT bus/addr, skipping\n");
		return false;
	}
	hp.se_pa = se_pa;
	hp.addr = (uint8_t)addr;

	uint32_t freq_hz = 0;
	if (nami_fdt_get_u32(parent, "qcom,clk-freq-out", &freq_hz) ||
	    nami_fdt_get_u32(parent, "clock-frequency", &freq_hz)) {
		hp.bus_khz = (freq_hz >= 400000u) ? 400u : 100u;
	} else {
		hp.bus_khz = hap_se9_khz;
	}

	nami_fdt_node_t ctrl = NAMI_FDT_NODE_INVALID;
	uint32_t pin = 0, flags = 0;
	if (nami_fdt_get_gpio(node, "ti,reset-gpio", 0, &ctrl, &pin, &flags) ||
	    nami_fdt_get_gpio(node, "reset-gpios", 0, &ctrl, &pin, &flags) ||
	    nami_fdt_get_gpio(node, "enable-gpios", 0, &ctrl, &pin, &flags)) {
		if (ctrl != NAMI_FDT_NODE_INVALID && nami_fdt_node_is_compatible(ctrl, "qcom,spmi-gpio")) {
			unsigned sid = 0;
			uint32_t base = 0;
			if (hap_fdt_pmic_sid(ctrl, &sid) &&
			    nami_fdt_get_u32_index(ctrl, "reg", 0, &base) && pin >= 1u) {
				hp.has_rst = true;
				hp.rst_is_pmic = true;
				hp.rst_sid = sid;
				hp.rst_base = base + (pin - 1u) * 0x100u;
			}
		} else {
			hp.has_rst = true;
			hp.rst_is_pmic = false;
			hp.rst_pin = pin;
		}
	}

	/* DRV2624 LRA tuning parameters from FDT (safe open-loop LRA defaults if omitted). */
	hp.rated_v         = 109u;
	hp.odclamp_v       = 161u;
	hp.lra_freq        = 172u;
	hp.ol_lra_freq     = 155u;
	hp.bemf_factor     = 150u;
	hp.bemf_gain       = 0u;
	hp.loop_gain       = 0u;
	hp.voltage_comp    = 18u;
	hp.blanking_time   = 2u;
	hp.idiss_time      = 2u;
	hp.zc_det_time     = 0u;
	hp.wave_shape      = 1u;
	hp.wave_interval   = 1u;
	hp.fb_brake_factor = 0u;
	(void)nami_fdt_get_u32(node, "ti,rated-voltage",   &hp.rated_v);
	(void)nami_fdt_get_u32(node, "ti,odclamp-voltage", &hp.odclamp_v);
	(void)nami_fdt_get_u32(node, "ti,lra-frequency",   &hp.lra_freq);
	(void)nami_fdt_get_u32(node, "ti,ol-lra-frequency",&hp.ol_lra_freq);
	(void)nami_fdt_get_u32(node, "ti,bemf-factor",     &hp.bemf_factor);
	(void)nami_fdt_get_u32(node, "ti,bemf-gain",       &hp.bemf_gain);
	(void)nami_fdt_get_u32(node, "ti,loop-gain",       &hp.loop_gain);
	(void)nami_fdt_get_u32(node, "ti,voltage-comp",    &hp.voltage_comp);
	(void)nami_fdt_get_u32(node, "ti,blanking-time",   &hp.blanking_time);
	(void)nami_fdt_get_u32(node, "ti,idiss-time",      &hp.idiss_time);
	(void)nami_fdt_get_u32(node, "ti,zc-det-time",     &hp.zc_det_time);
	(void)nami_fdt_get_u32(node, "ti,lra-wave-shape",  &hp.wave_shape);
	(void)nami_fdt_get_u32(node, "ti,waveform-interval",&hp.wave_interval);
	(void)nami_fdt_get_u32(node, "ti,fb-brake-factor", &hp.fb_brake_factor);
	if (hp.lra_freq == 0 || hp.lra_freq > 1000u) {
		hp.lra_freq = 172u;
	}
	if (hp.ol_lra_freq == 0) {
		hp.ol_lra_freq = 155u;
	}

	printf("SWEET HAPTIC: FDT bound se=%#llx addr=%#x khz=%u rst=%s",
	    (unsigned long long)hp.se_pa, hp.addr, hp.bus_khz,
	    !hp.has_rst ? "none" : hp.rst_is_pmic ? "spmi" : "tlmm");
	if (hp.has_rst && hp.rst_is_pmic) {
		printf("(%u:%#x)\n", hp.rst_sid, hp.rst_base);
	} else if (hp.has_rst) {
		printf("(gpio%u)\n", hp.rst_pin);
	} else {
		printf("\n");
	}
	return true;
}

/* Enable reset/NRST line via core/nami_pmic.h (PMIC GPIO) or core/nami_bus.h (SoC GPIO). */
static bool
hap_enable_line(void)
{
	if (!hp.has_rst) {
		return true;
	}
	if (!hp.rst_is_pmic) {
		if (!nami_gpio_pin_ready(hp.rst_pin)) {
			printf("SWEET HAPTIC: GPIO rst gpio%u unavailable\n", hp.rst_pin);
			return false;
		}
		return nami_gpio_config(hp.rst_pin, NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH,
		    NAMI_GPIO_PULL_NONE, 2u, 0u) == 0;
	}
	(void)nami_pmic_register_range(hp.rst_sid, hp.rst_base, hp.rst_base | 0xffu,
	    NAMI_PMIC_PERM_READ | NAMI_PMIC_PERM_WRITE_QUIET);
	if (nami_pmic_init() != 0) {
		printf("SWEET HAPTIC: PMIC bus unavailable\n");
		return false;
	}
	uint8_t type = 0, sub = 0;
	if (nami_pmic_read(hp.rst_sid, hp.rst_base + 0x04u, &type) != 0 ||
	    nami_pmic_read(hp.rst_sid, hp.rst_base + 0x05u, &sub) != 0) {
		return false;
	}
	if (type != 0x10) {
		printf("SWEET HAPTIC: SPMI %u:%#x is type %#x subtype %#x, not a GPIO\n",
		    hp.rst_sid, hp.rst_base, type, sub);
		return false;
	}
	/* DIG_OUT_SOURCE_CTL 0x44 = 0x80 (high), MODE_CTL 0x40 = 1 (output), EN_CTL 0x46 = 0x80 */
	static const struct { uint8_t off, val; } seq[] = { { 0x44, 0x80 }, { 0x40, 0x01 }, { 0x46, 0x80 } };
	for (unsigned i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
		if (nami_pmic_write_quiet(hp.rst_sid, hp.rst_base + seq[i].off, seq[i].val) != 0) {
			printf("SWEET HAPTIC: SPMI write %u:%#x failed\n", hp.rst_sid, hp.rst_base + seq[i].off);
			return false;
		}
	}
	uint8_t mode = 0, src = 0, en = 0;
	(void)nami_pmic_read(hp.rst_sid, hp.rst_base + 0x40u, &mode);
	(void)nami_pmic_read(hp.rst_sid, hp.rst_base + 0x44u, &src);
	(void)nami_pmic_read(hp.rst_sid, hp.rst_base + 0x46u, &en);
	printf("SWEET HAPTIC: PMIC GPIO %u:%#x (subtype %#x) mode %#x out %#x en %#x\n",
	    hp.rst_sid, hp.rst_base, sub, mode, src, en);
	return true;
}

static int
drv_read(uint8_t reg, uint8_t *val)
{
	return nami_i2c_write_read(hp.bus, hp.addr, &reg, 1, val, 1);
}

static int
drv_write(uint8_t reg, uint8_t val)
{
	uint8_t b[2] = { reg, val };
	return nami_i2c_write_read(hp.bus, hp.addr, b, 2, NULL, 0);
}

static int
drv_bits(uint8_t reg, uint8_t mask, uint8_t val)
{
	uint8_t old = 0;
	int err = drv_read(reg, &old);
	return err ? err : drv_write(reg, (uint8_t)((old & ~mask) | (val & mask)));
}

/* drv2624.c dev_init_platform_data with FDT tuning values */
static int
drv_config(void)
{
	const unsigned lra = hp.lra_freq, ol_lra = hp.ol_lra_freq;
	uint8_t drive_time = (uint8_t)(5u * (1000u - lra) / lra);
	unsigned ol_period = 1000000000u / (24615u * ol_lra);
	int err = 0;
	err |= drv_bits(DRV_MODE, 0x0c, 0x02 << 2);                     /* pin: interrupt */
	err |= drv_bits(DRV_CONTROL1, 0x80 | 0x40 | 0x10, 0x80 | 0x40 | 0x10);  /* LRA, open loop, auto brake ok */
	err |= drv_bits(DRV_CONTROL2, 0x80, 0x00);                      /* LRA library */
	err |= drv_write(DRV_RATED, (uint8_t)hp.rated_v);
	err |= drv_write(DRV_OD_CLAMP, (uint8_t)hp.odclamp_v);
	err |= drv_bits(DRV_DRIVE_TIME, 0x1f | 0x80, drive_time);
	err |= drv_bits(DRV_OL_PERIOD_H, 0x03, (uint8_t)((ol_period >> 8) & 3));
	err |= drv_write(DRV_OL_PERIOD_L, (uint8_t)ol_period);
	err |= drv_bits(DRV_LRA_OL_CTRL, 0x01, (uint8_t)(hp.wave_shape & 1u));
	err |= drv_write(DRV_CAL_COMP, (uint8_t)hp.voltage_comp);
	err |= drv_write(DRV_CAL_BEMF, (uint8_t)hp.bemf_factor);
	err |= drv_bits(DRV_LOOP, 0x03, (uint8_t)(hp.bemf_gain & 3u));
	err |= drv_bits(DRV_LOOP, 0x0c, (uint8_t)((hp.loop_gain & 3u) << 2));
	err |= drv_bits(DRV_LOOP, 0x70, (uint8_t)((hp.fb_brake_factor & 7u) << 4));
	err |= drv_bits(DRV_BLK_IDISS, 0xf0, (uint8_t)((hp.blanking_time & 0xfu) << 4));
	err |= drv_bits(DRV_BLK_IDISS, 0x0f, (uint8_t)(hp.idiss_time & 0xfu));
	err |= drv_bits(DRV_ZC_OD, 0x03, (uint8_t)(hp.zc_det_time & 3u));
	err |= drv_bits(DRV_CONTROL2, 0x20, (uint8_t)((hp.wave_interval & 1u) << 5));
	err |= drv_bits(DRV_MODE, 0x03, 0x00);                          /* RTP */
	return err;
}

int
sweet_haptic_buzz(unsigned ms, unsigned strength)
{
	if (!hp.ready || hp.dead) {
		printf("SWEET HAPTIC: not ready\n");
		return ENXIO;
	}
	if (ms == 0 || ms > 2000) {
		ms = 60;
	}
	if (strength == 0 || strength > 127) {
		strength = 127;
	}
	lck_mtx_lock(&sweet_haptic_lock);
	int err = hap_drv_rtp ? 0 : drv_bits(DRV_MODE, 0x03, 0x00);
	if (!err) {
		hap_drv_rtp = true;
	}
	err |= drv_write(DRV_RTP, (uint8_t)strength);
	err |= drv_write(DRV_GO, 0x01);
	if (!err) {
		hap_sleep(ms);
	}
	err |= drv_write(DRV_GO, 0x00);
	uint8_t st = 0;
	(void)drv_read(DRV_STATUS, &st);
	lck_mtx_unlock(&sweet_haptic_lock);
	static unsigned logs;
	if (logs++ < 6 || err) {
		printf("SWEET HAPTIC: buzz %u ms strength %u -> %d (status %#x)\n", ms, strength, err, st);
	}
	return err ? EIO : 0;
}

static void
hap_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t mode = 0;
	PE_parse_boot_argn("sweethaptic", &mode, sizeof(mode));
	hap_sleep(8000);
	if (!hap_probe_fdt()) {
		goto out;
	}
	if (!hap_enable_line()) {
		goto out;
	}
	hap_sleep(5);
	uint32_t khz = hp.bus_khz;
	(void)PE_parse_boot_argn("se9khz", &khz, sizeof(khz));
	hp.bus = nami_i2c_open_by_fdt_pa(hp.se_pa, khz, NAMI_I2C_OPEN_LATCH_FAIL);
	if (!hp.bus) {
		printf("SWEET HAPTIC: I2C open @%#llx failed\n", (unsigned long long)hp.se_pa);
		goto out;
	}
	if (khz != nami_i2c_get_khz(hp.bus)) {
		(void)nami_i2c_set_khz(hp.bus, khz);
	}
	hap_se9_khz = nami_i2c_get_khz(hp.bus);
	uint8_t id = 0xff, st = 0xff;
	int err = drv_read(DRV_ID, &id);
	(void)drv_read(DRV_STATUS, &st);
	printf("SWEET HAPTIC: drv2624 id %#x status %#x (err %d, irq %#x)\n", id, st, err,
	    nami_i2c_last_status(hp.bus));
	if (err || (id & 0xf0) != 0x00) {
		printf("SWEET HAPTIC: no DRV2624 at %#x\n", hp.addr);
		goto out;
	}
	err = drv_config();
	printf("SWEET HAPTIC: configured (LRA open loop, rated %u, clamp %u, %u kHz) -> %d\n",
	    hp.rated_v, hp.odclamp_v, hap_se9_khz, err);
	if (!err) {
		hap_drv_rtp = true;
		hp.ready = true;
		if (mode >= 2) {
			(void)sweet_haptic_buzz(80, 127);
		}
	}
	/* 0912/0914: the worker: the motor on at the newest level until its time is up. */
	{
		bool on = false;
		uint8_t level = 0;
		uint64_t until = 0, on_since = 0, rest_until = 0;
		unsigned drives = 0;
		while (hp.ready && !hp.dead) {
			uint64_t now = mach_absolute_time(), deadline;
			if (on) {
				deadline = until;
			} else {
				clock_interval_to_deadline(60000, NSEC_PER_MSEC, &deadline);
			}
			(void)assert_wait_deadline(&hap_req_chan, THREAD_UNINT, deadline);
			if (hap_req != 0 || (on && now >= until)) {
				nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			now = mach_absolute_time();
			uint32_t req = __atomic_exchange_n(&hap_req, 0, __ATOMIC_ACQ_REL);
			if (req && now >= rest_until) {
				unsigned ms = req & 0xffffu, strength = (req >> 16) & 0xffu;
				uint64_t t;
				clock_interval_to_deadline(ms, NSEC_PER_MSEC, &t);
				int err = 0;
				lck_mtx_lock(&sweet_haptic_lock);
				if (!on) {
					if (!hap_drv_rtp) {
						err |= drv_bits(DRV_MODE, 0x03, 0x00);
						if (!err) {
							hap_drv_rtp = true;
						}
					}
					err |= drv_write(DRV_RTP, (uint8_t)strength);
					err |= drv_write(DRV_GO, 0x01);
					on = true;
					on_since = now;
					until = t;
				} else {
					if (strength != level) {
						err |= drv_write(DRV_RTP, (uint8_t)strength);
					}
					until = t > until ? t : until;
				}
				lck_mtx_unlock(&sweet_haptic_lock);
				level = (uint8_t)strength;
				if (drives++ < 12 || err) {
					printf("SWEET HAPTIC: drive %u ms level %u%s -> %d\n", ms, strength,
					    on && now != on_since ? " (held)" : "", err);
				}
				if (err) {
					hp.dead = true;
				}
			}
			uint64_t max_on;
			nanoseconds_to_absolutetime((uint64_t)HAP_MAX_ON_MS * NSEC_PER_MSEC, &max_on);
			if (on && (now >= until || hp.dead || now - on_since >= max_on)) {
				lck_mtx_lock(&sweet_haptic_lock);
				(void)drv_write(DRV_GO, 0x00);
				lck_mtx_unlock(&sweet_haptic_lock);
				if (now - on_since >= max_on) {
					rest_until = now + max_on;
					printf("SWEET HAPTIC: on for %u ms: resting as long\n", HAP_MAX_ON_MS);
				}
				on = false;
				level = 0;
			}
		}
	}
out:
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

/* The motor on at strength (1..127) for at least ms more, from the driver's thread; newest wins. */
int
sweet_haptic_drive(unsigned ms, unsigned strength)
{
	if (!hp.ready || hp.dead) {
		return ENXIO;
	}
	ms = ms == 0 ? 1 : ms > 2000 ? 2000 : ms;
	strength = strength == 0 ? 1 : strength > 127 ? 127 : strength;
	__atomic_store_n(&hap_req, ms | (strength << 16), __ATOMIC_RELEASE);
	hap_reqs++;
	thread_wakeup(&hap_req_chan);
	return 0;
}

/* A pulse (kern.sweet_haptic): 0 = defaults (60 ms, full strength). */
int
sweet_haptic_request(unsigned ms, unsigned strength)
{
	if (!hp.ready || hp.dead) {
		return ENXIO;
	}
	if (ms == 0 || ms > 2000) {
		ms = 60;
	}
	if (strength == 0 || strength > 127) {
		strength = 127;
	}
	return sweet_haptic_drive(ms, strength);
}

static int
sysctl_sweet_haptic SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0;
	int changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)hap_reqs, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	return sweet_haptic_request((unsigned)value & 0xffffu, ((unsigned)value >> 16) & 0xffu);
}
SYSCTL_PROC(_nami_audio, OID_AUTO, haptic, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_haptic, "I", "SWEET vibration: write ms | strength << 16");

static int
sysctl_sweet_se9_khz SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = (int)hap_se9_khz;
	int changed = 0;
	int error = nami_kpi_sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 100 && value != 400) {
		return EINVAL;
	}
	lck_mtx_lock(&sweet_haptic_lock);
	if (hp.bus != NULL) {
		(void)nami_i2c_set_khz(hp.bus, (unsigned)value);
		hap_se9_khz = nami_i2c_get_khz(hp.bus);
		printf("SWEET HAPTIC: SE9 I2C clock set to %u kHz\n", hap_se9_khz);
	} else {
		hap_se9_khz = (unsigned)value;
	}
	lck_mtx_unlock(&sweet_haptic_lock);
	return 0;
}
SYSCTL_PROC(_nami_audio, OID_AUTO, se9_khz, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_se9_khz, "I", "SYS-08: QUPv3 SE9 I2C bus clock in kHz (100 or 400)");

void
sweet_haptic_init(void)
{
	uint32_t mode = 0;
	PE_parse_boot_argn("sweethaptic", &mode, sizeof(mode));
	if (!mode) {
		return;
	}
	thread_t t;
	if (nami_kpi_kernel_thread_start_priority(hap_thread, NULL, 92, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}

#include "nami_haptic.h"
#if CONFIG_NAMI_BRINGUP_DEBUG
#include "nami_poke.h"
static void
sweet_haptic_poke_v(const char *s, const char *end)
{
	uint64_t a = 0, b = 0;
	(void)nami_poke_num(&s, end, &a);
	bool hb = nami_poke_num(&s, end, &b);
	printf("POKE: v %llu ms -> %d\n", a, sweet_haptic_buzz((unsigned)a, hb ? (unsigned)b : 127));
}
#endif
static const struct nami_haptic_ops sweet_haptic_ops = {
	NAMI_OPS_INIT(NAMI_HAPTIC_OPS_ABI_VERSION, struct nami_haptic_ops),
	.drive   = sweet_haptic_drive,
	.request = sweet_haptic_request,
};

static void
sweet_haptic_startup(void)
{
	nami_haptic_register(&sweet_haptic_ops);
#if CONFIG_NAMI_BRINGUP_DEBUG
	nami_poke_register_op('v', false, sweet_haptic_poke_v);
#endif
	sweet_haptic_init();
}

#include "nami_startup.h"
NAMI_STARTUP_ENTRY(90, "haptic", sweet_haptic_startup);
#endif /* ARM64_BOARD_CONFIG_NAMI */
