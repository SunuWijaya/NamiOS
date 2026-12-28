/*
 * PWR-01: SM7250 (Pixel 5 / redfin) PSCI CPU idle and AOSS system sleep.
 *
 * Ported from ios-redfin (0965 / 1302 / 1621 / PWR-09 / PWR-11 / PWR-13 / PWR-14)
 * into a SWEET-owned module so Apple's osfmk/arm64/cpu.c stays cleanly rebaseable.
 *
 * CPU idle (kern.sweet_idle, boot-arg sweetidle, default 0 during bring-up; 0..5):
 *   0 = WFI only
 *   1 = PSCI core power collapse (0x40000003) on CPUs 1..7
 *   2 = PSCI rail power collapse (0x40000004) on CPUs 1..7
 *   3 = + CPU0 collapse
 *   4 = + cluster collapse (0x41002244) when all CPUs idle
 *   5 = + AOSS idle sleep (0x4100c244) + RPMh sleep-set switch
 *
 * System sleep (kern.sweet_syssleep, boot-arg sweetsyssleep, default 0; 0..3):
 *   0 = off (IOPMrootDomain refuses sleep)
 *   1 = WFI sleep on CPU0 (CPUs 1..7 PSCI CPU_OFF)
 *   2 = PSCI Cluster PC (0x41002244) on CPU0 (WFI fallback)
 *   3 = PSCI AOSS Sleep (0x4100c244) + RPMh SLEEP/WAKE TCS flush on CPU0 (WFI fallback)
 */
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/misc_protos.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/timer_queue.h>
#include <mach/mach_time.h>
#include <machine/atomic.h>
#include <arm/caches_internal.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/cpu_topology.h>
#include <arm/machine_cpu.h>
#include <arm/machine_routines.h>
#include <arm/misc_protos.h>
#include <arm/rtclock.h>
#include <arm64/proc_reg.h>
#include <vm/pmap.h>
#include <pexpert/pexpert.h>

#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"
/* Runtime PSCI suspend state IDs and broadcast timer frame discovered from FDT (SYS-14). */
static uint32_t sweet_psci_cpu_pc;
static uint32_t sweet_psci_cpu_rail_pc;
static uint32_t sweet_psci_cluster_pc;
static uint32_t sweet_psci_aoss_sleep;
static uint32_t sweet_idle_min_us[MAX_CPUS], sweet_idle_exit_us[MAX_CPUS];
static uint32_t sweet_idle_rail_min_us[MAX_CPUS], sweet_idle_rail_exit_us[MAX_CPUS];
static uint32_t sweet_idle_cl_min_us = 4000u, sweet_idle_aoss_min_us = 6000u, sweet_idle_cl_exit_us = 3000u;
static uint64_t sweet_fdt_bc_ctl_pa, sweet_fdt_bc_frame_pa;
static uint32_t sweet_fdt_bc_frame_num, sweet_fdt_bc_intid;
static bool sweet_power_fdt_probed;
static const char *sweet_psci_src = "none";

#define SWEET_BC_FRAME_OFF_DEF   0x1000u        /* fallback frame 0 CNTBase offset from CNTCTLBase */
static uint32_t sweet_bc_intid;
static const struct nami_broadcast_timer_ops *sweet_bc_ops;
static bool sweet_bc_ready;
static uint64_t sweet_bc_scale_num = 1, sweet_bc_scale_den = 1;
static uint64_t sweet_cnt_scale_num = 1, sweet_cnt_scale_den = 1;
#define SWEET_BC_CVAL_LO         0x20u
#define SWEET_BC_CVAL_HI         0x24u
#define SWEET_BC_CTL             0x2cu          /* bit 0 enable, 1 mask, 2 status */

#define SWEET_SYSSLEEP_WAKE_PWRKEY  (1u << 0)
#define SWEET_SYSSLEEP_WAKE_ALARM   (1u << 1)
#define SWEET_SYSSLEEP_WAKE_MODEM   (1u << 2)
#define SWEET_SYSSLEEP_WAKE_USB     (1u << 3)
#define SWEET_SYSSLEEP_WAKE_WLAN    (1u << 4)
#define SWEET_SYSSLEEP_WAKE_ALL     0x1fu

#define SWEET_WAKE_NONE          0u
#define SWEET_WAKE_PWRKEY        1u
#define SWEET_WAKE_ALARM         2u
#define SWEET_WAKE_MODEM         3u
#define SWEET_WAKE_USB           4u
#define SWEET_WAKE_WLAN          5u
#define SWEET_WAKE_OTHER         6u
#define SWEET_WAKE_DATA          7u     /* PWR-22: cellular data (IPA GSI, INTID 464) */

/* PWR-20: SPMI PMIC interrupt (PDC pin 1), sweet_keys.c — loaded from NAMI_IRQ_PMIC */

#define SWEET_PSCI_CPU_OFF       0x84000002ULL
#define SWEET_PSCI_AFFINITY_INFO 0xC4000004ULL

extern uint64_t wake_abstime;
extern vm_address_t start_cpu_paddr;
extern void sweet_secondary_entry(void);
extern void sweet_syssleep_psci_resume_entry(void);
extern int64_t sweet_syssleep_psci_suspend(uint32_t state, uint64_t entry_pa,
    uint64_t context_id, uint64_t *ctx_buf, bool use_hvc);
extern void sweet_gic_cpu_resume(void);
extern void sweet_gic_syssleep_enter(uint32_t wake_mask);
extern void sweet_gic_syssleep_cpu0_reinit(void);
extern void sweet_gic_syssleep_exit(void);
#include <arm64/nami_gic_spi.h>
extern bool sweet_wdt_pet_nosleep(void);
extern void sweet_pm_notify_syssleep_changed(void);
extern uint32_t sweet_vtimer_intid;
extern int sweet_tb24;
extern volatile uint64_t sweet_sleep_on_ac_end;         /* PWR-20: core/nami_cpufreq.c */
#include "nami_sleep.h"

/* Saved callee-saved registers + SP + TPIDR_EL1 for PSCI resume in sweet_power_asm.s */
uint64_t sweet_syssleep_ctx[16] __attribute__((aligned(64)));
static uint8_t sweet_syssleep_tramp_stack[2048] __attribute__((aligned(64)));

static volatile int sweet_idle_on;
static int sweet_idle_err;
static uint64_t sweet_idle_entry_pa;
static uint64_t sweet_idle_min_abs[MAX_CPUS], sweet_idle_exit_abs[MAX_CPUS];
static uint64_t sweet_idle_rail_min_abs[MAX_CPUS], sweet_idle_rail_exit_abs[MAX_CPUS];
static vm_offset_t sweet_bc;
static uint64_t sweet_idle_deadline[MAX_CPUS];  /* abs: when a sleeping CPU must be woken; 0 = awake */
static uint64_t sweet_bc_armed;
static _Atomic uint32_t sweet_bc_lock;
static uint64_t sweet_idle_enters[MAX_CPUS], sweet_idle_rail[MAX_CPUS];
static uint64_t sweet_idle_resumes[MAX_CPUS], sweet_idle_early[MAX_CPUS];
static uint64_t sweet_bc_fires, sweet_bc_kicks;
static uint64_t sweet_idle_cl_min_abs, sweet_idle_aoss_min_abs, sweet_idle_cl_exit_abs;
static uint64_t sweet_idle_mask, sweet_idle_all_mask;
static uint64_t sweet_idle_cpu0_res, sweet_idle_cl_enters, sweet_idle_aoss_enters;
static uint64_t sweet_idle_cl_res, sweet_idle_aoss_res, sweet_idle_denied;
static uint64_t sweet_idle_all8, sweet_idle_max_cre_us;
static uint32_t sweet_idle_req_state[MAX_CPUS];
static int64_t sweet_psci_smode_feat, sweet_psci_smode_rc;

static volatile int sweet_syssleep_on;
static bool sweet_syssleep_inited;
static volatile uint32_t sweet_syssleep_wake_mask = SWEET_SYSSLEEP_WAKE_ALL;
static volatile int sweet_syssleep_poll_ms;     /* PWR-20: 0: the PMIC interrupt reports the key; 200 without it */
static volatile uint64_t sweet_syssleep_alarm_hw;    /* absolute CNTVCT_EL0 deadline, 0 = none */
static volatile uint32_t sweet_syssleep_rel_alarm_s; /* relative alarm from sleep entry, 0 = none */

static uint64_t syssleep_cnt, syssleep_total_ms, syssleep_last_ms;
static uint32_t syssleep_last_wake, syssleep_last_intid;
static uint64_t syssleep_w_pwr, syssleep_w_alm, syssleep_w_ipcc, syssleep_w_usb, syssleep_w_wlan, syssleep_w_other, syssleep_w_data;
static uint64_t syssleep_psci_aoss, syssleep_psci_cl, syssleep_wfi_iters, syssleep_psci_denied, syssleep_psci_err;
static uint64_t syssleep_psci_skip;        /* PWR-11: PSCI skipped, non-wake interrupt pending -> WFI */
static uint32_t syssleep_last_nonwake;     /* PWR-11: INTID of the last pending non-wake interrupt */
static uint64_t syssleep_wdt_off;          /* PWR-13: sleep-loop pets that found the watchdog disabled */
static int syssleep_last_psci_err;
static uint64_t syssleep_cpu_off_err, syssleep_cpu_on_err, syssleep_aff_to, syssleep_rpmh_flushes;

/*
 * PWR-20: the last sleeps, for kern.sweet_syssleep_log. All times are ml_get_hwclock() (keeps counting in sleep).
 * timer_us: how long the loop's own timer still had to run when CPU0 came back: > 0 = the interrupt itself ended
 * the sleep, <= 0 = it was found when the timer (key poll / watchdog pet) fired.
 */
#define SWEET_SLOG_N    16u
enum { SWEET_STAGE_ROOT, SWEET_STAGE_KEY, SWEET_STAGE_DISP, SWEET_STAGE_PANEL, SWEET_STAGE_COUNT };
static struct sweet_slog {
	uint64_t start, wake, due;
	int64_t  timer_us;
	uint32_t slept_ms, reason, intid, aoss, wfi;
	uint64_t stage[SWEET_STAGE_COUNT];
} sweet_slog[SWEET_SLOG_N];
static volatile uint32_t sweet_slog_next;       /* sleeps logged; the newest is [next - 1] */

/* First time each stage is reached after the newest wake: root domain, key event, display power on, panel lit. */
void sweet_wake_stage(int stage);
void
sweet_wake_stage(int stage)
{
	uint32_t n = sweet_slog_next;
	if (n == 0 || stage < 0 || stage >= SWEET_STAGE_COUNT) {
		return;
	}
	struct sweet_slog *e = &sweet_slog[(n - 1) % SWEET_SLOG_N];
	if (e->stage[stage] == 0) {
		e->stage[stage] = ml_get_hwclock();
	}
}

static int64_t
sweet_hw_us(uint64_t from, uint64_t to)
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(to >= from ? to - from : from - to, &ns);
	return to >= from ? (int64_t)(ns / NSEC_PER_USEC) : -(int64_t)(ns / NSEC_PER_USEC);
}

static int64_t
sweet_psci(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	if (nami_fdt_psci_is_hvc()) {
		__asm__ volatile ("hvc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
		    :
		    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
		      "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
	} else {
		__asm__ volatile ("smc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
		    :
		    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
		      "x12", "x13", "x14", "x15", "x16", "x17", "cc", "memory");
	}
	return (int64_t)(int32_t)x0;
}

int32_t sweet_psci_cpu_on(uint64_t target, uint64_t entry, uint64_t context);
int32_t
sweet_psci_cpu_on(uint64_t target, uint64_t entry, uint64_t context)
{
	return (int32_t)sweet_psci(0xC4000003ULL, target, entry, context);
}

void sweet_psci_system_off(void);
void
sweet_psci_system_off(void)
{
	(void)sweet_psci(0x84000008ULL, 0, 0, 0);
}

void sweet_psci_system_reset(void);
void
sweet_psci_system_reset(void)
{
	(void)sweet_psci(0x84000009ULL, 0, 0, 0);
}

boolean_t sweet_cpu_signal_is_enabled(unsigned int cpu);
boolean_t
sweet_cpu_signal_is_enabled(unsigned int cpu)
{
	if (cpu >= MAX_CPUS) {
		return FALSE;
	}
	cpu_data_t *cdp = CpuDataEntries[cpu].cpu_data_vaddr;
	return cdp != NULL && !(os_atomic_load(&cdp->cpu_signal, acquire) & SIGPdisabled);
}

int32_t sweet_psci_affinity_info(uint64_t mpidr);
int32_t
sweet_psci_affinity_info(uint64_t mpidr)
{
	return (int32_t)sweet_psci(SWEET_PSCI_AFFINITY_INFO, mpidr, 0, 0);
}

static void
sweet_bc_lock_take(void)
{
	while (!os_atomic_cmpxchg(&sweet_bc_lock, 0, 1, acquire)) {
		while (os_atomic_load(&sweet_bc_lock, relaxed)) {
			;
		}
	}
}

static void
sweet_bc_lock_drop(void)
{
	os_atomic_store(&sweet_bc_lock, 0, release);
}

static void
sweet_bc_wr(uint32_t off, uint32_t v)
{
	__builtin_arm_dmb(DMB_OSHST);
	*(volatile uint32_t *)(sweet_bc + off) = v;
	__builtin_arm_dsb(DSB_OSH);
}

static uint64_t
sweet_bc_read_cnt(void)
{
	if (sweet_bc_ops != NULL && sweet_bc_ops->read_counter != NULL) {
		return sweet_bc_ops->read_counter();
	}
	if (!sweet_bc) {
		return 0;
	}
	uint32_t hi1, lo, hi2;
	do {
		hi1 = *(volatile uint32_t *)(sweet_bc + 0x04);
		lo  = *(volatile uint32_t *)(sweet_bc + 0x00);
		hi2 = *(volatile uint32_t *)(sweet_bc + 0x04);
	} while (hi1 != hi2);
	return ((uint64_t)hi1 << 32) | lo;
}

static void
sweet_bc_disable(void)
{
	if (sweet_bc_ops != NULL && sweet_bc_ops->disable != NULL) {
		sweet_bc_ops->disable();
	} else if (sweet_bc) {
		sweet_bc_wr(SWEET_BC_CTL, 0);
	}
}

static void
sweet_bc_arm_delta(uint64_t hw_ticks)
{
	if (sweet_bc_ops != NULL && sweet_bc_ops->program_delta != NULL) {
		sweet_bc_ops->program_delta(hw_ticks);
	} else if (sweet_bc) {
		uint64_t hw = sweet_bc_read_cnt() + hw_ticks;
		sweet_bc_wr(SWEET_BC_CTL, 0);
		sweet_bc_wr(SWEET_BC_CVAL_LO, (uint32_t)hw);
		sweet_bc_wr(SWEET_BC_CVAL_HI, (uint32_t)(hw >> 32));
		sweet_bc_wr(SWEET_BC_CTL, 1);
	}
}

static uint64_t
sweet_gcd64(uint64_t a, uint64_t b)
{
	while (b != 0) {
		uint64_t t = a % b;
		a = b;
		b = t;
	}
	return a ? a : 1ULL;
}

static void
sweet_compute_ratio(uint64_t hw_hz, uint64_t abs_hz, uint64_t *out_num, uint64_t *out_den)
{
	if (hw_hz == 0 || abs_hz == 0 || hw_hz == abs_hz) {
		*out_num = 1;
		*out_den = 1;
		return;
	}
	uint64_t g = sweet_gcd64(hw_hz, abs_hz);
	uint64_t num = hw_hz / g;
	uint64_t den = abs_hz / g;
	/* Keep den <= 2^30 so (r * num + den - 1) never overflows uint64_t. */
	while (den > (1ULL << 30) || num > (1ULL << 30)) {
		num = (num + 1ULL) >> 1;
		den = (den + 1ULL) >> 1;
	}
	*out_num = num ? num : 1ULL;
	*out_den = den ? den : 1ULL;
}

static void
sweet_init_timer_ratios(uint64_t bc_hw_hz)
{
	uint64_t cntfrq = __builtin_arm_rsr64("CNTFRQ_EL0");
	uint64_t abs_hz = gPEClockFrequencyInfo.timebase_frequency_hz;
	if (!sweet_tb24 || abs_hz == 0) {
		abs_hz = cntfrq;
	}
	sweet_compute_ratio(cntfrq, abs_hz, &sweet_cnt_scale_num, &sweet_cnt_scale_den);
	uint64_t eff_bc_hz = bc_hw_hz ? bc_hw_hz : cntfrq;
	sweet_compute_ratio(eff_bc_hz, abs_hz, &sweet_bc_scale_num, &sweet_bc_scale_den);
}

static inline uint64_t
sweet_scale_ceil(uint64_t d_abs, uint64_t num, uint64_t den)
{
	if (den == 0 || num == den) {
		return d_abs;
	}
	uint64_t q = d_abs / den;
	uint64_t r = d_abs % den;
	return q * num + (r * num + den - 1ULL) / den;
}

static inline uint64_t
sweet_bc_abs_to_hw(uint64_t d_abs)
{
	return sweet_scale_ceil(d_abs, sweet_bc_scale_num, sweet_bc_scale_den);
}

static inline uint64_t
sweet_cnt_abs_to_hw(uint64_t d_abs)
{
	return sweet_scale_ceil(d_abs, sweet_cnt_scale_num, sweet_cnt_scale_den);
}

/* Lock held: arm the broadcast timer at the earliest sleeper deadline (or stop it). */
static void
sweet_bc_program_locked(void)
{
	uint64_t min = EndOfAllTime;
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		if (sweet_idle_deadline[i] && sweet_idle_deadline[i] < min) {
			min = sweet_idle_deadline[i];
		}
	}
	if (min == sweet_bc_armed) {
		return;
	}
	sweet_bc_disable();
	sweet_bc_armed = min;
	if (min == EndOfAllTime) {
		return;
	}
	uint64_t now_abs = mach_absolute_time();
	uint64_t d_hw = (min <= now_abs) ? 0ULL : sweet_bc_abs_to_hw(min - now_abs);
	sweet_bc_arm_delta(d_hw);
}

/* Reprogram any active broadcast timer deadline after cpu_timebase_init(FALSE) shifts rtclock_base_abstime. */
void sweet_bc_resync_offset(void);
void
sweet_bc_resync_offset(void)
{
	if (!sweet_bc_ready) {
		return;
	}
	sweet_bc_lock_take();
	sweet_bc_armed = 1;     /* force a reprogram against current mach_absolute_time() / cnt */
	sweet_bc_program_locked();
	sweet_bc_lock_drop();
}

/* The broadcast timer's interrupt (CPU0): wake every sleeper whose deadline has come. */
static void
sweet_bc_fire(void *arg __unused)
{
	uint64_t now = mach_absolute_time() + sweet_idle_exit_abs[0] / 32;    /* ~30 us slack */
	uint64_t kick = 0;
	sweet_bc_lock_take();
	sweet_bc_disable();             /* level interrupt: drop it */
	sweet_bc_armed = 0;
	sweet_bc_fires++;
	for (unsigned i = 0; i < MAX_CPUS && i < 64u; i++) {
		if (sweet_idle_deadline[i] && sweet_idle_deadline[i] <= now) {
			sweet_idle_deadline[i] = 0;
			kick |= 1ULL << i;
		}
	}
	sweet_bc_armed = 1;     /* force a reprogram */
	sweet_bc_program_locked();
	sweet_bc_lock_drop();
	unsigned me = (unsigned)cpu_number();
	for (unsigned i = 0; i < MAX_CPUS && i < 64u; i++) {
		if ((kick & (1ULL << i)) && i != me) {
			sweet_bc_kicks++;
			(void)cpu_signal(cpu_datap((int)i), SIGPnop, NULL, NULL);
		}
	}
}

/* From cpu_idle() with interrupts masked; true if the CPU idled (and woke) without WFI. */
#include "nami_pmu.h"
bool sweet_idle_enter(cpu_data_t *cdp);
bool
sweet_idle_enter(cpu_data_t *cdp)
{
	int mode = sweet_idle_on;
	unsigned cpu = cdp->cpu_number;
	if (!mode || (cpu == 0 && mode < 3) || cpu >= MAX_CPUS) {
		return false;
	}
	uint64_t now = mach_absolute_time(), pop = cdp->rtcPop;
	if (pop <= now) {
		return false;
	}
	uint64_t rem = pop - now, exit_abs;
	uint32_t state;
	if (mode >= 2 && sweet_psci_cpu_rail_pc != 0 && rem >= sweet_idle_rail_min_abs[cpu]) {
		state = sweet_psci_cpu_rail_pc;
		exit_abs = sweet_idle_rail_exit_abs[cpu];
		sweet_idle_rail[cpu]++;
	} else if (sweet_psci_cpu_pc != 0 && rem >= sweet_idle_min_abs[cpu]) {
		state = sweet_psci_cpu_pc;
		exit_abs = sweet_idle_exit_abs[cpu];
		sweet_idle_enters[cpu]++;
	} else {
		return false;
	}
	sweet_bc_lock_take();
	sweet_idle_deadline[cpu] = pop - exit_abs;     /* wake early by the exit latency */
	if (cpu < 64u) {
		sweet_idle_mask |= (1ULL << cpu);
	}
	if (mode >= 3 && sweet_idle_all_mask && sweet_idle_mask == sweet_idle_all_mask) {
		sweet_idle_all8++;
		uint64_t earliest = EndOfAllTime;
		for (unsigned i = 0; i < MAX_CPUS; i++) {
			if (sweet_idle_deadline[i] && sweet_idle_deadline[i] < earliest) {
				earliest = sweet_idle_deadline[i];
			}
		}
		if (earliest > now) {
			uint64_t cre = earliest - now;
			uint64_t cre_ns = 0;
			absolutetime_to_nanoseconds(cre, &cre_ns);
			uint64_t cre_us = cre_ns / NSEC_PER_USEC;
			if (cre_us > sweet_idle_max_cre_us) {
				sweet_idle_max_cre_us = cre_us;
			}
			if (mode >= 5 && sweet_psci_aoss_sleep != 0 && cre >= sweet_idle_aoss_min_abs) {
				state = sweet_psci_aoss_sleep;
				sweet_idle_aoss_enters++;
			} else if (mode >= 4 && sweet_psci_cluster_pc != 0 && cre >= sweet_idle_cl_min_abs) {
				state = sweet_psci_cluster_pc;
				sweet_idle_cl_enters++;
			}
		}
	}
	sweet_idle_req_state[cpu] = state;
	sweet_bc_program_locked();
	sweet_bc_lock_drop();
	if (sweet_psci_aoss_sleep != 0 && state == sweet_psci_aoss_sleep) {
		nami_sleep_pre_collapse();
	}
	if (__improbable(nami_pmu_active)) {
		nami_pmu_idle();       /* GPU-32: a collapse loses the counters */
	}
	__builtin_arm_dsb(DSB_SY);
	int64_t rc = sweet_psci(0xC4000001ULL, state, sweet_idle_entry_pa, cpu);
	/* Back here: the core did not power down (a wake-up was pending), or an error. */
	sweet_bc_lock_take();
	sweet_idle_req_state[cpu] = 0;
	if (cpu < 64u) {
		sweet_idle_mask &= ~(1ULL << cpu);
	}
	sweet_idle_deadline[cpu] = 0;
	sweet_bc_program_locked();
	sweet_bc_lock_drop();
	if (rc != 0) {
		if (rc == -3 && ((sweet_psci_cluster_pc != 0 && state == sweet_psci_cluster_pc) ||
		    (sweet_psci_aoss_sleep != 0 && state == sweet_psci_aoss_sleep))) {
			sweet_idle_denied++;
			return false;
		}
		sweet_idle_err = (int)rc;
		if (sweet_psci_aoss_sleep != 0 && state == sweet_psci_aoss_sleep) {
			sweet_idle_on = 4;
		} else if (sweet_psci_cluster_pc != 0 && state == sweet_psci_cluster_pc) {
			sweet_idle_on = 3;
		} else {
			sweet_idle_on = 0;
		}
		return false;
	}
	sweet_idle_early[cpu]++;
	return true;
}

/* arm_init_idle_cpu() after a power collapse: the GIC CPU interface and the timer are per core. */
void sweet_idle_resume(cpu_data_t *cdp);
void
sweet_idle_resume(cpu_data_t *cdp)
{
	unsigned cpu = cdp->cpu_number;
	sweet_gic_cpu_resume();
	if (__improbable(nami_pmu_active)) {
		nami_pmu_resume();
	}
	if (cpu < MAX_CPUS && sweet_bc_ready) {
		sweet_bc_lock_take();
		uint32_t req_st = sweet_idle_req_state[cpu];
		sweet_idle_req_state[cpu] = 0;
		if (cpu < 64u) {
			sweet_idle_mask &= ~(1ULL << cpu);
		}
		sweet_idle_deadline[cpu] = 0;
		sweet_bc_program_locked();
		sweet_bc_lock_drop();
		sweet_idle_resumes[cpu]++;
		if (cpu == 0) {
			sweet_idle_cpu0_res++;
		}
		if (sweet_psci_cluster_pc != 0 && req_st == sweet_psci_cluster_pc) {
			sweet_idle_cl_res++;
		} else if (sweet_psci_aoss_sleep != 0 && req_st == sweet_psci_aoss_sleep) {
			sweet_idle_aoss_res++;
		}
	}
	cdp->rtcPop = EndOfAllTime;
	timer_resync_deadlines();
}

static bool
sweet_power_str_contains(const char *hay, const char *needle)
{
	if (!hay || !needle || !*needle) {
		return false;
	}
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		if (strncmp(p, needle, nlen) == 0) {
			return true;
		}
	}
	return false;
}

static void
sweet_power_probe_fdt(void)
{
	if (sweet_power_fdt_probed) {
		return;
	}
	sweet_power_fdt_probed = true;

	/* Conservative fallback latencies (us) when FDT does not provide per-CPU numbers. */
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		sweet_idle_min_us[i] = 2000u;
		sweet_idle_exit_us[i] = 1000u;
		sweet_idle_rail_min_us[i] = 4500u;
		sweet_idle_rail_exit_us[i] = 1200u;
	}

	if (!nami_fdt_available()) {
		return;
	}

	/* Build /cpus phandle -> logical CPU index table. */
	uint32_t cpu_ph[MAX_CPUS] = { 0 };
	unsigned ncpu = 0;
	nami_fdt_node_t cpus = nami_fdt_find_path("/cpus");
	if (cpus != NAMI_FDT_NODE_INVALID) {
		for (nami_fdt_node_t n = nami_fdt_first_child(cpus);
		    n != NAMI_FDT_NODE_INVALID && ncpu < MAX_CPUS;
		    n = nami_fdt_next_sibling(n)) {
			const char *dt = nami_fdt_get_string(n, "device_type");
			if (!dt || strcmp(dt, "cpu") != 0) {
				continue;
			}
			(void)nami_fdt_get_u32(n, "phandle", &cpu_ph[ncpu]);
			ncpu++;
		}
	}

	/* 1. Try upstream /cpus/idle-states (arm,psci-suspend-param). */
	nami_fdt_node_t idle_root = nami_fdt_find_path("/cpus/idle-states");
	if (idle_root != NAMI_FDT_NODE_INVALID) {
		for (nami_fdt_node_t st = nami_fdt_first_child(idle_root);
		    st != NAMI_FDT_NODE_INVALID;
		    st = nami_fdt_next_sibling(st)) {
			if (!nami_fdt_node_enabled(st)) {
				continue;
			}
			uint32_t param = 0, min_res = 0, exit_lat = 0;
			if (!nami_fdt_get_u32(st, "arm,psci-suspend-param", &param)) {
				continue;
			}
			(void)nami_fdt_get_u32(st, "min-residency-us", &min_res);
			(void)nami_fdt_get_u32(st, "exit-latency-us", &exit_lat);
			if ((param & 0x40000000u) == 0) {
				continue; /* retention / WFI only */
			}
			unsigned pwr_lvl = (param >> 24) & 3u;
			if (pwr_lvl == 0) {
				if (sweet_psci_cpu_pc == 0) {
					sweet_psci_cpu_pc = param;
					for (unsigned i = 0; i < MAX_CPUS; i++) {
						if (min_res) {
							sweet_idle_min_us[i] = min_res;
						}
						if (exit_lat) {
							sweet_idle_exit_us[i] = exit_lat;
						}
					}
				} else if (sweet_psci_cpu_rail_pc == 0) {
					sweet_psci_cpu_rail_pc = param;
					for (unsigned i = 0; i < MAX_CPUS; i++) {
						if (min_res) {
							sweet_idle_rail_min_us[i] = min_res;
						}
						if (exit_lat) {
							sweet_idle_rail_exit_us[i] = exit_lat;
						}
					}
				}
			} else if (pwr_lvl >= 1) {
				if (sweet_psci_cluster_pc == 0) {
					sweet_psci_cluster_pc = param;
				} else {
					sweet_psci_aoss_sleep = param;
				}
			}
		}
		if (sweet_psci_cpu_pc != 0) {
			sweet_psci_src = "idle-states";
		}
	}

	/* 2. Downstream Qualcomm qcom,lpm-levels (SM7250/SM8150/SM8250 Android DTB). */
	if (sweet_psci_cpu_pc == 0) {
		nami_fdt_node_t lpm = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,lpm-levels");
		if (lpm != NAMI_FDT_NODE_INVALID) {
			nami_fdt_node_t cl = nami_fdt_first_child(lpm);
			if (cl != NAMI_FDT_NODE_INVALID) {
				uint32_t cl_shift = 4u, cl_mask = 0xfffu;
				(void)nami_fdt_get_u32(cl, "qcom,psci-mode-shift", &cl_shift);
				(void)nami_fdt_get_u32(cl, "qcom,psci-mode-mask", &cl_mask);
				uint32_t cpu_pc_raw = 0, cpu_rail_raw = 0;
				uint32_t cl_cx_raw = 0, cl_aoss_raw = 0;
				/* Pass A: CPU levels and per-CPU latencies. */
				for (nami_fdt_node_t ch = nami_fdt_first_child(cl);
				    ch != NAMI_FDT_NODE_INVALID;
				    ch = nami_fdt_next_sibling(ch)) {
					uint32_t nph = nami_fdt_u32_count(ch, "qcom,cpu");
					if (nph == 0) {
						continue;
					}
					uint64_t mask = 0;
					for (uint32_t k = 0; k < nph; k++) {
						uint32_t ph = 0;
						if (!nami_fdt_get_u32_index(ch, "qcom,cpu", k, &ph)) {
							continue;
						}
						for (unsigned c = 0; c < ncpu && c < 64u; c++) {
							if (cpu_ph[c] == ph) {
								mask |= (1ULL << c);
							}
						}
					}
					for (nami_fdt_node_t lv = nami_fdt_first_child(ch);
					    lv != NAMI_FDT_NODE_INVALID;
					    lv = nami_fdt_next_sibling(lv)) {
						if (!nami_fdt_get_prop(lv, "qcom,is-reset", NULL)) {
							continue;
						}
						uint32_t mode = 0, min_res = 0, exit_lat = 0;
						if (!nami_fdt_get_u32(lv, "qcom,psci-cpu-mode", &mode)) {
							continue;
						}
						(void)nami_fdt_get_u32(lv, "qcom,min-residency-us", &min_res);
						(void)nami_fdt_get_u32(lv, "qcom,exit-latency-us", &exit_lat);
						const char *lbl = nami_fdt_get_string(lv, "label");
						bool is_rail = sweet_power_str_contains(lbl, "rail") ||
						    (cpu_pc_raw != 0 && mode != cpu_pc_raw);
						if (!is_rail) {
							cpu_pc_raw = mode;
							for (unsigned c = 0; c < MAX_CPUS && c < 64u; c++) {
								if (mask & (1ULL << c)) {
									if (min_res) {
										sweet_idle_min_us[c] = min_res;
									}
									if (exit_lat) {
										sweet_idle_exit_us[c] = exit_lat;
									}
								}
							}
						} else {
							cpu_rail_raw = mode;
							for (unsigned c = 0; c < MAX_CPUS && c < 64u; c++) {
								if (mask & (1ULL << c)) {
									if (min_res) {
										sweet_idle_rail_min_us[c] = min_res;
									}
									if (exit_lat) {
										sweet_idle_rail_exit_us[c] = exit_lat;
									}
								}
							}
						}
					}
				}
				/* Pass B: Cluster / AOSS levels. */
				for (nami_fdt_node_t ch = nami_fdt_first_child(cl);
				    ch != NAMI_FDT_NODE_INVALID;
				    ch = nami_fdt_next_sibling(ch)) {
					uint32_t mode = 0;
					if (!nami_fdt_get_u32(ch, "qcom,psci-mode", &mode)) {
						continue;
					}
					if (!nami_fdt_get_prop(ch, "qcom,notify-rpm", NULL)) {
						continue;
					}
					const char *lbl = nami_fdt_get_string(ch, "label");
					if (sweet_power_str_contains(lbl, "llcc") || cl_cx_raw != 0) {
						cl_aoss_raw = mode;
					} else {
						cl_cx_raw = mode;
					}
				}
				if (cpu_pc_raw != 0) {
					sweet_psci_cpu_pc = 0x40000000u | cpu_pc_raw;
				}
				if (cpu_rail_raw != 0) {
					sweet_psci_cpu_rail_pc = 0x40000000u | cpu_rail_raw;
				}
				uint32_t base_cpu = cpu_rail_raw ? cpu_rail_raw : cpu_pc_raw;
				if (cl_cx_raw != 0 && base_cpu != 0) {
					sweet_psci_cluster_pc = 0x41000000u | ((cl_cx_raw & cl_mask) << cl_shift) | base_cpu;
				}
				if (cl_aoss_raw != 0 && base_cpu != 0) {
					sweet_psci_aoss_sleep = 0x41000000u | ((cl_aoss_raw & cl_mask) << cl_shift) | base_cpu;
				}
				if (sweet_psci_cpu_pc != 0) {
					sweet_psci_src = "lpm-levels";
				}
			}
		}
	}

	/* 3. Broadcast timer (arm,armv7-timer-mem) frame address, number, and IRQ. */
	nami_fdt_node_t tmr = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "arm,armv7-timer-mem");
	if (tmr != NAMI_FDT_NODE_INVALID) {
		(void)nami_fdt_get_reg(tmr, 0, &sweet_fdt_bc_ctl_pa, NULL);
		for (nami_fdt_node_t fr = nami_fdt_first_child(tmr);
		    fr != NAMI_FDT_NODE_INVALID;
		    fr = nami_fdt_next_sibling(fr)) {
			if (!nami_fdt_node_enabled(fr)) {
				continue;
			}
			uint32_t fnum = 0;
			uint64_t fpa = 0;
			if (nami_fdt_get_u32(fr, "frame-number", &fnum) &&
			    nami_fdt_get_reg(fr, 0, &fpa, NULL) && fpa != 0) {
				sweet_fdt_bc_frame_num = fnum;
				sweet_fdt_bc_frame_pa = fpa;
				(void)nami_fdt_get_irq(fr, 0, &sweet_fdt_bc_intid);
				break;
			}
		}
	}
}

/* Called once from the SweetCPU startup thread when every CPU is up. */
void sweet_idle_setup(void);
void
sweet_idle_setup(void)
{
	sweet_init_timer_ratios(0);
	sweet_power_probe_fdt();
	printf("SWEET IDLE: psci states src=%s pc=%#x rail=%#x cl=%#x aoss=%#x ratio=%llu/%llu\n",
	    sweet_psci_src, sweet_psci_cpu_pc, sweet_psci_cpu_rail_pc,
	    sweet_psci_cluster_pc, sweet_psci_aoss_sleep,
	    (unsigned long long)sweet_cnt_scale_num, (unsigned long long)sweet_cnt_scale_den);
	unsigned want = 2;      /* PWR-01: default PSCI rail-PC on CPUs 1..7 (override via sweetidle=N or kern.sweet_idle) */
	PE_parse_boot_argn("sweetidle", &want, sizeof(want));
	if (want > 5) {
		want = 2;
	}
	int64_t feat = sweet_psci(0x8400000AULL, 0xC4000001ULL, 0, 0);  /* PSCI_FEATURES(CPU_SUSPEND) */
	sweet_psci_smode_feat = sweet_psci(0x8400000AULL, 0x8400000FULL, 0, 0); /* PSCI_FEATURES(SET_SUSPEND_MODE) */
	sweet_psci_smode_rc = (sweet_psci_smode_feat == 0) ? sweet_psci(0x8400000FULL, 1, 0, 0) : -1;
	printf("SWEET IDLE: PSCI_FEATURES(CPU_SUSPEND) = %lld, SET_SUSPEND_MODE feat=%lld rc=%lld\n",
	    feat, sweet_psci_smode_feat, sweet_psci_smode_rc);
	if (feat < 0 || sweet_psci_cpu_pc == 0) {
		printf("SWEET IDLE: PSCI CPU_SUSPEND unavailable or no FDT idle states, staying WFI\n");
		return;
	}
	/* the broadcast timer's interrupt must reach CPU0 */
	thread_bind(master_processor);
	thread_block(THREAD_CONTINUE_NULL);

	/* Prefer a registered SoC broadcast timer backend (e.g. Exynos/Tensor MCT or MTK systimer). */
	const struct nami_broadcast_timer_ops *bops = nami_broadcast_timer_get();
	if (bops != NULL && bops->program_delta != NULL && bops->disable != NULL) {
		if (bops->init == NULL || bops->init(sweet_bc_fire, NULL) == 0) {
			sweet_bc_ops = bops;
			sweet_bc_intid = bops->irq_intid;
			uint64_t bhz = (bops->freq_hz != NULL) ? bops->freq_hz() : 0;
			sweet_init_timer_ratios(bhz);
			if (sweet_bc_intid != 0 &&
			    nami_gic_irq_attach(sweet_bc_intid, NAMI_GIC_IRQ_LEVEL_HIGH | NAMI_GIC_IRQ_WAKE_SOURCE,
			        sweet_bc_fire, NULL) != 0) {
				printf("SWEET IDLE: broadcast timer %s SPI %u attach failed\n",
				    bops->name ? bops->name : "custom", sweet_bc_intid);
				sweet_bc_ops = NULL;
				goto out;
			}
			sweet_bc_ready = true;
			printf("SWEET IDLE: broadcast timer backend=%s irq=%u ratio=%llu/%llu\n",
			    bops->name ? bops->name : "custom", sweet_bc_intid,
			    (unsigned long long)sweet_bc_scale_num, (unsigned long long)sweet_bc_scale_den);
		}
	}

	if (!sweet_bc_ready) {
		/* Built-in default backend: ARM memory-mapped architected timer (arm,armv7-timer-mem). */
		uint64_t bc_ctl_pa = 0;
		if (!nami_soc_pa(NAMI_PA_BC_TIMER_CTL, &bc_ctl_pa)) {
			bc_ctl_pa = sweet_fdt_bc_ctl_pa;
		}
		if (!bc_ctl_pa) {
			printf("SWEET IDLE: missing bc_timer_ctl address (board/FDT), skipping\n");
			sweet_bc = 0;
			goto out;
		}
		uint64_t bc_frame_pa = sweet_fdt_bc_frame_pa ? sweet_fdt_bc_frame_pa : (bc_ctl_pa + SWEET_BC_FRAME_OFF_DEF);
		uint32_t bc_acr_off = 0x40u + 4u * sweet_fdt_bc_frame_num;
		vm_offset_t ctl = ml_io_map((vm_offset_t)bc_ctl_pa, 0x1000);
		sweet_bc = ml_io_map((vm_offset_t)bc_frame_pa, 0x1000);
		if (!ctl || !sweet_bc) {
			printf("SWEET IDLE: timer map failed\n");
			sweet_bc = 0;
			goto out;
		}
		uint32_t tidr = *(volatile uint32_t *)(ctl + 0x08), acr0 = *(volatile uint32_t *)(ctl + bc_acr_off);
		*(volatile uint32_t *)(ctl + bc_acr_off) = 0x3f; /* CNTACR<n>: RPCT RVCT RFRQ RVOFF RWVT RWPT (as Linux) */
		__builtin_arm_dsb(DSB_OSH);
		uint32_t acr = *(volatile uint32_t *)(ctl + bc_acr_off);
		*(volatile uint32_t *)(sweet_bc + SWEET_BC_CTL) = 0;
		uint32_t lo = *(volatile uint32_t *)(sweet_bc + 0x00), hi = *(volatile uint32_t *)(sweet_bc + 0x04);
		uint64_t cnt = ((uint64_t)hi << 32) | lo;
		uint32_t bc_frq = *(volatile uint32_t *)(sweet_bc + 0x10);
		sweet_init_timer_ratios(bc_frq);
		printf("SWEET IDLE: timer-mem CNTTIDR %x CNTACR%u %x -> %x, frame%u(%#llx) CNTFRQ %u count %llx, tb24 %d, cpu%d\n",
		    tidr, sweet_fdt_bc_frame_num, acr0, acr, sweet_fdt_bc_frame_num, (unsigned long long)bc_frame_pa,
		    bc_frq, cnt, sweet_tb24, cpu_number());
		if ((acr & 0x21) != 0x21 || cnt == 0 || cpu_number() != 0) {
			printf("SWEET IDLE: no usable broadcast timer: power collapse stays off\n");
			sweet_bc = 0;
			goto out;
		}
		if (!nami_soc_irq(NAMI_IRQ_BC_TIMER, &sweet_bc_intid)) {
			sweet_bc_intid = sweet_fdt_bc_intid;
		}
		if (!sweet_bc_intid) {
			printf("SWEET IDLE: missing bc_timer IRQ (board/FDT): power collapse stays off\n");
			sweet_bc = 0;
			goto out;
		}
		if (nami_gic_irq_attach(sweet_bc_intid, NAMI_GIC_IRQ_LEVEL_HIGH | NAMI_GIC_IRQ_WAKE_SOURCE,
		    sweet_bc_fire, NULL) != 0) {
			printf("SWEET IDLE: SPI %u attach failed\n", sweet_bc_intid);
			sweet_bc = 0;
			goto out;
		}
		sweet_bc_ready = true;
	}
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		nanoseconds_to_absolutetime((uint64_t)sweet_idle_min_us[i] * NSEC_PER_USEC, &sweet_idle_min_abs[i]);
		nanoseconds_to_absolutetime((uint64_t)sweet_idle_exit_us[i] * NSEC_PER_USEC, &sweet_idle_exit_abs[i]);
		nanoseconds_to_absolutetime((uint64_t)sweet_idle_rail_min_us[i] * NSEC_PER_USEC, &sweet_idle_rail_min_abs[i]);
		nanoseconds_to_absolutetime((uint64_t)sweet_idle_rail_exit_us[i] * NSEC_PER_USEC, &sweet_idle_rail_exit_abs[i]);
	}
	nanoseconds_to_absolutetime((uint64_t)sweet_idle_cl_min_us * NSEC_PER_USEC, &sweet_idle_cl_min_abs);
	nanoseconds_to_absolutetime((uint64_t)sweet_idle_aoss_min_us * NSEC_PER_USEC, &sweet_idle_aoss_min_abs);
	nanoseconds_to_absolutetime((uint64_t)sweet_idle_cl_exit_us * NSEC_PER_USEC, &sweet_idle_cl_exit_abs);
	if (real_ncpus > 0 && real_ncpus <= MAX_CPUS && real_ncpus <= 64) {
		sweet_idle_all_mask = (real_ncpus == 64) ? ~0ULL : ((1ULL << real_ncpus) - 1ULL);
	} else {
		sweet_idle_all_mask = 0ULL;
	}
	CleanPoC_DcacheRegion_Force((vm_offset_t)&BootCpuData, sizeof(cpu_data_t));
	__builtin_arm_dsb(DSB_SY);
	sweet_idle_entry_pa = ml_static_vtop((vm_offset_t)&sweet_secondary_entry);
	__builtin_arm_dmb(DMB_ISH);
	sweet_idle_on = (int)want;
	printf("SWEET IDLE: power collapse %s (mode %d, state %#x, entry %#llx)\n",
	    want ? "on" : "off", (int)want,
	    (want >= 2 && sweet_psci_cpu_rail_pc != 0) ? sweet_psci_cpu_rail_pc : sweet_psci_cpu_pc,
	    sweet_idle_entry_pa);
out:
	thread_bind(PROCESSOR_NULL);
	thread_block(THREAD_CONTINUE_NULL);
}

int sweet_idle_mode_get(void);
int
sweet_idle_mode_get(void)
{
	return sweet_idle_on;
}

int sweet_idle_mode_set(int mode);
int
sweet_idle_mode_set(int mode)
{
	if (mode < 0 || mode > 5) {
		return -1;
	}
	if (mode > 0 && (!sweet_bc_ready || !sweet_idle_entry_pa)) {
		return -2;
	}
	__builtin_arm_dmb(DMB_ISH);
	sweet_idle_on = mode;
	printf("SWEET IDLE: mode=%d\n", mode);
	return 0;
}

/* For the 5 s "SWEET CPUFREQ:" line. */
void sweet_idle_stats(char *buf, size_t len);
void
sweet_idle_stats(char *buf, size_t len)
{
	uint64_t e = 0, rl = 0, r = 0, x = 0;
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		e += sweet_idle_enters[i];
		rl += sweet_idle_rail[i];
		r += sweet_idle_resumes[i];
		x += sweet_idle_early[i];
	}
	snprintf(buf, len, "idle m%d: p%llu rl%llu res%llu bc%llu/%llu c0:%llu a8:%llu/%lluus cl:%llu/%llu ao:%llu/%llu d%llu e%llu sm%lld err%d",
	    sweet_idle_on, e, rl, r, sweet_bc_fires, sweet_bc_kicks, sweet_idle_cpu0_res, sweet_idle_all8, sweet_idle_max_cre_us,
	    sweet_idle_cl_res, sweet_idle_cl_enters, sweet_idle_aoss_res, sweet_idle_aoss_enters,
	    sweet_idle_denied, x, sweet_psci_smode_rc, sweet_idle_err);
}

void sweet_syssleep_note_cpu_on_err(void);
void
sweet_syssleep_note_cpu_on_err(void)
{
	os_atomic_inc(&syssleep_cpu_on_err, relaxed);
}

int sweet_syssleep_mode_get(void);
int
sweet_syssleep_mode_get(void)
{
	if (!sweet_syssleep_inited) {
		int want = 3;   /* PWR-01: default PSCI AOSS sleep (override via sweetsyssleep=N or kern.sweet_syssleep) */
		(void)PE_parse_boot_argn("sweetsyssleep", &want, sizeof(want));
		if (want < 0 || want > 3) {
			want = 0;
		}
		sweet_syssleep_on = want;
		sweet_syssleep_inited = true;
	}
	return sweet_syssleep_on;
}

int sweet_syssleep_mode_set(int mode);
int
sweet_syssleep_mode_set(int mode)
{
	if (mode < 0 || mode > 3) {
		return -1;
	}
	sweet_syssleep_inited = true;
	__builtin_arm_dmb(DMB_ISH);
	sweet_syssleep_on = mode;
	printf("SWEET SYSSLEEP: mode=%d (wake_mask=%#x poll_ms=%d)\n",
	    mode, sweet_syssleep_wake_mask, sweet_syssleep_poll_ms);
	sweet_pm_notify_syssleep_changed();
	return 0;
}

uint32_t sweet_syssleep_wake_get(void);
uint32_t
sweet_syssleep_wake_get(void)
{
	return sweet_syssleep_wake_mask;
}

int sweet_syssleep_wake_set(uint32_t mask);
int
sweet_syssleep_wake_set(uint32_t mask)
{
	if (mask > SWEET_SYSSLEEP_WAKE_ALL) {
		return -1;
	}
	sweet_syssleep_wake_mask = mask;
	return 0;
}

int sweet_syssleep_poll_ms_get(void);
int
sweet_syssleep_poll_ms_get(void)
{
	return sweet_syssleep_poll_ms;
}

int sweet_syssleep_poll_ms_set(int ms);
int
sweet_syssleep_poll_ms_set(int ms)
{
	if (ms < 0 || ms > 60000) {
		return -1;
	}
	sweet_syssleep_poll_ms = ms;
	return 0;
}

void sweet_syssleep_set_alarm_rel(uint32_t secs);
void
sweet_syssleep_set_alarm_rel(uint32_t secs)
{
	sweet_syssleep_rel_alarm_s = secs;
}

void sweet_syssleep_set_alarm_delta(uint32_t delta_s);
void
sweet_syssleep_set_alarm_delta(uint32_t delta_s)
{
	if (delta_s == 0) {
		delta_s = 1;
	}
	uint64_t ticks = 0;
	nanoseconds_to_absolutetime((uint64_t)delta_s * NSEC_PER_SEC, &ticks);
	uint64_t dl = ml_get_hwclock() + ticks;
	uint64_t cur = sweet_syssleep_alarm_hw;
	if (cur == 0 || dl < cur) {
		sweet_syssleep_alarm_hw = dl;
	}
}

void sweet_syssleep_clear_alarm(void);
void
sweet_syssleep_clear_alarm(void)
{
	sweet_syssleep_alarm_hw = 0;
	sweet_syssleep_rel_alarm_s = 0;
}

uint32_t sweet_syssleep_alarm_rel_get(void);
uint32_t
sweet_syssleep_alarm_rel_get(void)
{
	return sweet_syssleep_rel_alarm_s;
}

static const char *
sweet_wake_name(uint32_t w)
{
	switch (w) {
	case SWEET_WAKE_PWRKEY: return "pwrkey";
	case SWEET_WAKE_ALARM:  return "alarm";
	case SWEET_WAKE_MODEM:  return "modem";
	case SWEET_WAKE_USB:    return "usb";
	case SWEET_WAKE_WLAN:   return "wlan";
	case SWEET_WAKE_OTHER:  return "other";
	case SWEET_WAKE_DATA:   return "data";
	default:                return "none";
	}
}

void sweet_syssleep_log(char *buf, size_t len);
void
sweet_syssleep_log(char *buf, size_t len)
{
	uint32_t n = sweet_slog_next;
	uint64_t now = ml_get_hwclock();
	size_t at = 0;
	buf[0] = 0;
	for (uint32_t i = n > SWEET_SLOG_N ? n - SWEET_SLOG_N : 0; i < n && at + 1 < len; i++) {
		const struct sweet_slog *e = &sweet_slog[i % SWEET_SLOG_N];
		int64_t us[SWEET_STAGE_COUNT];
		for (int k = 0; k < SWEET_STAGE_COUNT; k++) {
			us[k] = e->stage[k] ? sweet_hw_us(e->wake, e->stage[k]) : -1;
		}
		at += (size_t)scnprintf(buf + at, len - at,
		    "#%u %llds ago slept %u ms (aoss %u wfi %u) %s/%u timer_left %lld us | after wake us: root %lld key %lld disp %lld panel %lld",
		    i + 1, sweet_hw_us(e->wake, now) / 1000000, e->slept_ms, e->aoss, e->wfi, sweet_wake_name(e->reason), e->intid,
		    e->timer_us, us[0], us[1], us[2], us[3]);
		if (e->due && at + 1 < len) {
			at += (size_t)scnprintf(buf + at, len - at, " | alarm->wake %lld us", sweet_hw_us(e->due, e->wake));
		}
		if (at + 1 < len) {
			at += (size_t)scnprintf(buf + at, len - at, "\n");
		}
	}
}

/* PWR-22: what ended the last sleep (GIC INTID, 0 = timer), and the number of that sleep in kern.sweet_syssleep_log */
uint32_t sweet_syssleep_last_wake(uint32_t *sleep_no);
uint32_t
sweet_syssleep_last_wake(uint32_t *sleep_no)
{
	*sleep_no = sweet_slog_next;
	return syssleep_last_intid;
}

void sweet_syssleep_stats(char *buf, size_t len);
void
sweet_syssleep_stats(char *buf, size_t len)
{
	uint64_t now_hw = ml_get_hwclock();
	uint64_t alm_s = 0;
	if (sweet_syssleep_alarm_hw > now_hw) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(sweet_syssleep_alarm_hw - now_hw, &ns);
		alm_s = (ns + NSEC_PER_SEC - 1) / NSEC_PER_SEC;
	} else if (sweet_syssleep_rel_alarm_s) {
		alm_s = sweet_syssleep_rel_alarm_s;
	}
	snprintf(buf, len,
	    "mode=%d wake=%#x poll=%dms sleeps=%llu total_ms=%llu last_ms=%llu last_wake=%s intid=%u | "
	    "wakes pwr=%llu alm=%llu ipcc=%llu usb=%llu wlan=%llu oth=%llu data=%llu | "
	    "psci aoss=%llu cl=%llu wfi=%llu den=%llu err=%llu(%d) | "
	    "cpu off_e=%llu on_e=%llu aff_to=%llu | rpmh_fl=%llu alm_s=%llu | skip=%llu nwk=%u | wdt_off=%llu",
	    sweet_syssleep_mode_get(), sweet_syssleep_wake_mask, sweet_syssleep_poll_ms,
	    syssleep_cnt, syssleep_total_ms, syssleep_last_ms,
	    sweet_wake_name(syssleep_last_wake), syssleep_last_intid,
	    syssleep_w_pwr, syssleep_w_alm, syssleep_w_ipcc, syssleep_w_usb, syssleep_w_wlan, syssleep_w_other, syssleep_w_data,
	    syssleep_psci_aoss, syssleep_psci_cl, syssleep_wfi_iters, syssleep_psci_denied,
	    syssleep_psci_err, syssleep_last_psci_err,
	    syssleep_cpu_off_err, syssleep_cpu_on_err, syssleep_aff_to,
	    syssleep_rpmh_flushes, alm_s, syssleep_psci_skip, syssleep_last_nonwake, syssleep_wdt_off);
}

/* Called on secondary CPUs (1..7) from SweetCPU::quiesceCPU() with DAIF masked. */
void __attribute__((noreturn)) sweet_secondary_cpu_off(void);
void __attribute__((noreturn))
sweet_secondary_cpu_off(void)
{
	cpu_data_t *cdp = getCpuDatap();
	__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
	__builtin_arm_isb(ISB_SY);
	cdp->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;
	CleanPoC_DcacheRegion_Force((vm_offset_t)cdp, sizeof(cpu_data_t));
	__builtin_arm_dsb(DSB_SY);
	int64_t rc = sweet_psci(SWEET_PSCI_CPU_OFF, 0, 0, 0);
	/* PSCI_CPU_OFF does not return on success. */
	os_atomic_inc(&syssleep_cpu_off_err, relaxed);
	(void)rc;
	for (;;) {
		__builtin_arm_wfi();
	}
}

static void
sweet_syssleep_ack_timer_intid(uint32_t expected_intid)
{
	uint64_t hppir = __builtin_arm_rsr64("ICC_HPPIR1_EL1") & 0xFFFFFFULL;
	if ((uint32_t)hppir == expected_intid) {
		uint64_t iar = __builtin_arm_rsr64("ICC_IAR1_EL1");
		uint32_t id = (uint32_t)(iar & 0xFFFFFFULL);
		if (id < 1020) {
			__builtin_arm_wsr64("ICC_EOIR1_EL1", iar);
			__builtin_arm_isb(ISB_SY);
		}
	}
}

static uint32_t
sweet_syssleep_classify_intid(uint32_t intid, uint32_t wake_mask)
{
	if (!nami_gic_irq_is_wake(intid)) {
		return SWEET_WAKE_NONE;
	}
	switch (nami_gic_irq_wake_class(intid)) {
	case NAMI_GIC_WAKE_MODEM:
		return (wake_mask & SWEET_SYSSLEEP_WAKE_MODEM) ? SWEET_WAKE_MODEM : SWEET_WAKE_NONE;
	case NAMI_GIC_WAKE_DATA:
		return (wake_mask & SWEET_SYSSLEEP_WAKE_MODEM) ? SWEET_WAKE_DATA : SWEET_WAKE_NONE;
	case NAMI_GIC_WAKE_USB:
		return (wake_mask & SWEET_SYSSLEEP_WAKE_USB) ? SWEET_WAKE_USB : SWEET_WAKE_NONE;
	case NAMI_GIC_WAKE_WLAN:
		return (wake_mask & SWEET_SYSSLEEP_WAKE_WLAN) ? SWEET_WAKE_WLAN : SWEET_WAKE_NONE;
	case NAMI_GIC_WAKE_PWRKEY:
		return SWEET_WAKE_NONE; /* handled by sweet_syssleep_pmic_wake() */
	default:
		if (sweet_bc_intid != 0 && intid == sweet_bc_intid) {
			return SWEET_WAKE_NONE;
		}
		return SWEET_WAKE_OTHER;
	}
}

/* PWR-20: did the PMIC latch a power press or a cable? hppir: the pending interrupt, or anything else. */
static uint32_t
sweet_syssleep_pmic_wake(uint32_t hppir, uint32_t wake_mask)
{
	unsigned got = nami_wake_keys_syssleep_check();
	if ((got & 1u) && (wake_mask & SWEET_SYSSLEEP_WAKE_PWRKEY)) {
		nami_wake_keys_mark_wake_pending(true);
		return SWEET_WAKE_PWRKEY;
	}
	if ((got & 2u) && (wake_mask & SWEET_SYSSLEEP_WAKE_USB)) {
		nami_wake_keys_mark_wake_pending(false);
		return SWEET_WAKE_USB;
	}
	if (hppir >= 32 && nami_gic_irq_wake_class(hppir) == NAMI_GIC_WAKE_PWRKEY) {
		nami_gic_irq_set_mask(hppir, true); /* not a wake source: quiet until keys_thread sorts it out */
	}
	return SWEET_WAKE_NONE;
}

/* Called on boot CPU 0 from SweetCPU::quiesceCPU() with DAIF masked and CPUs 1..7 offline. */
void __attribute__((noreturn)) sweet_boot_cpu_sleep(void);
void __attribute__((noreturn))
sweet_boot_cpu_sleep(void)
{
	cpu_data_t *cdp = getCpuDatap();
	int max_cpu = ml_get_max_cpu_number();
	const ml_topology_info_t *topo = ml_get_topology_info();

	/* Wait for all secondary CPUs to mark sleep token and finish PSCI CPU_OFF. */
	for (int cpu = 0; cpu <= max_cpu; cpu++) {
		cpu_data_t *tcdp = (cpu_data_t *)CpuDataEntries[cpu].cpu_data_vaddr;
		if (tcdp == NULL || tcdp == cdp) {
			continue;
		}
		while (tcdp->cpu_sleep_token != ARM_CPU_ON_SLEEP_PATH) {
			__builtin_arm_yield();
		}
		if (topo && (unsigned)cpu < topo->num_cpus) {
			uint64_t mpidr = topo->cpus[cpu].phys_id;
			uint64_t lim = 0;
			nanoseconds_to_absolutetime(50ULL * NSEC_PER_MSEC, &lim);
			uint64_t dl = ml_get_hwclock() + lim;
			while (sweet_psci_affinity_info(mpidr) != 1) {
				if (ml_get_hwclock() >= dl) {
					syssleep_aff_to++;
					break;
				}
				__builtin_arm_yield();
			}
		}
	}

	/* Freeze mach_absolute_time across sleep; hwclock (CNTVCT_EL0) keeps ticking. */
	wake_abstime = ml_get_timebase();
	ml_set_reset_time(UINT64_MAX);
	cdp->cpu_sleep_token = ARM_CPU_ON_SLEEP_PATH;

	uint64_t sleep_start_hw = ml_get_hwclock();
	/* PWR-13: keep APSS watchdog armed through sleep; pet at least every 4 s. */
	bool wdt_armed = sweet_wdt_pet_nosleep();
	uint64_t wdt_pet_interval = 0;
	nanoseconds_to_absolutetime(4ULL * NSEC_PER_SEC, &wdt_pet_interval);
	int64_t timer_left_us = 0;
	uint64_t aoss0 = syssleep_psci_aoss, wfi0 = syssleep_wfi_iters;
	uint64_t test_end_hw = sweet_sleep_on_ac_end;   /* PWR-20: a timed sleep-on-cable test ends in sleep, too */

	/* Stop per-CPU idle broadcast timer and clear stale idle deadlines. */
	if (sweet_bc_ready) {
		sweet_bc_disable();
		sweet_bc_armed = EndOfAllTime;
	}
	sweet_idle_mask = 0;
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		sweet_idle_deadline[i] = 0;
		sweet_idle_req_state[i] = 0;
	}
	__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
	__builtin_arm_isb(ISB_SY);

	int mode = sweet_syssleep_mode_get();
	int poll_ms = sweet_syssleep_poll_ms;
	uint32_t wake_mask = sweet_syssleep_wake_mask;

	/* Resolve relative alarm once from this sleep entry. */
	uint64_t alarm_hw = sweet_syssleep_alarm_hw;
	if (sweet_syssleep_rel_alarm_s > 0) {
		uint64_t rel_ticks = 0;
		nanoseconds_to_absolutetime((uint64_t)sweet_syssleep_rel_alarm_s * NSEC_PER_SEC, &rel_ticks);
		uint64_t rel_dl = sleep_start_hw + rel_ticks;
		if (alarm_hw == 0 || rel_dl < alarm_hw) {
			alarm_hw = rel_dl;
		}
		sweet_syssleep_alarm_hw = alarm_hw;
		sweet_syssleep_rel_alarm_s = 0;
	}

	uint32_t wake_reason = SWEET_WAKE_NONE;
	uint32_t wake_intid = 0;

	/* PWR-14: notify registered sleep drivers (e.g. mask ADSP on shared IPCC INTID). */
	nami_sleep_enter_locked();

	/* Race checks right before entering sleep: pending modem IPC/data or held power key. */
	int modem_wake = (wake_mask & SWEET_SYSSLEEP_WAKE_MODEM) ? nami_sleep_check_modem_wake() : NAMI_MODEM_WAKE_NONE;
	if (modem_wake == NAMI_MODEM_WAKE_IPC) {
		wake_reason = SWEET_WAKE_MODEM;
	} else if (modem_wake == NAMI_MODEM_WAKE_DATA) {
		wake_reason = SWEET_WAKE_DATA;
	} else if ((wake_mask & SWEET_SYSSLEEP_WAKE_PWRKEY) && nami_wake_keys_power_pressed_nosleep()) {
		nami_wake_keys_mark_wake_pending(true);
		wake_reason = SWEET_WAKE_PWRKEY;
	} else if ((wake_mask & SWEET_SYSSLEEP_WAKE_PWRKEY) && nami_wake_keys_syssleep_late_press()) {
		wake_reason = SWEET_WAKE_PWRKEY;
	}
	if (!nami_wake_keys_syssleep_arm() && poll_ms == 0) {
		poll_ms = 200;
	}
	uint64_t poll_ticks = 0;
	if (poll_ms > 0) {
		nanoseconds_to_absolutetime((uint64_t)poll_ms * NSEC_PER_MSEC, &poll_ticks);
	}

	sweet_gic_syssleep_enter(wake_mask);

	/* Drain any stale pre-sleep vtimer / broadcast timer interrupt. */
	sweet_syssleep_ack_timer_intid(sweet_vtimer_intid);
	if (sweet_bc_intid != 0) {
		sweet_syssleep_ack_timer_intid(sweet_bc_intid);
	}

	uint64_t entry_pa = sweet_idle_entry_pa ? sweet_idle_entry_pa :
	    ml_static_vtop((vm_offset_t)&sweet_secondary_entry);
	vm_offset_t resume_paddr = ml_static_vtop((vm_offset_t)&sweet_syssleep_psci_resume_entry);
	vm_offset_t saved_intstack_top = cdp->intstack_top;

	if (wake_reason == SWEET_WAKE_NONE && mode >= 3) {
		if (nami_sleep_syssleep_flush() == 0) {
			syssleep_rpmh_flushes++;
		}
	}

	unsigned psci_empty_streak = 0;
	while (wake_reason == SWEET_WAKE_NONE) {
		uint64_t now_hw = ml_get_hwclock();
		if (!sweet_wdt_pet_nosleep() && wdt_armed) {
			syssleep_wdt_off++;
		}

		if ((wake_mask & SWEET_SYSSLEEP_WAKE_ALARM) && alarm_hw != 0 && now_hw >= alarm_hw) {
			sweet_syssleep_alarm_hw = 0;
			sweet_syssleep_rel_alarm_s = 0;
			wake_reason = SWEET_WAKE_ALARM;
			break;
		}

		if (test_end_hw != 0 && now_hw >= test_end_hw) {
			wake_reason = SWEET_WAKE_ALARM;
			break;
		}

		/* Peek if a wake SPI is already pending (without acking it!). */
		uint32_t pre_hppir = (uint32_t)(__builtin_arm_rsr64("ICC_HPPIR1_EL1") & 0xFFFFFFULL);
		uint32_t pre_cls = sweet_syssleep_pmic_wake(pre_hppir, wake_mask);
		if (pre_cls != SWEET_WAKE_NONE) {
			wake_reason = pre_cls;
			wake_intid = (pre_hppir < 1020 || pre_hppir >= NAMI_GIC_ESPI_BASE) ? pre_hppir : 0;
			break;
		}
		pre_cls = sweet_syssleep_classify_intid(pre_hppir, wake_mask);
		if (pre_cls != SWEET_WAKE_NONE) {
			wake_reason = pre_cls;
			wake_intid = pre_hppir;
			break;
		}

		uint64_t delta_ticks = 0;
		if ((wake_mask & SWEET_SYSSLEEP_WAKE_PWRKEY) && poll_ticks > 0) {
			delta_ticks = poll_ticks;
		}
		if ((wake_mask & SWEET_SYSSLEEP_WAKE_ALARM) && alarm_hw > now_hw) {
			uint64_t rem = alarm_hw - now_hw;
			if (delta_ticks == 0 || rem < delta_ticks) {
				delta_ticks = rem;
			}
		}
		if (test_end_hw > now_hw && (delta_ticks == 0 || test_end_hw - now_hw < delta_ticks)) {
			delta_ticks = test_end_hw - now_hw;
		}
		if (wdt_armed && (delta_ticks == 0 || delta_ticks > wdt_pet_interval)) {
			delta_ticks = wdt_pet_interval;
		}

		/* PWR-11: sleep in WFI if a non-wake SPI is pending so PSCI does not bounce. */
		bool nonwake_pending = (pre_hppir < 1020 || pre_hppir >= NAMI_GIC_ESPI_BASE) &&
		    (pre_hppir != sweet_vtimer_intid) &&
		    (sweet_bc_intid == 0 || pre_hppir != sweet_bc_intid);
		if (nonwake_pending) {
			syssleep_last_nonwake = pre_hppir;
		}

		uint32_t pstate = (mode >= 3 && sweet_psci_aoss_sleep != 0) ? sweet_psci_aoss_sleep : sweet_psci_cluster_pc;
		bool try_psci = (mode >= 2) && (pstate != 0) && sweet_bc_ready && (entry_pa != 0) && (psci_empty_streak < 2) &&
		    !nonwake_pending;
		if ((mode >= 2) && nonwake_pending) {
			syssleep_psci_skip++;
		}
		bool used_psci_pd = false;
		uint64_t psci_dl_hw = 0;

		if (try_psci) {
			if (delta_ticks > 0) {
				psci_dl_hw = now_hw + delta_ticks;
				sweet_bc_arm_delta(sweet_bc_abs_to_hw(delta_ticks));
			} else {
				sweet_bc_disable();
			}
			cdp->cpu_reset_handler = (uintptr_t)resume_paddr;
			cdp->intstack_top = (vm_offset_t)(sweet_syssleep_tramp_stack + sizeof(sweet_syssleep_tramp_stack));
			CleanPoC_DcacheRegion_Force((vm_offset_t)cdp, sizeof(cpu_data_t));
			CleanPoC_DcacheRegion_Force((vm_offset_t)sweet_syssleep_ctx, sizeof(sweet_syssleep_ctx));
			__builtin_arm_dsb(DSB_SY);

			int64_t prc = sweet_syssleep_psci_suspend(pstate, entry_pa, 0,
			    sweet_syssleep_ctx, nami_fdt_psci_is_hvc());

			cdp->intstack_top = saved_intstack_top;
			cdp->cpu_reset_handler = (uintptr_t)start_cpu_paddr;
			CleanPoC_DcacheRegion_Force((vm_offset_t)cdp, sizeof(cpu_data_t));
			__builtin_arm_dsb(DSB_SY);

			if (prc == 1) {
#if __ARM_PAN_AVAILABLE__
				__builtin_arm_wsr("pan", 1);
#endif
				pmap_clear_user_ttb();
				flush_mmu_tlb();
				sweet_gic_syssleep_cpu0_reinit();
				used_psci_pd = true;
				if (sweet_psci_aoss_sleep != 0 && pstate == sweet_psci_aoss_sleep) {
					syssleep_psci_aoss++;
				} else {
					syssleep_psci_cl++;
				}
			} else if (prc == -3) {
				syssleep_psci_denied++;
			} else if (prc < 0) {
				syssleep_psci_err++;
				syssleep_last_psci_err = (int)prc;
			}
			sweet_bc_disable();
			if (sweet_bc_intid != 0) {
				sweet_syssleep_ack_timer_intid(sweet_bc_intid);
			}
		}

		if (!used_psci_pd) {
			if (delta_ticks > 0) {
				__builtin_arm_wsr64("CNTV_CVAL_EL0",
				    __builtin_arm_rsr64("CNTVCT_EL0") + sweet_cnt_abs_to_hw(delta_ticks));
				__builtin_arm_wsr64("CNTV_CTL_EL0", 1);
				__builtin_arm_isb(ISB_SY);
			} else {
				__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
				__builtin_arm_isb(ISB_SY);
			}
			__builtin_arm_dsb(DSB_SY);
			__builtin_arm_wfi();
			syssleep_wfi_iters++;
			__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
			__builtin_arm_isb(ISB_SY);
			sweet_syssleep_ack_timer_intid(sweet_vtimer_intid);
			psci_empty_streak = 0;
		}

		if (delta_ticks > 0) {
			timer_left_us = sweet_hw_us(ml_get_hwclock(), now_hw + delta_ticks);
		}
		uint32_t hppir = (uint32_t)(__builtin_arm_rsr64("ICC_HPPIR1_EL1") & 0xFFFFFFULL);
		uint32_t cls = sweet_syssleep_pmic_wake(hppir, wake_mask);
		if (cls != SWEET_WAKE_NONE) {
			wake_reason = cls;
			wake_intid = (hppir < 1020 || hppir >= NAMI_GIC_ESPI_BASE) ? hppir : 0;
			break;
		}
		cls = sweet_syssleep_classify_intid(hppir, wake_mask);
		if (cls != SWEET_WAKE_NONE) {
			wake_reason = cls;
			wake_intid = hppir;
			break;
		}
		if ((wake_mask & SWEET_SYSSLEEP_WAKE_PWRKEY) && nami_wake_keys_power_pressed_nosleep()) {
			nami_wake_keys_mark_wake_pending(true);
			wake_reason = SWEET_WAKE_PWRKEY;
			break;
		}
		if ((wake_mask & SWEET_SYSSLEEP_WAKE_ALARM) && alarm_hw != 0 && ml_get_hwclock() >= alarm_hw) {
			sweet_syssleep_alarm_hw = 0;
			sweet_syssleep_rel_alarm_s = 0;
			wake_reason = SWEET_WAKE_ALARM;
			break;
		}
		bool timer_wake = (psci_dl_hw != 0) && (ml_get_hwclock() >= psci_dl_hw);
		if (used_psci_pd && hppir >= 1020 && !timer_wake) {
			psci_empty_streak++;
		} else {
			psci_empty_streak = 0;
		}
	}

	__builtin_arm_wsr64("CNTV_CTL_EL0", 0);
	__builtin_arm_isb(ISB_SY);
	if (sweet_bc_ready) {
		sweet_bc_disable();
	}
	sweet_syssleep_ack_timer_intid(sweet_vtimer_intid);
	if (sweet_bc_intid != 0) {
		sweet_syssleep_ack_timer_intid(sweet_bc_intid);
	}

	cdp->intstack_top = saved_intstack_top;
	cdp->cpu_reset_handler = (uintptr_t)start_cpu_paddr;

	uint64_t slept_hw = ml_get_hwclock() - sleep_start_hw;
	uint64_t slept_ns = 0;
	absolutetime_to_nanoseconds(slept_hw, &slept_ns);
	uint64_t slept_ms = slept_ns / NSEC_PER_MSEC;

	syssleep_cnt++;
	syssleep_total_ms += slept_ms;
	syssleep_last_ms = slept_ms;
	syssleep_last_wake = wake_reason;
	syssleep_last_intid = wake_intid;
	struct sweet_slog *e = &sweet_slog[sweet_slog_next % SWEET_SLOG_N];
	*e = (struct sweet_slog){
		.start = sleep_start_hw, .wake = sleep_start_hw + slept_hw, .timer_us = timer_left_us,
		.slept_ms = (uint32_t)slept_ms, .reason = wake_reason, .intid = wake_intid,
		.aoss = (uint32_t)(syssleep_psci_aoss - aoss0), .wfi = (uint32_t)(syssleep_wfi_iters - wfi0),
	};
	if (wake_reason == SWEET_WAKE_PWRKEY && nami_wake_keys_test_due() > sleep_start_hw) {
		e->due = nami_wake_keys_test_due();
	}
	sweet_slog_next++;
	switch (wake_reason) {
	case SWEET_WAKE_PWRKEY: syssleep_w_pwr++; break;
	case SWEET_WAKE_ALARM:  syssleep_w_alm++; break;
	case SWEET_WAKE_MODEM:  syssleep_w_ipcc++; break;
	case SWEET_WAKE_USB:    syssleep_w_usb++; break;
	case SWEET_WAKE_WLAN:   syssleep_w_wlan++; break;
	case SWEET_WAKE_DATA:   syssleep_w_data++; break;
	default:                syssleep_w_other++; break;
	}

	nami_sleep_exit_locked();
	sweet_gic_syssleep_exit();
	sweet_wdt_pet_nosleep();

	/* Return through XNU's standard S2R warm-wake path (updates timebase, GIC, timers, slave_main). */
	arm_init_cpu(cdp, 0);
	__builtin_unreachable();
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
