/*
 * SWEET internal UFS transport driver (Qualcomm UFSHCI 2.1).
 *
 * The Qualcomm UFS host (UFSHCI 2.1) is left enabled with the link up by the
 * bootloader, which loaded our boot image from it. This driver reuses that
 * state: it points the transfer request list at its own memory (verifying the
 * host took it before ringing any doorbell) and issues SCSI commands, one at a
 * time, to LUN 0, registering with core/nami_blkdev for GPT discovery, 512 B
 * logical framing, BSD root-disk plumbing, write-guard, and persistent logs.
 *
 * All DMA goes through one physically contiguous allocation (descriptors and
 * a 1 MiB bounce buffer); the host is not cache coherent, so caches are
 * cleaned/invalidated around each command.
 *
 * Defense-in-depth: in addition to core/nami_blkdev's generic write-guard,
 * ufs_blk_write* latches the discovered partition bounds on ready and refuses
 * any write outside [guard_first, guard_first + guard_nblocks) right before
 * issuing SCSI WRITE(10).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_sysctl.h"
#include "nami_blkdev.h"
#include "nami_ufs.h"
#include "nami_touchid.h"
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include <machine/atomic.h>
#include "nami_stall.h"

extern ppnum_t pmap_find_phys(pmap_t pmap, addr64_t va);
/* osfmk/arm/machine_routines.h, not exported to the BSD layer */
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
/* osfmk/arm/cpu_data.h, not exported to the BSD layer */
extern int get_preemption_level(void);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern int hz;
#include "nami_kpi.h"
/* Uses nami_kpi_irq_* from core/nami_kpi.h (SYS-43). */

#define REG_CAP         0x00
#define REG_IS          0x20
#define REG_IE          0x24
#define REG_HCS         0x30
#define REG_HCE         0x34
#define REG_UTRLBA      0x50
#define REG_UTRLBAU     0x54
#define REG_UTRLDBR     0x58
#define REG_UTRLCLR     0x5c
#define REG_UTRLRSR     0x60
/* 1069 (kern.sweet_ufs_recover): error status, UIC commands, Qualcomm vendor timers (Linux ufshci.h, ufs-qcom.h) */
#define REG_UECPA       0x38
#define REG_UECDL       0x3c
#define REG_UECN        0x40
#define REG_UECT        0x44
#define REG_UECDME      0x48
#define REG_UTMRLDBR    0x78
#define REG_UICCMD      0x90
#define REG_UCMDARG1    0x94
#define REG_UCMDARG2    0x98
#define REG_UCMDARG3    0x9c
#define REG_QC_SYS1CLK_1US      0xc0
#define REG_QC_TX_SYMBOL_CLK    0xc4
#define REG_QC_LINK_STARTUP_TMR 0xd8
#define REG_QC_CFG2             0xe0
#define IS_UTRCS        (1u << 0)
#define IS_UPMS         (1u << 4)
#define IS_UCCS         (1u << 10)
#define IS_FATAL        ((1u << 2) | (1u << 11) | (1u << 12) | (1u << 16) | (1u << 17))  /* UE DFES UTPES HCFES SBFES */
#define HCS_UCRDY       (1u << 3)

#define HCS_DP          (1u << 0)
#define HCS_UTRLRDY     (1u << 1)
#define CAP_64AS        (1u << 24)              /* 64-bit DMA addressing */

#define UFS_BLOCK       4096u
#define BOUNCE_SIZE     (1u << 20)
#define PRDT_CHUNK      (256u << 10)            /* PRDT byte count field: 18 bits */
#define PRDT_MAX        (BOUNCE_SIZE / PRDT_CHUNK)
#define CMD_TIMEOUT_NS  (5ull * NSEC_PER_SEC)
#define CMD_SPIN_NS     (50ull * NSEC_PER_USEC)
#define CMD_SLEEP_NS    (200ull * NSEC_PER_USEC)

struct utrd {
	uint32_t dw0, dw1, dw2, dw3;
	uint32_t ucdba, ucdbau;
	uint32_t resp;          /* [31:16] response UPIU offset, [15:0] length, DWORDs */
	uint32_t prdt;          /* [31:16] PRDT offset (DWORDs), [15:0] entries */
};

struct ucd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct {
		uint32_t addr_lo, addr_hi, rsvd, dbc;
	} prdt[PRDT_MAX];
};

/* Layout of the contiguous DMA allocation. */
#define DMA_UTRL        0x0000                  /* 1 KiB aligned */
#define DMA_UCD         0x1000                  /* 128 byte aligned */
#define DMA_BOUNCE      0x4000
#define DMA_SIZE        (DMA_BOUNCE + BOUNCE_SIZE)

static struct {
	vm_offset_t regs;
	uint64_t regs_pa;
	vm_offset_t dma;                        /* kernel VA of the DMA allocation */
	uint64_t dma_pa;
	uint8_t lun;
	uint8_t tag;
	bool cache;                             /* boot-arg ufscache=1 */
	bool wait;                              /* boot-arg ufswait=1 */
	bool hw_ready;                          /* UFSHCI host handoff complete (reads allowed) */
	bool ready;                             /* root partition attached (IRQs/RPMB/writes allowed) */
	/* Defense-in-depth hardware write bounds latched from core/nami_blkdev on ready. */
	uint64_t guard_first;
	uint64_t guard_nblocks;
	bool guard_writable;
} su;

static LCK_GRP_DECLARE(sweet_ufs_grp, "sweet_ufs");
static LCK_MTX_DECLARE(sweet_ufs_lock, &sweet_ufs_grp);

static inline uint32_t
ufs_rd(uint32_t off)
{
	sweet_mmio_enter("ufs_rd", su.regs_pa + off);
	uint32_t v = *(volatile uint32_t *)(su.regs + off);
	sweet_mmio_exit();
	return v;
}

static inline void
ufs_wr(uint32_t off, uint32_t v)
{
	sweet_mmio_enter("ufs_wr", su.regs_pa + off);
	*(volatile uint32_t *)(su.regs + off) = v;
	sweet_mmio_exit();
}

static void
dma_sync(uint32_t off, uint32_t len)
{
	flush_dcache64((addr64_t)(su.dma_pa + off), len, TRUE);
}

static void
dma_clean(uint32_t off, uint32_t len)
{
	nami_kpi_dcache_op(su.dma_pa + off, len, NAMI_DCACHE_CLEAN | NAMI_DCACHE_PHYS);
}

/*
 * One SCSI command in slot 0, data (if any) to/from the bounce buffer
 * (to the device when write is set). Returns 0 or an errno.
 */
int sweet_ufs_recover;                  /* 1069: 0 off (as before), 1 log, 2 + abort/retry, 3 + host reset (sweet_ssr.c reads it) */
static void ufs_diag(const char *what, uint8_t op);
static uint32_t ufs_sim_fail;           /* kern.sweet_ufs_recover_test=1: the next command fails without being sent */
extern int sweet_ufs_diag;
int sweet_ufs_diag;                     /* 1077: kern.sweet_ufs_diag (0 off) */
static void udx_on_timeout(uint8_t op);
/* 1191 (redfin-ufs-rpmb): LUN override for the RPMB W-LUN, SCSI status + autosense of the last command */
static uint8_t ufs_lun_ovr;             /* nonzero: UPIU LUN of the next commands (0xC4 = RPMB W-LUN) */
static bool ufs_quiet;                  /* no "failed" line (RPMB: CHECK CONDITION is an answer, not an error) */
static uint8_t ufs_last_status;         /* SCSI status of the last command, 0xff = none (OCS error, timeout) */
static uint8_t ufs_last_sense[18];
static uint32_t _Atomic ufs_dma_inflight;

/*
 * FS-06: UFS command completion by interrupt (UFSHCI UTRCS -> GIC SPI 265 = INTID 297, level-high).
 * Boot-args: sweetufsirq=0|1 (default 1), sweetufsirqid=<intid> (default 297),
 * sweetufsirqspin=<us> (default 25). Runtime A/B via kern.sweet_ufs_irq and kern.sweet_ufs_irq_spin_us.
 */
/* SM7250/lito ufshc@1d84000 IRQ INTID loaded from NAMI_IRQ_UFS (override: sweetufsirqid) */
static uint32_t ufs_irq_intid;
static int _Atomic ufs_irq_on;
static int _Atomic sweet_ufs_irq_spin_us = 25;
static bool ufs_irq_attached;
static bool ufs_in_reset;
static bool ufs_crash_polled;
static int ufs_irq_chan;
static uint32_t _Atomic ufs_irq_waiting;
static uint32_t ufs_irq_empty_run;
static uint64_t _Atomic ufs_irq_cmds;
static uint64_t _Atomic ufs_irq_irqs;
static uint64_t _Atomic ufs_irq_wakeups;
static uint64_t _Atomic ufs_irq_spin_done;
static uint64_t _Atomic ufs_irq_early_done;
static uint64_t _Atomic ufs_irq_sleeps;
static uint64_t _Atomic ufs_irq_spurious;
static uint64_t _Atomic ufs_irq_timeouts;
static uint64_t _Atomic ufs_irq_missed;
static uint64_t _Atomic ufs_irq_storm_off;

static void
ufs_irq(__unused void *arg)
{
	uint32_t st = ufs_rd(REG_IS) & IS_UTRCS;
	if (st == 0) {
		os_atomic_inc(&ufs_irq_spurious, relaxed);
		if (++ufs_irq_empty_run > 100000u) {
			nami_kpi_irq_set_mask(ufs_irq_intid, true);
			ufs_wr(REG_IE, 0);
			os_atomic_store(&ufs_irq_on, 0, release);
			os_atomic_inc(&ufs_irq_storm_off, relaxed);
			thread_wakeup((event_t)&ufs_irq_chan);
		}
		return;
	}
	ufs_irq_empty_run = 0;
	ufs_wr(REG_IS, st);
	(void)ufs_rd(REG_IS); /* ensure W1C clears level line before GIC EOI */
	os_atomic_inc(&ufs_irq_irqs, seq_cst);
	if (os_atomic_load(&ufs_irq_waiting, seq_cst)) {
		os_atomic_inc(&ufs_irq_wakeups, relaxed);
		thread_wakeup((event_t)&ufs_irq_chan);
	}
}

static int
ufs_irq_set_locked(bool on)
{
	if (!su.ready) {
		return ENXIO;
	}
	if (on && !ufs_irq_attached) {
		if (ufs_irq_intid == 0 && !nami_soc_irq(NAMI_IRQ_UFS, &ufs_irq_intid)) {
			printf("SWEET UFS IRQ: missing ufs board IRQ, staying on poll\n");
			return ENODEV;
		}
		ufs_wr(REG_IE, 0);
		ufs_wr(REG_IS, IS_UTRCS);
		(void)ufs_rd(REG_IS);
		ufs_irq_attached = (nami_kpi_irq_attach(ufs_irq_intid, NAMI_IRQ_LEVEL_HIGH, ufs_irq, NULL) == 0);
		if (!ufs_irq_attached) {
			printf("SWEET UFS IRQ: nami_kpi_irq_attach(intid %u) failed\n", ufs_irq_intid);
			return ENXIO;
		}
	}
	if (on) {
		ufs_irq_empty_run = 0;
		ufs_wr(REG_IS, IS_UTRCS);
		(void)ufs_rd(REG_IS);
		ufs_wr(REG_IE, IS_UTRCS);
		nami_kpi_irq_set_mask(ufs_irq_intid, false);
		os_atomic_store(&ufs_irq_on, 1, release);
	} else {
		os_atomic_store(&ufs_irq_on, 0, release);
		ufs_wr(REG_IE, 0);
		if (ufs_irq_attached) {
			nami_kpi_irq_set_mask(ufs_irq_intid, true);
		}
		ufs_wr(REG_IS, IS_UTRCS);
	}
	return 0;
}

static int
sysctl_sweet_ufs_irq SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = os_atomic_load(&ufs_irq_on, acquire);
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		if (val != 0 && val != 1) {
			return EINVAL;
		}
		lck_mtx_lock(&sweet_ufs_lock);
		err = ufs_irq_set_locked(val != 0);
		lck_mtx_unlock(&sweet_ufs_lock);
		if (err == 0) {
			printf("SWEET UFS IRQ: %s (INTID %u, spin %d us)\n",
			    val ? "on" : "off", ufs_irq_intid,
			    os_atomic_load(&sweet_ufs_irq_spin_us, relaxed));
		}
	}
	return err;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, irq, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_ufs_irq, "I", "FS-06: UFS completion by UTRCS IRQ (0=poll, 1=spin+IRQ)");

static int
sysctl_sweet_ufs_irq_spin_us SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = os_atomic_load(&sweet_ufs_irq_spin_us, relaxed);
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		if (val < 0 || val > 5000) {
			return EINVAL;
		}
		os_atomic_store(&sweet_ufs_irq_spin_us, val, relaxed);
	}
	return err;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, irq_spin_us, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_ufs_irq_spin_us, "I", "FS-06: UFS spin duration in us before sleeping on UTRCS IRQ");

static int
sysctl_sweet_ufs_irq_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[320];
	int n = snprintf(s, sizeof(s),
	    "on %d intid %u attached %d spin_us %d cmds %llu irqs %llu wakeups %llu "
	    "spin_done %llu early_done %llu sleeps %llu spurious %llu timeouts %llu missed %llu storm_off %llu",
	    os_atomic_load(&ufs_irq_on, acquire), ufs_irq_intid, ufs_irq_attached ? 1 : 0,
	    os_atomic_load(&sweet_ufs_irq_spin_us, relaxed),
	    os_atomic_load(&ufs_irq_cmds, relaxed),
	    os_atomic_load(&ufs_irq_irqs, relaxed),
	    os_atomic_load(&ufs_irq_wakeups, relaxed),
	    os_atomic_load(&ufs_irq_spin_done, relaxed),
	    os_atomic_load(&ufs_irq_early_done, relaxed),
	    os_atomic_load(&ufs_irq_sleeps, relaxed),
	    os_atomic_load(&ufs_irq_spurious, relaxed),
	    os_atomic_load(&ufs_irq_timeouts, relaxed),
	    os_atomic_load(&ufs_irq_missed, relaxed),
	    os_atomic_load(&ufs_irq_storm_off, relaxed));
	return SYSCTL_OUT(req, s, (size_t)MIN(n, (int)sizeof(s) - 1) + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, irq_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_ufs_irq_stats, "A", "FS-06: UFS UTRCS IRQ counters");

static int
ufs_scsi_once(const uint8_t *cdb, unsigned cdb_len, uint32_t len, bool write)
{
	struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint64_t ucd_pa = su.dma_pa + DMA_UCD, bounce_pa = su.dma_pa + DMA_BOUNCE;
	int ret = 0;

	assert(len <= BOUNCE_SIZE);
	os_atomic_inc(&ufs_dma_inflight, acq_rel);
	bzero(utrd, sizeof(*utrd));
	bzero(ucd, sizeof(*ucd));

	ucd->cmd[0] = 0x01;                     /* COMMAND UPIU */
	ucd->cmd[1] = len ? (write ? 0x20 : 0x40) : 0x00;      /* W: data out, R: data in */
	ucd->cmd[2] = ufs_lun_ovr ? ufs_lun_ovr : su.lun;
	ucd->cmd[3] = ++su.tag;
	ufs_last_status = 0xff;
	ucd->cmd[12] = (uint8_t)(len >> 24);
	ucd->cmd[13] = (uint8_t)(len >> 16);
	ucd->cmd[14] = (uint8_t)(len >> 8);
	ucd->cmd[15] = (uint8_t)len;
	memcpy(&ucd->cmd[16], cdb, cdb_len);

	/* DD: 1 = memory to device, 2 = device to memory. */
	utrd->dw0 = (1u << 28) | ((len ? (write ? 1u : 2u) : 0u) << 25) | (1u << 24);
	utrd->dw2 = 0x0f;                       /* OCS invalid until updated */
	utrd->ucdba = (uint32_t)ucd_pa;
	utrd->ucdbau = (uint32_t)(ucd_pa >> 32);
	utrd->resp = (512u / 4) << 16 | (512u / 4);
	if (len) {
		uint32_t n = 0;
		for (uint32_t done = 0; done < len; done += PRDT_CHUNK, n++) {
			uint32_t chunk = MIN(PRDT_CHUNK, len - done);
			ucd->prdt[n].addr_lo = (uint32_t)(bounce_pa + done);
			ucd->prdt[n].addr_hi = (uint32_t)((bounce_pa + done) >> 32);
			ucd->prdt[n].dbc = chunk - 1;
		}
		utrd->prdt = (1024u / 4) << 16 | n;
	}

	if (su.cache) {
		dma_clean(DMA_UTRL, sizeof(*utrd));
		dma_clean(DMA_UCD, 16 + cdb_len);
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
		if (len) {
			dma_clean(DMA_UCD + offsetof(struct ucd, prdt),
			    (utrd->prdt & 0xffff) * sizeof(ucd->prdt[0]));
		}
	} else {
		dma_sync(DMA_UTRL, sizeof(*utrd));
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	if (len) {
		if (su.cache && write) {
			dma_clean(DMA_BOUNCE, len);
		} else {
			dma_sync(DMA_BOUNCE, len);
		}
	}
	__builtin_arm_dsb(0xf);

	if (ufs_sim_fail && sweet_ufs_recover >= 1) {
		ufs_sim_fail--;
		printf("SWEET UFS: command 0x%02x: simulated timeout (kern.sweet_ufs_recover_test), not sent\n", cdb[0]);
		ret = ETIMEDOUT;
		goto out;
	}
	bool irq_mode = (os_atomic_load(&ufs_irq_on, acquire) != 0) && !ufs_in_reset &&
	    !ufs_crash_polled && su.ready && ml_get_interrupts_enabled() &&
	    !ml_at_interrupt_context() && get_preemption_level() == 0;
	uint64_t irq_gen = irq_mode ? os_atomic_load(&ufs_irq_irqs, acquire) : 0;
	if (irq_mode) {
		os_atomic_inc(&ufs_irq_cmds, relaxed);
	}
	ufs_wr(REG_UTRLDBR, 1);
	uint64_t t_start = mach_absolute_time();
	uint64_t deadline;
	nanoseconds_to_absolutetime(CMD_TIMEOUT_NS, &deadline);
	deadline += t_start;
	bool sleepable = !irq_mode && !ufs_crash_polled && su.wait && su.ready &&
	    ml_get_interrupts_enabled() &&
	    !ml_at_interrupt_context() && get_preemption_level() == 0;
	uint64_t spin_until = t_start, sleep_interval = 0, spin_step = 0;
	nanoseconds_to_absolutetime(NSEC_PER_USEC, &spin_step);
	if (irq_mode) {
		int spin_us = os_atomic_load(&sweet_ufs_irq_spin_us, relaxed);
		if (spin_us > 0) {
			uint64_t spin_abs;
			nanoseconds_to_absolutetime((uint64_t)spin_us * NSEC_PER_USEC, &spin_abs);
			spin_until = t_start + spin_abs;
		}
	} else if (sleepable) {
		nanoseconds_to_absolutetime(CMD_SPIN_NS, &spin_until);
		spin_until += t_start;
		nanoseconds_to_absolutetime(CMD_SLEEP_NS, &sleep_interval);
	}
	bool slept = false;
	while (ufs_rd(REG_UTRLDBR) & 1) {
		uint64_t now = mach_absolute_time();
		if (now > deadline) {
			if (irq_mode) {
				os_atomic_inc(&ufs_irq_timeouts, relaxed);
			}
			if (sweet_ufs_diag) {
				udx_on_timeout(cdb[0]);         /* 1077: first timeout only; before 1069 reads the UEC registers */
			}
			if (sweet_ufs_recover >= 1) {
				ufs_diag("timeout", cdb[0]);
			}
			ufs_wr(REG_UTRLCLR, ~1u);
			printf("SWEET UFS: command 0x%02x timed out\n", cdb[0]);
			if (sweet_ufs_recover >= 1) {
				/* as Linux ufshcd_clear_cmd: the slot must be free before it is used again */
				for (int i = 0; i < 1000 && (ufs_rd(REG_UTRLDBR) & 1); i++) {
					delay(100);
				}
				if (ufs_rd(REG_UTRLDBR) & 1) {
					printf("SWEET UFS: slot 0 still busy 100 ms after UTRLCLR\n");
				}
				ufs_wr(REG_IS, ufs_rd(REG_IS));
			}
			ret = ETIMEDOUT;
			goto out;
		}
		if (irq_mode && now >= spin_until) {
			/* Re-check IRQ status in case storm guard disabled it. */
			if (os_atomic_load(&ufs_irq_on, acquire) == 0) {
				irq_mode = false;
				continue;
			}
			/* Keep the mutex: slot 0 and the bounce buffer are still owned. */
			if (assert_wait_deadline_with_leeway((event_t)&ufs_irq_chan, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0) == THREAD_WAITING) {
				os_atomic_store(&ufs_irq_waiting, 1u, seq_cst);
				uint64_t cur_irqs = os_atomic_load(&ufs_irq_irqs, seq_cst);
				if (!(ufs_rd(REG_UTRLDBR) & 1) || cur_irqs != irq_gen) {
					os_atomic_store(&ufs_irq_waiting, 0u, release);
					(void)nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
					irq_gen = cur_irqs;
					if (!(ufs_rd(REG_UTRLDBR) & 1)) {
						os_atomic_inc(&ufs_irq_early_done, relaxed);
						break;
					}
					continue;
				}
				slept = true;
				os_atomic_inc(&ufs_irq_sleeps, relaxed);
				wait_result_t br = thread_block(THREAD_CONTINUE_NULL);
				os_atomic_store(&ufs_irq_waiting, 0u, release);
				irq_gen = os_atomic_load(&ufs_irq_irqs, acquire);
				if (br == THREAD_TIMED_OUT && !(ufs_rd(REG_UTRLDBR) & 1)) {
					os_atomic_inc(&ufs_irq_missed, relaxed);
				}
			}
		} else if (sleepable && now >= spin_until) {
			uint64_t wake = now + MIN(sleep_interval, deadline - now);
			/* Keep the mutex: slot 0 and the bounce buffer are still owned. */
			if (assert_wait_deadline_with_leeway((event_t)&su.wait, THREAD_UNINT,
			    TIMEOUT_URGENCY_SYS_CRITICAL, wake, 0) == THREAD_WAITING) {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			/* DSP-03: busy-spin 1 us instead of delay(1), which blocks on a 1 us vtimer
			 * because cpu_idle_latency is 0 on SWEET (eliminates 78k vtimer IRQs/s storm). */
			uint64_t t1 = now + spin_step;
			while (mach_absolute_time() < t1) {
				__builtin_arm_yield();
			}
		}
	}
	if (irq_mode && !slept) {
		os_atomic_inc(&ufs_irq_spin_done, relaxed);
	}
	__builtin_arm_dsb(0xf);
	if (os_atomic_load(&ufs_irq_on, acquire) == 0 || ufs_in_reset) {
		ufs_wr(REG_IS, ufs_rd(REG_IS));         /* acknowledge completion status */
	} else {
		uint32_t non_utrcs = ufs_rd(REG_IS) & ~IS_UTRCS;
		if (non_utrcs) {
			ufs_wr(REG_IS, non_utrcs);
		}
	}

	dma_sync(DMA_UTRL, sizeof(*utrd));
	if (su.cache) {
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), sizeof(ucd->resp));
	} else {
		dma_sync(DMA_UCD, sizeof(*ucd));
	}
	if (len && !(su.cache && write)) {
		dma_sync(DMA_BOUNCE, len);
	}

	uint32_t ocs = utrd->dw2 & 0xff;
	if (ocs || ucd->resp[0] != 0x21 || ucd->resp[6] || ucd->resp[7]) {
		bzero(ufs_last_sense, sizeof(ufs_last_sense));
		if (!ocs && ucd->resp[0] == 0x21 && !ucd->resp[6]) {
			uint16_t dsl = (uint16_t)(ucd->resp[10] << 8 | ucd->resp[11]);
			uint16_t sl = (uint16_t)(ucd->resp[32] << 8 | ucd->resp[33]);
			ufs_last_status = ucd->resp[7];
			if (dsl >= 2 && sl) {
				memcpy(ufs_last_sense, &ucd->resp[34], MIN(sl, sizeof(ufs_last_sense)));
			}
		}
		if (ufs_quiet) {
			ret = EIO;
			goto out;
		}
		printf("SWEET UFS: command 0x%02x failed: ocs 0x%x upiu 0x%x response 0x%x status 0x%x\n",
		    cdb[0], ocs, ucd->resp[0], ucd->resp[6], ucd->resp[7]);
		if (sweet_ufs_recover >= 1) {
			ufs_diag("failed", cdb[0]);
		}
		ret = EIO;
		goto out;
	}
	ufs_last_status = 0;
out:
	os_atomic_dec(&ufs_dma_inflight, acq_rel);
	return ret;
}

/*
 * 1069: error handling (kern.sweet_ufs_recover, boot-arg sweetufsrec; default 0 = the driver as before 1069).
 * Reference: Linux ufshcd.c (ufshcd_print_host_regs / ufshcd_clear_cmd / ufshcd_err_handler -> ufshcd_reset_and_restore
 * -> ufshcd_hba_enable + ufshcd_link_startup + ufshcd_verify_dev_init + ufshcd_config_pwr_mode) and ufs-qcom.c.
 *   1  log: at a timeout or a failed command, the error bits (IS, HCS with its UTP error code, UEC PA/DL/N/T/DME, doorbells,
 *      the descriptor's OCS and the response UPIU); after a timeout the slot is cleared and waited for (<= 100 ms).
 *   2  + retry: the same request is issued again once (same LBA, same data in the bounce buffer: READ/WRITE(10),
 *      SYNCHRONIZE CACHE and TEST UNIT READY are idempotent; nothing is skipped or reported done that was not done).
 *   3  + host reset when the retry fails: HCE off/on, the vendor timers ABL set put back, DME_LINKSTARTUP (3 tries),
 *      our request list again, NOP OUT/IN, the power mode ABL negotiated (gears, lanes, series, termination, timeouts;
 *      read with DME_GET while the link was healthy) restored, TEST UNIT READY; then the request once more.
 *      No device reset (no GPIO; the device keeps its cache and its state), no task management.
 *      At most one reset per 2 s; after 5 failed resets in a row only 1/2 run until a request succeeds again.
 * If everything fails the error goes up as before (EIO/ETIMEDOUT). kern.sweet_ufs_recover_stats counts it all.
 * kern.sweet_ufs_recover_test (write): 1 = the next command fails as a timeout without being sent (tests 2), 2 = host reset
 * now + TEST UNIT READY (tests 3 on a healthy link; needs recover=3).
 */
#define UIC_DME_GET             0x01u
#define UIC_DME_SET             0x02u
#define UIC_DME_LINKSTARTUP     0x16u

#define PA_ACTIVETXDATALANES    0x1560u
#define PA_TXGEAR               0x1568u
#define PA_TXTERMINATION        0x1569u
#define PA_HSSERIES             0x156au
#define PA_PWRMODE              0x1571u
#define PA_ACTIVERXDATALANES    0x1580u
#define PA_RXGEAR               0x1583u
#define PA_RXTERMINATION        0x1584u
#define PA_LOCAL_TX_LCC_ENABLE  0x155eu
#define PA_PWRMODEUSERDATA0     0x15b0u

static struct {
	uint32_t timeouts, errors, retries, retry_ok, resets, reset_ok, reset_fail, fail_streak, gave_up, sim;
	uint64_t last_reset;
} ufs_ur;

/* the link as ABL left it (DME_GET at boot or when recover is set to 3) */
static const uint16_t pm_attr[] = {
	PA_RXGEAR, PA_ACTIVERXDATALANES, PA_RXTERMINATION, PA_TXGEAR, PA_ACTIVETXDATALANES, PA_TXTERMINATION, PA_HSSERIES,
	PA_PWRMODEUSERDATA0, PA_PWRMODEUSERDATA0 + 1, PA_PWRMODEUSERDATA0 + 2, PA_PWRMODEUSERDATA0 + 3,
	PA_PWRMODEUSERDATA0 + 4, PA_PWRMODEUSERDATA0 + 5, 0xd041, 0xd042, 0xd043,  /* DME_Local FC0/TC0/AFC0 timeouts */
};
#define PM_N    (sizeof(pm_attr) / sizeof(pm_attr[0]))
static struct {
	bool have;
	uint32_t v[PM_N];
	uint32_t pwrmode, lcc;
	bool lcc_ok;
	uint32_t qc[4];                 /* SYS1CLK_1US, TX_SYMBOL_CLK, LINK_STARTUP_TMR, CFG2 */
} ufs_pm;
static const uint32_t qc_reg[4] = { REG_QC_SYS1CLK_1US, REG_QC_TX_SYMBOL_CLK, REG_QC_LINK_STARTUP_TMR, REG_QC_CFG2 };

static void
ufs_diag(const char *what, uint8_t op)
{
	struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint32_t is = ufs_rd(REG_IS), hcs = ufs_rd(REG_HCS);

	if (*what == 't') {
		ufs_ur.timeouts++;
	} else {
		ufs_ur.errors++;
	}
	dma_sync(DMA_UTRL, sizeof(*utrd));
	dma_sync(DMA_UCD + offsetof(struct ucd, resp), 32);
	/* the UEC registers clear when read: read once, print once */
	uint32_t pa = ufs_rd(REG_UECPA), dl = ufs_rd(REG_UECDL), n = ufs_rd(REG_UECN), t = ufs_rd(REG_UECT), dme = ufs_rd(REG_UECDME);
	printf("SWEET UFS ERR: %s op 0x%02x: IS 0x%x%s%s%s%s%s%s HCS 0x%x (utp err %u tag %u lun %u, upmcrs %u) HCE 0x%x "
	    "DBR 0x%x RSR 0x%x TMDBR 0x%x | UEC pa 0x%x dl 0x%x n 0x%x t 0x%x dme 0x%x | OCS 0x%x upiu 0x%x resp 0x%x status 0x%x\n",
	    what, op, is, (is & (1u << 2)) ? " UE" : "", (is & (1u << 11)) ? " DFES" : "", (is & (1u << 12)) ? " UTPES" : "",
	    (is & (1u << 16)) ? " HCFES" : "", (is & (1u << 17)) ? " SBFES" : "", (is & (1u << 5 | 1u << 6)) ? " HIBERN8" : "",
	    hcs, (hcs >> 12) & 0xf, (hcs >> 16) & 0xff, (hcs >> 24) & 0xff, (hcs >> 8) & 7, ufs_rd(REG_HCE), ufs_rd(REG_UTRLDBR),
	    ufs_rd(REG_UTRLRSR), ufs_rd(REG_UTMRLDBR), pa, dl, n, t, dme, utrd->dw2 & 0xff, ucd->resp[0], ucd->resp[6], ucd->resp[7]);
}

/* one UIC command (UFSHCI 5.6.x): 0 or an errno; *val = UCMDARG3 afterwards */
static int
ufs_uic(uint32_t cmd, uint32_t attr, uint32_t val, uint32_t *out, uint32_t timeout_ms)
{
	for (int i = 0; i < 1000 && !(ufs_rd(REG_HCS) & HCS_UCRDY); i++) {
		delay(100);
	}
	if (!(ufs_rd(REG_HCS) & HCS_UCRDY)) {
		printf("SWEET UFS REC: UIC 0x%x attr 0x%x: controller not ready for UIC commands (HCS 0x%x)\n", cmd, attr, ufs_rd(REG_HCS));
		return EBUSY;
	}
	ufs_wr(REG_IS, IS_UCCS);
	ufs_wr(REG_UCMDARG1, attr << 16);
	ufs_wr(REG_UCMDARG2, 0);
	ufs_wr(REG_UCMDARG3, val);
	__builtin_arm_dsb(0xf);
	ufs_wr(REG_UICCMD, cmd);
	for (uint32_t i = 0; i < timeout_ms * 10 && !(ufs_rd(REG_IS) & IS_UCCS); i++) {
		delay(100);
	}
	if (!(ufs_rd(REG_IS) & IS_UCCS)) {
		printf("SWEET UFS REC: UIC 0x%x attr 0x%x: no completion in %u ms\n", cmd, attr, timeout_ms);
		return ETIMEDOUT;
	}
	ufs_wr(REG_IS, IS_UCCS);
	uint32_t rc = ufs_rd(REG_UCMDARG2) & 0xff;
	if (out) {
		*out = ufs_rd(REG_UCMDARG3);
	}
	if (rc) {
		printf("SWEET UFS REC: UIC 0x%x attr 0x%x: result code %u\n", cmd, attr, rc);
		return EIO;
	}
	return 0;
}

/* sweet_ufs_lock held, no request outstanding */
static void
ufs_pm_snapshot(void)
{
	bool ok = true;
	for (unsigned i = 0; i < PM_N && ok; i++) {
		ok = ufs_uic(UIC_DME_GET, pm_attr[i], 0, &ufs_pm.v[i], 100) == 0;
	}
	ok = ok && ufs_uic(UIC_DME_GET, PA_PWRMODE, 0, &ufs_pm.pwrmode, 100) == 0;
	ufs_pm.lcc_ok = ufs_uic(UIC_DME_GET, PA_LOCAL_TX_LCC_ENABLE, 0, &ufs_pm.lcc, 100) == 0;
	for (unsigned i = 0; i < 4; i++) {
		ufs_pm.qc[i] = ufs_rd(qc_reg[i]);
	}
	ufs_pm.have = ok;
	printf("SWEET UFS REC: link %s: pwrmode 0x%x gear rx %u tx %u, lanes rx %u tx %u, term rx %u tx %u, series %u, tx lcc %d; "
	    "qc 1us 0x%x sym 0x%x lst 0x%x cfg2 0x%x\n", ok ? "saved" : "NOT READ (no power mode restore after a reset)", ufs_pm.pwrmode,
	    ufs_pm.v[0], ufs_pm.v[3], ufs_pm.v[1], ufs_pm.v[4], ufs_pm.v[2], ufs_pm.v[5], ufs_pm.v[6], ufs_pm.lcc_ok ? (int)ufs_pm.lcc : -1, ufs_pm.qc[0], ufs_pm.qc[1], ufs_pm.qc[2],
	    ufs_pm.qc[3]);
}

/* Linux ufshcd_change_power_mode + ufshcd_uic_change_pwr_mode, with the values ABL had negotiated */
static int
ufs_pm_restore(void)
{
	uint32_t txm = ufs_pm.pwrmode & 0xf, rxm = (ufs_pm.pwrmode >> 4) & 0xf;
	if (!ufs_pm.have || !((txm == 1 || txm == 4) && (rxm == 1 || rxm == 4))) {
		printf("SWEET UFS REC: no saved fast mode (pwrmode 0x%x): the link stays in PWM-G1 (slow, data safe)\n", ufs_pm.pwrmode);
		return ENOENT;
	}
	for (unsigned i = 0; i < PM_N; i++) {
		if (ufs_uic(UIC_DME_SET, pm_attr[i], ufs_pm.v[i], NULL, 100) != 0) {
			return EIO;
		}
	}
	ufs_wr(REG_IS, IS_UPMS);
	if (ufs_uic(UIC_DME_SET, PA_PWRMODE, ufs_pm.pwrmode, NULL, 500) != 0) {
		return EIO;
	}
	for (int i = 0; i < 5000 && !(ufs_rd(REG_IS) & IS_UPMS); i++) {
		delay(100);
	}
	uint32_t is = ufs_rd(REG_IS), st = (ufs_rd(REG_HCS) >> 8) & 7;
	ufs_wr(REG_IS, IS_UPMS);
	if (!(is & IS_UPMS) || st != 1) {       /* PWR_LOCAL */
		printf("SWEET UFS REC: power mode change to 0x%x: %s, status %u\n", ufs_pm.pwrmode, (is & IS_UPMS) ? "done" : "no UPMS", st);
		return EIO;
	}
	return 0;
}

/* NOP OUT -> NOP IN in slot 0 (Linux ufshcd_verify_dev_init: 10 tries) */
static int
ufs_nop(void)
{
	struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint64_t ucd_pa = su.dma_pa + DMA_UCD;

	int ret = EIO;
	os_atomic_inc(&ufs_dma_inflight, acq_rel);
	for (int t = 0; t < 10; t++) {
		bzero(utrd, sizeof(*utrd));
		bzero(ucd, offsetof(struct ucd, prdt));
		ucd->cmd[0] = 0x00;             /* NOP OUT */
		ucd->cmd[3] = ++su.tag;
		utrd->dw0 = (1u << 28) | (1u << 24);
		utrd->dw2 = 0x0f;
		utrd->ucdba = (uint32_t)ucd_pa;
		utrd->ucdbau = (uint32_t)(ucd_pa >> 32);
		utrd->resp = (512u / 4) << 16 | (512u / 4);
		dma_sync(DMA_UTRL, sizeof(*utrd));
		dma_sync(DMA_UCD, offsetof(struct ucd, prdt));
		__builtin_arm_dsb(0xf);
		ufs_wr(REG_UTRLDBR, 1);
		for (int i = 0; i < 500 && (ufs_rd(REG_UTRLDBR) & 1); i++) {
			delay(100);
		}
		if (ufs_rd(REG_UTRLDBR) & 1) {
			ufs_wr(REG_UTRLCLR, ~1u);
			for (int i = 0; i < 1000 && (ufs_rd(REG_UTRLDBR) & 1); i++) {
				delay(100);
			}
			continue;
		}
		__builtin_arm_dsb(0xf);
		ufs_wr(REG_IS, ufs_rd(REG_IS));
		dma_sync(DMA_UTRL, sizeof(*utrd));
		dma_sync(DMA_UCD + offsetof(struct ucd, resp), 32);
		if ((utrd->dw2 & 0xff) == 0 && ucd->resp[0] == 0x20 && ucd->resp[6] == 0) {
			ret = 0;
			break;
		}
	}
	os_atomic_dec(&ufs_dma_inflight, acq_rel);
	return ret;
}

/* sweet_ufs_lock held: Linux ufshcd_reset_and_restore without the device reset */
static int
ufs_host_reset(const char *why)
{
	int e = 0;
	ufs_in_reset = true;
	ufs_ur.resets++;
	ufs_ur.last_reset = mach_absolute_time();
	printf("SWEET UFS REC: host reset #%u (%s)\n", ufs_ur.resets, why);
	for (int round = 0; round < 2; round++) {
		ufs_wr(REG_UTRLRSR, 0);
		ufs_wr(REG_HCE, 0);
		for (int i = 0; i < 100 && (ufs_rd(REG_HCE) & 1); i++) {
			delay(100);
		}
		delay(1000);
		/* ufs-qcom's hce/link-startup notifications program these; HCE may or may not reset them: put ABL's back */
		for (unsigned i = 0; i < 4; i++) {
			uint32_t now = ufs_rd(qc_reg[i]);
			if (ufs_pm.have && now != ufs_pm.qc[i]) {
				printf("SWEET UFS REC: vendor reg 0x%x 0x%x -> 0x%x (ABL's)\n", qc_reg[i], now, ufs_pm.qc[i]);
				ufs_wr(qc_reg[i], ufs_pm.qc[i]);
			}
		}
		ufs_wr(REG_HCE, 1);
		delay(1000);
		for (int i = 0; i < 50 && !(ufs_rd(REG_HCE) & 1); i++) {
			delay(1000);
		}
		if (!(ufs_rd(REG_HCE) & 1)) {
			printf("SWEET UFS REC: HCE did not come back (HCS 0x%x)\n", ufs_rd(REG_HCS));
			e = EIO;
			continue;
		}
		ufs_wr(REG_IE, 0);
		ufs_wr(REG_IS, ufs_rd(REG_IS));
		if (ufs_pm.lcc_ok && ufs_pm.lcc == 0) {
			(void)ufs_uic(UIC_DME_SET, PA_LOCAL_TX_LCC_ENABLE, 0, NULL, 100);      /* ufs-qcom pre link startup */
		}
		e = EIO;
		for (int t = 0; t < 3 && e; t++) {
			e = ufs_uic(UIC_DME_LINKSTARTUP, 0, 0, NULL, 500);
			if (e == 0 && !(ufs_rd(REG_HCS) & HCS_DP)) {
				printf("SWEET UFS REC: link startup done but no device present (HCS 0x%x)\n", ufs_rd(REG_HCS));
				e = ENXIO;
			}
			ufs_wr(REG_IS, ufs_rd(REG_IS));
		}
		if (e == 0) {
			break;
		}
	}
	if (e == 0) {
		for (int i = 0; i < 1000 && !(ufs_rd(REG_HCS) & HCS_UTRLRDY); i++) {
			delay(100);
		}
		uint64_t list = su.dma_pa + DMA_UTRL;
		ufs_wr(REG_UTRLBA, (uint32_t)list);
		ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
		ufs_wr(REG_UTRLRSR, 1);
		if (!(ufs_rd(REG_HCS) & HCS_UTRLRDY) || ufs_rd(REG_UTRLBA) != (uint32_t)list ||
		    ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) || !(ufs_rd(REG_UTRLRSR) & 1)) {
			printf("SWEET UFS REC: host did not take our request list again (HCS 0x%x)\n", ufs_rd(REG_HCS));
			e = EIO;
		}
	}
	if (e == 0 && (e = ufs_nop()) != 0) {
		printf("SWEET UFS REC: no NOP IN from the device\n");
	}
	if (e == 0) {
		int pe = ufs_pm_restore();
		printf("SWEET UFS REC: power mode %s\n", pe == 0 ? "restored (as ABL set it)" : "NOT restored: PWM-G1");
		static const uint8_t tur[6] = { 0x00 };
		for (int i = 0; i < 3 && (e = ufs_scsi_once(tur, sizeof(tur), 0, false)); i++) {
		}
	}
	if (e == 0) {
		ufs_ur.reset_ok++;
		ufs_ur.fail_streak = 0;
		if (os_atomic_load(&ufs_irq_on, acquire) != 0) {
			ufs_wr(REG_IS, IS_UTRCS);
			(void)ufs_rd(REG_IS);
			ufs_wr(REG_IE, IS_UTRCS);
		}
	} else {
		ufs_ur.reset_fail++;
		ufs_ur.fail_streak++;
	}
	ufs_in_reset = false;
	printf("SWEET UFS REC: host reset #%u %s (ok %u, failed %u)\n", ufs_ur.resets, e == 0 ? "OK" : "FAILED", ufs_ur.reset_ok, ufs_ur.reset_fail);
	return e;
}

/* every command goes through here (sweet_ufs_lock held) */
static int
ufs_scsi(const uint8_t *cdb, unsigned cdb_len, uint32_t len, bool write)
{
	int e = ufs_scsi_once(cdb, cdb_len, len, write);
	int level = sweet_ufs_recover;
	if (e == 0 || level < 2) {
		if (e == 0 && ufs_ur.fail_streak) {
			ufs_ur.fail_streak = 0;
		}
		return e;
	}
	ufs_ur.retries++;
	e = ufs_scsi_once(cdb, cdb_len, len, write);
	if (e == 0) {
		ufs_ur.retry_ok++;
		printf("SWEET UFS REC: command 0x%02x OK on the retry\n", cdb[0]);
		return 0;
	}
	if (level >= 3) {
		uint64_t gap;
		nanoseconds_to_absolutetime(2ull * NSEC_PER_SEC, &gap);
		if (ufs_ur.fail_streak >= 5) {
			if (ufs_ur.gave_up++ % 100 == 0) {
				printf("SWEET UFS REC: %u host resets in a row failed: no more resets until a command succeeds\n", ufs_ur.fail_streak);
			}
		} else if (ufs_ur.last_reset && mach_absolute_time() - ufs_ur.last_reset < gap) {
			ufs_ur.gave_up++;
		} else if (ufs_host_reset(e == ETIMEDOUT ? "timeout after retry" : "error after retry") == 0) {
			ufs_ur.retries++;
			e = ufs_scsi_once(cdb, cdb_len, len, write);
			if (e == 0) {
				ufs_ur.retry_ok++;
				printf("SWEET UFS REC: command 0x%02x OK after the host reset\n", cdb[0]);
				return 0;
			}
		}
	}
	printf("SWEET UFS REC: command 0x%02x still failing (%d): error to the caller\n", cdb[0], e);
	return e;
}

/*
 * 1191 (redfin-ufs-rpmb): RPMB pass-through for a userland QSEE RPMB listener (qseeprobe), as Linux qseecomd + librpmb do
 * with SG_IO on the RPMB W-LUN. The kernel never sees the RPMB key: TrustZone builds and checks every MAC and nonce.
 *   kern.sweet_rpmb       0 off (default, no log), 1 read-only relay (request types 2 counter read, 4 authenticated read),
 *                         2 read + authenticated write (types 3; the result read 5 is built here). Type 1 (key
 *                         programming) is refused at every value. Every relayed or refused request is logged at 1/2.
 *   kern.sweet_rpmb_xfer  root only. newp = {u32 op (1 read, 2 write), u32 nframes (1..64), u32 rel_wr_count,
 *                         frames}: read = 1 request frame, OUT 1 + IN nframes; write = nframes frames, OUT nframes,
 *                         OUT a result request, IN 1. oldp = {s32 err, u32 scsi status, u8 sense[18], u16 0,
 *                         u32 frames out} + the frames. Refusals return EPERM. One UNIT ATTENTION retry of the
 *                         first OUT only, no other retry, no host reset.
 *   kern.sweet_rpmb_info  RPMB unit descriptor (block size, count) + geometry bRPMB_ReadWriteSize (QUERY READ
 *                         DESCRIPTOR, read only), mode and counters.
 */
#define RPMB_WLUN_UPIU          0xC4
#define RPMB_FRAME              512u
#define RPMB_MAX_FRAMES         64u

static int sweet_rpmb;                  /* 0 off, 1 read only, 2 read/write */
static struct {
	uint32_t ops, reads, writes, refused, errors;
	int query_err;                  /* 1 = not run yet */
	uint8_t blk_log2, rw_size;
	uint64_t blocks;
	uint32_t last_counter;
	bool have_counter;
} rpmb = { .query_err = 1 };

static inline uint16_t
rpmb_be16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

static inline uint32_t
rpmb_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static const char *
rpmb_type_name(uint16_t t)
{
	switch (t) {
	case 1: return "key-program";
	case 2: return "counter-read";
	case 3: return "auth-write";
	case 4: return "auth-read";
	case 5: return "result-read";
	default: return "unknown";
	}
}

/* QUERY REQUEST READ DESCRIPTOR in slot 0 (caller holds sweet_ufs_lock). Returns the descriptor length or -errno. */
static int
ufs_query_read_desc(uint8_t idn, uint8_t index, uint8_t *out, unsigned outlen)
{
	struct utrd *utrd = (struct utrd *)(su.dma + DMA_UTRL);
	struct ucd *ucd = (struct ucd *)(su.dma + DMA_UCD);
	uint64_t ucd_pa = su.dma_pa + DMA_UCD;
	int ret;

	os_atomic_inc(&ufs_dma_inflight, acq_rel);
	bzero(utrd, sizeof(*utrd));
	bzero(ucd, offsetof(struct ucd, prdt));
	ucd->cmd[0] = 0x16;                     /* QUERY REQUEST UPIU */
	ucd->cmd[3] = ++su.tag;
	ucd->cmd[5] = 0x01;                     /* standard read request */
	ucd->cmd[12] = 0x01;                    /* READ DESCRIPTOR */
	ucd->cmd[13] = idn;
	ucd->cmd[14] = index;
	ucd->cmd[18] = 0;
	ucd->cmd[19] = 0xff;                    /* length */
	utrd->dw0 = (1u << 28) | (1u << 24);
	utrd->dw2 = 0x0f;
	utrd->ucdba = (uint32_t)ucd_pa;
	utrd->ucdbau = (uint32_t)(ucd_pa >> 32);
	utrd->resp = (512u / 4) << 16 | (512u / 4);
	dma_sync(DMA_UTRL, sizeof(*utrd));
	dma_sync(DMA_UCD, offsetof(struct ucd, prdt));
	__builtin_arm_dsb(0xf);
	ufs_wr(REG_UTRLDBR, 1);
	uint64_t deadline;
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &deadline);
	deadline += mach_absolute_time();
	while (ufs_rd(REG_UTRLDBR) & 1) {
		if (mach_absolute_time() > deadline) {
			ufs_wr(REG_UTRLCLR, ~1u);
			for (int i = 0; i < 1000 && (ufs_rd(REG_UTRLDBR) & 1); i++) {
				delay(100);
			}
			ufs_wr(REG_IS, ufs_rd(REG_IS));
			printf("SWEET RPMB: query idn %u index 0x%x timed out\n", idn, index);
			ret = -ETIMEDOUT;
			goto out;
		}
		delay(1);
	}
	__builtin_arm_dsb(0xf);
	if (os_atomic_load(&ufs_irq_on, acquire) == 0 || ufs_in_reset) {
		ufs_wr(REG_IS, ufs_rd(REG_IS));
	} else {
		uint32_t non_utrcs = ufs_rd(REG_IS) & ~IS_UTRCS;
		if (non_utrcs) {
			ufs_wr(REG_IS, non_utrcs);
		}
	}
	dma_sync(DMA_UTRL, sizeof(*utrd));
	dma_sync(DMA_UCD, offsetof(struct ucd, prdt));
	uint32_t ocs = utrd->dw2 & 0xff;
	if (ocs || ucd->resp[0] != 0x36 || ucd->resp[6]) {
		printf("SWEET RPMB: query idn %u index 0x%x failed: ocs 0x%x upiu 0x%x response 0x%x\n",
		    idn, index, ocs, ucd->resp[0], ucd->resp[6]);
		ret = -EIO;
		goto out;
	}
	unsigned dsl = (unsigned)ucd->resp[10] << 8 | ucd->resp[11];
	dsl = MIN(dsl, 512u - 32u);
	memcpy(out, &ucd->resp[32], MIN(dsl, outlen));
	ret = (int)dsl;
out:
	os_atomic_dec(&ufs_dma_inflight, acq_rel);
	return ret;
}

static void
rpmb_query_locked(void)
{
	uint8_t d[255];
	int n = ufs_query_read_desc(0x02, RPMB_WLUN_UPIU, d, sizeof(d));      /* RPMB unit descriptor */
	if (n < 0x13) {
		rpmb.query_err = n < 0 ? -n : EIO;
		return;
	}
	rpmb.blk_log2 = d[0x0a];
	rpmb.blocks = 0;
	for (int i = 0; i < 8; i++) {
		rpmb.blocks = rpmb.blocks << 8 | d[0x0b + i];
	}
	n = ufs_query_read_desc(0x07, 0, d, sizeof(d));                         /* geometry descriptor */
	if (n < 0x18) {
		rpmb.query_err = n < 0 ? -n : EIO;
		return;
	}
	rpmb.rw_size = d[0x17];
	rpmb.query_err = 0;
}

int sweet_rpmb_kset(int value);
/* 1256: kern.sweet_rpmb's write (checks + side effects), also called by the boot-arg sweettouchid */
int
sweet_rpmb_kset(int value)
{
	if (value < 0 || value > 2) {
		return EINVAL;
	}
	sweet_rpmb = value;
	printf("SWEET RPMB: mode %d (%s)\n", value, value == 2 ? "read/write" : value == 1 ? "read-only" : "off");
	return 0;
}

static int
sysctl_sweet_rpmb SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, sweet_rpmb, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	return sweet_rpmb_kset(value);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, rpmb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_rpmb, "I",
    "redfin 1191: RPMB relay 0 off, 1 read-only, 2 read/write (key programming never)");

static int
sysctl_sweet_rpmb_info SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[320];
	if (su.ready && rpmb.query_err == 1) {
		lck_mtx_lock(&sweet_ufs_lock);
		if (rpmb.query_err == 1) {
			rpmb_query_locked();
		}
		lck_mtx_unlock(&sweet_ufs_lock);
	}
	int n = snprintf(s, sizeof(s),
	    "mode=%d ready=%d query_err=%d blk_log2=%u blocks=%llu bytes=%llu rw_size=%u ops=%u reads=%u writes=%u "
	    "refused=%u errors=%u counter=%s%u",
	    sweet_rpmb, su.ready, rpmb.query_err, rpmb.blk_log2, rpmb.blocks,
	    rpmb.blk_log2 < 32 ? rpmb.blocks << rpmb.blk_log2 : 0, rpmb.rw_size, rpmb.ops, rpmb.reads, rpmb.writes,
	    rpmb.refused, rpmb.errors, rpmb.have_counter ? "" : "unread:", rpmb.last_counter);
	return SYSCTL_OUT(req, s, (size_t)MIN(n, (int)sizeof(s) - 1) + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, rpmb_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_rpmb_info,
    "A", "redfin 1191: RPMB unit (UFS descriptors), mode, counters");

/* SECURITY PROTOCOL OUT (0xB5) / IN (0xA2), protocol 0xEC, SPSP 0x0001, byte length. */
static int
rpmb_sec(bool out, uint32_t len)
{
	uint8_t cdb[12] = { out ? 0xB5 : 0xA2, 0xEC, 0x00, 0x01, 0, 0,
		            (uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len, 0, 0 };
	return ufs_scsi_once(cdb, sizeof(cdb), len, out);
}

static bool
rpmb_unit_attention(void)
{
	return ufs_last_status == 0x02 && (ufs_last_sense[2] & 0x0f) == 0x06;
}

struct rpmb_xfer_res {
	int32_t err;
	uint32_t scsi_status;
	uint8_t sense[18];
	uint16_t pad;
	uint32_t nframes;
};

static int
sysctl_sweet_rpmb_xfer SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (!req->newptr) {
		return 0;                       /* nothing to read without a request (sysctl -a) */
	}
	if (sweet_rpmb == 0) {
		return ENOTSUP;
	}
	size_t newlen = req->newlen;
	if (newlen < 12 + RPMB_FRAME || newlen > 12 + RPMB_MAX_FRAMES * RPMB_FRAME) {
		return EINVAL;
	}
	uint32_t hdr[3];
	int error = SYSCTL_IN(req, hdr, sizeof(hdr));
	if (error) {
		return error;
	}
	uint32_t op = hdr[0], nf = hdr[1], rwc = hdr[2];
	uint32_t in_frames = op == 2 ? nf : 1;
	if ((op != 1 && op != 2) || nf < 1 || nf > RPMB_MAX_FRAMES || newlen != 12 + (size_t)in_frames * RPMB_FRAME) {
		return EINVAL;
	}
	size_t olen = sizeof(struct rpmb_xfer_res) + (size_t)(op == 1 ? nf : 1) * RPMB_FRAME;
	uint8_t *buf = kalloc_data(MAX((size_t)in_frames * RPMB_FRAME, olen), Z_WAITOK | Z_ZERO);
	if (!buf) {
		return ENOMEM;
	}
	error = SYSCTL_IN(req, buf, (size_t)in_frames * RPMB_FRAME);
	char who[32] = "?";
	proc_selfname(who, sizeof(who));
	uint16_t t0 = rpmb_be16(buf + 510);
	/* The filter: every frame of the request, before anything reaches the device. */
	const char *refuse = NULL;
	for (uint32_t i = 0; !error && !refuse && i < in_frames; i++) {
		uint16_t t = rpmb_be16(buf + i * RPMB_FRAME + 510);
		if (t == 1) {
			refuse = "key programming is never relayed";
		} else if (op == 1 && t != 2 && t != 4) {
			refuse = "read op with a non-read request";
		} else if (op == 1 && t == 2 && nf != 1) {
			refuse = "counter read must return 1 frame";
		} else if (op == 2 && sweet_rpmb < 2) {
			refuse = "write refused in read-only mode";
		} else if (op == 2 && t != 3) {
			refuse = "write op with a non-write frame";
		} else if (op == 2 && rwc && nf > rwc) {
			refuse = "more frames than rel_wr_count";
		}
	}
	if (error || refuse) {
		if (refuse) {
			rpmb.refused++;
			printf("SWEET RPMB: REFUSED op %s type 0x%04x (%s) n %u from %s: %s\n", op == 2 ? "write" : "read",
			    t0, rpmb_type_name(t0), nf, who, refuse);
			error = EPERM;
		}
		kfree_data(buf, MAX((size_t)in_frames * RPMB_FRAME, olen));
		return error;
	}
	if (!su.ready) {
		kfree_data(buf, MAX((size_t)in_frames * RPMB_FRAME, olen));
		return ENXIO;
	}

	struct rpmb_xfer_res res = { 0 };
	uint8_t *bounce = (uint8_t *)(su.dma + DMA_BOUNCE);
	uint8_t *frames_out = buf;              /* reuse: request frames are not needed after they are sent */
	int e;
	lck_mtx_lock(&sweet_ufs_lock);
	ufs_lun_ovr = RPMB_WLUN_UPIU;
	ufs_quiet = true;
	memcpy(bounce, buf, (size_t)in_frames * RPMB_FRAME);
	e = rpmb_sec(true, in_frames * RPMB_FRAME);
	if (e == EIO && rpmb_unit_attention()) {
		printf("SWEET RPMB: unit attention on the first OUT, sent once more\n");
		memcpy(bounce, buf, (size_t)in_frames * RPMB_FRAME);
		e = rpmb_sec(true, in_frames * RPMB_FRAME);
	}
	if (!e && op == 2) {
		/* result read request (type 5), built here like librpmb */
		bzero(bounce, RPMB_FRAME);
		bounce[511] = 0x05;
		e = rpmb_sec(true, RPMB_FRAME);
	}
	uint32_t out_frames = op == 1 ? nf : 1;
	if (!e) {
		e = rpmb_sec(false, out_frames * RPMB_FRAME);
	}
	res.err = e;
	res.scsi_status = ufs_last_status;
	memcpy(res.sense, ufs_last_sense, sizeof(res.sense));
	if (!e) {
		res.nframes = out_frames;
		bzero(frames_out, olen - sizeof(res));
		memcpy(frames_out, bounce, (size_t)out_frames * RPMB_FRAME);
	}
	ufs_lun_ovr = 0;
	ufs_quiet = false;
	lck_mtx_unlock(&sweet_ufs_lock);

	rpmb.ops++;
	if (op == 1) {
		rpmb.reads++;
	} else {
		rpmb.writes++;
	}
	if (e) {
		rpmb.errors++;
	}
	const uint8_t *last = frames_out + (size_t)(res.nframes ? res.nframes - 1 : 0) * RPMB_FRAME;
	uint16_t rtype = res.nframes ? rpmb_be16(last + 510) : 0, rresult = res.nframes ? rpmb_be16(last + 508) : 0;
	uint32_t wc = res.nframes ? rpmb_be32(last + 500) : 0;
	if (!e && rtype == 0x0200 && (rresult & 0x7f) == 0) {
		rpmb.last_counter = wc;
		rpmb.have_counter = true;
	}
	printf("SWEET RPMB: op %s type 0x%04x (%s) n %u from %s -> err %d status 0x%x sense %02x/%02x/%02x resp 0x%04x "
	    "result 0x%04x counter %u\n", op == 2 ? "write" : "read", t0, rpmb_type_name(t0), nf, who, e, res.scsi_status,
	    res.sense[2] & 0x0f, res.sense[12], res.sense[13], rtype, rresult, wc);

	/* oldp: header + frames */
	uint8_t *o = kalloc_data(olen, Z_WAITOK | Z_ZERO);
	if (!o) {
		kfree_data(buf, MAX((size_t)in_frames * RPMB_FRAME, olen));
		return ENOMEM;
	}
	memcpy(o, &res, sizeof(res));
	if (res.nframes) {
		memcpy(o + sizeof(res), frames_out, (size_t)res.nframes * RPMB_FRAME);
	}
	error = SYSCTL_OUT(req, o, olen);
	kfree_data(o, olen);
	kfree_data(buf, MAX((size_t)in_frames * RPMB_FRAME, olen));
	return error;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, rpmb_xfer, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_rpmb_xfer,
    "S", "redfin 1191: RPMB frame pass-through (root, kern.sweet_rpmb >= 1)");

/* KMV-02: in-kernel RPMB helpers for sweet_qsee.c (same filter, mode checks, and sweet_ufs_lock as sysctl) */
int sweet_rpmb_mode_kern(void);
int sweet_rpmb_set_mode_kern(int mode);
int sweet_rpmb_info_kern(uint32_t *size_half, uint32_t *rw_size);
int sweet_rpmb_xfer_kern(uint32_t op, uint32_t nf, uint32_t rwc, const uint8_t *in_frames,
    uint8_t *out_frames, uint32_t *out_nframes, int32_t *err_out, uint32_t *scsi_status, uint8_t sense[18]);

int
sweet_rpmb_mode_kern(void)
{
	return sweet_rpmb;
}

int
sweet_rpmb_set_mode_kern(int mode)
{
	if (mode < 1 || mode > 2) {
		return -1;
	}
	lck_mtx_lock(&sweet_ufs_lock);
	int prev = sweet_rpmb;
	if (prev >= 1) {
		sweet_rpmb = mode;
	}
	lck_mtx_unlock(&sweet_ufs_lock);
	return prev >= 1 ? prev : -1;
}

int
sweet_rpmb_info_kern(uint32_t *size_half, uint32_t *rw_size)
{
	if (!su.ready) {
		return ENXIO;
	}
	if (rpmb.query_err == 1) {
		lck_mtx_lock(&sweet_ufs_lock);
		if (rpmb.query_err == 1) {
			rpmb_query_locked();
		}
		lck_mtx_unlock(&sweet_ufs_lock);
	}
	if (rpmb.query_err != 0) {
		return rpmb.query_err;
	}
	if (size_half) {
		*size_half = (uint32_t)rpmb.blocks >> 1;
	}
	if (rw_size) {
		*rw_size = rpmb.rw_size;
	}
	return 0;
}

int
sweet_rpmb_xfer_kern(uint32_t op, uint32_t nf, uint32_t rwc, const uint8_t *in_frames,
    uint8_t *out_frames, uint32_t *out_nframes, int32_t *err_out, uint32_t *scsi_status, uint8_t sense[18])
{
	if (sweet_rpmb == 0) {
		return ENOTSUP;
	}
	uint32_t in_cnt = op == 2 ? nf : 1;
	if ((op != 1 && op != 2) || nf < 1 || nf > RPMB_MAX_FRAMES || !in_frames || !out_frames) {
		return EINVAL;
	}
	uint16_t t0 = rpmb_be16(in_frames + 510);
	const char *refuse = NULL;
	for (uint32_t i = 0; !refuse && i < in_cnt; i++) {
		uint16_t t = rpmb_be16(in_frames + i * RPMB_FRAME + 510);
		if (t == 1) {
			refuse = "key programming is never relayed";
		} else if (op == 1 && t != 2 && t != 4) {
			refuse = "read op with a non-read request";
		} else if (op == 1 && t == 2 && nf != 1) {
			refuse = "counter read must return 1 frame";
		} else if (op == 2 && sweet_rpmb < 2) {
			refuse = "write refused in read-only mode";
		} else if (op == 2 && t != 3) {
			refuse = "write op with a non-write frame";
		} else if (op == 2 && rwc && nf > rwc) {
			refuse = "more frames than rel_wr_count";
		}
	}
	if (refuse) {
		rpmb.refused++;
		printf("SWEET RPMB: REFUSED op %s type 0x%04x (%s) n %u from sweet_qsee: %s\n",
		    op == 2 ? "write" : "read", t0, rpmb_type_name(t0), nf, refuse);
		return EPERM;
	}
	if (!su.ready) {
		return ENXIO;
	}
	uint8_t *bounce = (uint8_t *)(su.dma + DMA_BOUNCE);
	uint32_t out_cnt = op == 1 ? nf : 1;
	int e;
	lck_mtx_lock(&sweet_ufs_lock);
	ufs_lun_ovr = RPMB_WLUN_UPIU;
	ufs_quiet = true;
	memcpy(bounce, in_frames, (size_t)in_cnt * RPMB_FRAME);
	e = rpmb_sec(true, in_cnt * RPMB_FRAME);
	if (e == EIO && rpmb_unit_attention()) {
		printf("SWEET RPMB: unit attention on the first OUT, sent once more\n");
		memcpy(bounce, in_frames, (size_t)in_cnt * RPMB_FRAME);
		e = rpmb_sec(true, in_cnt * RPMB_FRAME);
	}
	if (!e && op == 2) {
		bzero(bounce, RPMB_FRAME);
		bounce[511] = 0x05;
		e = rpmb_sec(true, RPMB_FRAME);
	}
	if (!e) {
		e = rpmb_sec(false, out_cnt * RPMB_FRAME);
	}
	if (err_out) {
		*err_out = e;
	}
	if (scsi_status) {
		*scsi_status = ufs_last_status;
	}
	if (sense) {
		memcpy(sense, ufs_last_sense, 18);
	}
	uint32_t got = 0;
	if (!e) {
		got = out_cnt;
		memcpy(out_frames, bounce, (size_t)out_cnt * RPMB_FRAME);
	}
	if (out_nframes) {
		*out_nframes = got;
	}
	ufs_lun_ovr = 0;
	ufs_quiet = false;

	rpmb.ops++;
	if (op == 1) {
		rpmb.reads++;
	} else {
		rpmb.writes++;
	}
	if (e) {
		rpmb.errors++;
	}
	const uint8_t *last = out_frames + (size_t)(got ? got - 1 : 0) * RPMB_FRAME;
	uint16_t rtype = got ? rpmb_be16(last + 510) : 0;
	uint16_t rresult = got ? rpmb_be16(last + 508) : 0;
	uint32_t wc = got ? rpmb_be32(last + 500) : 0;
	if (!e && rtype == 0x0200 && (rresult & 0x7f) == 0) {
		rpmb.last_counter = wc;
		rpmb.have_counter = true;
	}
	lck_mtx_unlock(&sweet_ufs_lock);
	return 0;
}

static int
sysctl_sweet_ufs_recover SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, sweet_ufs_recover, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 3) {
		return EINVAL;
	}
	if (value >= 3 && su.ready && !ufs_pm.have) {
		lck_mtx_lock(&sweet_ufs_lock);
		ufs_pm_snapshot();
		lck_mtx_unlock(&sweet_ufs_lock);
	}
	sweet_ufs_recover = value;
	printf("SWEET UFS REC: mode %d (%s)\n", value, value == 3 ? "log + retry + host reset" : value == 2 ? "log + retry" :
	    value == 1 ? "log" : "off");
	return 0;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, recover, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_ufs_recover, "I",
    "redfin 1069: UFS errors: 0 off (as before), 1 log error bits, 2 + retry the request, 3 + host reset and retry");

static int
sysctl_sweet_ufs_recover_test SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	if (!su.ready || sweet_ufs_recover < 2) {
		return ENXIO;           /* (a simulated failure with no retry would reach the file system) */
	}
	if (value == 1) {
		ufs_ur.sim++;
		lck_mtx_lock(&sweet_ufs_lock);
		ufs_sim_fail = 1;
		lck_mtx_unlock(&sweet_ufs_lock);
		printf("SWEET UFS REC: test: the next command fails as a timeout without being sent\n");
		return 0;
	}
	if (value == 2) {
		if (sweet_ufs_recover < 3) {
			return EPERM;
		}
		lck_mtx_lock(&sweet_ufs_lock);
		error = ufs_host_reset("kern.sweet_ufs_recover_test=2");
		lck_mtx_unlock(&sweet_ufs_lock);
		return error;
	}
	return EINVAL;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, recover_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_ufs_recover_test,
    "I", "redfin 1069: write 1 = next UFS command fails without being sent (needs recover >= 2); 2 = host reset now (recover 3)");

static int
sysctl_sweet_ufs_recover_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[256];
	int n = snprintf(s, sizeof(s), "mode %d | timeouts %u errors %u | retries %u ok %u | resets %u ok %u failed %u streak %u | "
	    "gave up %u | simulated %u | link saved %d pwrmode 0x%x", sweet_ufs_recover, ufs_ur.timeouts, ufs_ur.errors, ufs_ur.retries,
	    ufs_ur.retry_ok, ufs_ur.resets, ufs_ur.reset_ok, ufs_ur.reset_fail, ufs_ur.fail_streak, ufs_ur.gave_up, ufs_ur.sim, ufs_pm.have, ufs_pm.pwrmode);
	return SYSCTL_OUT(req, s, (size_t)MIN(n, (int)sizeof(s) - 1) + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, recover_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_sweet_ufs_recover_stats, "A", "redfin 1069: UFS error handling counters");

/*
 * redfin 1077: UFS link-death diagnostics (kern.sweet_ufs_diag, boot-arg sweetufs & 1|2 (1078), older name sweetufsdiag=1|3; default 0 = nothing changes).
 * Read-only MMIO, no UIC/DME command, no RPMh vote, no storage I/O, no sleeping on I/O, no lock that I/O holds.
 *   0  off
 *   1  armed: one snapshot when the link is healthy (at boot with the boot-arg, else when 1 is written) and, at the FIRST
 *      command timeout only, the same registers again printed as "boot|now" pairs (changed ones marked '*')
 *   2  (write) dump now against the snapshot (taken first if there is none); the mode stays as it was
 *   3  as 1 + a 1 Hz watcher thread that logs any change of the watched clock / GDSC / PHY / reset-pin / HCI bits and any
 *      UIC error (UECxx registers: read-to-clear, so it keeps a sticky copy that the timeout dump prints)
 * Writing 1 or 3 again re-arms the first-timeout dump. kern.sweet_ufs_diag_phy=0 skips the PHY reads.
 * Addresses (live redfin DT recon/live.dtb + LineageOS redbull lito sources): ufshc@1d84000 (su.regs, vendor regs
 * ufs-qcom.h 0xc0-0xfc), ufsphy_mem@1d87000 size 0xe00 (phy-qcom-ufs-qmp-v4-lito.h: COM 0x000, PCS 0xc00; QSERDES V4
 * CMN_STATUS 0x140 / RESET_SM_STATUS 0x144 / C_READY_STATUS 0x178), GCC qcom,gcc@100000 (gcc-lito.c UFS PHY branches
 * 0x77xxx, GCC_UFS_PHY_BCR 0x77000, gcc_ufs_1x_clkref_clk 0x8c000) with qcom,gdsc@177004 (ufs_phy_gdsc), TLMM
 * pinctrl@f000000 ufs_reset (pinctrl-lito.c UFS_RESET 0x5bc000: ctl, io +4 bit 0 = output level).
 * HCI and PHY reads are skipped while ufs_phy_gdsc reads powered off (an unpowered block may not answer a read).
 * RPMh: our driver (sweet_rpmh.c) can only send votes, the aggregated RPMh state cannot be read from APPS. What can be
 * read without side effects is what this DRV (apps DRV2) has in its TCS command registers: ACTIVE 0-1 (our last votes),
 * SLEEP 2-4 and WAKE 5-7 (left by the boot loader; nothing here programs them). Printed at the snapshot and again when
 * they changed, with cmd-db names.
 */
static int udx_phy_on = 1;
static bool udx_have, udx_dumped, udx_thread_on;
static uint64_t udx_snap_ns;
static int udx_chan;
static vm_offset_t udx_gcc, udx_gcc2, udx_phy, udx_tlmm;

extern int sweet_rpmh_tcs_peek(unsigned t, uint32_t *enable, uint32_t *addr, uint32_t *data, unsigned max, unsigned *ncmd);
extern int sweet_rpmh_name(uint32_t address, char *out, unsigned len);
extern int sweet_rpmh_find(const char *res, uint32_t *address);

#define UDX_OFF_GCC_UFS  0x77000ull     /* GCC + 0x77000 (UFS PHY block, ufs_phy_gdsc at +4) */
#define UDX_OFF_GCC_REF  0x8c000ull     /* GCC + 0x8c000 (clkref gates) */
#define UDX_OFF_TLMM_RST 0x5bc000ull    /* TLMM + 0x5bc000, ufs_reset */
#define UDX_GDSCR        0x004u         /* in the GCC_UFS page */

enum { UDX_HCI, UDX_PHY, UDX_GCC, UDX_GCC2, UDX_TLMM };
#define UDX_CBCR        0x1u            /* flags: branch clock (CLK_OFF ignored by the watcher while HW_CTL is set) */
#define UDX_HCIW        0x2u            /* HCI register the watcher may read */
static const struct {
	const char *name;
	uint8_t blk, flags;
	uint16_t off;
	uint32_t watch;                 /* bits the watcher reports; 0 = dump only */
} udx_regs[] = {
	{ "CAP", UDX_HCI, 0, 0x00, 0 },                 { "VER", UDX_HCI, 0, 0x08, 0 },
	{ "AHIT", UDX_HCI, UDX_HCIW, 0x18, ~0u },       { "IS", UDX_HCI, UDX_HCIW, 0x20, 0x00031ffeu },
	{ "IE", UDX_HCI, 0, 0x24, 0 },                  { "HCS", UDX_HCI, UDX_HCIW, 0x30, 0x0000070fu },
	{ "HCE", UDX_HCI, UDX_HCIW, 0x34, ~0u },        { "UTRLBA", UDX_HCI, UDX_HCIW, 0x50, ~0u },
	{ "UTRLBAU", UDX_HCI, UDX_HCIW, 0x54, ~0u },    { "UTRLDBR", UDX_HCI, 0, 0x58, 0 },
	{ "UTRLRSR", UDX_HCI, UDX_HCIW, 0x60, ~0u },    { "UTMRLDBR", UDX_HCI, 0, 0x78, 0 },
	{ "UICCMD", UDX_HCI, 0, 0x90, 0 },              { "UCMDARG1", UDX_HCI, 0, 0x94, 0 },
	{ "UCMDARG2", UDX_HCI, 0, 0x98, 0 },            { "UCMDARG3", UDX_HCI, 0, 0x9c, 0 },
	{ "SYS1CLK_1US", UDX_HCI, UDX_HCIW, 0xc0, ~0u }, { "TX_SYMCLK", UDX_HCI, UDX_HCIW, 0xc4, ~0u },
	{ "PA_ERR_CODE", UDX_HCI, UDX_HCIW, 0xcc, ~0u }, { "RETRY_TMR", UDX_HCI, 0, 0xd0, 0 },
	{ "LSTART_TMR", UDX_HCI, UDX_HCIW, 0xd8, ~0u }, { "CFG1", UDX_HCI, UDX_HCIW, 0xdc, ~0u },
	{ "CFG2", UDX_HCI, UDX_HCIW, 0xe0, ~0u },       { "HW_VER", UDX_HCI, 0, 0xe4, 0 },
	{ "TESTBUS", UDX_HCI, 0, 0xe8, 0 },             { "UNIPRO_CFG", UDX_HCI, UDX_HCIW, 0xf8, ~0u },
	{ "AH8_CFG", UDX_HCI, UDX_HCIW, 0xfc, ~0u },
	{ "phy.SYSCLK_EN", UDX_PHY, 0, 0x094, ~0u },    { "phy.LOCK_CMP1", UDX_PHY, 0, 0x0ac, ~0u },
	{ "phy.DEC_START", UDX_PHY, 0, 0x0bc, ~0u },    { "phy.CMN_STAT", UDX_PHY, 0, 0x140, ~0u },
	{ "phy.RESET_SM", UDX_PHY, 0, 0x144, ~0u },     { "phy.C_READY", UDX_PHY, 0, 0x178, ~0u },
	{ "pcs.START", UDX_PHY, 0, 0xc00, ~0u },        { "pcs.PWRDN", UDX_PHY, 0, 0xc04, ~0u },
	{ "pcs.SWRST", UDX_PHY, 0, 0xc08, ~0u },        { "pcs.READY", UDX_PHY, 0, 0xd80, ~0u },
	{ "pcs.MLANE1", UDX_PHY, 0, 0xde0, ~0u },
	{ "gcc.BCR", UDX_GCC, 0, 0x000, ~0u },          { "gcc.GDSCR", UDX_GCC, 0, 0x004, 0x80000003u },
	{ "gcc.GDSCCFG", UDX_GCC, 0, 0x008, 0 },        { "gcc.AXI", UDX_GCC, UDX_CBCR, 0x010, 0x80000003u },
	{ "gcc.AHB", UDX_GCC, UDX_CBCR, 0x018, 0x80000003u }, { "gcc.TXSYM0", UDX_GCC, UDX_CBCR, 0x01c, 0x80000003u },
	{ "gcc.RXSYM0", UDX_GCC, UDX_CBCR, 0x020, 0x80000003u }, { "gcc.RXSYM1", UDX_GCC, UDX_CBCR, 0x0b8, 0x80000003u },
	{ "gcc.UNIPRO", UDX_GCC, UDX_CBCR, 0x05c, 0x80000003u }, { "gcc.ICE", UDX_GCC, UDX_CBCR, 0x064, 0x80000003u },
	{ "gcc.PHYAUX", UDX_GCC, UDX_CBCR, 0x09c, 0x80000003u }, { "gcc.AGGRAXI", UDX_GCC, UDX_CBCR, 0x0cc, 0x80000003u },
	{ "gcc.AXI_RCG", UDX_GCC, 0, 0x024, 0x80000000u }, { "gcc.AXI_CFG", UDX_GCC, 0, 0x028, ~0u },
	{ "gcc.UNI_RCG", UDX_GCC, 0, 0x084, 0x80000000u }, { "gcc.UNI_CFG", UDX_GCC, 0, 0x088, ~0u },
	{ "gcc.ICE_RCG", UDX_GCC, 0, 0x06c, 0x80000000u }, { "gcc.AUX_RCG", UDX_GCC, 0, 0x0a0, 0x80000000u },
	{ "gcc.CLKREF", UDX_GCC2, UDX_CBCR, 0x000, 0x80000003u },
	{ "tlmm.RST_CTL", UDX_TLMM, 0, 0x000, ~0u },    { "tlmm.RST_IO", UDX_TLMM, 0, 0x004, 0x1u },
};
#define UDX_N   (sizeof(udx_regs) / sizeof(udx_regs[0]))
static uint32_t udx_boot_v[UDX_N], udx_last_v[UDX_N];
static bool udx_boot_ok[UDX_N], udx_last_ok[UDX_N];
static uint32_t udx_uec_sticky[5], udx_uec_first[5];
static uint64_t udx_uec_first_ns;
static const uint16_t udx_uec_off[5] = { REG_UECPA, REG_UECDL, REG_UECN, REG_UECT, REG_UECDME };

/* TCS command registers of the apps DRV: 8 TCS x up to 16 commands (lito: ACTIVE 2, SLEEP 3, WAKE 3) */
#define UDX_TCS         8u
#define UDX_CMDS        16u
static struct {
	bool ok;
	uint32_t en;
	unsigned n;
	uint32_t addr[UDX_CMDS], data[UDX_CMDS];
} udx_tcs_boot[UDX_TCS];

static uint32_t
udx_mmio(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
udx_map(void)
{
	/* each mapping on its own; a failed one only drops its registers ("-" in the dump) */
	uint64_t pa = 0;
	if ((!udx_gcc || !udx_gcc2) && nami_soc_pa(NAMI_PA_GCC, &pa)) {
		if (!udx_gcc) {
			udx_gcc = ml_io_map((vm_offset_t)(pa + UDX_OFF_GCC_UFS), 0x1000);
		}
		if (!udx_gcc2) {
			udx_gcc2 = ml_io_map((vm_offset_t)(pa + UDX_OFF_GCC_REF), 0x1000);
		}
	}
	if (!udx_phy && nami_soc_pa(NAMI_PA_UFS_PHY, &pa)) {
		udx_phy = ml_io_map((vm_offset_t)pa, 0x1000);
	}
	if (!udx_tlmm && nami_soc_pa(NAMI_PA_TLMM, &pa)) {
		udx_tlmm = ml_io_map((vm_offset_t)(pa + UDX_OFF_TLMM_RST), 0x1000);
	}
}

/* ufs_phy_gdsc PWR_ON (bit 31); true when it cannot be read (the old driver reads the HCI regardless) */
static bool
udx_gdsc_on(void)
{
	return !udx_gcc || (udx_mmio(udx_gcc, UDX_GDSCR) & 0x80000000u);
}

/* one pass over the table; watcher_only: only what the 1 Hz watcher looks at */
static void
udx_read_all(uint32_t *v, bool *ok, bool watcher_only)
{
	bool gdsc = udx_gdsc_on();
	for (unsigned i = 0; i < UDX_N; i++) {
		vm_offset_t b = 0;
		ok[i] = false;
		if (watcher_only && !udx_regs[i].watch) {
			continue;
		}
		switch (udx_regs[i].blk) {
		case UDX_HCI:
			b = (gdsc && su.regs && (!watcher_only || (udx_regs[i].flags & UDX_HCIW))) ? su.regs : 0;
			break;
		case UDX_PHY:
			b = (gdsc && udx_phy_on) ? udx_phy : 0;
			break;
		case UDX_GCC:
			b = udx_gcc;
			break;
		case UDX_GCC2:
			b = udx_gcc2;
			break;
		case UDX_TLMM:
			b = udx_tlmm;
			break;
		}
		if (b) {
			v[i] = udx_mmio(b, udx_regs[i].off);
			ok[i] = true;
		}
	}
}

/* UECxx clear when read: fold what is there into the sticky copy; returns true if any error was pending */
static bool
udx_uec_poll(uint32_t now[5])
{
	bool any = false;
	if (!su.regs || !udx_gdsc_on()) {
		bzero(now, 5 * sizeof(now[0]));
		return false;
	}
	for (int k = 0; k < 5; k++) {
		now[k] = ufs_rd(udx_uec_off[k]);
		if (now[k] & 0x80000000u) {
			any = true;
			if (!udx_uec_first[k]) {
				udx_uec_first[k] = now[k];
			}
			udx_uec_sticky[k] |= now[k];
		}
	}
	if (any && !udx_uec_first_ns) {
		absolutetime_to_nanoseconds(mach_absolute_time(), &udx_uec_first_ns);
	}
	return any;
}

static uint32_t
udx_mask(unsigned i, uint32_t v)
{
	uint32_t m = udx_regs[i].watch;
	if ((udx_regs[i].flags & UDX_CBCR) && (v & 0x2u)) {
		m &= ~0x80000000u;      /* HW-controlled branch: CLK_OFF follows activity */
	}
	return v & m;
}

static void
udx_tcs_print(const char *tag, unsigned t, uint32_t en, unsigned n, const uint32_t *addr, const uint32_t *data)
{
	char line[400], nm[16];
	int p = snprintf(line, sizeof(line), "SWEET UFSDIAG: rpmh %s tcs%u (%s) en 0x%x:", tag, t,
	    t < 2 ? "active" : t < 5 ? "sleep" : "wake", en);
	for (unsigned c = 0; c < n && p < (int)sizeof(line) - 40; c++) {
		if (!(en & (1u << c)) && !addr[c]) {
			continue;
		}
		if (sweet_rpmh_name(addr[c], nm, sizeof(nm)) != 0) {
			snprintf(nm, sizeof(nm), "?");
		}
		p += snprintf(line + p, sizeof(line) - p, " %s%s=%x", (en & (1u << c)) ? "" : "(off)", nm, data[c]);
	}
	printf("%s\n", line);
}

static void
udx_snapshot(const char *why)
{
	udx_map();
	udx_read_all(udx_boot_v, udx_boot_ok, false);
	memcpy(udx_last_v, udx_boot_v, sizeof(udx_last_v));
	memcpy(udx_last_ok, udx_boot_ok, sizeof(udx_last_ok));
	uint32_t uec[5];
	(void)udx_uec_poll(uec);
	absolutetime_to_nanoseconds(mach_absolute_time(), &udx_snap_ns);
	udx_have = true;
	unsigned nok = 0;
	for (unsigned i = 0; i < UDX_N; i++) {
		nok += udx_boot_ok[i];
	}
	printf("SWEET UFSDIAG: snapshot (%s): %u/%u registers (gcc %s, clkref %s, phy %s, tlmm %s, gdsc %s) | UEC pa %x dl %x n %x t %x dme %x\n",
	    why, nok, (unsigned)UDX_N, udx_gcc ? "ok" : "unmapped", udx_gcc2 ? "ok" : "unmapped",
	    !udx_phy ? "unmapped" : udx_phy_on ? "ok" : "off", udx_tlmm ? "ok" : "unmapped", udx_gdsc_on() ? "on" : "OFF",
	    uec[0], uec[1], uec[2], uec[3], uec[4]);
	/* the RPMh side: what the apps DRV has programmed, and whether cmd-db knows the PHY's level resource */
	uint32_t qphy = 0;
	int qe = sweet_rpmh_find("qphy.lvl", &qphy);
	printf("SWEET UFSDIAG: cmd-db qphy.lvl (Android's UFS PHY votes it on, we never do): %s 0x%x\n",
	    qe == 0 ? "at" : qe == ENODEV ? "absent" : "lookup failed", qphy);
	for (unsigned t = 0; t < UDX_TCS; t++) {
		udx_tcs_boot[t].ok = sweet_rpmh_tcs_peek(t, &udx_tcs_boot[t].en, udx_tcs_boot[t].addr, udx_tcs_boot[t].data,
		    UDX_CMDS, &udx_tcs_boot[t].n) == 0;
		if (udx_tcs_boot[t].ok && (udx_tcs_boot[t].en || t < 2)) {
			udx_tcs_print("boot", t, udx_tcs_boot[t].en, udx_tcs_boot[t].n, udx_tcs_boot[t].addr, udx_tcs_boot[t].data);
		}
	}
}

/* the dump: "name boot|now", 4 per line, '*' where they differ; then UEC (now + sticky) and changed TCS contents */
static void
udx_dump(const char *why, uint8_t op)
{
	static uint32_t now[UDX_N];     /* (static: not on the I/O thread's stack; dumps are rare) */
	static bool nok[UDX_N];
	uint32_t uec[5];
	uint64_t ns;

	udx_map();
	if (!udx_have) {
		udx_snapshot("taken at the dump, link state unknown");
	}
	udx_read_all(now, nok, false);
	(void)udx_uec_poll(uec);
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	unsigned ndiff = 0;
	for (unsigned i = 0; i < UDX_N; i++) {
		ndiff += (nok[i] != udx_boot_ok[i]) || (nok[i] && now[i] != udx_boot_v[i]);
	}
	printf("SWEET UFSDIAG: ==== %s op 0x%02x at %llu.%03llu s | snapshot %llu.%03llu s | boot|now, * = differs (%u) | gdsc %s ====\n",
	    why, op, ns / NSEC_PER_SEC, (ns % NSEC_PER_SEC) / NSEC_PER_MSEC, udx_snap_ns / NSEC_PER_SEC,
	    (udx_snap_ns % NSEC_PER_SEC) / NSEC_PER_MSEC, ndiff, udx_gdsc_on() ? "on" : "OFF");
	for (unsigned i = 0; i < UDX_N;) {
		char line[300];
		int p = snprintf(line, sizeof(line), "SWEET UFSDIAG:");
		for (unsigned k = 0; k < 4 && i < UDX_N; k++, i++) {
			bool d = (nok[i] != udx_boot_ok[i]) || (nok[i] && now[i] != udx_boot_v[i]);
			char b[12], n[12];
			if (udx_boot_ok[i]) {
				snprintf(b, sizeof(b), "%08x", udx_boot_v[i]);
			} else {
				snprintf(b, sizeof(b), "-");
			}
			if (nok[i]) {
				snprintf(n, sizeof(n), "%08x", now[i]);
			} else {
				snprintf(n, sizeof(n), "-");
			}
			p += snprintf(line + p, sizeof(line) - p, " %s%s %s|%s", d ? "*" : "", udx_regs[i].name, b, n);
		}
		printf("%s\n", line);
	}
	printf("SWEET UFSDIAG: UEC now pa %x dl %x n %x t %x dme %x | sticky since snapshot pa %x dl %x n %x t %x dme %x"
	    " | first seen %llu.%03llu s: pa %x dl %x\n", uec[0], uec[1], uec[2], uec[3], uec[4],
	    udx_uec_sticky[0], udx_uec_sticky[1], udx_uec_sticky[2], udx_uec_sticky[3], udx_uec_sticky[4],
	    udx_uec_first_ns / NSEC_PER_SEC, (udx_uec_first_ns % NSEC_PER_SEC) / NSEC_PER_MSEC, udx_uec_first[0], udx_uec_first[1]);
	unsigned same = 0;
	for (unsigned t = 0; t < UDX_TCS; t++) {
		uint32_t en = 0, a[UDX_CMDS], dv[UDX_CMDS];
		unsigned n = 0;
		if (sweet_rpmh_tcs_peek(t, &en, a, dv, UDX_CMDS, &n) != 0) {
			continue;
		}
		if (udx_tcs_boot[t].ok && en == udx_tcs_boot[t].en && n == udx_tcs_boot[t].n &&
		    !memcmp(a, udx_tcs_boot[t].addr, n * sizeof(a[0])) && !memcmp(dv, udx_tcs_boot[t].data, n * sizeof(dv[0]))) {
			same++;
			continue;
		}
		udx_tcs_print("now", t, en, n, a, dv);
	}
	printf("SWEET UFSDIAG: ==== end (%u TCS unchanged since the snapshot) ====\n", same);
}

/* called from ufs_scsi_once's timeout branch (sweet_ufs_lock held: no lock, no sleep, no I/O here) */
static void
udx_on_timeout(uint8_t op)
{
	if (udx_dumped) {
		return;
	}
	udx_dumped = true;
	udx_dump("first timeout", op);
}

static void
udx_watch_thread(__unused void *arg, __unused wait_result_t wr)
{
	static uint32_t v[UDX_N];
	static bool ok[UDX_N];
	unsigned budget = 60;           /* change lines per minute */
	unsigned tick = 0, dropped = 0;

	printf("SWEET UFSDIAG W: watcher up (1 Hz)\n");
	while (sweet_ufs_diag == 3) {
		(void)tsleep(&udx_chan, PZERO, "ufsdiag", hz);
		if (++tick % 60 == 0) {
			if (dropped) {
				printf("SWEET UFSDIAG W: %u change lines suppressed in the last minute\n", dropped);
			}
			budget = 60;
			dropped = 0;
		}
		udx_read_all(v, ok, true);
		char line[300];
		int p = 0, nin = 0;
		for (unsigned i = 0; i < UDX_N; i++) {
			if (!udx_regs[i].watch) {
				continue;
			}
			bool changed = ok[i] != udx_last_ok[i] ||
			    (ok[i] && udx_mask(i, v[i]) != udx_mask(i, udx_last_v[i]));
			if (changed) {
				char e[64], o[12], n[12];
				if (udx_last_ok[i]) {
					snprintf(o, sizeof(o), "%x", udx_last_v[i]);
				} else {
					snprintf(o, sizeof(o), "-");
				}
				if (ok[i]) {
					snprintf(n, sizeof(n), "%x", v[i]);
				} else {
					snprintf(n, sizeof(n), "-");
				}
				snprintf(e, sizeof(e), " %s %s>%s", udx_regs[i].name, o, n);
				if (!p) {
					p = snprintf(line, sizeof(line), "SWEET UFSDIAG W:");
				}
				p += snprintf(line + p, sizeof(line) - p, "%s", e);
				nin++;
				if (nin == 4 || p > (int)sizeof(line) - 60) {
					if (budget) {
						budget--;
						printf("%s\n", line);
					} else {
						dropped++;
					}
					p = 0;
					nin = 0;
				}
			}
			if (ok[i]) {
				udx_last_v[i] = v[i];
			}
			udx_last_ok[i] = ok[i];
		}
		if (p) {
			if (budget) {
				budget--;
				printf("%s\n", line);
			} else {
				dropped++;
			}
		}
		uint32_t uec[5];
		if (udx_uec_poll(uec)) {
			if (budget) {
				budget--;
				printf("SWEET UFSDIAG W: UIC error pa %x dl %x n %x t %x dme %x\n", uec[0], uec[1], uec[2], uec[3], uec[4]);
			} else {
				dropped++;
			}
		}
	}
	printf("SWEET UFSDIAG W: watcher stopped\n");
	udx_thread_on = false;
}

static void
udx_set(int value, const char *why)
{
	if (!udx_have) {
		udx_snapshot(why);
	}
	if (value == 1 || value == 3) {
		udx_dumped = false;
	}
	sweet_ufs_diag = value;
	if (value == 3 && !udx_thread_on) {
		thread_t thread;
		udx_thread_on = true;
		if (kernel_thread_start(udx_watch_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			udx_thread_on = false;
			printf("SWEET UFSDIAG: no watcher thread\n");
		}
	}
}

/* sweet_ufs_init, after ufs_take_over_host and before the first command (after 1078's votes when those are on) */
static void
udx_boot(uint32_t bits)
{
	uint32_t d = (bits & 2) ? 3 : (bits & 1) ? 1 : 0;
	if (!d) {
		return;
	}
	udx_set((int)d, (bits & 4) ? "boot, after the 1078 power votes" : "boot, link as ABL left it");
	printf("SWEET UFSDIAG: mode %u (%s)\n", d, d == 3 ? "first-timeout dump + 1 Hz watcher" : "first-timeout dump");
}

static int
sysctl_sweet_ufs_diag SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, sweet_ufs_diag, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	if (value < 0 || value > 3) {
		return EINVAL;
	}
	if (!su.regs) {
		return ENXIO;
	}
	if (value == 2) {
		udx_dump("on demand", 0);
		return 0;
	}
	if (value == 0) {
		sweet_ufs_diag = 0;     /* the watcher ends within a second */
		printf("SWEET UFSDIAG: off\n");
		return 0;
	}
	udx_set(value, "kern.sweet_ufs_diag written");
	printf("SWEET UFSDIAG: mode %d\n", value);
	return 0;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, diag, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_ufs_diag, "I",
    "redfin 1077: UFS diagnostics: 0 off, 1 dump at the first timeout, 2 (write) dump now, 3 = 1 + 1 Hz watcher");
SYSCTL_INT(_nami_ufs, OID_AUTO, diag_phy, CTLFLAG_RW | CTLFLAG_LOCKED, &udx_phy_on, 0,
    "redfin 1077: 0 = the UFS diagnostics skip the PHY registers");


/*
 * redfin 1078: UFS power ownership (boot-arg sweetufs & 4; default off = no vote, the rails stay as ABL and the other
 * subsystems leave them). The kernel holds, from the apps DRV's ACTIVE set, the votes Android's UFS drivers hold on
 * redfin, so no other subsystem's vote change can take the UFS PHY or device supply away (research/cc/
 * M1-ufs-hang-analysis.md s.5). Sent once, in sweet_ufs_init before the first command after the handoff; never
 * un-voted, no sleep/wake set (sweet_rpmh has no sleep/wake programming; idle power collapse is off).
 * Values (live redfin DT, recon/live.dtb; LineageOS redbull drivers):
 *   qphy.lvl ARC 1   ufsphy_mem qcom,rpmh-resource-name = "qphy.lvl"; phy-qcom-ufs.c ufs_qcom_phy_setup_rpmh_rsc() writes
 *                    data = 1 (on), RPMH_ACTIVE_ONLY_STATE, before the PHY rails
 *   ldoa5  880 mV    vdda-phy (pm8150_l5, DT range 720-1056 mV): the UFS PHY asks 800-925 mV (phy-qcom-ufs.c
 *                    VDDA_PHY_MIN_UV/MAX_UV), the other L5 users that run here ask 880 mV fixed (hsphy@88e3000 and
 *                    ssphy@88e8000 qcom,vdd-voltage-level <0 880000 880000>, mdss_dsi_phy0 supply-min/max 880000): Android's
 *                    aggregate with USB or the display on is 880 mV; 800 mV from this DRV could lower the rail under USB/DSI
 *   ldoa9  1200 mV   vdda-pll + vddp-ref-clk (pm8150_l9, DT range 1152-1320 mV): phy-qcom-ufs.c VDDA_PLL_MIN_UV and
 *                    VDDP_REF_CLK_MIN/MAX_UV 1200000
 *   ldoc7  2950 mV   vcc (pm8150a_l7, DT range 2704-3304 mV): ufshc vcc-voltage-level <2950000 2960000> (ufshcd-pltfrm min)
 *   smpa4  1800 mV   vccq2 (pm8150_s4, DT fixed 1800 mV); voltage + enable = exactly what btd/wland send (1800, 1); mode
 *                    AUTO (PMIC5 HFSMPS raw 6): DT qcom,supported-modes <RET AUTO>, thresholds <0 1> uA, vccq2 load 800 mA.
 *                    btd/wland never write the mode field, so there is no field both sides write. Skipped with sweetufs & 8.
 * LDO mode HPM (PMIC5 LDO raw 7): DT qcom,supported-modes <LPM HPM>, qcom,mode-threshold-currents <0 1>, and the UFS loads
 * (vdda-phy 90200 uA, vdda-pll 19000 uA, vcc 800000 uA) are above 1 uA. Same apps DRV as wland/btd: per field the last
 * write wins; none of these resources is in wland's or btd's table (ldoa1/14, ldoc2/10/11, smpa4 v+en, cx/mss.lvl).
 * Read-back: sweet_rpmh_write returns 0 only after every command of the TCS reported issued + completed (the ACK);
 * the aggregated rail state is not readable from APPS.
 */
extern int sweet_rpmh_write(const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);
static char ufs_pwr_state[640] = "off (boot-arg sweetufs & 4 not set)";

/*
 * 1083: every 1078 vote switchable from the same boot-arg (sweetufs, bit 4 = votes on):
 *   0x08 skip smpa4   0x10 skip qphy.lvl   0x20 skip ldoa5   0x40 skip ldoa9   0x80 skip ldoc7
 *   0x100 ldoa5 voltage + enable only (mode field not voted)   0x200 the same for ldoa9 and ldoc7
 */
static void
ufs_pwr_vote(uint32_t bits)
{
	static const struct {
		const char *res, *what, *what_nomode;
		unsigned n;
		uint32_t off[3], val[3];
		uint32_t skip, nomode;
	} v[] = {
		{ "qphy.lvl", "ARC level 1 (UFS PHY on)", NULL, 1, { 0 }, { 1 }, 0x10, 0 },
		{ "ldoa5", "880 mV HPM on (vdda-phy)", "880 mV on, mode not voted (vdda-phy)", 3, { 0, 8, 4 }, { 880, 7, 1 },
		  0x20, 0x100 },
		{ "ldoa9", "1200 mV HPM on (vdda-pll, vddp-ref-clk)", "1200 mV on, mode not voted (vdda-pll, vddp-ref-clk)", 3,
		  { 0, 8, 4 }, { 1200, 7, 1 }, 0x40, 0x200 },
		{ "ldoc7", "2950 mV HPM on (vcc)", "2950 mV on, mode not voted (vcc)", 3, { 0, 8, 4 }, { 2950, 7, 1 }, 0x80, 0x200 },
		{ "smpa4", "1800 mV AUTO on (vccq2)", NULL, 3, { 0, 8, 4 }, { 1800, 6, 1 }, 0x08, 0 },
	};
	uint64_t ns;
	int p;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	p = snprintf(ufs_pwr_state, sizeof(ufs_pwr_state), "votes at %llu.%03llu s (sweetufs 0x%x):", ns / NSEC_PER_SEC,
	    (ns % NSEC_PER_SEC) / NSEC_PER_MSEC, bits);
	printf("SWEET UFS PWR: holding UFS power from the apps DRV at %llu.%03llu s (sweetufs 0x%x: skip mask 0x%x%s%s%s%s%s,"
	    " no-mode mask 0x%x%s%s)\n", ns / NSEC_PER_SEC, (ns % NSEC_PER_SEC) / NSEC_PER_MSEC, bits, bits & 0xf8u,
	    (bits & 0x08) ? " smpa4" : "", (bits & 0x10) ? " qphy.lvl" : "", (bits & 0x20) ? " ldoa5" : "",
	    (bits & 0x40) ? " ldoa9" : "", (bits & 0x80) ? " ldoc7" : "", bits & 0x300u,
	    (bits & 0x100) ? " ldoa5" : "", (bits & 0x200) ? " ldoa9+ldoc7" : "");
	for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		uint32_t addr = 0;
		if (bits & v[i].skip) {
			printf("SWEET UFS PWR: %s not voted (sweetufs & 0x%x)\n", v[i].res, v[i].skip);
			p += snprintf(ufs_pwr_state + p, sizeof(ufs_pwr_state) - (size_t)p, " %s skipped;", v[i].res);
			if (p >= (int)sizeof(ufs_pwr_state)) {
				p = (int)sizeof(ufs_pwr_state) - 1;
			}
			continue;
		}
		bool nomode = (bits & v[i].nomode) != 0;
		/* without the mode: voltage (+0) then enable (+4), the order rh_send uses */
		const uint32_t off2[2] = { v[i].off[0], v[i].off[2] }, val2[2] = { v[i].val[0], v[i].val[2] };
		const char *what = nomode ? v[i].what_nomode : v[i].what;
		int fe = sweet_rpmh_find(v[i].res, &addr);
		int e = fe ? fe : nomode ? sweet_rpmh_write(v[i].res, 2, off2, val2) :
		    sweet_rpmh_write(v[i].res, v[i].n, v[i].off, v[i].val);
		if (!e) {
			printf("SWEET UFS PWR: %s addr 0x%x %s sent/ack\n", v[i].res, addr, what);
		} else {
			printf("SWEET UFS PWR: %s addr 0x%x %s NOT acked (error %d%s)\n", v[i].res, addr, what, e,
			    fe ? ", cmd-db lookup" : "");
		}
		p += snprintf(ufs_pwr_state + p, sizeof(ufs_pwr_state) - (size_t)p, " %s %s %s;", v[i].res, what,
		    e ? "FAILED" : "ack");
		if (p >= (int)sizeof(ufs_pwr_state)) {
			p = (int)sizeof(ufs_pwr_state) - 1;
		}
	}
}

static int
sysctl_sweet_ufs_pwr SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return SYSCTL_OUT(req, ufs_pwr_state, strlen(ufs_pwr_state) + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, pwr, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0, sysctl_sweet_ufs_pwr, "A",
    "redfin 1078: UFS power votes held by the kernel (boot-arg sweetufs & 4)");

/* boot-arg sweetufs (1077/1078/1083): 1 diag first-timeout dump + boot snapshot, 2 diag watcher, 4 power votes,
 * 0x08-0x80 skip smpa4/qphy.lvl/ldoa5/ldoa9/ldoc7, 0x100/0x200 no mode vote for ldoa5 / ldoa9+ldoc7 */
static uint32_t
ufs_bootbits(void)
{
	uint32_t b = 0, d = 0;
	if (PE_parse_boot_argn("sweetufs", &b, sizeof(b))) {
		return b;
	}
	if (PE_parse_boot_argn("sweetufsdiag", &d, sizeof(d)) && (d == 1 || d == 3)) {
		return d;               /* 1077's older name: 1 = dump, 3 = dump + watcher */
	}
	return 0;
}

/* READ(10) of count device blocks at lba into the bounce buffer (sweet_ufs_lock held). */
static int
ufs_read_blocks_locked(uint64_t lba, uint32_t count)
{
	if (count == 0 || count > BOUNCE_SIZE / UFS_BLOCK ||
	    lba > UINT32_MAX || count - 1u > UINT32_MAX - lba) {
		return EINVAL;
	}
	uint8_t cdb[10] = {
		0x28, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * UFS_BLOCK, false);
}

/*
 * WRITE(10) of count device blocks from the bounce buffer to lba (sweet_ufs_lock held).
 * Defense-in-depth hardware partition-bounds check in addition to core/nami_blkdev.
 */
static int
ufs_write_blocks_locked(uint64_t lba, uint32_t count)
{
	if (!su.ready || !su.guard_writable || !su.guard_nblocks ||
	    count == 0 || count > BOUNCE_SIZE / UFS_BLOCK ||
	    lba < su.guard_first || lba - su.guard_first >= su.guard_nblocks ||
	    count > su.guard_nblocks - (lba - su.guard_first) ||
	    lba > UINT32_MAX || count - 1u > UINT32_MAX - lba) {
		printf("SWEET UFS: refusing write of %u blocks at 0x%llx\n", count, lba);
		return EPERM;
	}
	uint8_t cdb[10] = {
		0x2a, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * UFS_BLOCK, true);
}

static int
ufs_sync_cache_locked(void)
{
	static const uint8_t cdb[10] = { 0x35 };       /* SYNCHRONIZE CACHE(10), whole LUN */
	return ufs_scsi(cdb, sizeof(cdb), 0, false);
}

static int ufs_blk_probe(void *ctx, struct nami_blkdev_info *info_out);

/* Raw UFS helpers for in-kernel DSU: same lock/bounce, no root-partition guard. */
int
nami_ufs_raw_ensure(void)
{
	if (su.hw_ready) {
		return 0;
	}
	struct nami_blkdev_info info;
	return ufs_blk_probe(NULL, &info);
}

int
nami_ufs_raw_read(uint64_t lba, uint32_t count, void *buf)
{
	if (!su.hw_ready || buf == NULL) {
		return ENXIO;
	}
	if (count == 0 || count > BOUNCE_SIZE / UFS_BLOCK) {
		return EINVAL;
	}
	lck_mtx_lock(&sweet_ufs_lock);
	int error = ufs_read_blocks_locked(lba, count);
	if (error == 0) {
		memcpy(buf, (const void *)(su.dma + DMA_BOUNCE), (size_t)count * UFS_BLOCK);
	}
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

static int
ufs_write_blocks_raw_locked(uint64_t lba, uint32_t count)
{
	if (!su.hw_ready || count == 0 || count > BOUNCE_SIZE / UFS_BLOCK ||
	    lba > UINT32_MAX || count - 1u > UINT32_MAX - lba) {
		return EINVAL;
	}
	uint8_t cdb[10] = {
		0x2a, 0,
		(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
		0, (uint8_t)(count >> 8), (uint8_t)count, 0
	};
	return ufs_scsi(cdb, sizeof(cdb), count * UFS_BLOCK, true);
}

int
nami_ufs_raw_write(uint64_t lba, uint32_t count, const void *buf)
{
	if (!su.hw_ready || buf == NULL) {
		return ENXIO;
	}
	if (count == 0 || count > BOUNCE_SIZE / UFS_BLOCK) {
		return EINVAL;
	}
	lck_mtx_lock(&sweet_ufs_lock);
	memcpy((void *)(su.dma + DMA_BOUNCE), buf, (size_t)count * UFS_BLOCK);
	int error = ufs_write_blocks_raw_locked(lba, count);
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

int
nami_ufs_raw_flush(void)
{
	if (!su.hw_ready) {
		return ENXIO;
	}
	lck_mtx_lock(&sweet_ufs_lock);
	int error = ufs_sync_cache_locked();
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

uint32_t
nami_ufs_raw_max_xfer(void)
{
	return BOUNCE_SIZE;
}

static int
ufs_take_over_host(void)
{
	uint32_t hce = ufs_rd(REG_HCE), hcs = ufs_rd(REG_HCS);
	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		printf("SWEET UFS: host not ready (hce 0x%x hcs 0x%x)\n", hce, hcs);
		return ENXIO;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		printf("SWEET UFS: requests outstanding from the bootloader\n");
		return EBUSY;
	}
	/* With RAM above 4 GiB (mkadt.py --highmem) the DMA memory can be there too. */
	if (((su.dma_pa + DMA_SIZE - 1) >> 32) && !(ufs_rd(REG_CAP) & CAP_64AS)) {
		printf("SWEET UFS: DMA memory at 0x%llx but the host has no 64-bit addressing\n",
		    su.dma_pa);
		return ENXIO;
	}
	ufs_wr(REG_IE, 0);                      /* polled operation */
	ufs_wr(REG_IS, ufs_rd(REG_IS));
	ufs_wr(REG_UTRLRSR, 0);
	uint64_t list = su.dma_pa + DMA_UTRL;
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	/* Never ring a doorbell unless the host uses our list. */
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		printf("SWEET UFS: host did not take our request list\n");
		return EIO;
	}
	return 0;
}

/* --------------------------------------------------------------------------
 * core/nami_blkdev backend callbacks (SYS-20)
 * -------------------------------------------------------------------------- */

static int
ufs_blk_probe(__unused void *ctx, struct nami_blkdev_info *info_out)
{
	DTEntry node;
	uintptr_t const *reg = NULL;
	unsigned int size = 0;
	int error;

	if (su.hw_ready) {
		/* A DSU probe (or an earlier attach) already brought the host up. */
		info_out->block_size = UFS_BLOCK;
		info_out->max_xfer_bytes = BOUNCE_SIZE;
		info_out->total_blocks = 0;
		info_out->flags = NAMI_BLKDEV_F_POLL_CRASH;
		info_out->lun = su.lun;
		return 0;
	}
	if ((SecureDTLookupEntry(NULL, "/nami-ufs", &node) != kSuccess &&
	    SecureDTLookupEntry(NULL, "/sweet-ufs", &node) != kSuccess) ||
	    SecureDTGetProperty(node, "reg", (void const **)&reg, &size) != kSuccess ||
	    size < 2 * sizeof(uintptr_t)) {
		printf("SWEET UFS: no /nami-ufs or /sweet-ufs node in the device tree\n");
		return ENXIO;
	}
	uint32_t cache = 0, wait = 0;
	PE_parse_boot_argn("ufscache", &cache, sizeof(cache));
	PE_parse_boot_argn("ufswait", &wait, sizeof(wait));
	su.cache = (cache == 1);
	su.wait = (wait == 1);

	su.regs_pa = (uint64_t)reg[0];
	su.regs = ml_io_map(reg[0], reg[1]);
	if (!su.regs) {
		printf("SWEET UFS: ml_io_map(0x%llx) failed\n", su.regs_pa);
		return ENXIO;
	}
	if (nami_kpi_kmem_alloc_contig(kernel_map, &su.dma, DMA_SIZE, PAGE_MASK, 0, 0,
	    KMA_DATA | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("SWEET UFS: no contiguous DMA memory\n");
		return ENOMEM;
	}
	ppnum_t pn = pmap_find_phys(kernel_pmap, (addr64_t)su.dma);
	if (!pn) {
		return ENOMEM;
	}
	su.dma_pa = ptoa_64(pn);
	su.lun = 0;

	uint32_t rec = 0;
	PE_parse_boot_argn("sweetufsrec", &rec, sizeof(rec));
	sweet_ufs_recover = rec <= 3 ? (int)rec : 0;

	lck_mtx_lock(&sweet_ufs_lock);
	error = ufs_take_over_host();
	if (!error && sweet_ufs_recover >= 3) {
		ufs_pm_snapshot();              /* 1069: the link as ABL made it, before anything can go wrong */
	}
	if (!error) {
		uint32_t ub = ufs_bootbits();   /* boot-arg sweetufs: 1 diag dump, 2 diag watcher, 4 power votes, 8 no smpa4 */
		if (ub & 4) {
			ufs_pwr_vote(ub);       /* 1078: before the first command after the handoff */
		}
		udx_boot(ub);                   /* 1077: registers while the link is healthy */
	}
	if (!error) {
		static const uint8_t tur[6] = { 0x00 };
		/* The first command after the bootloader may report a unit attention. */
		for (int i = 0; i < 3 && (error = ufs_scsi(tur, sizeof(tur), 0, false)); i++) {
		}
	}
	if (!error) {
		su.hw_ready = true;
	}
	lck_mtx_unlock(&sweet_ufs_lock);
	if (error) {
		return error;
	}

	info_out->block_size = UFS_BLOCK;
	info_out->max_xfer_bytes = BOUNCE_SIZE;
	info_out->total_blocks = 0;
	info_out->flags = NAMI_BLKDEV_F_POLL_CRASH;
	info_out->lun = su.lun;
	return 0;
}

static int
ufs_blk_read(__unused void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	if (!su.hw_ready) {
		return ENXIO;
	}
	if (count == 0 || count > BOUNCE_SIZE / UFS_BLOCK) {
		return EINVAL;
	}
	lck_mtx_lock(&sweet_ufs_lock);
	int error = ufs_read_blocks_locked(lba, count);
	if (error == 0) {
		memcpy(buf, (const void *)(su.dma + DMA_BOUNCE), (size_t)count * UFS_BLOCK);
	}
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

static int
ufs_blk_write(__unused void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
	if (!su.ready) {
		return ENXIO;
	}
	if (count == 0 || count > BOUNCE_SIZE / UFS_BLOCK) {
		return EINVAL;
	}
	lck_mtx_lock(&sweet_ufs_lock);
	memcpy((void *)(su.dma + DMA_BOUNCE), buf, (size_t)count * UFS_BLOCK);
	int error = ufs_write_blocks_locked(lba, count);
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

static int
ufs_blk_flush(__unused void *ctx)
{
	if (!su.ready) {
		return ENXIO;
	}
	lck_mtx_lock(&sweet_ufs_lock);
	int error = ufs_sync_cache_locked();
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

static bool
ufs_crash_try_acquire(bool *locked_out)
{
	bool locked = lck_mtx_try_lock(&sweet_ufs_lock);
	/* Wait up to 200 ms to acquire sweet_ufs_lock and let in-flight UFS DMA settle. */
	for (int i = 0; i < 2000; i++) {
		if (!locked) {
			locked = lck_mtx_try_lock(&sweet_ufs_lock);
		}
		if (locked && os_atomic_load(&ufs_dma_inflight, acquire) == 0 &&
		    ufs_rd(REG_UTRLDBR) == 0) {
			break;
		}
		delay(100);
	}
	*locked_out = locked;
	if (os_atomic_load(&ufs_dma_inflight, acquire) != 0 || ufs_rd(REG_UTRLDBR) != 0) {
		if (locked) {
			lck_mtx_unlock(&sweet_ufs_lock);
			*locked_out = false;
		}
		return false;
	}
	return true;
}

static int
ufs_blk_write_polled(__unused void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
	if (!su.ready || !su.guard_writable) {
		return EPERM;
	}
	if (count == 0 || count > BOUNCE_SIZE / UFS_BLOCK) {
		return EINVAL;
	}
	bool locked = false;
	if (!ufs_crash_try_acquire(&locked)) {
		return EBUSY;
	}
	ufs_crash_polled = true;
	memcpy((void *)(su.dma + DMA_BOUNCE), buf, (size_t)count * UFS_BLOCK);
	int error = ufs_write_blocks_locked(lba, count);
	ufs_crash_polled = false;
	if (locked) {
		lck_mtx_unlock(&sweet_ufs_lock);
	}
	return error;
}

static int
ufs_blk_flush_polled(__unused void *ctx)
{
	if (!su.ready || !su.guard_writable) {
		return EPERM;
	}
	bool locked = false;
	if (!ufs_crash_try_acquire(&locked)) {
		return EBUSY;
	}
	ufs_crash_polled = true;
	int error = ufs_sync_cache_locked();
	ufs_crash_polled = false;
	if (locked) {
		lck_mtx_unlock(&sweet_ufs_lock);
	}
	return error;
}

static void
ufs_blk_on_ready(__unused void *ctx, uint64_t first_block, uint64_t nblocks, bool writable)
{
	su.guard_first = first_block;
	su.guard_nblocks = nblocks;
	su.guard_writable = writable;
	su.ready = true;

	uint32_t irq_want = 1, irq_id = 0, irq_spin = 25;
	(void)nami_soc_irq(NAMI_IRQ_UFS, &irq_id);
	PE_parse_boot_argn("sweetufsirq", &irq_want, sizeof(irq_want));
	PE_parse_boot_argn("sweetufsirqid", &irq_id, sizeof(irq_id));
	if (PE_parse_boot_argn("sweetufsirqspin", &irq_spin, sizeof(irq_spin)) && irq_spin <= 5000) {
		os_atomic_store(&sweet_ufs_irq_spin_us, (int)irq_spin, relaxed);
	}
	ufs_irq_intid = irq_id;
	if (irq_want) {
		lck_mtx_lock(&sweet_ufs_lock);
		int ie = ufs_irq_set_locked(true);
		lck_mtx_unlock(&sweet_ufs_lock);
		printf("SWEET UFS IRQ: on (INTID %u, spin %d us) -> %d\n",
		    ufs_irq_intid, os_atomic_load(&sweet_ufs_irq_spin_us, relaxed), ie);
	} else {
		printf("SWEET UFS IRQ: off (boot-arg sweetufsirq=0; INTID %u, spin %d us, nami.ufs.irq=1 to enable)\n",
		    ufs_irq_intid, os_atomic_load(&sweet_ufs_irq_spin_us, relaxed));
	}
	printf("SWEET UFS: LUN %u ready, first block 0x%llx, %llu MiB, %s, DMA at 0x%llx\n",
	    su.lun, first_block, (nblocks * UFS_BLOCK) >> 20,
	    writable ? "read-write" : "read-only", su.dma_pa);
	nami_touchid_register_rpmb_kset(sweet_rpmb_kset);
}

static int
ufs_blk_write_gpt_block(__unused void *ctx, uint64_t lba, const void *buf, uint32_t len)
{
	if (!su.ready || !su.guard_writable || !su.guard_nblocks ||
	    buf == NULL || len != UFS_BLOCK || lba == 0 || lba > UINT32_MAX) {
		printf("SWEET UFS GPT: refusing write at lba 0x%llx len %u (not ready/writable)\n",
		    (unsigned long long)lba, len);
		return EPERM;
	}
	/* Must never overlap the root partition or LBA 0 (Protective MBR). */
	if (lba >= su.guard_first && lba - su.guard_first < su.guard_nblocks) {
		printf("SWEET UFS GPT: refusing write at lba 0x%llx (inside root partition)\n",
		    (unsigned long long)lba);
		return EPERM;
	}
	lck_mtx_lock(&sweet_ufs_lock);
	/*
	 * Defense-in-depth: read LBA 1 (Primary GPT header) and verify `lba` lies
	 * strictly in primary or backup GPT metadata ([1, first_usable - 1] or
	 * [last_usable + 1, alt_lba]), never in any usable partition block.
	 */
	int error = ufs_read_blocks_locked(1u, 1u);
	if (error == 0) {
		const uint8_t *hdr = (const uint8_t *)(su.dma + DMA_BOUNCE);
		struct nami_gpt_header_info gpt;
		error = nami_blkdev_parse_gpt_header(hdr, UFS_BLOCK, &gpt);
		if (error == 0) {
			uint64_t alt_lba = 0;
			memcpy(&alt_lba, hdr + 32, sizeof(alt_lba));
			bool in_pri = (gpt.first_usable_lba >= 3u &&
			    lba >= 1u && lba < gpt.first_usable_lba);
			bool in_bak = (gpt.last_usable_lba >= gpt.first_usable_lba &&
			    alt_lba > gpt.last_usable_lba &&
			    lba > gpt.last_usable_lba && lba <= alt_lba);
			if (!in_pri && !in_bak) {
				printf("SWEET UFS GPT: refusing write at lba 0x%llx (outside GPT metadata: "
				    "usable 0x%llx..0x%llx alt 0x%llx)\n",
				    (unsigned long long)lba,
				    (unsigned long long)gpt.first_usable_lba,
				    (unsigned long long)gpt.last_usable_lba,
				    (unsigned long long)alt_lba);
				error = EPERM;
			}
		} else {
			printf("SWEET UFS GPT: refusing write at lba 0x%llx (invalid primary GPT: %d)\n",
			    (unsigned long long)lba, error);
			error = EPERM;
		}
	}
	if (error == 0) {
		memcpy((void *)(su.dma + DMA_BOUNCE), buf, UFS_BLOCK);
		uint8_t cdb[10] = {
			0x2a, 0,
			(uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
			0, 0, 1, 0
		};
		error = ufs_scsi(cdb, sizeof(cdb), UFS_BLOCK, true);
	}
	if (error == 0) {
		error = ufs_sync_cache_locked();
	}
	lck_mtx_unlock(&sweet_ufs_lock);
	return error;
}

static const struct nami_blkdev_ops ufs_blkdev_ops = {
	NAMI_OPS_INIT(NAMI_BLKDEV_OPS_ABI_VERSION, struct nami_blkdev_ops),
	.name                = "ufs",
	.probe               = ufs_blk_probe,
	.read_blocks         = ufs_blk_read,
	.write_blocks        = ufs_blk_write,
	.flush               = ufs_blk_flush,
	.write_blocks_polled = ufs_blk_write_polled,
	.flush_polled        = ufs_blk_flush_polled,
	.on_ready            = ufs_blk_on_ready,
	.write_gpt_block     = ufs_blk_write_gpt_block,
};

static void
sweet_ufs_register_blkdev(void)
{
	(void)nami_blkdev_register(&ufs_blkdev_ops, NULL, NULL);
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, sweet_ufs_register_blkdev);
#endif /* ARM64_BOARD_CONFIG_NAMI */
