/*
 * 1190 redfin (Pixel 5) fingerprint sensor (FPC1028, "fpc,fpc1020"): kernel control of its two GPIOs, nothing else.
 * The sensor's SPI bus (QUP0 SE1 0x884000, gpio0-3) belongs to TrustZone: the stock FPC TA drives it, and this file
 * never touches it. The Linux driver (redbull drivers/input/misc/fpc_fingerprint/fpc1020_platform_tee.c) only resets
 * the sensor and forwards its interrupt line to the HAL, and so does this one.
 *
 *   reset = TLMM gpio16 (EAST tile, active low; pinctrl fpc_reset_low/high)
 *   irq   = TLMM gpio112 (WEST tile, input, bias pull-down; high while a sensor event is pending)
 *
 * kern.sweet_fpc (RW, bit values 1 and 2, default 0 = untouched: gpio16 and gpio112 stay exactly as the bootloader left them and
 * nothing is logged):
 *   1  hw_reset as the stock driver: reset high 100 us, low 5 ms, high 5 ms (left released = high), gpio112
 *          as input pull-down; logs "SWEET FPC reset done irq=<gpio112 level>" (stock: "IRQ after reset 1").
 *          Runs on every write that has value 1 set.
 *   2  gpio112 rising-edge interrupt (stock: IRQF_TRIGGER_RISING) on the TLMM summary interrupt (INTID 240,
 *          owned by sec_ts touch, which hands other pins' status to sweet_fpc_tlmm_irq()). Counts events in
 *          kern.sweet_fpc_irq (RO) and logs each "SWEET FPC irq n=N t=US level=L" (at most 8 lines per wakeup).
 *          Clearing value 2 restores gpio112's boot INTR_CFG.
 * kern.sweet_fpc_wait (RW int): write N ms (1..60000) = block until gpio112 is high (the level, like the HAL's
 *   fpc_irq_wait on the sysfs "irq" attribute) or N ms pass; the same call reads back 1 (high) or 0 (timeout).
 *   Woken by the interrupt when value 2 is on and the summary interrupt is live; otherwise polls every 5 ms.
 * kern.sweet_fpc_state (RO string): "rst=gpio16 out=O oe=E cfg=C irq=gpio112 in=I cfg=C intr=C irqs=N mode=M
 *   storms=S masked=0|1" (1193: storm guard, see FPC_STORM_N).
 * kern.sweet_fpc_wait_edge (RW int, 1235): interrupt-driven wait for screen-off finger detect, see below.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include "nami_stall.h"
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
#include <libkern/OSAtomic.h>        /* 1235 */
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_kpi.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);

#define FPC_STORM_N     100u
#define FPC_STORM_MS    100u

static LCK_GRP_DECLARE(fpc_grp, "sweet-fpc");
static LCK_MTX_DECLARE(fpc_lock, &fpc_grp);
static bool fpc_probed;
static bool fpc_pins_ok;
static unsigned fpc_pin_rst;
static unsigned fpc_pin_irq;
static int fpc_mode;                    /* kern.sweet_fpc */
static uint32_t fpc_boot_intr;          /* gpio112 INTR_CFG at the first bit-2 write */
static bool fpc_boot_saved, fpc_thread_on;
static volatile bool fpc_irq_on;        /* read by fpc_tlmm_irq in interrupt context */
static volatile uint32_t fpc_irqs, fpc_logged;
static volatile bool fpc_storm_masked;          /* 1193: set by the handler, cleared by kern.sweet_fpc_wait */
static volatile uint32_t fpc_storms, fpc_storms_logged, fpc_win_n;
static volatile uint64_t fpc_win_t;             /* start of the current FPC_STORM_MS window (mach time) */
static uint64_t fpc_storm_abs;                  /* FPC_STORM_MS in mach time units, set when the irq is enabled */
static volatile uint64_t fpc_irq_t[8];  /* mach time of event n, at [n & 7] */
static int fpc_wait_chan, fpc_log_chan;
extern uint32_t sweet_pm_idle_flags;
static int fpc_wait_last;

/* Under fpc_lock. Probe fpc,fpc1020 from live FDT once; fail closed if absent/disabled. */
static void
fpc_map(void)
{
	if (fpc_probed) {
		return;
	}
	fpc_probed = true;
	if (!nami_fdt_available()) {
		printf("SWEET FPC: no live FDT, skipping\n");
		return;
	}
	nami_fdt_node_t node = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "fpc,fpc1020");
	if (node == NAMI_FDT_NODE_INVALID) {
		printf("SWEET FPC: no fpc,fpc1020 in FDT, skipping\n");
		return;
	}
	uint32_t rst = 0, irq = 0;
	bool has_rst = nami_fdt_get_gpio(node, "fpc,gpio_rst", 0, NULL, &rst, NULL) ||
	    nami_fdt_get_gpio(node, "reset-gpios", 0, NULL, &rst, NULL);
	bool has_irq = nami_fdt_get_gpio(node, "fpc,gpio_irq", 0, NULL, &irq, NULL) ||
	    nami_fdt_get_gpio(node, "irq-gpios", 0, NULL, &irq, NULL);
	if (!has_rst || !has_irq) {
		printf("SWEET FPC: fpc,fpc1020 missing rst/irq gpios in FDT, skipping\n");
		return;
	}
	fpc_pin_rst = rst;
	fpc_pin_irq = irq;
	fpc_pins_ok = nami_gpio_pin_ready(fpc_pin_rst) && nami_gpio_pin_ready(fpc_pin_irq);
	if (!fpc_pins_ok) {
		printf("SWEET FPC: GPIO pins gpio%u/gpio%u unavailable, skipping\n",
		    fpc_pin_rst, fpc_pin_irq);
		return;
	}
	printf("SWEET FPC: FDT bound rst=gpio%u irq=gpio%u\n", fpc_pin_rst, fpc_pin_irq);
}

static unsigned
fpc_level(void)
{
	return (fpc_pins_ok && nami_gpio_read(fpc_pin_irq) > 0) ? 1u : 0u;
}

static void
fpc_rst_set(bool high)
{
	(void)nami_gpio_write(fpc_pin_rst, high ? 1 : 0);
}

/* Stock hw_reset(): fpc1020_reset_active, 100 us, _reset, 5 ms, _active, 5 ms, read the irq line. */
static void
fpc_reset(void)
{
	struct nami_gpio_info r0, i0, r1, i1;
	(void)nami_gpio_get_info(fpc_pin_rst, &r0);
	(void)nami_gpio_get_info(fpc_pin_irq, &i0);
	/* irq pin: function 0 (GPIO), input, pull-down (pinctrl fpc_irq_default), as the stock probe selects it */
	(void)nami_gpio_config(fpc_pin_irq, NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_DOWN, 2u, 0u);
	/* rst pin: function 0, output, 2 mA, no pull; out level set before the output is enabled */
	(void)nami_gpio_config(fpc_pin_rst, NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH, NAMI_GPIO_PULL_NONE, 2u, 0u);
	delay(100);
	fpc_rst_set(false);
	delay(5000);
	fpc_rst_set(true);
	delay(5000);
	(void)nami_gpio_get_info(fpc_pin_rst, &r1);
	(void)nami_gpio_get_info(fpc_pin_irq, &i1);
	printf("SWEET FPC reset done irq=%u (gpio%u cfg %#x->%#x, gpio%u cfg %#x->%#x)\n", fpc_level(),
	    fpc_pin_rst, r0.raw_cfg, r1.raw_cfg,
	    fpc_pin_irq, i0.raw_cfg, i1.raw_cfg);
}

/* Vendor-neutral GPIO IRQ handler (interrupt context). */
static void
fpc_bus_irq(__unused void *arg)
{
	if (!fpc_irq_on || !fpc_pins_ok) {
		return;
	}
	uint64_t now = mach_absolute_time();
	uint32_t n = fpc_irqs + 1u;
	fpc_irq_t[n & 7u] = now;
	fpc_irqs = n;
	/* 1193: storm guard (interrupt context: lock-free mask and counters only) */
	if (fpc_win_t == 0 || now - fpc_win_t > fpc_storm_abs) {
		fpc_win_t = now;
		fpc_win_n = 0;
	}
	if (++fpc_win_n > FPC_STORM_N) {
		(void)nami_gpio_irq_set_mask(fpc_pin_irq, true);
		fpc_storm_masked = true;
		fpc_storms++;
		fpc_win_t = 0;
	}
	thread_wakeup(&fpc_wait_chan);
	thread_wakeup(&fpc_log_chan);
}

/* 1193: kern.sweet_fpc_wait unmasks irq pin after a storm (under fpc_lock). */
static void
fpc_storm_unmask(void)
{
	if (fpc_storm_masked && fpc_irq_on && fpc_pins_ok) {
		fpc_win_t = 0;
		fpc_win_n = 0;
		fpc_storm_masked = false;
		(void)nami_gpio_irq_set_mask(fpc_pin_irq, false);
		printf("SWEET FPC irq unmasked by kern.sweet_fpc_wait (storms %u) level=%u\n", fpc_storms, fpc_level());
	}
}

static void
fpc_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		(void)assert_wait(&fpc_log_chan, THREAD_UNINT);
		if (fpc_logged == fpc_irqs) {
			thread_block(THREAD_CONTINUE_NULL);
		} else {
			nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
		}
		if (fpc_storms_logged != fpc_storms) {
			fpc_storms_logged = fpc_storms;
			printf("SWEET FPC irq storm, masked (> %u interrupts in %u ms; storms %u, irqs %u, level=%u); "
			    "kern.sweet_fpc_wait unmasks\n", FPC_STORM_N, FPC_STORM_MS, fpc_storms, fpc_irqs, fpc_level());
		}
		uint32_t now = fpc_irqs, lines = 0;
		while (fpc_logged != now && lines < 8u) {
			uint32_t n = ++fpc_logged;
			uint64_t ns;
			absolutetime_to_nanoseconds(fpc_irq_t[n & 7u], &ns);
			printf("SWEET FPC irq n=%u t=%llu us level=%u\n", n, ns / 1000u, fpc_level());
			lines++;
		}
		if (fpc_logged != now) {
			printf("SWEET FPC irq n=%u (%u more not logged)\n", now, now - fpc_logged);
			fpc_logged = now;
		}
	}
}

/* Under fpc_lock. */
static void
fpc_irq_enable(bool on)
{
	struct nami_gpio_info gi;
	if (on) {
		if (!fpc_boot_saved) {
			(void)nami_gpio_get_info(fpc_pin_irq, &gi);
			fpc_boot_intr = gi.raw_irq;
			fpc_boot_saved = true;
		}
		if (!fpc_thread_on) {
			thread_t t;
			if (kernel_thread_start(fpc_log_thread, NULL, &t) == KERN_SUCCESS) {
				thread_deallocate(t);
				fpc_thread_on = true;
			}
		}
		nanoseconds_to_absolutetime((uint64_t)FPC_STORM_MS * NSEC_PER_MSEC, &fpc_storm_abs);
		fpc_win_t = 0;
		fpc_win_n = 0;
		fpc_storm_masked = false;
		fpc_irq_on = true;
		if (nami_gpio_irq_attach(fpc_pin_irq, NAMI_GPIO_IRQ_EDGE_RISING, fpc_bus_irq, NULL) != 0) {
			fpc_irq_on = false;
		}
		(void)nami_gpio_get_info(fpc_pin_irq, &gi);
		printf("SWEET FPC irq on (gpio%u rising, INTR_CFG %#x, boot %#x) level=%u\n",
		    fpc_pin_irq, gi.raw_irq, fpc_boot_intr, fpc_level());
	} else if (fpc_boot_saved) {
		fpc_irq_on = false;
		fpc_storm_masked = false;
		(void)nami_gpio_irq_detach(fpc_pin_irq);
		(void)nami_gpio_get_info(fpc_pin_irq, &gi);
		printf("SWEET FPC irq off (INTR_CFG %#x) irqs=%u\n",
		    gi.raw_irq, fpc_irqs);
	}
}

int sweet_fpc_kset(int value);
/* 1256: kern.sweet_fpc's write (checks + side effects), also called by the boot-arg sweettouchid */
int
sweet_fpc_kset(int value)
{
	if (value & ~3) {
		return EINVAL;
	}
	lck_mtx_lock(&fpc_lock);
	fpc_map();
	if (!fpc_pins_ok) {
		lck_mtx_unlock(&fpc_lock);
		return ENXIO;
	}
	if (value & 1) {
		fpc_reset();
	}
	if ((value & 2) != (fpc_mode & 2)) {
		fpc_irq_enable(value & 2);
	}
	fpc_mode = value;
	lck_mtx_unlock(&fpc_lock);
	return 0;
}

static int
sysctl_sweet_fpc SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, fpc_mode, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	return sweet_fpc_kset(value);
}
SYSCTL_PROC(_nami_input, OID_AUTO, fpc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_fpc, "I", "1190 FPC fingerprint GPIOs: 1 reset, 2 irq, 3 both (0 = untouched)");

SYSCTL_UINT(_nami_input, OID_AUTO, fpc_irq, CTLFLAG_RD | CTLFLAG_LOCKED, (uint32_t *)(uintptr_t)&fpc_irqs, 0,
    "1190 FPC gpio112 interrupts");

static int
sysctl_sweet_fpc_wait SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int ms = 0;
	if (req->newptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, &fpc_wait_last, sizeof(fpc_wait_last));
	}
	int error = SYSCTL_IN(req, &ms, sizeof(ms));
	if (error) {
		return error;
	}
	if (ms < 1 || ms > 60000) {
		return EINVAL;
	}
	lck_mtx_lock(&fpc_lock);
	fpc_map();
	fpc_storm_unmask();     /* 1193 */
	lck_mtx_unlock(&fpc_lock);
	if (!fpc_pins_ok) {
		return ENXIO;
	}
	uint64_t deadline, now;
	clock_interval_to_deadline((uint32_t)ms, NSEC_PER_MSEC, &deadline);
	int result = 0;
	for (;;) {
		if (fpc_level()) {
			result = 1;
			break;
		}
		now = mach_absolute_time();
		if (now >= deadline) {
			break;
		}
		uint64_t until = deadline;
		if (!fpc_irq_on || fpc_storm_masked || !(sweet_pm_idle_flags & 0x40u)) {
			uint64_t step;
			clock_interval_to_deadline(5, NSEC_PER_MSEC, &step);
			if (step < until) {
				until = step;
			}
		}
		(void)assert_wait_deadline(&fpc_wait_chan, THREAD_ABORTSAFE, until);
		if (fpc_level()) {
			nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			result = 1;
			break;
		}
		if (thread_block(THREAD_CONTINUE_NULL) == THREAD_INTERRUPTED) {
			return EINTR;
		}
	}
	fpc_wait_last = result;
	return SYSCTL_OUT(req, &result, sizeof(result));
}
SYSCTL_PROC(_nami_input, OID_AUTO, fpc_wait, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_fpc_wait, "I", "1190 FPC: write N ms = wait for gpio112 high; reads 1 high / 0 timeout");

/*
 * 1235 (touchid-wake-2026-11-18.md): kern.sweet_fpc_wait_edge, an interrupt-driven wait for sweetfpcd's screen-off
 * finger detect (the sensor armed with g10/2, nothing else running). Write N ms (1..60000): block until gpio112 is
 * high, a gpio112 interrupt arrives after the call began (a finger can show as short pulses that are low again before
 * any level check: why hal_wait polls kern.sweet_fpc_irq every 20 ms), a kick, or N ms pass; the same call reads back
 * 1 high, 2 interrupt, 3 kicked, 0 timeout. While the interrupt is live (kern.sweet_fpc bit 1, not storm-masked) the
 * thread only sleeps: no 5 ms level poll. Write 0 = kick: every waiter returns 3 at once (sweetfpcd writes it when its
 * operation changes, so a Cancel / MatchMode does not wait for the slice). Unmasks after a storm as kern.sweet_fpc_wait.
 */
static volatile SInt32 fpc_kicks;
static int fpc_edge_last;

static int
sysctl_sweet_fpc_wait_edge SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int ms = 0;
	if (req->newptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, &fpc_edge_last, sizeof(fpc_edge_last));
	}
	int error = SYSCTL_IN(req, &ms, sizeof(ms));
	if (error) {
		return error;
	}
	if (ms == 0) {
		OSAddAtomic(1, &fpc_kicks);
		thread_wakeup(&fpc_wait_chan);
		int k = 3;
		return SYSCTL_OUT(req, &k, sizeof(k));
	}
	if (ms < 0 || ms > 60000) {
		return EINVAL;
	}
	lck_mtx_lock(&fpc_lock);
	fpc_map();
	fpc_storm_unmask();
	lck_mtx_unlock(&fpc_lock);
	if (!fpc_pins_ok) {
		return ENXIO;
	}
	uint32_t irq0 = fpc_irqs;
	SInt32 k0 = fpc_kicks;
	uint64_t deadline;
	clock_interval_to_deadline((uint32_t)ms, NSEC_PER_MSEC, &deadline);
	int result = 0;
	for (;;) {
		if (fpc_level()) {
			result = 1;
		} else if (fpc_irqs != irq0) {
			result = 2;
		} else if (fpc_kicks != k0) {
			result = 3;
		}
		if (result || mach_absolute_time() >= deadline) {
			break;
		}
		uint64_t until = deadline;
		if (!fpc_irq_on || fpc_storm_masked) {        /* no interrupt to wake us: poll the level as kern.sweet_fpc_wait */
			uint64_t step;
			clock_interval_to_deadline(5, NSEC_PER_MSEC, &step);
			if (step < until) {
				until = step;
			}
		}
		(void)assert_wait_deadline(&fpc_wait_chan, THREAD_ABORTSAFE, until);
		if (fpc_level() || fpc_irqs != irq0 || fpc_kicks != k0) {
			nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		if (thread_block(THREAD_CONTINUE_NULL) == THREAD_INTERRUPTED) {
			return EINTR;
		}
	}
	fpc_edge_last = result;
	return SYSCTL_OUT(req, &result, sizeof(result));
}
SYSCTL_PROC(_nami_input, OID_AUTO, fpc_wait_edge, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_fpc_wait_edge, "I", "1235 FPC: write N ms = wait for gpio112 high or a new interrupt (no poll); "
    "reads 1 high / 2 irq / 3 kicked / 0 timeout; write 0 = kick the waiters");

static int
sysctl_sweet_fpc_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[200];
	lck_mtx_lock(&fpc_lock);
	fpc_map();
	if (!fpc_pins_ok) {
		lck_mtx_unlock(&fpc_lock);
		return ENXIO;
	}
	struct nami_gpio_info rinfo, iinfo;
	(void)nami_gpio_get_info(fpc_pin_rst, &rinfo);
	(void)nami_gpio_get_info(fpc_pin_irq, &iinfo);
	lck_mtx_unlock(&fpc_lock);
	snprintf(s, sizeof(s), "rst=gpio%u out=%u oe=%u cfg=%#x irq=gpio%u in=%u cfg=%#x intr=%#x irqs=%u mode=%d storms=%u masked=%d",
	    fpc_pin_rst, rinfo.out_val, rinfo.is_output, rinfo.raw_cfg, fpc_pin_irq, iinfo.in_val, iinfo.raw_cfg, iinfo.raw_irq,
	    fpc_irqs, fpc_mode, fpc_storms, fpc_storm_masked ? 1 : 0);
	return SYSCTL_OUT(req, s, strlen(s) + 1);
}
SYSCTL_PROC(_nami_input, OID_AUTO, fpc_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sweet_fpc_state, "A", "1190 FPC: gpio16 out level, gpio112 in level, irq count");

/* KMV-02: direct in-kernel FPC GPIO wait helpers for sweet_fpcd.c (no sysctl overhead) */
uint32_t sweet_fpc_irq_count_kern(void);
int sweet_fpc_level_kern(void);
int sweet_fpc_wait_kern(int ms);
int sweet_fpc_wait_edge_kern(int ms);

uint32_t
sweet_fpc_irq_count_kern(void)
{
	return fpc_irqs;
}

int
sweet_fpc_level_kern(void)
{
	lck_mtx_lock(&fpc_lock);
	fpc_map();
	lck_mtx_unlock(&fpc_lock);
	if (!fpc_pins_ok) {
		return 0;
	}
	return (int)fpc_level();
}

int
sweet_fpc_wait_kern(int ms)
{
	if (ms < 1) {
		return 0;
	}
	if (ms > 60000) {
		ms = 60000;
	}
	lck_mtx_lock(&fpc_lock);
	fpc_map();
	fpc_storm_unmask();
	lck_mtx_unlock(&fpc_lock);
	if (!fpc_pins_ok) {
		return -1;
	}
	uint64_t deadline;
	clock_interval_to_deadline((uint32_t)ms, NSEC_PER_MSEC, &deadline);
	int result = 0;
	for (;;) {
		if (fpc_level()) {
			result = 1;
			break;
		}
		if (mach_absolute_time() >= deadline) {
			break;
		}
		uint64_t until = deadline;
		if (!fpc_irq_on || fpc_storm_masked || !(sweet_pm_idle_flags & 0x40u)) {
			uint64_t step;
			clock_interval_to_deadline(5, NSEC_PER_MSEC, &step);
			if (step < until) {
				until = step;
			}
		}
		(void)assert_wait_deadline(&fpc_wait_chan, THREAD_ABORTSAFE, until);
		if (fpc_level()) {
			nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			result = 1;
			break;
		}
		if (thread_block(THREAD_CONTINUE_NULL) == THREAD_INTERRUPTED) {
			return 0;
		}
	}
	fpc_wait_last = result;
	return result;
}

int
sweet_fpc_wait_edge_kern(int ms)
{
	if (ms == 0) {
		OSAddAtomic(1, &fpc_kicks);
		thread_wakeup(&fpc_wait_chan);
		return 3;
	}
	if (ms < 0) {
		return -1;
	}
	if (ms > 60000) {
		ms = 60000;
	}
	lck_mtx_lock(&fpc_lock);
	fpc_map();
	fpc_storm_unmask();
	lck_mtx_unlock(&fpc_lock);
	if (!fpc_pins_ok) {
		return -1;
	}
	uint32_t irq0 = fpc_irqs;
	SInt32 k0 = fpc_kicks;
	uint64_t deadline;
	clock_interval_to_deadline((uint32_t)ms, NSEC_PER_MSEC, &deadline);
	int result = 0;
	for (;;) {
		if (fpc_level()) {
			result = 1;
		} else if (fpc_irqs != irq0) {
			result = 2;
		} else if (fpc_kicks != k0) {
			result = 3;
		}
		if (result || mach_absolute_time() >= deadline) {
			break;
		}
		uint64_t until = deadline;
		if (!fpc_irq_on || fpc_storm_masked) {
			uint64_t step;
			clock_interval_to_deadline(5, NSEC_PER_MSEC, &step);
			if (step < until) {
				until = step;
			}
		}
		(void)assert_wait_deadline(&fpc_wait_chan, THREAD_ABORTSAFE, until);
		if (fpc_level() || fpc_irqs != irq0 || fpc_kicks != k0) {
			nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		if (thread_block(THREAD_CONTINUE_NULL) == THREAD_INTERRUPTED) {
			return 0;
		}
	}
	fpc_edge_last = result;
	return result;
}

#include <kern/startup.h>
#include "nami_startup.h"
#include "nami_touchid.h"

static const struct nami_fpc_irq_ops sweet_fpc_irq_ops = {
	NAMI_OPS_INIT(NAMI_FPC_IRQ_OPS_ABI_VERSION, struct nami_fpc_irq_ops),
	.irq_count = sweet_fpc_irq_count_kern,
	.level     = sweet_fpc_level_kern,
	.wait      = sweet_fpc_wait_kern,
	.wait_edge = sweet_fpc_wait_edge_kern,
};

static void
sweet_fpc_register_early(void)
{
	nami_fpc_irq_register(&sweet_fpc_irq_ops);
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, sweet_fpc_register_early);

static void
sweet_fpc_register_hooks(void)
{
	nami_touchid_register_fpc_kset(sweet_fpc_kset);
}
NAMI_STARTUP_ENTRY(163, "fpc_hooks", sweet_fpc_register_hooks);

#endif /* ARM64_BOARD_CONFIG_NAMI */
