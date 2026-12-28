/*
 * Minimal polled SWEET keys. Call once after the scheduler is running.
 * flame: power (KPDPWR) and volume down (RESIN) on the PM8150 PON block,
 * volume up: redfin PM8150L GPIO5 (SID 4, 0xc400, active low; sunfish PM6150L GPIO2 0xc100,
 * Pixel 4 PM8150 GPIO6). The shim sets its pull-up (shim.c redfin_pmic_gpios).
 * Key state is read through the observer channel (EXT_READL). PWR-20 added the PMIC interrupt (below): its
 * only PMIC writes are the interrupt registers listed in keys_irq_wr(). No PON config or reset write exists.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"
#include <mach/mach_time.h>
#include "nami_spmi.h"
#include "nami_qcom_pmic_profile.h"
#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"
#include "nami_tlmm.h"
#include "nami_kpi.h"

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void sweet_hid_key(int key, int down);
extern volatile int sweet_display_off;
extern uint32_t sweet_pm_idle_flags;
void sweet_keys_init(void);

static uint64_t keys_chnl_pa;
#define KEYS_NO_APID     0xffffu

/* Linux input key codes used in FDT PON & gpio-keys bindings */
#define LINUX_KEY_VOLUMEDOWN 114u
#define LINUX_KEY_VOLUMEUP   115u
#define LINUX_KEY_POWER      116u

/* FDT-discovered key topology (zero hardcoded board SIDs/bases/GPIOs) */
static bool     keys_pon_present;
static unsigned keys_pon_sid;
static uint16_t keys_pon_base;
static uint8_t  keys_kpdpwr_bit = 1u << 0;
static uint8_t  keys_resin_bit  = 1u << 1;

static bool     keys_volup_present;
static bool     keys_volup_is_tlmm;
static bool     keys_volup_active_low = true;
static unsigned keys_volup_sid;
static uint16_t keys_volup_base;
static unsigned keys_volup_tlmm_pin;

static bool     keys_usbin_present;
static unsigned keys_usbin_sid;
static uint16_t keys_usbin_base;

static bool     keys_rtc_present;
static unsigned keys_rtc_sid;
static uint16_t keys_rtc_rw_base;
static uint16_t keys_rtc_alarm_base;
static uint8_t  keys_rtc_bit = 1u << 1;

static uint32_t keys_pdc_pin = 1u;
static bool     keys_pdc_pin_found;
static uint32_t keys_ee = 0u;

static vm_offset_t keys_core, keys_obs, keys_cnfg;
static uint16_t keys_pon_apid = KEYS_NO_APID, keys_gpio_apid = KEYS_NO_APID;
static uint32_t keys_version, keys_last_status;
static bool keys_started;
static int keys_sleep_chan;
/*
 * 1062: a key change is reported only if the peripheral still reads back as itself: TYPE (0x04) and
 * SUBTYPE (0x05) equal to what init read, and the RT_STS byte reads the same again. A read that raced
 * another driver's (r5au1f: pon=0x9, volup 0x80) is dropped. Boot-arg sweetkeyscheck=0: off.
 */
static uint8_t keys_pon_type, keys_pon_sub, keys_gpio_type, keys_gpio_sub;
static bool keys_pon_id, keys_gpio_id;
static int keys_check = 1;
static unsigned keys_dropped;
static volatile uint32_t keys_sleep_wake_pending;
static volatile uint32_t keys_sleep_wake_rd;

static uint32_t
keys_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static bool keys_read(uint16_t apid, uint16_t addr, uint8_t *out);
static uint16_t keys_find_apid(uint16_t ppid, uint32_t count);

/*
 * PWR-20: the PMIC interrupt. Path (stock redfin DTB): PMIC peripheral -> SPMI arbiter v5 (one accumulated
 * level line, "periph_irq") -> PDC pin 1 (always on, stays powered in AOSS sleep) -> GIC SPI 481 = INTID 513.
 * Each source latches a rising edge in the PMIC and in the arbiter, so a press shorter than any poll is kept:
 *   KPDPWR  PM8150  0x08 bit 0  power key pressed: ends AP sleep, and tells keys_thread about a tap it missed
 *   USBIN   PM7250B 0x13 bit 4  cable plugged in: ends AP sleep
 *   RTC     PM8150  0x61 bit 1  only for kern.sweet_keys_test: a press nobody has to make, over the same path
 * keys_irq() only masks the line and wakes keys_thread, which does the SPMI work under the bus lock and unmasks.
 * Boot-arg sweetkeysirq (default 1); 0 = polling only, as before.
 */
#define KEYS_PDC_ENABLE  0x10u
#define KEYS_PDC_CFG(p)  (0x110u + 4u * (p))
#define KEYS_PDC_HIGH    4u              /* level, active high */
static uint32_t keys_irq_intid;
#define KEYS_ACC_ENABLE  0x100u
#define KEYS_IRQ_STATUS  0x104u
#define KEYS_IRQ_CLEAR   0x108u

/* Uses nami_kpi_irq_* from core/nami_kpi.h (SYS-43). */
extern int sweet_power_external_refresh(void);

enum { KSRC_PWR, KSRC_USBIN, KSRC_RTC, KSRC_COUNT };
static struct keys_src {
	const char     *name;
	uint16_t        ppid;
	uint8_t         bit;
	bool            present;
	uint16_t        apid;
	vm_offset_t     ch;
	bool            live;
	uint32_t        hits;
} keys_src[KSRC_COUNT] = {
	[KSRC_PWR]   = { .name = "kpdpwr", .ppid = 0, .bit = 1u << 0, .present = false, .apid = KEYS_NO_APID },
	[KSRC_USBIN] = { .name = "usbin",  .ppid = 0, .bit = 1u << 4, .present = false, .apid = KEYS_NO_APID },
	[KSRC_RTC]   = { .name = "rtc",    .ppid = 0, .bit = 1u << 1, .present = false, .apid = KEYS_NO_APID },
};
static vm_offset_t keys_intr, keys_pdc;
static uint32_t keys_apids;
static int keys_irq_want = 1;
static volatile bool keys_irq_live;
static volatile uint32_t keys_irq_flag;         /* the line fired; keys_thread has to look */
static volatile uint32_t keys_busy;             /* keys_thread is between taking an event and reporting it */
static volatile bool keys_power_down;           /* iOS was told the power key is down */
static volatile uint64_t keys_off_press;        /* abs time of the last power press reported with the display off */
static uint32_t keys_irqs, keys_foreign, keys_taps, keys_irq_errs;
static volatile int keys_test_req;
static uint64_t keys_test_due_hw;               /* when the test alarm fires (hardware clock) */

static void
keys_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = v;
	__asm__ volatile("dsb osh" ::: "memory");
}

/*
 * One PMIC register write. Interrupt type / polarity / latched clear / enable set / enable clear (0x11-0x16) of
 * the three sources, and the RTC alarm's own registers for the test source. Nothing else gets through.
 */
static bool
keys_irq_wr(int src, uint8_t off, uint8_t val)
{
	struct keys_src *k = &keys_src[src];
	bool ok = (off >= 0x11 && off <= 0x16) ||
	    (src == KSRC_RTC && ((off >= 0x40 && off <= 0x43) || off == 0x46 || off == 0x48));
	if (!ok || !k->ch) {
		return false;
	}
	uint32_t status = 0;
	int bus = sweet_spmi_bus_lock();
	keys_wr(k->ch, 0x10u, val);                             /* WDATA0 */
	keys_wr(k->ch, 0x00u, (uint32_t)off << 4);              /* EXT_WRITEL, one byte */
	for (unsigned i = 0; i < 1000 && !(status & 1u); ++i) {
		status = keys_rd(k->ch, 0x08u);
		if (!(status & 1u)) {
			delay(1);
		}
	}
	sweet_spmi_bus_unlock(bus);
	if ((status & 0xfu) != 1u) {
		keys_irq_errs++;
		printf("SWEET KEYS: %s write %#x = %#x failed, status %#x\n", k->name, off, val, status);
		return false;
	}
	return true;
}

static uint8_t
keys_irq_rd(int src, uint8_t off)
{
	uint8_t v = 0xee;
	(void)keys_read(keys_src[src].apid, (uint16_t)((keys_src[src].ppid << 8) | off), &v);
	return v;
}

/* Rising edge only: a latch always means "pressed" / "plugged in", never the release. */
static bool
keys_src_arm(int src)
{
	struct keys_src *k = &keys_src[src];
	bool ok = keys_irq_wr(src, 0x16, k->bit) &&
	    keys_irq_wr(src, 0x11, keys_irq_rd(src, 0x11) | k->bit) &&
	    keys_irq_wr(src, 0x12, keys_irq_rd(src, 0x12) | k->bit) &&
	    keys_irq_wr(src, 0x13, keys_irq_rd(src, 0x13) & (uint8_t)~k->bit) &&
	    keys_irq_wr(src, 0x14, k->bit);
	if (!ok) {
		return false;
	}
	keys_wr(k->ch, KEYS_IRQ_CLEAR, 0xffu);
	keys_wr(k->ch, KEYS_ACC_ENABLE, 1u);
	return keys_irq_wr(src, 0x15, k->bit) && (keys_irq_rd(src, 0x15) & k->bit) != 0;
}

static void
keys_irq(__unused void *arg)
{
	nami_kpi_irq_set_mask(keys_irq_intid, true);
	keys_irqs++;
	__atomic_store_n(&keys_irq_flag, 1u, __ATOMIC_RELEASE);
	thread_wakeup(&keys_sleep_chan);
}

static void
keys_rtc_disarm(void)
{
	uint8_t ctrl = keys_irq_rd(KSRC_RTC, 0x46);
	(void)keys_irq_wr(KSRC_RTC, 0x16, keys_src[KSRC_RTC].bit);
	(void)keys_irq_wr(KSRC_RTC, 0x46, ctrl & 0x7fu);
	(void)keys_irq_wr(KSRC_RTC, 0x48, 1);
	(void)keys_irq_wr(KSRC_RTC, 0x14, keys_src[KSRC_RTC].bit);
	keys_wr(keys_src[KSRC_RTC].ch, KEYS_IRQ_CLEAR, 0xffu);
	keys_wr(keys_src[KSRC_RTC].ch, KEYS_ACC_ENABLE, 0);
	keys_src[KSRC_RTC].live = false;
}

/* Thread context: take and acknowledge what the sources latched. Returns whether a power press was among it. */
static bool
keys_irq_service(void)
{
	bool press = false, plug = false;
	__atomic_store_n(&keys_irq_flag, 0u, __ATOMIC_RELEASE);
	for (int i = 0; i < KSRC_COUNT; ++i) {
		struct keys_src *k = &keys_src[i];
		if (!k->live || !(keys_rd(k->ch, KEYS_IRQ_STATUS) & k->bit)) {
			continue;
		}
		k->hits++;
		keys_wr(k->ch, KEYS_IRQ_CLEAR, k->bit);
		(void)keys_irq_wr(i, 0x14, k->bit);
		plug |= i == KSRC_USBIN;
		press |= i != KSRC_USBIN;
		if (i == KSRC_RTC) {
			keys_rtc_disarm();
		}
	}
	/* The line is shared by every PMIC peripheral. Nobody else in this kernel uses it: close whatever else is on it. */
	for (uint32_t w = 0; w < (keys_apids + 31u) / 32u; ++w) {
		uint32_t acc = keys_rd(keys_intr, 4u * w);
		while (acc) {
			uint32_t apid = 32u * w + (uint32_t)__builtin_ctz(acc);
			acc &= acc - 1u;
			bool ours = false;
			for (int i = 0; i < KSRC_COUNT; ++i) {
				ours |= keys_src[i].live && keys_src[i].apid == apid;
			}
			vm_offset_t ch = (ours || keys_chnl_pa == 0) ? 0 : ml_io_map((vm_offset_t)(keys_chnl_pa + 0x10000ULL * apid), 0x1000);
			if (ch) {
				printf("SWEET KEYS: interrupt from APID %u (status %#x) has no driver: off\n", apid,
				    keys_rd(ch, KEYS_IRQ_STATUS));
				keys_wr(ch, KEYS_ACC_ENABLE, 0);
				keys_foreign++;
			}
		}
	}
	if (keys_irq_intid != 0) {
		nami_kpi_irq_set_mask(keys_irq_intid, !keys_irq_live);
	}
	if (plug) {
		(void)sweet_power_external_refresh();
	}
	return press;
}

static void
keys_irq_init(void)
{
	(void)PE_parse_boot_argn("sweetkeysirq", &keys_irq_want, sizeof(keys_irq_want));
	uint64_t intr_pa = 0, pdc_pa = 0;
	if (!nami_soc_pa(NAMI_PA_SPMI_INTR, &intr_pa) ||
	    !nami_soc_pa(NAMI_PA_PDC, &pdc_pa) ||
	    !nami_soc_pa(NAMI_PA_SPMI_CHNLS, &keys_chnl_pa)) {
		printf("SWEET KEYS: irq: missing spmi/pdc board address, polling only\n");
		return;
	}
	keys_intr = ml_io_map((vm_offset_t)intr_pa, 0x1000);
	keys_pdc = ml_io_map((vm_offset_t)pdc_pa, 0x1000);
	if (!keys_intr || !keys_pdc) {
		printf("SWEET KEYS: irq: mapping failed, polling only\n");
		return;
	}
	for (int i = 0; i < KSRC_COUNT; ++i) {
		struct keys_src *k = &keys_src[i];
		if (!k->present) {
			continue;
		}
		k->apid = keys_find_apid(k->ppid, keys_apids);
		uint32_t owner = k->apid == KEYS_NO_APID ? 7u : (keys_rd(keys_cnfg, 0x700u + 4u * k->apid) & 7u);
		if (owner == keys_ee) {
			k->ch = ml_io_map((vm_offset_t)(keys_chnl_pa + 0x10000ULL * k->apid), 0x1000);
		}
		printf("SWEET KEYS: irq: %s apid %u owner %u rt/type/hi/lo %02x %02x %02x %02x latched %02x en %02x | arb en %x st %x\n",
		    k->name, k->apid, owner, keys_irq_rd(i, 0x10), keys_irq_rd(i, 0x11), keys_irq_rd(i, 0x12),
		    keys_irq_rd(i, 0x13), keys_irq_rd(i, 0x18), keys_irq_rd(i, 0x15),
		    k->ch ? keys_rd(k->ch, KEYS_ACC_ENABLE) : 0xeeu, k->ch ? keys_rd(k->ch, KEYS_IRQ_STATUS) : 0xeeu);
	}
	uint32_t cfg = keys_rd(keys_pdc, KEYS_PDC_CFG(keys_pdc_pin)), en = keys_rd(keys_pdc, KEYS_PDC_ENABLE);
	printf("SWEET KEYS: irq: pdc pin %u cfg %#x bank0 enable %#x\n", keys_pdc_pin, cfg, en);
	if (!keys_irq_want || !keys_src[KSRC_PWR].present || !keys_src_arm(KSRC_PWR)) {
		printf("SWEET KEYS: irq: %s, polling only\n", keys_irq_want ? "KPDPWR did not arm" : "off (sweetkeysirq=0)");
		return;
	}
	if (keys_irq_intid == 0 && !nami_soc_irq(NAMI_IRQ_PMIC, &keys_irq_intid)) {
		printf("SWEET KEYS: missing pmic board IRQ, polling only\n");
		return;
	}
	keys_src[KSRC_PWR].live = true;
	keys_src[KSRC_USBIN].live = keys_src[KSRC_USBIN].present && keys_src_arm(KSRC_USBIN);
	keys_wr(keys_pdc, KEYS_PDC_CFG(keys_pdc_pin), (cfg & ~7u) | KEYS_PDC_HIGH);
	keys_wr(keys_pdc, KEYS_PDC_ENABLE, en | (1u << keys_pdc_pin));
	keys_irq_live = (nami_kpi_irq_attach(keys_irq_intid,
	    NAMI_IRQ_LEVEL_HIGH | NAMI_IRQ_WAKE_SOURCE | NAMI_IRQ_WAKE_PWRKEY, keys_irq, NULL) == 0);
	printf("SWEET KEYS: irq: %s intid %u, usbin %d, pdc cfg %#x enable %#x\n", keys_irq_live ? "live" : "NO SPI",
	    keys_irq_intid, keys_src[KSRC_USBIN].live, keys_rd(keys_pdc, KEYS_PDC_CFG(keys_pdc_pin)),
	    keys_rd(keys_pdc, KEYS_PDC_ENABLE));
}

/*
 * kern.sweet_keys_test (keys_thread runs it):
 *   N > 0  the PM8150 RTC alarm in N..N+1 s counts as a power tap: arm it, let the phone sleep, look at
 *          kern.sweet_syssleep_log. It toggles the display like the real key, asleep or awake.
 *   -1     KPDPWR's own bit: make the released key count as active for 1 ms (level, active low), put the rising
 *          edge back. Goes through PMIC latch, arbiter, PDC and GIC, and ends as one power tap.
 */
static void
keys_test_run(int req)
{
	if (!keys_irq_live) {
		printf("SWEET KEYS: test: no interrupt\n");
		return;
	}
	if (req == -1) {
		const int p = KSRC_PWR;
		const uint8_t bit = keys_src[p].bit;
		(void)keys_irq_wr(p, 0x12, keys_irq_rd(p, 0x12) & (uint8_t)~bit);
		(void)keys_irq_wr(p, 0x13, keys_irq_rd(p, 0x13) | bit);
		(void)keys_irq_wr(p, 0x11, keys_irq_rd(p, 0x11) & (uint8_t)~bit);
		delay(1000);
		uint8_t latched = keys_irq_rd(p, 0x18);
		uint32_t st = keys_rd(keys_src[p].ch, KEYS_IRQ_STATUS), flag = keys_irq_flag;
		(void)keys_irq_wr(p, 0x11, keys_irq_rd(p, 0x11) | bit);
		(void)keys_irq_wr(p, 0x12, keys_irq_rd(p, 0x12) | bit);
		(void)keys_irq_wr(p, 0x13, keys_irq_rd(p, 0x13) & (uint8_t)~bit);
		printf("SWEET KEYS: test kpdpwr: pmic latched %#x, arbiter %#x, cpu irq %u, now type/hi/lo %02x %02x %02x\n",
		    latched, st, flag, keys_irq_rd(p, 0x11), keys_irq_rd(p, 0x12), keys_irq_rd(p, 0x13));
		return;
	}
	if (!keys_rtc_present) {
		printf("SWEET KEYS: test: no RTC in FDT\n");
		return;
	}
	uint16_t rtc_ppid = (uint16_t)((keys_rtc_sid << 8) | (keys_rtc_rw_base >> 8));
	uint16_t rtc = keys_find_apid(rtc_ppid, keys_apids);
	uint8_t b[4] = {0}, first = 0;
	if (!keys_src[KSRC_RTC].ch || !keys_read(rtc, (uint16_t)(keys_rtc_rw_base + 0x48u), &first)) {
		printf("SWEET KEYS: test: no RTC\n");
		return;
	}
	uint64_t tick = nami_kpi_hwclock(), last = tick, close = 0;
	nanoseconds_to_absolutetime(5 * NSEC_PER_MSEC, &close);
	for (int i = 0; i < 2500; ++i) {        /* a second tick seen within 5 ms (no sleep in between): when the alarm is due */
		(void)keys_read(rtc, (uint16_t)(keys_rtc_rw_base + 0x48u), &b[0]);
		tick = nami_kpi_hwclock();
		if (b[0] != first && tick - last < close) {
			break;
		}
		first = b[0];
		last = tick;
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	(void)keys_read(rtc, (uint16_t)(keys_rtc_rw_base + 0x49u), &b[1]);
	(void)keys_read(rtc, (uint16_t)(keys_rtc_rw_base + 0x4au), &b[2]);
	(void)keys_read(rtc, (uint16_t)(keys_rtc_rw_base + 0x4bu), &b[3]);
	uint32_t at = (b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24) + (uint32_t)req;
	keys_rtc_disarm();
	bool ok = true;
	for (uint8_t i = 0; i < 4; ++i) {
		ok = ok && keys_irq_wr(KSRC_RTC, 0x40u + i, (uint8_t)(at >> (8 * i)));
	}
	ok = ok && keys_src_arm(KSRC_RTC);
	keys_src[KSRC_RTC].live = ok;
	ok = ok && keys_irq_wr(KSRC_RTC, 0x46, keys_irq_rd(KSRC_RTC, 0x46) | 0x80u);
	uint64_t t = 0;
	nanoseconds_to_absolutetime(((uint64_t)req + 1) * NSEC_PER_SEC, &t);    /* it fires as that second ends */
	keys_test_due_hw = tick + t;
	printf("SWEET KEYS: test rtc: alarm at %u, in %d s: %s\n", at, req, ok ? "armed" : "FAILED");
}

/* ---- called by sweet_boot_cpu_sleep() on CPU0 with interrupts masked and the other CPUs off ---- */

/* The interrupt can end this sleep (then the key needs no poll). Unmasks it: keys_thread may have been cut off. */
bool sweet_keys_syssleep_arm(void);
bool
sweet_keys_syssleep_arm(void)
{
	if (keys_irq_live && keys_irq_intid != 0) {
		nami_kpi_irq_set_mask(keys_irq_intid, false);
	}
	return keys_irq_live;
}

/* Latched so far: bit 0 power key (or the test alarm), bit 1 cable plugged in. MMIO reads only. */
unsigned sweet_keys_syssleep_check(void);
unsigned
sweet_keys_syssleep_check(void)
{
	unsigned r = 0;
	for (int i = 0; keys_irq_live && i < KSRC_COUNT; ++i) {
		if (keys_src[i].live && (keys_rd(keys_src[i].ch, KEYS_IRQ_STATUS) & keys_src[i].bit)) {
			r |= i == KSRC_USBIN ? 2u : 1u;
		}
	}
	return r;
}

/* A press that came while the phone was already on its way down: sleeping now would hold it back until the next wake. */
bool sweet_keys_syssleep_late_press(void);
bool
sweet_keys_syssleep_late_press(void)
{
	uint64_t at = __atomic_exchange_n(&keys_off_press, 0, __ATOMIC_ACQ_REL), lim = 0;
	nanoseconds_to_absolutetime(3 * NSEC_PER_SEC, &lim);
	bool late = keys_busy || (at != 0 && mach_absolute_time() - at < lim);
	if (late) {
		__atomic_store_n(&keys_sleep_wake_rd, 1u, __ATOMIC_RELEASE);
	}
	return late;
}

uint64_t sweet_keys_test_due(void);
uint64_t
sweet_keys_test_due(void)
{
	return keys_test_due_hw;
}

static int
sysctl_sweet_keys_test SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = 0, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed || v == 0) {
		return err;
	}
	if (v < -1 || v > 3600) {
		return EINVAL;
	}
	keys_test_req = v;
	thread_wakeup(&keys_sleep_chan);
	return 0;
}
SYSCTL_PROC(_nami_input, OID_AUTO, keys_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_keys_test, "I",
    "PWR-20: simulated power tap: N = by the PMIC RTC alarm in N s (also asleep), -1 = by KPDPWR's own interrupt now");

static int
sysctl_sweet_keys_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	snprintf(buf, sizeof(buf), "irq=%s fired=%u kpdpwr=%u usbin=%u rtc=%u foreign=%u write_err=%u missed_taps=%u dropped=%u",
	    keys_irq_live ? "live" : "off", keys_irqs, keys_src[KSRC_PWR].hits, keys_src[KSRC_USBIN].hits,
	    keys_src[KSRC_RTC].hits, keys_foreign, keys_irq_errs, keys_taps, keys_dropped);
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_input, OID_AUTO, keys_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_keys_stats,
    "A", "PWR-20: PMIC interrupt counters; missed_taps = presses seen only by the latch");

/* PWR-09: lock-free SPMI observer read of PON KPDPWR while AP sleeps on CPU0. */
bool sweet_keys_power_pressed_nosleep(void);
bool
sweet_keys_power_pressed_nosleep(void)
{
	/* PWR-20: held since before the sleep (a long press to lock): not a new press */
	if (keys_obs == 0 || keys_pon_apid == KEYS_NO_APID || keys_power_down) {
		return false;
	}
	uint32_t off = 0x80u * keys_pon_apid;
	uint32_t cmd = (1u << 27) | ((uint32_t)((keys_pon_base + 0x10u) & 0xffu) << 4);
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(keys_obs + off) = cmd;
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 4000; ++i) {
		uint32_t st = keys_rd(keys_obs, off + 0x08u);
		if (st & 1u) {
			if (!(st & 0x0eu)) {
				uint8_t pon = (uint8_t)keys_rd(keys_obs, off + 0x18u);
				return (pon & keys_kpdpwr_bit) != 0;
			}
			return false;
		}
		__asm__ volatile("yield");
	}
	return false;
}

/* The sleep ended for the user: a full wake. tap: by the power key, so keys_thread owes iOS a press. */
void sweet_keys_mark_wake_pending(bool tap);
void
sweet_keys_mark_wake_pending(bool tap)
{
	if (tap) {
		__atomic_store_n(&keys_sleep_wake_pending, 1u, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&keys_sleep_wake_rd, 1u, __ATOMIC_RELEASE);
}

bool sweet_keys_consume_rd_wake(void);
bool
sweet_keys_consume_rd_wake(void)
{
	return __atomic_exchange_n(&keys_sleep_wake_rd, 0u, __ATOMIC_ACQ_REL) != 0;
}

/* v5 can map one PPID more than once; prefer the apps-owned entry. */
static uint16_t
keys_find_apid(uint16_t ppid, uint32_t count)
{
	uint16_t found = KEYS_NO_APID;
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t map = keys_rd(keys_core, 0x900u + 4u * i);
		if (map == 0 || ((map >> 8) & 0xfffu) != ppid) {
			continue;
		}
		uint32_t owner = keys_rd(keys_cnfg, 0x700u + 4u * i) & 7u;
		if (found == KEYS_NO_APID || owner == 0) {
			found = (uint16_t)i;
		}
	}
	return found;
}

static bool
keys_read(uint16_t apid, uint16_t addr, uint8_t *out)
{
	if (apid == KEYS_NO_APID) {
		return false;
	}
	uint32_t off = 0x80u * apid; /* obs + EE(0)*0x10000 */
	uint32_t cmd = (1u << 27) | ((uint32_t)(addr & 0xffu) << 4);
	bool ok = false;
	int bus = sweet_spmi_bus_lock();        /* 1062 */
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(keys_obs + off) = cmd; /* EXT_READL, one byte */
	__asm__ volatile("dsb osh" ::: "memory");
	for (unsigned i = 0; i < 1000; ++i) {
		keys_last_status = keys_rd(keys_obs, off + 0x08u);
		if (keys_last_status & 1u) {
			if (!(keys_last_status & 0x0eu)) {
				*out = (uint8_t)keys_rd(keys_obs, off + 0x18u);
				ok = true;
			}
			break;
		}
		if ((sweet_pm_idle_flags & 0x10u) && i < 64u) {
			__asm__ volatile("yield");
		} else {
			delay(1);
		}
	}
	sweet_spmi_bus_unlock(bus);
	return ok;
}

/* 1062: the peripheral's TYPE/SUBTYPE as init saw them, and the RT byte again equal to val */
static bool
keys_still(uint16_t apid, uint16_t base, uint16_t rt, bool known, uint8_t type, uint8_t sub, uint8_t val,
    uint8_t *t, uint8_t *s, uint8_t *again)
{
	if (!keys_check) {
		return true;
	}
	*t = *s = *again = 0xee;
	if (!known) {   /* init could not confirm the identity: the second read alone */
		return keys_read(apid, rt, again) && *again == val;
	}
	return keys_read(apid, base + 0x04u, t) && keys_read(apid, base + 0x05u, s) &&
	       keys_read(apid, rt, again) && *t == type && *s == sub && *again == val;
}

extern uint32_t sweet_wake_opt;         /* 1310 (sweet_wakeprof.c) */

static void
keys_wait(bool held)
{
	uint64_t deadline;
	unsigned ms = ((sweet_pm_idle_flags & 0x10u) && sweet_display_off) ? 50u : 20u;
	if ((sweet_wake_opt & 0x10u) && !held) {
		ms = 50u;       /* 1310: 50 ms whatever the display state (20 ms while a key is held) */
	}
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&keys_sleep_chan, THREAD_UNINT, deadline);
	if (__atomic_load_n(&keys_irq_flag, __ATOMIC_ACQUIRE) || keys_test_req) {
		(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);    /* PWR-20: it fired before the wait */
	}
	thread_block(THREAD_CONTINUE_NULL);
}

static void
keys_note_press(void)
{
	if (sweet_display_off) {
		__atomic_store_n(&keys_off_press, mach_absolute_time(), __ATOMIC_RELEASE);
	}
}

static void
keys_thread(void *arg, wait_result_t result)
{
	int state[3] = {0, 0, 0};
	unsigned errors = 0;
	bool press = false;     /* PWR-20: a press was latched and not reported yet */
	(void)arg;
	(void)result;
	for (;;) {
		uint8_t pon = 0, gpio = 0;
		int test = __atomic_exchange_n(&keys_test_req, 0, __ATOMIC_ACQ_REL);
		if (test) {
			keys_test_run(test);
		}
		/*
		 * PWR-20: the latch is taken before the key is read, and in the same pass as the sleep code's note: one
		 * press gives one tap whichever of the two reported it.
		 */
		bool noted = __atomic_exchange_n(&keys_sleep_wake_pending, 0u, __ATOMIC_ACQ_REL) != 0;
		if (noted || keys_irq_flag) {
			__atomic_store_n(&keys_busy, 1u, __ATOMIC_RELEASE);
		}
		if (keys_irq_live && (noted || keys_irq_flag)) {
			press |= keys_irq_service();
		}
		press |= noted;
		if (noted && state[0]) {
			/* Asleep since a press iOS still sees as held: a new press ended the sleep, so that one is over. */
			state[0] = 0;
			keys_power_down = false;
			sweet_hid_key(0, 0);
		}
		bool pok = keys_pon_present && keys_read(keys_pon_apid, (uint16_t)(keys_pon_base + 0x10u), &pon);
		bool gok = false;
		if (keys_volup_present) {
			if (keys_volup_is_tlmm) {
				gpio = (uint8_t)nami_gpio_read(keys_volup_tlmm_pin);
				gok = true;
			} else {
				gok = keys_read(keys_gpio_apid, (uint16_t)(keys_volup_base + 0x10u), &gpio);
			}
		}
		int volup_down = keys_volup_active_low ? !(gpio & 1u) : !!(gpio & 1u);
		int now[3] = { !!(pon & keys_kpdpwr_bit), volup_down, !!(pon & keys_resin_bit) };
		if ((keys_pon_present && !pok) || (keys_volup_present && !gok)) {
			if ((errors++ % 250u) == 0) {
				printf("SWEET KEYS: read error pon-ok=%d gpio-ok=%d arb-status=%#x\n",
				    pok, gok, keys_last_status);
			}
		} else {
			errors = 0;
		}
		/* 1062: a change only if the read is confirmed (keys_still) */
		bool pchg = pok && (now[0] != state[0] || now[2] != state[2]);
		bool gchg = gok && !keys_volup_is_tlmm && now[1] != state[1];
		uint8_t t, s, again;
		if (pchg && !keys_still(keys_pon_apid, keys_pon_base, (uint16_t)(keys_pon_base + 0x10u),
		    keys_pon_id, keys_pon_type, keys_pon_sub, pon, &t, &s, &again)) {
			if (keys_dropped++ < 40) {
				printf("SWEET KEYS: pon read %#x dropped: type %#x/%#x subtype %#x/%#x again %#x\n",
				    pon, t, keys_pon_type, s, keys_pon_sub, again);
			}
			pok = false;
		}
		if (gchg && !keys_still(keys_gpio_apid, keys_volup_base, (uint16_t)(keys_volup_base + 0x10u),
		    keys_gpio_id, keys_gpio_type, keys_gpio_sub, gpio, &t, &s, &again)) {
			if (keys_dropped++ < 40) {
				printf("SWEET KEYS: volup read %#x dropped: type %#x/%#x subtype %#x/%#x again %#x\n",
				    gpio, t, keys_gpio_type, s, keys_gpio_sub, again);
			}
			gok = false;
		}
		if (press && pok) {
			press = false;
			if (now[0] == 0 && state[0] == 0) {
				/* The key is up again already: report the tap the polls did not see. */
				printf("SWEET KEYS: power tap from the latch\n");
				keys_taps++;
				keys_note_press();
				sweet_hid_key(0, 1);
				delay_for_interval(20, NSEC_PER_MSEC);
				sweet_hid_key(0, 0);
			}
		}
		for (int k = 0; k < 3; ++k) {
			if ((k == 1 ? gok : pok) && now[k] != state[k]) {
				state[k] = now[k];
				if (k == 0) {
					keys_power_down = state[k] != 0;
				}
				printf("SWEET KEYS: key=%d down=%d pon=%#x volup=%#x\n",
				    k, state[k], pon, gpio);
				if (k == 0 && state[k]) {
					keys_note_press();
				}
				sweet_hid_key(k, state[k]);
			}
		}
		__atomic_store_n(&keys_busy, 0u, __ATOMIC_RELEASE);
		keys_wait(state[0] || state[1] || state[2]);
	}
}

static bool
keys_fdt_pmic_sid(nami_fdt_node_t node, unsigned *out_sid)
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
keys_probe_fdt(void)
{
	/* Seed default PMIC key/wake layout from registered pmic.qcom profile (SYS-53). */
	struct nami_profile_info pinfo;
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_qcom_pmic_profile *prof =
	    nami_qcom_pmic_profile_lookup(nami_board_codename(), nami_board_soc(), &pinfo);
	bool from_prof = false;
	if (prof != NULL) {
		from_prof = true;
		keys_ee = prof->spmi_ee;
		if (prof->pdc_pmic_pin < 128u) {
			keys_pdc_pin = prof->pdc_pmic_pin;
			keys_pdc_pin_found = true;
		}
		if (prof->pon_sid != NAMI_QCOM_PMIC_SID_NONE && prof->pon_base != 0) {
			keys_pon_present = true;
			keys_pon_sid = prof->pon_sid;
			keys_pon_base = prof->pon_base;
			if (prof->pon_kpdpwr_bit != 0) {
				keys_kpdpwr_bit = prof->pon_kpdpwr_bit;
			}
			if (prof->pon_resin_bit != 0) {
				keys_resin_bit = prof->pon_resin_bit;
			}
			keys_src[KSRC_PWR].present = true;
			keys_src[KSRC_PWR].ppid = (uint16_t)(((unsigned)prof->pon_sid << 8) | (prof->pon_base >> 8));
			keys_src[KSRC_PWR].bit = keys_kpdpwr_bit;
		}
		if (prof->volup_sid != NAMI_QCOM_PMIC_SID_NONE && prof->volup_base != 0) {
			keys_volup_present = true;
			keys_volup_is_tlmm = false;
			keys_volup_active_low = true;
			keys_volup_sid = prof->volup_sid;
			keys_volup_base = prof->volup_base;
		}
		if (prof->charger_sid != NAMI_QCOM_PMIC_SID_NONE && prof->usb_base != 0) {
			keys_usbin_present = true;
			keys_usbin_sid = prof->charger_sid;
			keys_usbin_base = prof->usb_base;
			keys_src[KSRC_USBIN].present = true;
			keys_src[KSRC_USBIN].ppid = (uint16_t)(((unsigned)prof->charger_sid << 8) | (prof->usb_base >> 8));
			keys_src[KSRC_USBIN].bit = 1u << 4;
		}
		if (prof->rtc_sid != NAMI_QCOM_PMIC_SID_NONE &&
		    prof->rtc_rw_base != 0 && prof->rtc_alarm_base != 0) {
			keys_rtc_present = true;
			keys_rtc_sid = prof->rtc_sid;
			keys_rtc_rw_base = prof->rtc_rw_base;
			keys_rtc_alarm_base = prof->rtc_alarm_base;
			if (prof->rtc_alarm_bit != 0) {
				keys_rtc_bit = prof->rtc_alarm_bit;
			}
			keys_src[KSRC_RTC].present = true;
			keys_src[KSRC_RTC].ppid = (uint16_t)(((unsigned)prof->rtc_sid << 8) | (prof->rtc_alarm_base >> 8));
			keys_src[KSRC_RTC].bit = keys_rtc_bit;
		}
	}

	bool from_fdt = false;
	if (nami_fdt_available()) {
		/* 1. PON block (qcom,qpnp-power-on on downstream Android DT; qcom,pm8916-pon upstream). */
		nami_fdt_node_t pon = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qpnp-power-on");
		if (pon == NAMI_FDT_NODE_INVALID) {
			pon = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,pm8916-pon");
		}
		if (pon != NAMI_FDT_NODE_INVALID) {
			unsigned sid = 0;
			uint32_t base = 0;
			if (keys_fdt_pmic_sid(pon, &sid) &&
			    nami_fdt_get_u32_index(pon, "reg", 0, &base) && base <= 0xff00u) {
				from_fdt = true;
				keys_pon_present = true;
				keys_pon_sid = sid;
				keys_pon_base = (uint16_t)base;
				keys_src[KSRC_PWR].present = true;
				keys_src[KSRC_PWR].ppid = (uint16_t)((sid << 8) | (base >> 8));
				keys_src[KSRC_PWR].bit = keys_kpdpwr_bit;
				for (nami_fdt_node_t ch = nami_fdt_first_child(pon); ch != NAMI_FDT_NODE_INVALID;
				    ch = nami_fdt_next_sibling(ch)) {
					uint32_t code = 0, ptype = 0;
					if (!nami_fdt_get_u32(ch, "linux,code", &code) ||
					    !nami_fdt_get_u32(ch, "qcom,pon-type", &ptype)) {
						continue;
					}
					if (code == LINUX_KEY_POWER && ptype < 8u) {
						keys_kpdpwr_bit = (uint8_t)(1u << ptype);
						keys_src[KSRC_PWR].bit = keys_kpdpwr_bit;
					} else if (code == LINUX_KEY_VOLUMEDOWN && ptype < 8u) {
						keys_resin_bit = (uint8_t)(1u << ptype);
					}
				}
			}
		}

		/* 2. gpio-keys (volume-up on either PMIC qcom,spmi-gpio or TLMM GPIO). */
		bool fdt_volup = false;
		nami_fdt_node_t gk = NAMI_FDT_NODE_INVALID;
		while ((gk = nami_fdt_next_node(gk, NULL)) != NAMI_FDT_NODE_INVALID && !fdt_volup) {
			if (!nami_fdt_node_enabled(gk) || !nami_fdt_node_is_compatible(gk, "gpio-keys")) {
				continue;
			}
			for (nami_fdt_node_t ch = nami_fdt_first_child(gk); ch != NAMI_FDT_NODE_INVALID;
			    ch = nami_fdt_next_sibling(ch)) {
				if (!nami_fdt_node_enabled(ch)) {
					continue;
				}
				uint32_t code = 0;
				if (!nami_fdt_get_u32(ch, "linux,code", &code) || code != LINUX_KEY_VOLUMEUP) {
					continue;
				}
				nami_fdt_node_t ctrl = NAMI_FDT_NODE_INVALID;
				uint32_t pin = 0, flags = 0;
				if (!nami_fdt_get_gpio(ch, "gpios", 0, &ctrl, &pin, &flags)) {
					continue;
				}
				keys_volup_active_low = (flags & 1u) != 0;
				if (ctrl != NAMI_FDT_NODE_INVALID &&
				    nami_fdt_node_is_compatible(ctrl, "qcom,spmi-gpio")) {
					unsigned sid = 0;
					uint32_t base = 0;
					if (keys_fdt_pmic_sid(ctrl, &sid) &&
					    nami_fdt_get_u32_index(ctrl, "reg", 0, &base) && pin >= 1u) {
						fdt_volup = true;
						from_fdt = true;
						keys_volup_present = true;
						keys_volup_is_tlmm = false;
						keys_volup_sid = sid;
						keys_volup_base = (uint16_t)(base + (pin - 1u) * 0x100u);
						break;
					}
				} else {
					fdt_volup = true;
					from_fdt = true;
					keys_volup_present = true;
					keys_volup_is_tlmm = true;
					keys_volup_tlmm_pin = pin;
					break;
				}
			}
		}

		/* 3. Optional USBIN wake source from qcom,qpnp-smb5 -> qcom,usb@*. */
		nami_fdt_node_t smb = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qpnp-smb5");
		if (smb != NAMI_FDT_NODE_INVALID) {
			unsigned sid = 0;
			if (keys_fdt_pmic_sid(smb, &sid)) {
				for (nami_fdt_node_t ch = nami_fdt_first_child(smb); ch != NAMI_FDT_NODE_INVALID;
				    ch = nami_fdt_next_sibling(ch)) {
					uint32_t ubase = 0;
					if (nami_fdt_node_name_has_prefix(ch, "qcom,usb@") &&
					    nami_fdt_get_u32_index(ch, "reg", 0, &ubase) && ubase <= 0xff00u) {
						keys_usbin_present = true;
						keys_usbin_sid = sid;
						keys_usbin_base = (uint16_t)ubase;
						keys_src[KSRC_USBIN].present = true;
						keys_src[KSRC_USBIN].ppid = (uint16_t)((sid << 8) | (ubase >> 8));
						keys_src[KSRC_USBIN].bit = 1u << 4;
						break;
					}
				}
			}
		}

		/* 4. Optional RTC wake/test source from qcom,pm8941-rtc. */
		nami_fdt_node_t rtc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,pm8941-rtc");
		if (rtc != NAMI_FDT_NODE_INVALID) {
			uint32_t isid = 0, iperiph = 0, ibit = 0;
			if (nami_fdt_get_u32_index(rtc, "interrupts", 0, &isid) &&
			    nami_fdt_get_u32_index(rtc, "interrupts", 1, &iperiph) &&
			    nami_fdt_get_u32_index(rtc, "interrupts", 2, &ibit) &&
			    isid <= 15u && iperiph >= 1u && iperiph <= 0xffu && ibit < 8u) {
				keys_rtc_present = true;
				keys_rtc_sid = isid;
				keys_rtc_alarm_base = (uint16_t)(iperiph << 8);
				keys_rtc_rw_base = (uint16_t)((iperiph - 1u) << 8);
				keys_rtc_bit = (uint8_t)(1u << ibit);
				keys_src[KSRC_RTC].present = true;
				keys_src[KSRC_RTC].ppid = (uint16_t)((isid << 8) | iperiph);
				keys_src[KSRC_RTC].bit = keys_rtc_bit;
			}
		}

		/* 5. SPMI arbiter EE, PDC pin, and GIC INTID from qcom,spmi-pmic-arb. */
		nami_fdt_node_t arb = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,spmi-pmic-arb");
		if (arb != NAMI_FDT_NODE_INVALID) {
			(void)nami_fdt_get_u32(arb, "qcom,ee", &keys_ee);
			uint32_t pdc_pin = 0;
			if (nami_fdt_get_u32_index(arb, "interrupts-extended", 1, &pdc_pin) && pdc_pin < 128u) {
				keys_pdc_pin = pdc_pin;
				keys_pdc_pin_found = true;
			}
			(void)nami_fdt_get_irq(arb, 0, &keys_irq_intid);
		}
	}

	if (!keys_pon_present && !keys_volup_present) {
		printf("SWEET KEYS: no pmic.qcom profile or FDT PON/gpio-keys, skipping\n");
		return false;
	}

	const char *bind_src = (from_prof && from_fdt) ? "profile+fdt" :
	    (from_prof ? "profile" : "fdt");
	printf("SWEET KEYS: %s(%s) bound pon=%s(%u:%#x) volup=%s",
	    bind_src, (from_prof && pinfo.owner) ? pinfo.owner : "none",
	    keys_pon_present ? "ok" : "none", keys_pon_sid, keys_pon_base,
	    !keys_volup_present ? "none" : keys_volup_is_tlmm ? "tlmm" : "spmi");
	if (keys_volup_present && keys_volup_is_tlmm) {
		printf("(gpio%u,%s)", keys_volup_tlmm_pin, keys_volup_active_low ? "low" : "high");
	} else if (keys_volup_present) {
		printf("(%u:%#x,%s)", keys_volup_sid, keys_volup_base, keys_volup_active_low ? "low" : "high");
	}
	printf(" usbin=%s rtc=%s pdc_pin=%u irq=%u\n",
	    keys_usbin_present ? "ok" : "none", keys_rtc_present ? "ok" : "none",
	    keys_pdc_pin, keys_irq_intid);
	return true;
}

void
sweet_keys_init(void)
{
	int enabled = 1;
	thread_t thread;
	if (keys_started) {
		return;
	}
	keys_started = true;
	(void)PE_parse_boot_argn("sweetkeys", &enabled, sizeof(enabled));
	(void)PE_parse_boot_argn("sweetkeyscheck", &keys_check, sizeof(keys_check));
	if (!enabled) {
		printf("SWEET KEYS: disabled (sweetkeys=0)\n");
		return;
	}
	if (!keys_probe_fdt()) {
		return;
	}
	if (keys_pon_present) {
		(void)nami_spmi_register_range(keys_pon_sid, keys_pon_base, keys_pon_base | 0xffu,
		    NAMI_SPMI_PERM_READ);
	}
	if (keys_volup_present && !keys_volup_is_tlmm) {
		(void)nami_spmi_register_range(keys_volup_sid, keys_volup_base, keys_volup_base | 0xffu,
		    NAMI_SPMI_PERM_READ);
	}
	if (keys_usbin_present) {
		(void)nami_spmi_register_range(keys_usbin_sid, keys_usbin_base, keys_usbin_base | 0xffu,
		    NAMI_SPMI_PERM_READ);
	}
	if (keys_rtc_present) {
		(void)nami_spmi_register_range(keys_rtc_sid, keys_rtc_alarm_base, keys_rtc_alarm_base | 0xffu,
		    NAMI_SPMI_PERM_READ);
	}
	if (keys_volup_present && keys_volup_is_tlmm) {
		if (!nami_tlmm_pin_ready(keys_volup_tlmm_pin)) {
			printf("SWEET KEYS: TLMM volup gpio%u unavailable\n", keys_volup_tlmm_pin);
			keys_volup_present = false;
		}
	}
	uint64_t core_pa = 0, cnfg_pa = 0, obs_pa = 0;
	if (keys_pon_present || (keys_volup_present && !keys_volup_is_tlmm)) {
		if (!nami_soc_pa(NAMI_PA_SPMI_CORE, &core_pa) ||
		    !nami_soc_pa(NAMI_PA_SPMI_CNFG, &cnfg_pa) ||
		    !nami_soc_pa(NAMI_PA_SPMI_OBS, &obs_pa)) {
			printf("SWEET KEYS: missing spmi board address, skipping\n");
			return;
		}
		keys_core = ml_io_map((vm_offset_t)core_pa, 0x2000);
		keys_cnfg = ml_io_map((vm_offset_t)cnfg_pa, 0x1000);
		keys_obs = ml_io_map((vm_offset_t)obs_pa, 0x10000);
		if (!keys_core || !keys_cnfg || !keys_obs) {
			printf("SWEET KEYS: MMIO mapping failed\n");
			return;
		}
		keys_version = keys_rd(keys_core, 0);
		uint32_t count = keys_rd(keys_core, 4) & 0x7ffu;
		if (keys_version < 0x50000000u || keys_version >= 0x70000000u ||
		    count == 0 || count > 512) {
			printf("SWEET KEYS: unsupported arbiter version=%#x apids=%u\n",
			    keys_version, count);
			return;
		}
		if (keys_pon_present) {
			keys_pon_apid = keys_find_apid((uint16_t)((keys_pon_sid << 8) | (keys_pon_base >> 8)), count);
		}
		if (keys_volup_present && !keys_volup_is_tlmm) {
			keys_gpio_apid = keys_find_apid((uint16_t)((keys_volup_sid << 8) | (keys_volup_base >> 8)), count);
		}
		uint8_t pon = 0, gpio = 0, mode = 0, en = 0, subtype = 0;
		bool pok = keys_pon_present && keys_read(keys_pon_apid, (uint16_t)(keys_pon_base + 0x10u), &pon);
		bool gok = false, mok = false, eok = false, sok = false;
		if (keys_volup_present && !keys_volup_is_tlmm) {
			gok = keys_read(keys_gpio_apid, (uint16_t)(keys_volup_base + 0x10u), &gpio);
			mok = keys_read(keys_gpio_apid, (uint16_t)(keys_volup_base + 0x40u), &mode);
			eok = keys_read(keys_gpio_apid, (uint16_t)(keys_volup_base + 0x46u), &en);
			sok = keys_read(keys_gpio_apid, (uint16_t)(keys_volup_base + 0x05u), &subtype);
		}
		printf("SWEET KEYS: arb=%#x apids=%u pon-apid=%u volup-apid=%u pon=%#x/%d gpio=%#x/%d mode=%#x/%d en=%#x/%d subtype=%#x/%d\n",
		    keys_version, count, keys_pon_apid, keys_gpio_apid,
		    pon, pok, gpio, gok, mode, mok, en, eok, subtype, sok);
		/* GPIO configuration belongs to firmware. Diagnose, never repair it here. */
		if (keys_volup_present && !keys_volup_is_tlmm) {
			unsigned dir = subtype >= 0x10u && subtype <= 0x13u ?
			    mode & 3u : (mode >> 4) & 7u;
			if (!eok || !mok || !sok || !(en & 0x80u) || (dir != 0 && dir != 2)) {
				printf("SWEET KEYS: volup PMIC GPIO not confirmed enabled as input; volume-up withheld, PMIC unchanged\n");
				keys_gpio_apid = KEYS_NO_APID;
				keys_volup_present = false;
			}
		}
		if (!pok && !gok && !keys_volup_is_tlmm) {
			printf("SWEET KEYS: no readable keys; polling retained for recovery\n");
		}
		/* 1062: the identity a later key change is checked against (two equal reads each) */
		uint8_t t2 = 0, s2 = 0;
		keys_pon_id = keys_pon_present &&
		    keys_read(keys_pon_apid, (uint16_t)(keys_pon_base + 0x04u), &keys_pon_type) &&
		    keys_read(keys_pon_apid, (uint16_t)(keys_pon_base + 0x05u), &keys_pon_sub) &&
		    keys_read(keys_pon_apid, (uint16_t)(keys_pon_base + 0x04u), &t2) &&
		    keys_read(keys_pon_apid, (uint16_t)(keys_pon_base + 0x05u), &s2) &&
		    t2 == keys_pon_type && s2 == keys_pon_sub;
		keys_gpio_id = keys_volup_present && !keys_volup_is_tlmm && keys_gpio_apid != KEYS_NO_APID &&
		    keys_read(keys_gpio_apid, (uint16_t)(keys_volup_base + 0x04u), &keys_gpio_type) &&
		    keys_read(keys_gpio_apid, (uint16_t)(keys_volup_base + 0x05u), &keys_gpio_sub) &&
		    keys_read(keys_gpio_apid, (uint16_t)(keys_volup_base + 0x04u), &t2) &&
		    keys_read(keys_gpio_apid, (uint16_t)(keys_volup_base + 0x05u), &s2) &&
		    t2 == keys_gpio_type && s2 == keys_gpio_sub && keys_gpio_type == 0x10;
		printf("SWEET KEYS: check %s: pon type %#x subtype %#x%s, volup type %#x subtype %#x%s\n",
		    keys_check ? "on" : "off",
		    keys_pon_type, keys_pon_sub, keys_pon_id ? "" : " (unconfirmed)",
		    keys_gpio_type, keys_gpio_sub, keys_gpio_id ? "" : " (unconfirmed)");
		keys_apids = count;
		keys_irq_init();
	}
	kern_return_t kr = kernel_thread_start(keys_thread, NULL, &thread);
	if (kr == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("SWEET KEYS: kernel_thread_start failed %d\n", kr);
	}
}

#include "nami_sleep.h"
#include "nami_startup.h"
static const struct nami_wake_keys_ops sweet_keys_ops = {
	NAMI_OPS_INIT(NAMI_WAKE_KEYS_OPS_ABI_VERSION, struct nami_wake_keys_ops),
	.consume_rd_wake       = sweet_keys_consume_rd_wake,
	.power_pressed_nosleep = sweet_keys_power_pressed_nosleep,
	.mark_wake_pending     = sweet_keys_mark_wake_pending,
	.syssleep_arm          = sweet_keys_syssleep_arm,
	.syssleep_check        = sweet_keys_syssleep_check,
	.syssleep_late_press   = sweet_keys_syssleep_late_press,
	.test_due              = sweet_keys_test_due,
};

static void
sweet_keys_startup(void)
{
	nami_wake_keys_register(&sweet_keys_ops);
	sweet_keys_init();
}
NAMI_STARTUP_ENTRY(50, "keys", sweet_keys_startup);
#endif /* ARM64_BOARD_CONFIG_NAMI */
