/*
 * redfin (Pixel 5) flashlight: the PM8150L flash LED module ("qcom,qpnp-flash-led-v2"), SPMI slave 5,
 * peripheral 0xd3 (registers 0xd300..0xd3ff). The rear flash LED is on channels 0 and 1 together
 * (camera-flash@0: torch-source led:torch_0 + led:torch_1, switch-source led:switch_2, mask 0x3).
 *
 * Sources: the live DT (/soc/qcom,spmi@c440000/qcom,pm8150l@5/qcom,leds@d300: torch current-ma 300,
 * max-current 500, ires-ua 12500, hdrm 325 mV) and drivers/leds/leds-qpnp-flash-v2.c of the redbull
 * kernel (LineageOS android_kernel_google_redbull), read as data:
 *
 *   on    IRES (0x47) = 2 bits per channel (0 = 12.5 mA steps; 3 = 5 mA steps, the PM8150L workaround
 *         for <= 20 mA), STROBE_CTRL(ch) (0x49 + ch) bit 2 clear (software strobe), TGR_CURRENT(ch)
 *         (0x43 + ch) = round(mA / step) - 1, SAFETY_TMR(ch) (0x40 + ch) = 0x13 (no timer: torch),
 *         MOD_CTRL (0x46) bit 7, then EN_LED_CTRL (0x4c) bits 0-1.
 *   off   EN_LED_CTRL bits 0-1 clear, MOD_CTRL bit 7 clear, TGR_CURRENT 0, SAFETY_TMR 0x13.
 *   faults  INT_RT_STS (0x10) bit 0 (led-fault-irq), LED_STATUS1 (0x08) != 0 (open/short),
 *         LED_STATUS2 (0x09) bit 4 (VPH droop), as qpnp_flash_led_irq_handler reads them.
 *         LED_STATUS2 bits 2:0 (OTST) are not faults: Linux reads them only to pick a derating
 *         step after lowering the thresholds itself (r15a lit 50 mA and saw 0x04 after 1.4 s).
 *   heat  the PM8150L's own temperature alarm (SID 4, 0x2400, qcom-spmi-temp-alarm.c: STATUS
 *         0x08, stage [1:0] on GEN1 / state [6:4] on GEN2): any stage above 0 and the light goes off.
 *
 * Writes go through one function that only takes the registers above on that one peripheral (the
 * arbiter channel is checked to be SID 5 / 0xd3 and owned by the APPS EE), and every write is read
 * back. Any surprise turns the light off and stops the driver for the rest of the boot (the
 * writes that turn it off are always allowed, also after a failure: r15a's were not).
 *
 * Boot-arg sweettorch=1: a look only (the module's type, subtype, and registers, nothing written);
 * sweettorch=2: the light can be switched: poke/command line "t MA [MS]" (tools/flame-cmd.py 't 50 1000'),
 * sysctl kern.sweet_torch (any user) = level 0..1000, thousandths of the torch current; 0 is off.
 * sweettorch=3: as 2, plus one 400 ms flash at the lowest current when ready.
 *
 * Limits whatever asks: at most sweettorch_ma per channel (default 100, never above 200: Android's own
 * torch is 300 mA per channel, its maximum 500); on for at most sweettorch_secs at a time (default 120,
 * never above 600), then off until asked again; ten checks a second for the faults above while lit.
 *
 * 0933: the flash for a camera frame (sweet_torch_flash(), /dev/redwood-camera's FLASH): lit at once from the
 * camera's frame loop, with the module's own safety timer (SAFETY_TMR(ch) = 0x80 | (ms / 10 - 1), as
 * leds-qpnp-flash-v2.c sets it for a flash: the LED goes off by itself when the time is up, whatever the software
 * does). At most sweettorch_flash_ma per channel (default 300, never above 300 until there are thermal and VPH
 * droop numbers) for at most 100 ms; a metering pre-flash at the torch's current (<= sweettorch_ma) may last 500 ms.
 * Not while the light is on as a torch (EBUSY). One lock (torch_lock) keeps the camera's calls and this thread's
 * apart.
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
#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"
#include "nami_spmi.h"
#include "nami_qcom_pmic_profile.h"
#include "nami_kpi.h"

extern int sweet_thermal_torch_dc(void);        /* 1062: sweet_thermal.c */
extern kern_return_t thread_terminate(thread_t);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
void sweet_torch_init(void);
int sweet_torch_set(unsigned ma, unsigned ms);
int sweet_torch_flash(unsigned ma, unsigned *ms, bool pre);
void sweet_torch_flash_off(void);

#define FL_TYPE         0x04            /* 0x18 = flash LED module */
#define FL_SUBTYPE      0x05
#define FL_STATUS1      0x08
#define FL_STATUS2      0x09
#define  FL_VPH_DROOP   0x10
#define  FL_OTST        0x07
#define FL_INT_RT_STS   0x10
#define  FL_RT_FAULT    0x01
#define FL_SAFETY(ch)   (0x40 + (ch))
#define  FL_SAFETY_OFF  0x13
#define FL_TGR(ch)      (0x43 + (ch))
#define FL_MOD_CTRL     0x46
#define  FL_MOD_EN      0x80
#define FL_IRES         0x47
#define FL_STROBE(ch)   (0x49 + (ch))
#define  FL_SW_STROBE   0x04            /* HW_SW_STROBE_SEL: clear = software */
#define FL_EN_LED       0x4c
#define FL_HDRM(ch)     (0x4d + (ch))
#define FL_CHICKEN      0x87            /* bit 0: current can change while lit */
#define FL_MAX_CH       3u

#define TORCH_MA_DEFAULT 100u
#define TORCH_MA_CAP     200u
#define TORCH_S_DEFAULT  120u
#define TORCH_S_CAP      600u
#define FLASH_MA_DEFAULT 300u            /* 0933 */
#define FLASH_MA_CAP     300u
#define FLASH_MS_CAP     100u
#define PREFLASH_MS_CAP  500u
/*
 * 1062: the temperature-alarm probe is tried ALARM_TRIES times, ALARM_GAP_MS apart (r5au1f: one read raced
 * sweet_keys.c and the torch refused everything for the whole boot). Without the alarm the torch still works,
 * at most sweettorch_noalarm_ma per channel (default 50, never above sweettorch_ma), and goes off when tsens
 * (the camera block, else the hottest sensor) reaches sweettorch_tsens_dc deci-degC (default 550).
 * sysctl kern.sweet_torch_reinit = 1: probe again (and start the driver again if it had stopped).
 */
#define ALARM_TRIES      5u
#define ALARM_GAP_MS     20u
#define NOALARM_MA_DEFAULT 50u
#define TSENS_DC_DEFAULT 550

static struct {
	bool     fdt_probed, fdt_ok;
	unsigned fl_sid, fl_base;
	uint8_t  ch_mask;               /* active LED channel bitmask from FDT (e.g. 0x3) */
	bool     has_alarm;
	unsigned alarm_sid, alarm_base;
	bool alarm_gen2;
	bool alarm_ok;                  /* 1062: the PMIC temperature alarm probed fine */
	unsigned noalarm_ma;            /* 1062 */
	int tsens_dc;                   /* 1062 */
	unsigned max_ma, max_s;
	bool ready, dead, lit, on_the_fly;
	bool flash;                     /* 0933: lit as a flash (the safety timer running) */
	unsigned flash_ma, flashes;
	unsigned lit_ma;
	uint64_t lit_since;
	unsigned writes;
} tc;
static int torch_chan;
static int torch_sleep_chan;
static volatile uint32_t torch_req;     /* bit 31 = new; [15:0] mA per channel; 0 = off */
static volatile uint32_t torch_req_ms;  /* 0 = until max_s */
static volatile unsigned torch_level;   /* last sysctl level */
static LCK_GRP_DECLARE(torch_grp, "sweet_torch");
static LCK_MTX_DECLARE(torch_lock, &torch_grp);        /* 0933: the camera's flash calls and this thread */
static volatile uint32_t torch_running;         /* 1062: torch_thread exists */
static volatile uint32_t torch_reinit_req;      /* 1062: kern.sweet_torch_reinit while it runs */
static unsigned torch_reinits;
static int torch_alarm_pub;                     /* 1062: kern.sweet_torch_alarm */

static void
tc_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&torch_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static bool
tc_fdt_pmic_sid(nami_fdt_node_t node, unsigned *out_sid)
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
tc_probe_fdt(void)
{
	if (tc.fdt_probed) {
		return tc.fdt_ok;
	}
	tc.fdt_probed = true;

	/* Seed defaults from registered pmic.qcom data profile (SYS-53). */
	struct nami_profile_info pinfo;
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_qcom_pmic_profile *prof =
	    nami_qcom_pmic_profile_lookup(nami_board_codename(), nami_board_soc(), &pinfo);
	bool from_prof = false;
	if (prof != NULL && prof->flash_sid != NAMI_QCOM_PMIC_SID_NONE && prof->flash_base != 0) {
		from_prof = true;
		tc.fl_sid = prof->flash_sid;
		tc.fl_base = prof->flash_base;
		tc.ch_mask = prof->flash_ch_mask ? prof->flash_ch_mask : 0x1u;
		if (prof->temp_alarm_sid != NAMI_QCOM_PMIC_SID_NONE && prof->temp_alarm_base != 0) {
			tc.has_alarm = true;
			tc.alarm_sid = prof->temp_alarm_sid;
			tc.alarm_base = prof->temp_alarm_base;
		}
	}

	bool from_fdt = false;
	if (nami_fdt_available()) {
		nami_fdt_node_t node = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qpnp-flash-led-v2");
		if (node != NAMI_FDT_NODE_INVALID) {
			unsigned fl_sid = 0;
			uint32_t fl_base = 0;
			if (tc_fdt_pmic_sid(node, &fl_sid) &&
			    nami_fdt_get_u32_index(node, "reg", 0, &fl_base) && fl_base <= 0xff00u) {
				uint8_t mask = 0;
				for (nami_fdt_node_t ch = nami_fdt_first_child(node); ch != NAMI_FDT_NODE_INVALID;
				    ch = nami_fdt_next_sibling(ch)) {
					if (!nami_fdt_node_enabled(ch)) {
						continue;
					}
					const char *lbl = nami_fdt_get_string(ch, "label");
					uint32_t id = 0;
					if (lbl && strcmp(lbl, "torch") == 0 &&
					    nami_fdt_get_u32(ch, "qcom,id", &id) && id < FL_MAX_CH) {
						mask |= (uint8_t)(1u << id);
					}
				}
				if (mask == 0) {
					mask = 0x1u;
				}
				from_fdt = true;
				tc.fl_sid = fl_sid;
				tc.fl_base = fl_base;
				tc.ch_mask = mask;

				/* Locate the companion PMIC temp-alarm (same PMIC pair: sid & ~1 or sid). */
				unsigned pair_sid = fl_sid & ~1u;
				nami_fdt_node_t an = NAMI_FDT_NODE_INVALID;
				while ((an = nami_fdt_next_node(an, NULL)) != NAMI_FDT_NODE_INVALID) {
					if (!nami_fdt_node_enabled(an) ||
					    !nami_fdt_node_is_compatible(an, "qcom,spmi-temp-alarm")) {
						continue;
					}
					unsigned asid = 0;
					uint32_t abase = 0;
					if (tc_fdt_pmic_sid(an, &asid) &&
					    nami_fdt_get_u32_index(an, "reg", 0, &abase) && abase <= 0xff00u &&
					    (asid == pair_sid || asid == fl_sid)) {
						tc.has_alarm = true;
						tc.alarm_sid = asid;
						tc.alarm_base = abase;
						break;
					}
				}
			}
		}
	}

	if (!from_prof && !from_fdt) {
		printf("SWEET TORCH: no pmic.qcom profile or FDT qcom,qpnp-flash-led-v2, skipping\n");
		return false;
	}
	tc.fdt_ok = true;
	const char *bind_src = (from_prof && from_fdt) ? "profile+fdt" :
	    (from_prof ? "profile" : "fdt");
	printf("SWEET TORCH: %s(%s) bound flash=%u:%#x ch_mask=%#x alarm=%s",
	    bind_src, (from_prof && pinfo.owner) ? pinfo.owner : "none",
	    tc.fl_sid, tc.fl_base, tc.ch_mask, tc.has_alarm ? "" : "none");
	if (tc.has_alarm) {
		printf("%u:%#x\n", tc.alarm_sid, tc.alarm_base);
	} else {
		printf("\n");
	}
	return true;
}

static int
tc_read(uint8_t reg, uint8_t *val)
{
	return sweet_spmi_read(tc.fl_sid, tc.fl_base + reg, val);
}

static int
tc_alarm_read(uint8_t reg, uint8_t *val)
{
	if (!tc.has_alarm) {
		return -1;
	}
	return sweet_spmi_read(tc.alarm_sid, tc.alarm_base + reg, val);
}

static bool
tc_writable(uint8_t reg)
{
	switch (reg) {
	case FL_SAFETY(0): case FL_SAFETY(1): case FL_SAFETY(2):
	case FL_TGR(0): case FL_TGR(1): case FL_TGR(2):
	case FL_MOD_CTRL: case FL_IRES:
	case FL_STROBE(0): case FL_STROBE(1): case FL_STROBE(2):
	case FL_EN_LED:
	case 0x50: case 0x51: case 0x52: case 0x55: case 0x5b: case 0x61: case 0x62: case 0x76:
		return true;
	default:
		return false;
	}
}

/*
 * masked write, read back; any mismatch stops the driver. dark = a write that only switches the
 * light off or its current to 0: allowed after the driver stopped, and tried even if the read fails.
 */
static int
tc_write_x(uint8_t reg, uint8_t mask, uint8_t val, bool dark)
{
	uint8_t old = 0, back = 0;
	if (!tc_writable(reg) || (tc.dead && !dark)) {
		return -1;
	}
	if (tc_read(reg, &old)) {
		tc.dead = true;
		if (!dark) {
			return -1;
		}
		old = 0;
	}
	uint8_t v = (uint8_t)((old & ~mask) | (val & mask));
	if (nami_spmi_write_quiet(tc.fl_sid, tc.fl_base + reg, v) || tc_read(reg, &back)) {
		tc.dead = true;
		return -1;
	}
	if ((back & mask) != (val & mask)) {
		printf("SWEET TORCH: %u:%#x wrote %#x read back %#x: stopping\n",
		    tc.fl_sid, tc.fl_base + reg, v, back);
		tc.dead = true;
		return -1;
	}
	if (tc.writes++ < 40) {
		printf("SWEET TORCH: %u:%#x %#x -> %#x\n", tc.fl_sid, tc.fl_base + reg, old, back);
	}
	return 0;
}

static int
tc_write(uint8_t reg, uint8_t mask, uint8_t val)
{
	return tc_write_x(reg, mask, val, false);
}

static void
tc_dump(const char *why)
{
	static const uint8_t regs[] = { FL_TYPE, FL_SUBTYPE, FL_STATUS1, FL_STATUS2, FL_INT_RT_STS,
		                        FL_SAFETY(0), FL_SAFETY(1), FL_TGR(0), FL_TGR(1), FL_MOD_CTRL, FL_IRES,
		                        FL_STROBE(0), FL_STROBE(1), FL_EN_LED, FL_HDRM(0), FL_HDRM(1), 0x48, 0x50, 0x51, 0x52,
		                        0x55, 0x56, 0x57, 0x58, 0x5b, 0x61, 0x62, 0x67, 0x6e, 0x70, 0x71, 0x76, FL_CHICKEN };
	char line[300];
	int n = snprintf(line, sizeof(line), "SWEET TORCH: %s:", why);
	for (unsigned i = 0; i < sizeof(regs) && n < (int)sizeof(line) - 12; i++) {
		uint8_t v = 0;
		if (tc_read(regs[i], &v)) {
			n += snprintf(line + n, sizeof(line) - n, " %02x=??", regs[i]);
		} else {
			n += snprintf(line + n, sizeof(line) - n, " %02x=%02x", regs[i], v);
		}
	}
	printf("%s\n", line);
}

/*
 * qpnp_flash_led_init_settings() with this DT's values (no thermal-thrsh, derate slow/fast, droop or ramp
 * properties: the driver's defaults). r15b: lit, then INT_RT_STS led-fault after ~1.7 s with
 * STATUS1/2 clear; headroom auto mode (0x50), which Linux turns off, is the first suspect.
 */
static int
tc_linux_init(void)
{
	static const struct { uint8_t reg, mask, val; } init[] = {
		{ 0x50, 0xff, 0x00 },   /* HDRM_AUTO_MODE_CTRL: off */
		{ 0x52, 0x03, 0x03 },   /* ISC_DELAY: FLASH_LED_ISC_DELAY_DEFAULT */
		{ 0x51, 0x03, 0x02 },   /* WARMUP_DELAY: FLASH_LED_WARMUP_DELAY_DEFAULT */
		{ 0x76, 0x07, 0x07 },   /* CURRENT_DERATE_EN: vph droop, open, short circuit detection */
		{ 0x55, 0x80, 0x80 },   /* THERMAL_RMP_DN_RATE: OTST1 ramp back up */
		{ 0x5b, 0x77, 0x55 },   /* RGLR_RAMP_RATE: 6.4 us up and down */
		{ 0x62, 0x03, 0x02 },   /* VPH_DROOP_DEBOUNCE */
		{ 0x61, 0x07, 0x05 },   /* VPH_DROOP_THRESHOLD */
		{ 0x61, 0x30, 0x20 },   /* ... hysteresis */
	};
	int err = 0;
	for (unsigned i = 0; i < sizeof(init) / sizeof(init[0]) && !err; i++) {
		err |= tc_write(init[i].reg, init[i].mask, init[i].val);
	}
	return err;
}

static void
tc_off(const char *why)
{
	bool was = tc.lit;
	int err = tc_write_x(FL_EN_LED, tc.ch_mask, 0, true);
	err |= tc_write_x(FL_MOD_CTRL, FL_MOD_EN, 0, true);
	for (unsigned ch = 0; ch < FL_MAX_CH; ch++) {
		if (!(tc.ch_mask & (1u << ch))) {
			continue;
		}
		err |= tc_write_x(FL_TGR(ch), 0x7f, 0, true);
		err |= tc_write_x(FL_SAFETY(ch), 0xff, FL_SAFETY_OFF, true);
	}
	if (err) {
		printf("SWEET TORCH: switching off did not read back (%s)\n", why);
	}
	tc.lit = false;
	tc.flash = false;
	tc.lit_ma = 0;
	if (was) {
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - tc.lit_since, &ns);
		printf("SWEET TORCH: off (%s) after %llu ms%s\n", why, ns / NSEC_PER_MSEC, tc.dead ? ", driver stopped" : "");
	}
}

/* mA per channel -> IRES bits/mask and current code (get_current_reg_code) */
static void
tc_code(unsigned ma, uint8_t *ires_mask, uint8_t *ires, uint8_t *code)
{
	unsigned step_ua = ma <= 20 ? 5000u : 12500u;
	unsigned idx = ma <= 20 ? 3u : 0u;
	unsigned c = (ma * 1000u + step_ua / 2) / step_ua;
	uint8_t im = 0, iv = 0;
	for (unsigned ch = 0; ch < FL_MAX_CH; ch++) {
		if (tc.ch_mask & (1u << ch)) {
			im |= (uint8_t)(3u << (2u * ch));
			iv |= (uint8_t)(idx << (2u * ch));
		}
	}
	*ires_mask = im;
	*ires = iv;
	*code = (uint8_t)(c ? c - 1 : 0);
}

static int
tc_on(unsigned ma)
{
	uint8_t ires_mask, ires, code;
	tc_code(ma, &ires_mask, &ires, &code);
	if (tc.lit && tc.flash) {
		tc_off("the torch after a flash");      /* 0933: (the flash's safety timer would cut the torch short) */
	}
	if (tc.lit && tc.on_the_fly) {
		int err = tc_write(FL_IRES, ires_mask, ires);
		for (unsigned ch = 0; ch < FL_MAX_CH; ch++) {
			if (tc.ch_mask & (1u << ch)) {
				err |= tc_write(FL_TGR(ch), 0x7f, code);
			}
		}
		if (!err) {
			tc.lit_ma = ma;
			printf("SWEET TORCH: %u mA per channel (code %u, ires %#x)\n", ma, code, ires);
		}
		return err;
	}
	if (tc.lit) {
		tc_off("current change");
	}
	int err = tc_write(FL_IRES, ires_mask, ires);
	for (unsigned ch = 0; ch < FL_MAX_CH && !err; ch++) {
		if (!(tc.ch_mask & (1u << ch))) {
			continue;
		}
		err |= tc_write(FL_STROBE(ch), FL_SW_STROBE, 0);
		err |= tc_write(FL_TGR(ch), 0x7f, code);
		err |= tc_write(FL_SAFETY(ch), 0xff, FL_SAFETY_OFF);
	}
	if (!err) {
		err |= tc_write(FL_MOD_CTRL, FL_MOD_EN, FL_MOD_EN);
	}
	if (!err) {
		err |= tc_write(FL_EN_LED, tc.ch_mask, tc.ch_mask);
	}
	if (err) {
		tc_off("write failed");
		return -1;
	}
	tc.lit = true;
	tc.lit_ma = ma;
	tc.lit_since = mach_absolute_time();
	printf("SWEET TORCH: on, %u mA per channel (code %u, ires %#x)\n", ma, code, ires);
	return 0;
}

/* 0933: lit as a flash: ma per channel, the module's safety timer at ms (10 ms steps) */
static int
tc_flash_on(unsigned ma, unsigned ms)
{
	uint8_t ires_mask, ires, code, tmr = (uint8_t)(0x80u | (ms / 10u - 1u));
	tc_code(ma, &ires_mask, &ires, &code);
	if (tc.lit) {
		tc_off("a new flash");
	}
	int err = tc_write(FL_IRES, ires_mask, ires);
	for (unsigned ch = 0; ch < FL_MAX_CH && !err; ch++) {
		if (!(tc.ch_mask & (1u << ch))) {
			continue;
		}
		err |= tc_write(FL_STROBE(ch), FL_SW_STROBE, 0);
		err |= tc_write(FL_TGR(ch), 0x7f, code);
		err |= tc_write(FL_SAFETY(ch), 0xff, tmr);
	}
	if (!err) {
		err |= tc_write(FL_MOD_CTRL, FL_MOD_EN, FL_MOD_EN);
	}
	if (!err) {
		err |= tc_write(FL_EN_LED, tc.ch_mask, tc.ch_mask);
	}
	if (err) {
		tc_off("flash write failed");
		return -1;
	}
	tc.lit = true;
	tc.flash = true;
	tc.lit_ma = ma;
	tc.lit_since = mach_absolute_time();
	if (tc.flashes++ < 20) {
		printf("SWEET TORCH: flash, %u mA per channel for at most %u ms (safety timer %#x)\n", ma, ms, tmr);
	}
	return 0;
}

/* faults while lit: true = keep going */
static bool
tc_check(void)
{
	uint8_t rt = 0, s1 = 0, s2 = 0, alarm = 0;
	static uint8_t otst_said = 0xff;
	if (tc_read(FL_INT_RT_STS, &rt) || tc_read(FL_STATUS1, &s1) || tc_read(FL_STATUS2, &s2) ||
	    (tc.alarm_ok && tc_alarm_read(0x08, &alarm))) {
		tc.dead = true;
		return false;
	}
	unsigned stage = tc.alarm_gen2 ? (alarm >> 4) & 7u : alarm & 3u;
	static unsigned bad_in_a_row, said;
	if (stage) {
		printf("SWEET TORCH: PM8150L temperature stage %u: off\n", stage);
		tc.dead = true;
		return false;
	}
	if (!tc.alarm_ok) {     /* 1062: tsens instead; off (not stopped) when hot */
		int dc = sweet_thermal_torch_dc();
		if (dc != -9999 && dc >= tc.tsens_dc) {
			printf("SWEET TORCH: tsens %d.%d C >= %d.%d C (no temp alarm): off\n", dc / 10, dc % 10,
			    tc.tsens_dc / 10, tc.tsens_dc % 10);
			return false;
		}
	}
	/*
	 * r15c: STATUS1 0x1 and INT_RT_STS 0x4 for one check, 0.7 s after lighting, gone at the next read
	 * with the LED still ramped up (0xd0). Linux only logs these (qpnp_flash_led_irq_handler); the
	 * module protects itself from a real short. So only a fault that stays for 3 checks counts.
	 */
	if ((rt & FL_RT_FAULT) || s1 || (s2 & FL_VPH_DROOP)) {
		if (said++ < 20) {
			printf("SWEET TORCH: fault flags: rt_sts %#x status1 %#x status2 %#x (%u in a row)\n", rt, s1, s2,
			    bad_in_a_row + 1);
		}
		if (++bad_in_a_row >= 3) {
			tc.dead = true;
			return false;
		}
	} else {
		bad_in_a_row = 0;
	}
	if ((s2 & FL_OTST) != otst_said) {
		otst_said = s2 & FL_OTST;
		printf("SWEET TORCH: OTST %#x (derating band, not a fault) at %u mA\n", otst_said, tc.lit_ma);
	}
	return true;
}

/* 1062: the cap per channel now (lower without the temperature alarm) */
static unsigned
tc_cap_ma(void)
{
	return tc.alarm_ok || tc.noalarm_ma > tc.max_ma ? tc.max_ma : tc.noalarm_ma;
}

/* 1062: companion PMIC temperature alarm: TYPE 0x09, SUBTYPE 0x08 (GEN1) / 0x09 (GEN2), STATUS */
static bool
tc_probe_alarm(const char *why)
{
	uint8_t atype = 0, asub = 0, astatus = 0;
	tc.alarm_ok = false;
	torch_alarm_pub = 0;
	if (!tc.has_alarm) {
		printf("SWEET TORCH: no PMIC temp-alarm in FDT; using tsens cutoff at %d.%d C\n",
		    tc.tsens_dc / 10, tc.tsens_dc % 10);
		return false;
	}
	for (unsigned t = 1; t <= ALARM_TRIES; t++) {
		atype = asub = astatus = 0;
		if (!tc_alarm_read(0x04, &atype) && !tc_alarm_read(0x05, &asub) &&
		    !tc_alarm_read(0x08, &astatus) && atype == 0x09 && (asub == 0x08 || asub == 0x09)) {
			tc.alarm_gen2 = asub == 0x09;
			tc.alarm_ok = true;
			torch_alarm_pub = 1;
			printf("SWEET TORCH: PMIC temp-alarm %u:%#x GEN%u, status %#x (%s, try %u)\n",
			    tc.alarm_sid, tc.alarm_base, tc.alarm_gen2 ? 2 : 1, astatus, why, t);
			return true;
		}
		printf("SWEET TORCH: PMIC temp-alarm %u:%#x: type %#x subtype %#x: try %u of %u failed (%s)%s\n",
		    tc.alarm_sid, tc.alarm_base, atype, asub, t, ALARM_TRIES, why, t < ALARM_TRIES ? ", again in 20 ms" : "");
		if (t < ALARM_TRIES) {
			tc_sleep(ALARM_GAP_MS);
		}
	}
	printf("SWEET TORCH: no temp alarm: torch limited to %u mA / thermal cutoff via tsens at %d.%d C (now %d)\n",
	    tc_cap_ma(), tc.tsens_dc / 10, tc.tsens_dc % 10, sweet_thermal_torch_dc());
	return false;
}

static void
torch_thread(void *arg, wait_result_t wr __unused)
{
	uint32_t mode = 0;
	PE_parse_boot_argn("sweettorch", &mode, sizeof(mode));
	tc.max_ma = TORCH_MA_DEFAULT;
	tc.max_s = TORCH_S_DEFAULT;
	PE_parse_boot_argn("sweettorch_ma", &tc.max_ma, sizeof(tc.max_ma));
	PE_parse_boot_argn("sweettorch_secs", &tc.max_s, sizeof(tc.max_s));
	tc.max_ma = tc.max_ma == 0 ? TORCH_MA_DEFAULT : tc.max_ma > TORCH_MA_CAP ? TORCH_MA_CAP : tc.max_ma;
	tc.flash_ma = FLASH_MA_DEFAULT;
	PE_parse_boot_argn("sweettorch_flash_ma", &tc.flash_ma, sizeof(tc.flash_ma));
	tc.flash_ma = tc.flash_ma == 0 ? FLASH_MA_DEFAULT : tc.flash_ma > FLASH_MA_CAP ? FLASH_MA_CAP : tc.flash_ma;
	tc.max_s = tc.max_s == 0 ? TORCH_S_DEFAULT : tc.max_s > TORCH_S_CAP ? TORCH_S_CAP : tc.max_s;
	tc.noalarm_ma = NOALARM_MA_DEFAULT;
	PE_parse_boot_argn("sweettorch_noalarm_ma", &tc.noalarm_ma, sizeof(tc.noalarm_ma));
	tc.noalarm_ma = tc.noalarm_ma == 0 ? 1 : tc.noalarm_ma;
	tc.tsens_dc = TSENS_DC_DEFAULT;
	PE_parse_boot_argn("sweettorch_tsens_dc", &tc.tsens_dc, sizeof(tc.tsens_dc));
	if (arg == NULL) {
		tc_sleep(6000);
	} else {
		printf("SWEET TORCH: started again (kern.sweet_torch_reinit)\n");
	}
	if (!tc.fdt_ok || sweet_spmi_init() != 0) {
		printf("SWEET TORCH: SPMI unavailable, skipping\n");
		goto out;
	}
	(void)tc_probe_alarm("start");  /* 1062: retried; without it the torch is limited, not refused */
	uint8_t type = 0, sub = 0, chicken = 0;
	if (tc_read(FL_TYPE, &type) || tc_read(FL_SUBTYPE, &sub)) {
		goto out;
	}
	(void)tc_read(FL_CHICKEN, &chicken);
	tc.on_the_fly = sub >= 4 && (chicken & 1u);     /* PM6150L_FLASH_SUBTYPE onwards */
	tc_dump("found");
	if (type != 0x18) {
		printf("SWEET TORCH: %u:%#x is type %#x, not a flash LED module\n", tc.fl_sid, tc.fl_base, type);
		goto out;
	}
	if (mode < 2) {
		printf("SWEET TORCH: look only (sweettorch=%u)\n", mode);
		goto out;
	}
	/* Start from a known dark state, then Linux's settings. */
	tc_off("start");
	if (tc.dead || tc_linux_init()) {
		tc_off("init failed");
		goto out;
	}
	tc_dump("configured");
	tc.ready = true;
	printf("SWEET TORCH: ready: at most %u mA per channel, %u s at a time; current change while lit %s%s\n",
	    tc_cap_ma(), tc.max_s, tc.on_the_fly ? "yes" : "no", tc.alarm_ok ? "" : "; no temp alarm (tsens cutoff)");
	if (mode >= 3) {
		(void)sweet_torch_set(5, 400);
	}
	uint64_t off_at = 0;
	while (!tc.dead) {
		uint64_t deadline;
		clock_interval_to_deadline(tc.lit ? 100 : 60000, NSEC_PER_MSEC, &deadline);
		(void)assert_wait_deadline(&torch_chan, THREAD_UNINT, deadline);
		if ((torch_req & (1u << 31)) || torch_reinit_req) {
			nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
		lck_mtx_lock(&torch_lock);
		if (__atomic_exchange_n(&torch_reinit_req, 0, __ATOMIC_ACQ_REL)) {
			(void)tc_probe_alarm("kern.sweet_torch_reinit");      /* 1062 */
			if (tc.lit && !tc.flash && tc.lit_ma > tc_cap_ma()) {
				(void)tc_on(tc_cap_ma());
			}
		}
		uint32_t req = __atomic_exchange_n(&torch_req, 0, __ATOMIC_ACQ_REL);
		uint64_t now = mach_absolute_time();
		if (req & (1u << 31)) {
			unsigned ma = req & 0xffffu, ms = torch_req_ms, cap = tc_cap_ma();
			if (ma == 0) {
				tc_off("asked");
			} else if (tc_on(ma > cap ? cap : ma) == 0) {
				uint64_t span;
				unsigned limit = ms && ms < tc.max_s * 1000u ? ms : tc.max_s * 1000u;
				nanoseconds_to_absolutetime((uint64_t)limit * NSEC_PER_MSEC, &span);
				off_at = now + span;
			}
		}
		if (tc.lit) {
			if (!tc_check() && !tc.dead) {
				tc_off("tsens");       /* 1062: hot without the alarm: off, the driver stays */
				torch_level = 0;
			} else if (tc.dead) {
				uint8_t raw[0x16];
				for (unsigned i = 0; i < sizeof(raw); i++) {
					if (tc_read((uint8_t)(0x06 + i), &raw[i])) {
						raw[i] = 0xee;
					}
				}
				tc_off("fault");
				printf("SWEET TORCH: at the fault 06..1b: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x "
				    "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n", raw[0], raw[1], raw[2], raw[3],
				    raw[4], raw[5], raw[6], raw[7], raw[8], raw[9], raw[10], raw[11], raw[12], raw[13], raw[14],
				    raw[15], raw[16], raw[17], raw[18], raw[19], raw[20], raw[21]);
				tc_dump("after fault");
			} else if (tc.flash) {
				/* 0933: a flash ends by itself (its safety timer); the camera switches it off */
			} else if (now >= off_at) {
				tc_off(torch_req_ms ? "time" : "time limit");
				torch_level = 0;
			}
		}
		lck_mtx_unlock(&torch_lock);
	}
	lck_mtx_lock(&torch_lock);
	tc_off("stopped");
	lck_mtx_unlock(&torch_lock);
out:
	tc.ready = false;
	__atomic_store_n(&torch_running, 0, __ATOMIC_RELEASE);
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

/* Light the torch at ma per channel (0 = off) for ms (0 = until the time limit), from any thread. */
int
sweet_torch_set(unsigned ma, unsigned ms)
{
	if (!tc.ready || tc.dead) {
		return ENXIO;
	}
	torch_req_ms = ms;
	__atomic_store_n(&torch_req, (1u << 31) | (ma & 0xffffu), __ATOMIC_RELEASE);
	thread_wakeup(&torch_chan);
	return 0;
}

/*
 * 0933: the flash for a camera frame, lit now (synchronously, from the camera's frame loop): ma per channel (at most
 * sweettorch_flash_ma; pre: a metering pre-flash, at most the torch's current), for at most *ms (10..100 ms, a
 * pre-flash 10..500), which the module's safety timer enforces; *ms says what was set. 0 lit; EBUSY while the torch
 * is on; ENXIO without the driver; EIO a write that failed (the driver stops).
 */
int
sweet_torch_flash(unsigned ma, unsigned *ms, bool pre)
{
	if (!tc.ready || tc.dead) {
		return ENXIO;
	}
	unsigned cap_ma = pre ? tc.max_ma : tc.flash_ma, cap_ms = pre ? PREFLASH_MS_CAP : FLASH_MS_CAP;
	ma = ma == 0 ? 1 : ma > cap_ma ? cap_ma : ma;
	unsigned t = *ms < 10 ? 10 : *ms > cap_ms ? cap_ms : *ms;
	*ms = t / 10 * 10;
	lck_mtx_lock(&torch_lock);
	int err = 0;
	if (tc.lit && !tc.flash) {
		err = EBUSY;
	} else if (tc.dead || tc_flash_on(ma, *ms) != 0) {
		err = EIO;
	}
	lck_mtx_unlock(&torch_lock);
	if (!err) {
		thread_wakeup(&torch_chan);     /* (the fault checks while lit) */
	}
	return err;
}

/* 0933: the flash off (after the lit frame's end); nothing if it is not lit as a flash */
void
sweet_torch_flash_off(void)
{
	if (!tc.ready) {
		return;
	}
	lck_mtx_lock(&torch_lock);
	if (tc.lit && tc.flash) {
		tc_off("flash done");
	}
	lck_mtx_unlock(&torch_lock);
}

static int
sysctl_sweet_torch SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)torch_level, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 1000) {
		return EINVAL;
	}
	torch_level = (unsigned)value;
	unsigned ma = value == 0 ? 0 : (tc_cap_ma() * (unsigned)value + 999u) / 1000u;
	return sweet_torch_set(ma, 0);
}
SYSCTL_PROC(_nami_cam, OID_AUTO, torch, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_torch, "I", "SWEET flashlight: level 0..1000 (0 off)");

/* 1062: write 1 = probe the temperature alarm again; if the driver had stopped, start it again (no 6 s wait) */
static int
sysctl_sweet_torch_reinit SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)torch_reinits, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value != 1) {
		return EINVAL;
	}
	uint32_t mode = 0;
	PE_parse_boot_argn("sweettorch", &mode, sizeof(mode));
	if (!mode || !tc.fdt_ok) {
		return ENODEV;
	}
	torch_reinits++;
	if (__atomic_load_n(&torch_running, __ATOMIC_ACQUIRE) && tc.ready && !tc.dead) {
		__atomic_store_n(&torch_reinit_req, 1, __ATOMIC_RELEASE);
		thread_wakeup(&torch_chan);
		return 0;
	}
	uint32_t idle = 0;
	if (!__atomic_compare_exchange_n(&torch_running, &idle, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return EBUSY;   /* still starting or stopping */
	}
	lck_mtx_lock(&torch_lock);
	tc.dead = false;
	tc.lit = tc.flash = false;
	lck_mtx_unlock(&torch_lock);
	thread_t t;
	if (kernel_thread_start(torch_thread, (void *)1, &t) != KERN_SUCCESS) {
		__atomic_store_n(&torch_running, 0, __ATOMIC_RELEASE);
		return ENOMEM;
	}
	thread_deallocate(t);
	return 0;
}
SYSCTL_PROC(_nami_cam, OID_AUTO, torch_reinit, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_torch_reinit, "I", "1062: 1 = probe the temperature alarm again / restart the torch driver");
SYSCTL_INT(_nami_cam, OID_AUTO, torch_alarm, CTLFLAG_RD | CTLFLAG_LOCKED, &torch_alarm_pub, 0,
    "1062: 1 = the PMIC temperature alarm is in use");

void
sweet_torch_init(void)
{
	uint32_t mode = 0;
	PE_parse_boot_argn("sweettorch", &mode, sizeof(mode));
	if (!mode) {
		return;
	}
	if (!tc_probe_fdt()) {
		return;
	}
	unsigned fl_perms = NAMI_SPMI_PERM_READ | (mode >= 2 ? NAMI_SPMI_PERM_WRITE_QUIET : 0u);
	(void)nami_spmi_register_range(tc.fl_sid, tc.fl_base, tc.fl_base | 0xffu, fl_perms);
	if (tc.has_alarm) {
		(void)nami_spmi_register_range(tc.alarm_sid, tc.alarm_base, tc.alarm_base | 0xffu,
		    NAMI_SPMI_PERM_READ);
	}
	thread_t t;
	__atomic_store_n(&torch_running, 1, __ATOMIC_RELEASE);
	if (kernel_thread_start(torch_thread, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	} else {
		__atomic_store_n(&torch_running, 0, __ATOMIC_RELEASE);
	}
}

#include <kern/startup.h>
#include "nami_camera.h"
#include "nami_startup.h"

static const struct nami_torch_ops sweet_torch_ops = {
	NAMI_OPS_INIT(NAMI_TORCH_OPS_ABI_VERSION, struct nami_torch_ops),
	.flash     = sweet_torch_flash,
	.flash_off = sweet_torch_flash_off,
};

static void
sweet_torch_register_early(void)
{
	nami_torch_register(&sweet_torch_ops);
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, sweet_torch_register_early);

#if CONFIG_NAMI_BRINGUP_DEBUG
#include "nami_poke.h"
static void
sweet_torch_poke_t(const char *s, const char *end)
{
	uint64_t a = 0, b = 0;
	(void)nami_poke_num(&s, end, &a);
	bool hb = nami_poke_num(&s, end, &b);
	printf("POKE: t %llu mA %llu ms -> %d\n", a, hb ? b : 1000,
	    sweet_torch_set((unsigned)a, hb ? (unsigned)b : 1000));
}
static void
sweet_torch_startup(void)
{
	nami_poke_register_op('t', false, sweet_torch_poke_t);
	sweet_torch_init();
}
NAMI_STARTUP_ENTRY(230, "torch", sweet_torch_startup);
#else
NAMI_STARTUP_ENTRY(230, "torch", sweet_torch_init);
#endif
#endif /* ARM64_BOARD_CONFIG_NAMI */
