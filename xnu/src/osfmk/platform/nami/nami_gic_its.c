/*
 * nami_gic_its.c — NamiOS GICv3 ITS (Interrupt Translation Service) and LPI
 * driver (SYS-50).
 *
 * Parses `arm,gic-v3-its` nodes from FDT, configures redistributor LPI property
 * and pending tables (GICR_PROPBASER / GICR_PENDBASER / GICR_CTLR.EnableLPIs),
 * initializes ITS device/collection tables and command queue, and provides LPI
 * allocation, MSI doorbell address/data, and lock-free LPI interrupt dispatch
 * hooked into nami_gic_register_lpi_dispatcher().
 *
 * Cleanly no-ops (single log line, zero allocation, zero panic) when no ITS
 * node exists in FDT (e.g. Pixel 5 / SM7250).
 *
 * Pure command-queue, LPI bitmap, and FDT msi-map helpers dual-compile in
 * standalone host unit tests (!KERNEL).
 */
#ifdef KERNEL
#include <pexpert/arm64/board_config.h>
#endif

#if !defined(KERNEL) || (defined(ARM64_BOARD_CONFIG_NAMI) && HAS_GIC_V3)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <arm/caches_internal.h>
#include <arm/machine_routines.h>
#include <arm64/nami_gic_spi.h>
#include <arm64/proc_reg.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <mach/vm_param.h>
#include <machine/atomic.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include "nami_fdt.h"
#include "nami_gic_its.h"
#else
#include <string.h>
#include "nami_gic_its.h"
#endif

/* ==========================================================================
 * Pure ITS command encoders, command-queue ring, LPI allocator, and msi-map
 * (compiled in both KERNEL and host C11 unit tests)
 * ========================================================================== */

static inline uint32_t
its_be32(uint32_t v)
{
	return ((v & 0x000000FFu) << 24) |
	       ((v & 0x0000FF00u) << 8)  |
	       ((v & 0x00FF0000u) >> 8)  |
	       ((v & 0xFF000000u) >> 24);
}

void
nami_its_cmd_mapc(struct nami_its_cmd *cmd, uint16_t icid, uint64_t rd_target, bool valid)
{
	cmd->dw[0] = (uint64_t)NAMI_ITS_CMD_MAPC;
	cmd->dw[1] = 0ULL;
	cmd->dw[2] = (uint64_t)icid | (rd_target & 0x000FFFFFFFFF0000ULL) |
	    (valid ? (1ULL << 63) : 0ULL);
	cmd->dw[3] = 0ULL;
}

void
nami_its_cmd_mapd(struct nami_its_cmd *cmd, uint32_t dev_id, uint64_t itt_pa,
    uint8_t size_bits, bool valid)
{
	cmd->dw[0] = (uint64_t)NAMI_ITS_CMD_MAPD | ((uint64_t)dev_id << 32);
	cmd->dw[1] = (uint64_t)(size_bits & 0x1Fu);
	cmd->dw[2] = (itt_pa & 0x000FFFFFFFFFFF00ULL) | (valid ? (1ULL << 63) : 0ULL);
	cmd->dw[3] = 0ULL;
}

void
nami_its_cmd_mapti(struct nami_its_cmd *cmd, uint32_t dev_id, uint32_t event_id,
    uint32_t lpi_intid, uint16_t icid)
{
	cmd->dw[0] = (uint64_t)NAMI_ITS_CMD_MAPTI | ((uint64_t)dev_id << 32);
	cmd->dw[1] = (uint64_t)event_id | ((uint64_t)lpi_intid << 32);
	cmd->dw[2] = (uint64_t)icid;
	cmd->dw[3] = 0ULL;
}

void
nami_its_cmd_discard(struct nami_its_cmd *cmd, uint32_t dev_id, uint32_t event_id)
{
	cmd->dw[0] = (uint64_t)NAMI_ITS_CMD_DISCARD | ((uint64_t)dev_id << 32);
	cmd->dw[1] = (uint64_t)event_id;
	cmd->dw[2] = 0ULL;
	cmd->dw[3] = 0ULL;
}

void
nami_its_cmd_inv(struct nami_its_cmd *cmd, uint32_t dev_id, uint32_t event_id)
{
	cmd->dw[0] = (uint64_t)NAMI_ITS_CMD_INV | ((uint64_t)dev_id << 32);
	cmd->dw[1] = (uint64_t)event_id;
	cmd->dw[2] = 0ULL;
	cmd->dw[3] = 0ULL;
}

void
nami_its_cmd_invall(struct nami_its_cmd *cmd, uint16_t icid)
{
	cmd->dw[0] = (uint64_t)NAMI_ITS_CMD_INVALL;
	cmd->dw[1] = 0ULL;
	cmd->dw[2] = (uint64_t)icid;
	cmd->dw[3] = 0ULL;
}

void
nami_its_cmd_sync(struct nami_its_cmd *cmd, uint64_t rd_target)
{
	cmd->dw[0] = (uint64_t)NAMI_ITS_CMD_SYNC;
	cmd->dw[1] = 0ULL;
	cmd->dw[2] = rd_target & 0x000FFFFFFFFF0000ULL;
	cmd->dw[3] = 0ULL;
}

void
nami_its_cmdq_init(struct nami_its_cmdq_ring *q, struct nami_its_cmd *buf, uint32_t size_bytes)
{
	q->base = buf;
	q->size_bytes = size_bytes;
	q->write_off = 0u;
}

bool
nami_its_cmdq_push(struct nami_its_cmdq_ring *q, const struct nami_its_cmd *cmd,
    uint32_t read_off, uint32_t *new_write_off)
{
	if (q == NULL || q->base == NULL || cmd == NULL ||
	    q->size_bytes < (2u * NAMI_ITS_CMD_SIZE) ||
	    (q->size_bytes & (q->size_bytes - 1u)) != 0u) {
		return false;
	}
	uint32_t mask = q->size_bytes - 1u;
	uint32_t cur = q->write_off & mask;
	uint32_t next = (cur + NAMI_ITS_CMD_SIZE) & mask;
	uint32_t rd = read_off & ~(NAMI_ITS_CMD_SIZE - 1u) & mask;
	if (next == rd) {
		return false; /* Ring full */
	}
	struct nami_its_cmd *slot = &q->base[cur / NAMI_ITS_CMD_SIZE];
	slot->dw[0] = cmd->dw[0];
	slot->dw[1] = cmd->dw[1];
	slot->dw[2] = cmd->dw[2];
	slot->dw[3] = cmd->dw[3];
	q->write_off = next;
	if (new_write_off != NULL) {
		*new_write_off = next;
	}
	return true;
}

uint32_t
nami_its_lpi_alloc(uint64_t *bitmap, uint32_t max_lpis, uint32_t count, uint32_t align_pow2)
{
	if (bitmap == NULL || count == 0u || count > max_lpis) {
		return 0u;
	}
	uint32_t step = 1u;
	if (align_pow2 > 1u) {
		/* Round align_pow2 up to next power of 2 */
		while (step < align_pow2 && step < max_lpis) {
			step <<= 1;
		}
	}
	for (uint32_t base = 0u; base + count <= max_lpis; base += step) {
		bool ok = true;
		for (uint32_t i = 0u; i < count; i++) {
			uint32_t idx = base + i;
			if ((bitmap[idx / 64u] & (1ULL << (idx % 64u))) != 0ULL) {
				ok = false;
				break;
			}
		}
		if (ok) {
			for (uint32_t i = 0u; i < count; i++) {
				uint32_t idx = base + i;
				bitmap[idx / 64u] |= (1ULL << (idx % 64u));
			}
			return NAMI_ITS_LPI_BASE + base;
		}
	}
	return 0u;
}

void
nami_its_lpi_free(uint64_t *bitmap, uint32_t max_lpis, uint32_t base_lpi, uint32_t count)
{
	if (bitmap == NULL || base_lpi < NAMI_ITS_LPI_BASE || count == 0u) {
		return;
	}
	uint32_t base = base_lpi - NAMI_ITS_LPI_BASE;
	if (base >= max_lpis) {
		return;
	}
	if (count > max_lpis - base) {
		count = max_lpis - base;
	}
	for (uint32_t i = 0u; i < count; i++) {
		uint32_t idx = base + i;
		bitmap[idx / 64u] &= ~(1ULL << (idx % 64u));
	}
}

bool
nami_its_translate_msi_map(const uint32_t *be_cells, uint32_t cell_count,
    uint32_t rid_mask, uint32_t rid, uint32_t *its_phandle_out, uint32_t *dev_id_out)
{
	if (be_cells == NULL || cell_count < 4u || (cell_count % 4u) != 0u) {
		return false;
	}
	uint32_t mask = (rid_mask != 0u) ? rid_mask : 0xFFFFu;
	uint32_t mrid = rid & mask;
	for (uint32_t i = 0u; i + 3u < cell_count; i += 4u) {
		uint32_t rid_base = its_be32(be_cells[i + 0u]);
		uint32_t phandle  = its_be32(be_cells[i + 1u]);
		uint32_t msi_base = its_be32(be_cells[i + 2u]);
		uint32_t length   = its_be32(be_cells[i + 3u]);
		if (length == 0u) {
			continue;
		}
		if (mrid >= rid_base && (mrid - rid_base) < length) {
			if (its_phandle_out != NULL) {
				*its_phandle_out = phandle;
			}
			if (dev_id_out != NULL) {
				*dev_id_out = msi_base + (mrid - rid_base);
			}
			return true;
		}
	}
	return false;
}

/* ==========================================================================
 * Kernel GICv3 ITS + Redistributor LPI Driver
 * ========================================================================== */
#ifdef KERNEL

/* Portable negative errno values (osfmk does not pull in bsd/sys/errno.h). */
#define NAMI_ITS_ENOMEM     12
#define NAMI_ITS_EBUSY      16
#define NAMI_ITS_ENODEV     19
#define NAMI_ITS_EINVAL     22
#define NAMI_ITS_ENOSPC     28
#define NAMI_ITS_ETIMEDOUT  60

/* GICD registers */
#define GICD_TYPER_OFF          0x0004u
#define GICD_TYPER_LPIS         (1u << 17)
#define GICD_TYPER_IDBITS(t)    ((((t) >> 19) & 0x1Fu) + 1u)

/* GICR registers (RD_base frame) */
#define GICR_CTLR_OFF           0x0000u
#define GICR_CTLR_ENABLE_LPIS   (1u << 0)
#define GICR_CTLR_RWP           (1u << 3)
#define GICR_TYPER_OFF          0x0008u
#define GICR_TYPER_PLPIS        (1ULL << 0)
#define GICR_TYPER_VLPIS_BIT    (1ULL << 1)
#define GICR_TYPER_LAST_BIT     (1ULL << 4)
#define GICR_TYPER_PROC_NUM(t)  ((uint16_t)(((t) >> 8) & 0xFFFFULL))
#define GICR_PROPBASER_OFF      0x0070u
#define GICR_PENDBASER_OFF      0x0078u
#define GICR_INVLPIR_OFF        0x00A0u
#define GICR_INVALLR_OFF        0x00B0u
#define GICR_SYNCR_OFF          0x00C0u

#define GICR_BASER_INNER_NC     (1ULL << 7)
#define GICR_BASER_INNER_RAWAWB (7ULL << 7)
#define GICR_BASER_INNER_MASK   (7ULL << 7)
#define GICR_BASER_SHARE_INNER  (1ULL << 10)
#define GICR_BASER_SHARE_MASK   (3ULL << 10)
#define GICR_PENDBASER_PTZ      (1ULL << 62)

/* GITS registers */
#define GITS_CTLR_OFF           0x0000u
#define GITS_CTLR_ENABLED       (1u << 0)
#define GITS_CTLR_QUIESCENT     (1u << 31)
#define GITS_IIDR_OFF           0x0004u
#define GITS_TYPER_OFF          0x0008u
#define GITS_TYPER_PHYSICAL     (1ULL << 0)
#define GITS_TYPER_ITT_ESZ(t)   ((uint32_t)((((t) >> 4) & 0xFULL) + 1u))
#define GITS_TYPER_IDBITS(t)    ((uint32_t)((((t) >> 8) & 0x1FULL) + 1u))
#define GITS_TYPER_DEVBITS(t)   ((uint32_t)((((t) >> 13) & 0x1FULL) + 1u))
#define GITS_TYPER_PTA          (1ULL << 19)
#define GITS_TYPER_HCC(t)       ((uint32_t)(((t) >> 24) & 0xFFULL))

#define GITS_CBASER_OFF         0x0080u
#define GITS_CWRITER_OFF        0x0088u
#define GITS_CREADR_OFF         0x0090u
#define GITS_CREADR_STALLED     (1ULL << 0)
#define GITS_BASER_OFF(n)       (0x0100u + 8u * (n))

#define GITS_BASER_VALID        (1ULL << 63)
#define GITS_BASER_INDIRECT     (1ULL << 62)
#define GITS_BASER_IC_NC        (1ULL << 59)
#define GITS_BASER_IC_RAWAWB    (7ULL << 59)
#define GITS_BASER_IC_MASK      (7ULL << 59)
#define GITS_BASER_TYPE(v)      ((uint32_t)(((v) >> 56) & 0x7ULL))
#define GITS_BASER_TYPE_DEVICE  1u
#define GITS_BASER_TYPE_COLL    4u
#define GITS_BASER_ESZ(v)       ((uint32_t)((((v) >> 48) & 0x1FULL) + 1u))
#define GITS_BASER_SHARE_INNER  (1ULL << 10)
#define GITS_BASER_SHARE_MASK   (3ULL << 10)
#define GITS_BASER_PGSZ_4K      (0ULL << 8)
#define GITS_BASER_PGSZ_16K     (1ULL << 8)
#define GITS_BASER_PGSZ_64K     (2ULL << 8)
#define GITS_BASER_PGSZ_MASK    (3ULL << 8)

/* LPI configuration table byte: priority 0xA0 | RES1 (bit 1) | Enable (bit 0) */
#define NAMI_LPI_PROP_PRIO      0xA0u
#define NAMI_LPI_PROP_RES1      (1u << 1)
#define NAMI_LPI_PROP_ENABLE    (1u << 0)

#define NAMI_ITS_MAX_CTRLS      4u
#define NAMI_ITS_MAX_RDISTS     16u
#define NAMI_ITS_MAX_DEVS       64u
#define NAMI_ITS_MAX_DEV_EVENTS 64u
#define NAMI_ITS_PROP_SIZE      16384u /* Covers 16384 LPIs (>= 8192 for IDbits=14) */
#define NAMI_ITS_PEND_SIZE      65536u /* 64 KiB aligned & sized */

static inline uint32_t
its_rd32(vm_offset_t addr)
{
	return *((volatile uint32_t *)addr);
}

static inline void
its_wr32(vm_offset_t addr, uint32_t v)
{
	*((volatile uint32_t *)addr) = v;
}

static inline uint64_t
its_rd64(vm_offset_t addr)
{
	return *((volatile uint64_t *)addr);
}

static inline void
its_wr64(vm_offset_t addr, uint64_t v)
{
	*((volatile uint64_t *)addr) = v;
}

struct nami_its_rdist {
	vm_offset_t va_base;
	uint64_t    phys_base;
	uint64_t    propbaser_val;
	uint64_t    pendbaser_val;
	vm_offset_t pend_va;
	uint64_t    pend_pa;
	uint32_t    mpidr_aff;
	uint16_t    proc_num;
	bool        enabled;
};

struct nami_its_table {
	vm_offset_t va;
	uint64_t    pa;
	size_t      bytes;
	uint32_t    page_bytes;
	uint32_t    entry_size;
	uint32_t    l1_entries;
	bool        indirect;
};

struct nami_its_ctrl {
	bool                     ready;
	bool                     non_coherent;
	bool                     pta;
	uint32_t                 fdt_phandle;
	uint64_t                 phys_base;
	uint64_t                 reg_size;
	vm_offset_t              va_base;
	uint32_t                 itt_entry_size;
	uint32_t                 id_bits;
	uint32_t                 dev_bits;
	uint32_t                 hcc;
	struct nami_its_table    dev_tbl;
	struct nami_its_table    coll_tbl;
	vm_offset_t              cmdq_va;
	uint64_t                 cmdq_pa;
	struct nami_its_cmdq_ring cmdq;
};

struct nami_its_dev {
	bool        used;
	uint32_t    its_idx;
	uint32_t    dev_id;
	vm_offset_t itt_va;
	uint64_t    itt_pa;
	size_t      itt_bytes;
	uint8_t     size_bits;
	uint64_t    event_bitmap;
};

struct nami_lpi_slot {
	void      (* _Atomic fn)(void *arg);
	void       *arg;
	uint32_t    its_idx;
	uint32_t    dev_id;
	uint32_t    event_id;
	uint16_t    icid;
	bool        allocated;
};

static struct nami_its_rdist g_rdists[NAMI_ITS_MAX_RDISTS];
static uint32_t              g_rdist_count;
static vm_offset_t           g_prop_va;
static uint64_t              g_prop_pa;
static uint32_t              g_lpi_id_bits; /* N where max INTID = 2^N - 1 (min 14) */
static bool                  g_rdist_non_coherent;

static struct nami_its_ctrl  g_its[NAMI_ITS_MAX_CTRLS];
static uint32_t              g_its_count;
static struct nami_its_dev   g_its_devs[NAMI_ITS_MAX_DEVS];
static struct nami_lpi_slot  g_lpi_slots[NAMI_ITS_MAX_LPIS];
static uint64_t              g_lpi_bitmap[NAMI_ITS_LPI_WORDS];
static uint32_t _Atomic      g_its_lock;
static int _Atomic           g_its_init_done;

static bool
its_lock_irqsave(void)
{
	bool ie = ml_set_interrupts_enabled(FALSE);
	while (!os_atomic_cmpxchg(&g_its_lock, 0u, 1u, acquire)) {
		__builtin_arm_yield();
	}
	return ie;
}

static void
its_unlock_irqrestore(bool ie)
{
	os_atomic_store(&g_its_lock, 0u, release);
	ml_set_interrupts_enabled(ie);
}

static bool
its_alloc_dma(size_t size, size_t align, vm_offset_t *va_out, uint64_t *pa_out)
{
	if (size < PAGE_SIZE) {
		size = PAGE_SIZE;
	}
	size = (size + PAGE_MASK) & ~(size_t)PAGE_MASK;
	ppnum_t pnum_mask = (align > PAGE_SIZE) ? (ppnum_t)(atop_64(align) - 1) : 0;
	vm_offset_t va = 0;
	kern_return_t kr = kmem_alloc_contig(kernel_map, &va, size, PAGE_MASK, 0, pnum_mask,
	    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_OSFMK);
	if (kr != KERN_SUCCESS || va == 0) {
		return false;
	}
	uint64_t pa = kvtophys(va);
	if (pa == 0 || (align > 0 && (pa & (align - 1)) != 0)) {
		kmem_free(kernel_map, va, size);
		return false;
	}
	CleanPoC_DcacheRegion(va, size);
	*va_out = va;
	*pa_out = pa;
	return true;
}

static inline uint64_t
its_baser_encode_pa(uint64_t pa, uint32_t pgsz_enc)
{
	if (pgsz_enc == 2u) { /* 64 KiB page */
		return (pa & 0x0000FFFFFFFF0000ULL) | ((pa >> 36) & 0xF000ULL);
	}
	return pa & 0x0000FFFFFFFFF000ULL;
}

static uint64_t
its_rd_target(const struct nami_its_ctrl *its, uint32_t rdist_idx)
{
	if (rdist_idx >= g_rdist_count) {
		return 0ULL;
	}
	if (its->pta) {
		return g_rdists[rdist_idx].phys_base & 0x000FFFFFFFFF0000ULL;
	}
	return ((uint64_t)g_rdists[rdist_idx].proc_num) << 16;
}

static int
its_wait_quiescent(struct nami_its_ctrl *its)
{
	for (uint32_t i = 0; i < 1000000u; i++) {
		if ((its_rd32(its->va_base + GITS_CTLR_OFF) & GITS_CTLR_QUIESCENT) != 0u) {
			return 0;
		}
		__builtin_arm_yield();
	}
	return -NAMI_ITS_ETIMEDOUT;
}

/* Must be called with g_its_lock held */
static int
its_submit_cmds_locked(struct nami_its_ctrl *its, const struct nami_its_cmd *cmds, uint32_t ncmds)
{
	if (its == NULL || !its->ready || cmds == NULL || ncmds == 0u) {
		return -NAMI_ITS_EINVAL;
	}
	uint32_t new_wr = its->cmdq.write_off;
	for (uint32_t i = 0; i < ncmds; i++) {
		uint32_t rd_off = (uint32_t)(its_rd64(its->va_base + GITS_CREADR_OFF) & ~GITS_CREADR_STALLED);
		if (!nami_its_cmdq_push(&its->cmdq, &cmds[i], rd_off, &new_wr)) {
			return -NAMI_ITS_EBUSY;
		}
		uint32_t slot_off = (new_wr - NAMI_ITS_CMD_SIZE) & (its->cmdq.size_bytes - 1u);
		CleanPoC_DcacheRegion(its->cmdq_va + slot_off, NAMI_ITS_CMD_SIZE);
	}
	__builtin_arm_dsb(DSB_ISHST);
	its_wr64(its->va_base + GITS_CWRITER_OFF, (uint64_t)new_wr);
	__builtin_arm_dsb(DSB_SY);

	for (uint32_t spin = 0; spin < 2000000u; spin++) {
		uint64_t creadr = its_rd64(its->va_base + GITS_CREADR_OFF);
		if ((creadr & GITS_CREADR_STALLED) != 0ULL) {
			return -NAMI_ITS_EBUSY;
		}
		if ((uint32_t)creadr == new_wr) {
			return 0;
		}
		__builtin_arm_yield();
	}
	return -NAMI_ITS_ETIMEDOUT;
}

static void
its_gicr_wait_rwp(vm_offset_t gicr_pe)
{
	for (uint32_t i = 0; i < 1000000u; i++) {
		if ((its_rd32(gicr_pe + GICR_CTLR_OFF) & GICR_CTLR_RWP) == 0u) {
			return;
		}
		__builtin_arm_yield();
	}
}

static void
its_gicr_wait_sync(vm_offset_t gicr_pe)
{
	for (uint32_t i = 0; i < 1000000u; i++) {
		if ((its_rd32(gicr_pe + GICR_SYNCR_OFF) & 1u) == 0u) {
			return;
		}
		__builtin_arm_yield();
	}
}

static void
its_cpu_resume_hook(vm_offset_t gicr_pe_base)
{
	if (g_its_count == 0u || gicr_pe_base == 0) {
		return;
	}
	if ((its_rd32(gicr_pe_base + GICR_CTLR_OFF) & GICR_CTLR_ENABLE_LPIS) != 0u) {
		return;
	}
	for (uint32_t i = 0; i < g_rdist_count; i++) {
		if (g_rdists[i].enabled && g_rdists[i].va_base == gicr_pe_base) {
			its_wr64(gicr_pe_base + GICR_PROPBASER_OFF, g_rdists[i].propbaser_val);
			its_wr64(gicr_pe_base + GICR_PENDBASER_OFF, g_rdists[i].pendbaser_val);
			__builtin_arm_dsb(DSB_SY);
			uint32_t ctlr = its_rd32(gicr_pe_base + GICR_CTLR_OFF);
			its_wr32(gicr_pe_base + GICR_CTLR_OFF, ctlr | GICR_CTLR_ENABLE_LPIS);
			__builtin_arm_dsb(DSB_SY);
			its_gicr_wait_rwp(gicr_pe_base);
			its_wr64(gicr_pe_base + GICR_INVALLR_OFF, 0ULL);
			__builtin_arm_dsb(DSB_SY);
			its_gicr_wait_sync(gicr_pe_base);
			break;
		}
	}
}

static bool
its_init_redistributors(void)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	vm_offset_t gicr_va = 0, gicr_size = 0, gicr_stride = 0;
	uint64_t gicr_phys = 0;

	if (gicd_base == 0 || !nami_gic_get_gicr_info(&gicr_va, &gicr_phys, &gicr_size, &gicr_stride)) {
		printf("NAMI ITS: GICD/GICR info unavailable\n");
		return false;
	}
	uint32_t gicd_typer = its_rd32(gicd_base + GICD_TYPER_OFF);
	if ((gicd_typer & GICD_TYPER_LPIS) == 0u) {
		printf("NAMI ITS: GICD_TYPER.LPIS=0; LPIs unsupported\n");
		return false;
	}
	uint32_t max_id_bits = GICD_TYPER_IDBITS(gicd_typer);
	if (max_id_bits < 14u) {
		printf("NAMI ITS: GICD IDbits=%u < 14\n", max_id_bits);
		return false;
	}
	/* 14-bit INTID space = LPIs 8192..16383 (8192 LPIs; property table 8 KiB <= 16 KiB alloc). */
	g_lpi_id_bits = 14u;

	if (!its_alloc_dma(NAMI_ITS_PROP_SIZE, PAGE_SIZE, &g_prop_va, &g_prop_pa)) {
		printf("NAMI ITS: failed to allocate LPI property table\n");
		return false;
	}
	uint8_t *prop_bytes = (uint8_t *)g_prop_va;
	for (uint32_t i = 0; i < NAMI_ITS_PROP_SIZE; i++) {
		prop_bytes[i] = NAMI_LPI_PROP_PRIO | NAMI_LPI_PROP_RES1; /* disabled */
	}
	CleanPoC_DcacheRegion(g_prop_va, NAMI_ITS_PROP_SIZE);

	g_rdist_count = 0u;
	for (vm_offset_t off = 0; off < gicr_size && g_rdist_count < NAMI_ITS_MAX_RDISTS; ) {
		vm_offset_t pe_va = gicr_va + off;
		uint64_t pe_pa = gicr_phys + (uint64_t)off;
		uint64_t typer = its_rd64(pe_va + GICR_TYPER_OFF);

		if ((typer & GICR_TYPER_PLPIS) != 0ULL) {
			struct nami_its_rdist *rd = &g_rdists[g_rdist_count];
			rd->va_base = pe_va;
			rd->phys_base = pe_pa;
			rd->mpidr_aff = (uint32_t)(typer >> 32);
			rd->proc_num = GICR_TYPER_PROC_NUM(typer);

			if (!its_alloc_dma(NAMI_ITS_PEND_SIZE, 65536u, &rd->pend_va, &rd->pend_pa)) {
				printf("NAMI ITS: failed to allocate pending table for rdist %u\n", g_rdist_count);
				break;
			}

			uint32_t ctlr = its_rd32(pe_va + GICR_CTLR_OFF);
			if ((ctlr & GICR_CTLR_ENABLE_LPIS) == 0u) {
				uint64_t prop_val = (g_prop_pa & 0x000FFFFFFFFFF000ULL) |
				    GICR_BASER_SHARE_INNER | GICR_BASER_INNER_RAWAWB |
				    (uint64_t)(g_lpi_id_bits - 1u);
				its_wr64(pe_va + GICR_PROPBASER_OFF, prop_val);
				uint64_t prop_rb = its_rd64(pe_va + GICR_PROPBASER_OFF);
				if ((prop_rb & GICR_BASER_SHARE_MASK) == 0ULL) {
					g_rdist_non_coherent = true;
					prop_val = (prop_val & ~(GICR_BASER_SHARE_MASK | GICR_BASER_INNER_MASK)) |
					    GICR_BASER_INNER_NC;
					its_wr64(pe_va + GICR_PROPBASER_OFF, prop_val);
				}

				uint64_t pend_val = (rd->pend_pa & 0x000FFFFFFFFF0000ULL) |
				    GICR_PENDBASER_PTZ | GICR_BASER_SHARE_INNER | GICR_BASER_INNER_RAWAWB;
				its_wr64(pe_va + GICR_PENDBASER_OFF, pend_val);
				uint64_t pend_rb = its_rd64(pe_va + GICR_PENDBASER_OFF);
				if ((pend_rb & GICR_BASER_SHARE_MASK) == 0ULL) {
					g_rdist_non_coherent = true;
					pend_val = (pend_val & ~(GICR_BASER_SHARE_MASK | GICR_BASER_INNER_MASK)) |
					    GICR_BASER_INNER_NC;
					its_wr64(pe_va + GICR_PENDBASER_OFF, pend_val);
				}

				rd->propbaser_val = prop_val;
				rd->pendbaser_val = pend_val;
				__builtin_arm_dsb(DSB_SY);
				its_wr32(pe_va + GICR_CTLR_OFF, ctlr | GICR_CTLR_ENABLE_LPIS);
				__builtin_arm_dsb(DSB_SY);
				its_gicr_wait_rwp(pe_va);
			} else {
				rd->propbaser_val = its_rd64(pe_va + GICR_PROPBASER_OFF);
				rd->pendbaser_val = its_rd64(pe_va + GICR_PENDBASER_OFF);
			}
			rd->enabled = true;
			g_rdist_count++;
		}

		if ((typer & GICR_TYPER_LAST_BIT) != 0ULL) {
			break;
		}
		vm_offset_t step = gicr_stride ? gicr_stride :
		    ((typer & GICR_TYPER_VLPIS_BIT) ? GICR_PE_SIZE_V4 : GICR_PE_SIZE);
		off += step;
	}

	return g_rdist_count > 0u;
}

static bool
its_setup_baser(struct nami_its_ctrl *its, uint32_t reg_idx, uint32_t want_type,
    struct nami_its_table *tbl)
{
	vm_offset_t reg = its->va_base + GITS_BASER_OFF(reg_idx);
	uint64_t orig = its_rd64(reg);
	if (GITS_BASER_TYPE(orig) != want_type) {
		return false;
	}

	uint32_t esz = GITS_BASER_ESZ(orig);
	uint32_t pgsz_enc = 0u;
	uint32_t page_bytes = 4096u;
	static const uint32_t try_enc[3] = { 2u, 1u, 0u };
	static const uint32_t try_bytes[3] = { 65536u, 16384u, 4096u };

	for (uint32_t i = 0; i < 3u; i++) {
		uint64_t probe = (orig & ~(GITS_BASER_VALID | GITS_BASER_PGSZ_MASK)) |
		    ((uint64_t)try_enc[i] << 8);
		its_wr64(reg, probe);
		uint64_t rb = its_rd64(reg);
		if (((rb >> 8) & 3ULL) == (uint64_t)try_enc[i]) {
			pgsz_enc = try_enc[i];
			page_bytes = try_bytes[i];
			break;
		}
	}

	bool indirect = false;
	uint32_t num_pages = 1u;
	uint32_t l1_entries = 0u;

	if (want_type == GITS_BASER_TYPE_DEVICE) {
		uint32_t dbits = its->dev_bits > 24u ? 24u : its->dev_bits;
		uint64_t max_devs = 1ULL << dbits;
		uint64_t flat_bytes = max_devs * (uint64_t)esz;
		uint64_t flat_pages = (flat_bytes + page_bytes - 1u) / page_bytes;
		if (flat_pages == 0u) {
			flat_pages = 1u;
		}
		if (flat_bytes <= (2ULL << 20) && flat_pages <= 256u) {
			num_pages = (uint32_t)flat_pages;
		} else {
			/* Probe 2-level indirect table support */
			uint64_t ind_probe = (orig & ~(GITS_BASER_VALID | GITS_BASER_PGSZ_MASK)) |
			    GITS_BASER_INDIRECT | ((uint64_t)pgsz_enc << 8);
			its_wr64(reg, ind_probe);
			if ((its_rd64(reg) & GITS_BASER_INDIRECT) != 0ULL) {
				indirect = true;
				uint32_t devs_per_l2 = page_bytes / esz;
				uint64_t need_l1 = (max_devs + devs_per_l2 - 1u) / devs_per_l2;
				uint64_t l1_bytes = need_l1 * sizeof(uint64_t);
				uint64_t l1_pages = (l1_bytes + page_bytes - 1u) / page_bytes;
				if (l1_pages == 0u) {
					l1_pages = 1u;
				}
				if (l1_pages > 256u) {
					l1_pages = 256u;
				}
				num_pages = (uint32_t)l1_pages;
				l1_entries = (uint32_t)((num_pages * (uint64_t)page_bytes) / sizeof(uint64_t));
			} else {
				uint64_t cap = (2ULL << 20) / page_bytes;
				if (cap > 256u) {
					cap = 256u;
				}
				if (cap == 0u) {
					cap = 1u;
				}
				num_pages = (uint32_t)(flat_pages < cap ? flat_pages : cap);
			}
		}
	} else {
		/* Collection table: 1 page holds >= 512..8192 collections (MAX_CPUS <= 16). */
		num_pages = 1u;
	}

	size_t alloc_bytes = (size_t)num_pages * (size_t)page_bytes;
	vm_offset_t va = 0;
	uint64_t pa = 0;
	if (!its_alloc_dma(alloc_bytes, page_bytes, &va, &pa)) {
		printf("NAMI ITS: failed to alloc BASER%u type=%u (%zu B)\n",
		    reg_idx, want_type, alloc_bytes);
		return false;
	}

	uint64_t val = GITS_BASER_VALID |
	    (indirect ? GITS_BASER_INDIRECT : 0ULL) |
	    GITS_BASER_IC_RAWAWB |
	    GITS_BASER_SHARE_INNER |
	    ((uint64_t)pgsz_enc << 8) |
	    its_baser_encode_pa(pa, pgsz_enc) |
	    (uint64_t)(num_pages - 1u);
	its_wr64(reg, val);
	uint64_t rb = its_rd64(reg);
	if ((rb & GITS_BASER_SHARE_MASK) == 0ULL) {
		its->non_coherent = true;
		val = (val & ~(GITS_BASER_SHARE_MASK | GITS_BASER_IC_MASK)) | GITS_BASER_IC_NC;
		its_wr64(reg, val);
	}

	tbl->va = va;
	tbl->pa = pa;
	tbl->bytes = alloc_bytes;
	tbl->page_bytes = page_bytes;
	tbl->entry_size = esz;
	tbl->l1_entries = l1_entries;
	tbl->indirect = indirect;
	return true;
}

static bool
its_ensure_dev_table_l2(struct nami_its_ctrl *its, uint32_t dev_id)
{
	if (!its->dev_tbl.indirect) {
		uint64_t max_devs = its->dev_tbl.bytes / its->dev_tbl.entry_size;
		return (uint64_t)dev_id < max_devs;
	}
	uint32_t devs_per_l2 = its->dev_tbl.page_bytes / its->dev_tbl.entry_size;
	uint32_t l1_idx = dev_id / devs_per_l2;
	if (l1_idx >= its->dev_tbl.l1_entries) {
		return false;
	}
	uint64_t *l1 = (uint64_t *)its->dev_tbl.va;
	if ((l1[l1_idx] & GITS_BASER_VALID) != 0ULL) {
		return true;
	}
	vm_offset_t l2_va = 0;
	uint64_t l2_pa = 0;
	if (!its_alloc_dma(its->dev_tbl.page_bytes, its->dev_tbl.page_bytes, &l2_va, &l2_pa)) {
		return false;
	}
	l1[l1_idx] = (l2_pa & 0x0000FFFFFFFFF000ULL) | GITS_BASER_VALID;
	CleanPoC_DcacheRegion((vm_offset_t)&l1[l1_idx], sizeof(uint64_t));
	__builtin_arm_dsb(DSB_ISHST);
	return true;
}

static bool
its_init_one(nami_fdt_node_t node)
{
	if (g_its_count >= NAMI_ITS_MAX_CTRLS) {
		return false;
	}
	uint64_t pa = 0, sz = 0;
	if (!nami_fdt_get_reg(node, 0, &pa, &sz) || pa == 0) {
		return false;
	}
	if (sz < 0x20000ULL) {
		sz = 0x20000ULL;
	}
	uint32_t phandle = 0;
	if (!nami_fdt_get_u32(node, "phandle", &phandle)) {
		(void)nami_fdt_get_u32(node, "linux,phandle", &phandle);
	}

	vm_offset_t va = ml_io_map((vm_offset_t)pa, (vm_size_t)sz);
	if (va == 0) {
		printf("NAMI ITS: failed to map ITS @%#llx (%#llx)\n",
		    (unsigned long long)pa, (unsigned long long)sz);
		return false;
	}

	struct nami_its_ctrl *its = &g_its[g_its_count];
	bzero(its, sizeof(*its));
	its->fdt_phandle = phandle;
	its->phys_base = pa;
	its->reg_size = sz;
	its->va_base = va;

	/* Disable ITS before programming tables */
	uint32_t ctlr = its_rd32(va + GITS_CTLR_OFF);
	if ((ctlr & GITS_CTLR_ENABLED) != 0u) {
		its_wr32(va + GITS_CTLR_OFF, ctlr & ~GITS_CTLR_ENABLED);
		(void)its_wait_quiescent(its);
	}

	uint64_t typer = its_rd64(va + GITS_TYPER_OFF);
	if ((typer & GITS_TYPER_PHYSICAL) == 0ULL) {
		printf("NAMI ITS: @%#llx does not support physical LPIs\n", (unsigned long long)pa);
		return false;
	}
	its->itt_entry_size = GITS_TYPER_ITT_ESZ(typer);
	its->id_bits = GITS_TYPER_IDBITS(typer);
	its->dev_bits = GITS_TYPER_DEVBITS(typer);
	its->pta = (typer & GITS_TYPER_PTA) != 0ULL;
	its->hcc = GITS_TYPER_HCC(typer);

	bool have_dev = false;
	for (uint32_t n = 0; n < 8u; n++) {
		uint64_t b = its_rd64(va + GITS_BASER_OFF(n));
		uint32_t t = GITS_BASER_TYPE(b);
		if (t == GITS_BASER_TYPE_DEVICE && !have_dev) {
			have_dev = its_setup_baser(its, n, GITS_BASER_TYPE_DEVICE, &its->dev_tbl);
		} else if (t == GITS_BASER_TYPE_COLL) {
			(void)its_setup_baser(its, n, GITS_BASER_TYPE_COLL, &its->coll_tbl);
		}
	}
	if (!have_dev) {
		printf("NAMI ITS: @%#llx missing/failed Device BASER table\n", (unsigned long long)pa);
		return false;
	}

	/* Allocate and program 64 KiB command queue */
	if (!its_alloc_dma(NAMI_ITS_CMDQ_SIZE, 65536u, &its->cmdq_va, &its->cmdq_pa)) {
		printf("NAMI ITS: @%#llx failed to allocate command queue\n", (unsigned long long)pa);
		return false;
	}
	nami_its_cmdq_init(&its->cmdq, (struct nami_its_cmd *)its->cmdq_va, NAMI_ITS_CMDQ_SIZE);

	uint64_t cbaser = GITS_BASER_VALID |
	    GITS_BASER_IC_RAWAWB |
	    GITS_BASER_SHARE_INNER |
	    (its->cmdq_pa & 0x000FFFFFFFFFF000ULL) |
	    (uint64_t)((NAMI_ITS_CMDQ_SIZE / 4096u) - 1u);
	its_wr64(va + GITS_CBASER_OFF, cbaser);
	uint64_t cbaser_rb = its_rd64(va + GITS_CBASER_OFF);
	if ((cbaser_rb & GITS_BASER_SHARE_MASK) == 0ULL) {
		its->non_coherent = true;
		cbaser = (cbaser & ~(GITS_BASER_SHARE_MASK | GITS_BASER_IC_MASK)) | GITS_BASER_IC_NC;
		its_wr64(va + GITS_CBASER_OFF, cbaser);
	}
	its_wr64(va + GITS_CWRITER_OFF, 0ULL);
	__builtin_arm_dsb(DSB_SY);

	/* Enable ITS */
	its_wr32(va + GITS_CTLR_OFF, its_rd32(va + GITS_CTLR_OFF) | GITS_CTLR_ENABLED);
	__builtin_arm_dsb(DSB_SY);
	its->ready = true;

	/* Map one collection per enabled redistributor (ICID = rdist_idx) */
	bool ie = its_lock_irqsave();
	for (uint32_t r = 0; r < g_rdist_count; r++) {
		if (!g_rdists[r].enabled) {
			continue;
		}
		uint64_t target = its_rd_target(its, r);
		struct nami_its_cmd cmds[3];
		nami_its_cmd_mapc(&cmds[0], (uint16_t)r, target, true);
		nami_its_cmd_invall(&cmds[1], (uint16_t)r);
		nami_its_cmd_sync(&cmds[2], target);
		int rc = its_submit_cmds_locked(its, cmds, 3u);
		if (rc != 0) {
			its_unlock_irqrestore(ie);
			printf("NAMI ITS: @%#llx MAPC rdist=%u failed (%d)\n",
			    (unsigned long long)pa, r, rc);
			its->ready = false;
			return false;
		}
	}
	its_unlock_irqrestore(ie);

	printf("NAMI ITS: ready @%#llx phandle=%#x devbits=%u idbits=%u itt_esz=%u pta=%u rdists=%u dev_tbl=%zuB(%s)\n",
	    (unsigned long long)pa, phandle, its->dev_bits, its->id_bits, its->itt_entry_size,
	    its->pta ? 1u : 0u, g_rdist_count, its->dev_tbl.bytes,
	    its->dev_tbl.indirect ? "2-level" : "flat");
	g_its_count++;
	return true;
}

static bool
nami_gic_its_dispatch(uint32_t intid)
{
	if (intid < NAMI_ITS_LPI_BASE || intid >= NAMI_ITS_LPI_BASE + NAMI_ITS_MAX_LPIS) {
		return false;
	}
	struct nami_lpi_slot *s = &g_lpi_slots[intid - NAMI_ITS_LPI_BASE];
	void (*fn)(void *) = os_atomic_load(&s->fn, acquire);
	if (fn == NULL) {
		return false;
	}
	fn(s->arg);
	return true;
}

void
nami_gic_its_init(void)
{
	if (os_atomic_xchg(&g_its_init_done, 1, acq_rel) != 0) {
		return;
	}
	if (!nami_fdt_available()) {
		printf("NAMI ITS: no FDT available (disabled)\n");
		return;
	}

	/* First check if at least one enabled arm,gic-v3-its node exists before touching GICR. */
	nami_fdt_node_t first = NAMI_FDT_NODE_INVALID;
	for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "arm,gic-v3-its");
	    n != NAMI_FDT_NODE_INVALID;
	    n = nami_fdt_find_compatible(n, "arm,gic-v3-its")) {
		if (!nami_fdt_node_enabled(n)) {
			continue;
		}
		if (nami_fdt_get_prop(n, "msi-controller", NULL) == NULL) {
			continue;
		}
		first = n;
		break;
	}

	if (first == NAMI_FDT_NODE_INVALID) {
		printf("NAMI ITS: no arm,gic-v3-its node in FDT (disabled)\n");
		return;
	}

	if (!its_init_redistributors()) {
		return;
	}

	for (nami_fdt_node_t n = first;
	    n != NAMI_FDT_NODE_INVALID;
	    n = nami_fdt_find_compatible(n, "arm,gic-v3-its")) {
		if (!nami_fdt_node_enabled(n)) {
			continue;
		}
		if (nami_fdt_get_prop(n, "msi-controller", NULL) == NULL) {
			continue;
		}
		(void)its_init_one(n);
	}

	if (g_its_count > 0u) {
		nami_gic_register_lpi_dispatcher(nami_gic_its_dispatch);
		nami_gic_register_cpu_resume_hook(its_cpu_resume_hook);
	}
}

bool
nami_gic_its_available(void)
{
	return g_its_count > 0u;
}

static int
its_find_ctrl(uint32_t its_phandle)
{
	if (g_its_count == 0u) {
		return -1;
	}
	if (its_phandle == 0u) {
		return g_its[0].ready ? 0 : -1;
	}
	for (uint32_t i = 0; i < g_its_count; i++) {
		if (g_its[i].ready && g_its[i].fdt_phandle == its_phandle) {
			return (int)i;
		}
	}
	return -1;
}

static int
its_find_dev_locked(uint32_t its_idx, uint32_t dev_id)
{
	for (uint32_t i = 0; i < NAMI_ITS_MAX_DEVS; i++) {
		if (g_its_devs[i].used &&
		    g_its_devs[i].its_idx == its_idx &&
		    g_its_devs[i].dev_id == dev_id) {
			return (int)i;
		}
	}
	return -1;
}

static int
its_alloc_dev_events_locked(struct nami_its_dev *dev, uint32_t count, uint32_t *base_ev_out)
{
	uint32_t step = 1u;
	while (step < count && step < NAMI_ITS_MAX_DEV_EVENTS) {
		step <<= 1;
	}
	for (uint32_t base = 0u; base + count <= NAMI_ITS_MAX_DEV_EVENTS; base += step) {
		uint64_t mask = (count == 64u) ? ~0ULL : (((1ULL << count) - 1ULL) << base);
		if ((dev->event_bitmap & mask) == 0ULL) {
			dev->event_bitmap |= mask;
			*base_ev_out = base;
			return 0;
		}
	}
	return -NAMI_ITS_ENOSPC;
}

int
nami_gic_its_alloc_msi(uint32_t its_phandle, uint32_t device_id,
    uint32_t count, struct nami_its_msi_msg *out_msgs)
{
	if (count == 0u || count > NAMI_ITS_MAX_DEV_EVENTS || out_msgs == NULL) {
		return -NAMI_ITS_EINVAL;
	}
	int its_idx = its_find_ctrl(its_phandle);
	if (its_idx < 0) {
		return -NAMI_ITS_ENODEV;
	}
	struct nami_its_ctrl *its = &g_its[its_idx];

	if (!its_ensure_dev_table_l2(its, device_id)) {
		return -NAMI_ITS_ENOMEM;
	}

	/* Pre-allocate an ITT buffer outside IRQ-disabled lock in case this DeviceID is new. */
	uint32_t max_ev = NAMI_ITS_MAX_DEV_EVENTS;
	uint8_t size_bits = 5u; /* 2^(5+1) = 64 events */
	if (its->id_bits < 6u) {
		size_bits = (uint8_t)(its->id_bits > 0u ? its->id_bits - 1u : 0u);
		max_ev = 1u << (size_bits + 1u);
	}
	if (count > max_ev) {
		return -NAMI_ITS_EINVAL;
	}
	size_t itt_bytes = (size_t)max_ev * (size_t)its->itt_entry_size;
	if (itt_bytes < PAGE_SIZE) {
		itt_bytes = PAGE_SIZE;
	}
	itt_bytes = (itt_bytes + PAGE_MASK) & ~(size_t)PAGE_MASK;

	vm_offset_t new_itt_va = 0;
	uint64_t new_itt_pa = 0;
	bool need_new_dev = false;

	bool ie = its_lock_irqsave();
	int dev_slot = its_find_dev_locked((uint32_t)its_idx, device_id);
	if (dev_slot < 0) {
		need_new_dev = true;
	}
	its_unlock_irqrestore(ie);

	if (need_new_dev) {
		if (!its_alloc_dma(itt_bytes, PAGE_SIZE, &new_itt_va, &new_itt_pa)) {
			return -NAMI_ITS_ENOMEM;
		}
	}

	ie = its_lock_irqsave();
	dev_slot = its_find_dev_locked((uint32_t)its_idx, device_id);
	bool mapped_new_dev = false;
	if (dev_slot < 0) {
		for (uint32_t i = 0; i < NAMI_ITS_MAX_DEVS; i++) {
			if (!g_its_devs[i].used) {
				dev_slot = (int)i;
				break;
			}
		}
		if (dev_slot < 0 || new_itt_va == 0) {
			its_unlock_irqrestore(ie);
			if (new_itt_va != 0) {
				kmem_free(kernel_map, new_itt_va, itt_bytes);
			}
			return dev_slot < 0 ? -NAMI_ITS_ENOSPC : -NAMI_ITS_ENOMEM;
		}
		g_its_devs[dev_slot].used = true;
		g_its_devs[dev_slot].its_idx = (uint32_t)its_idx;
		g_its_devs[dev_slot].dev_id = device_id;
		g_its_devs[dev_slot].itt_va = new_itt_va;
		g_its_devs[dev_slot].itt_pa = new_itt_pa;
		g_its_devs[dev_slot].itt_bytes = itt_bytes;
		g_its_devs[dev_slot].size_bits = size_bits;
		g_its_devs[dev_slot].event_bitmap = 0ULL;
		new_itt_va = 0; /* ownership transferred */
		mapped_new_dev = true;
	}

	struct nami_its_dev *dev = &g_its_devs[dev_slot];
	uint32_t base_ev = 0u;
	int rc = its_alloc_dev_events_locked(dev, count, &base_ev);
	if (rc != 0) {
		if (mapped_new_dev) {
			new_itt_va = dev->itt_va;
			itt_bytes = dev->itt_bytes;
			bzero(dev, sizeof(*dev));
		}
		its_unlock_irqrestore(ie);
		if (new_itt_va != 0) {
			kmem_free(kernel_map, new_itt_va, itt_bytes);
		}
		return rc;
	}

	uint32_t base_lpi = nami_its_lpi_alloc(g_lpi_bitmap, NAMI_ITS_MAX_LPIS, count, count);
	if (base_lpi == 0u) {
		uint64_t mask = (count == 64u) ? ~0ULL : (((1ULL << count) - 1ULL) << base_ev);
		dev->event_bitmap &= ~mask;
		if (mapped_new_dev) {
			new_itt_va = dev->itt_va;
			itt_bytes = dev->itt_bytes;
			bzero(dev, sizeof(*dev));
		}
		its_unlock_irqrestore(ie);
		if (new_itt_va != 0) {
			kmem_free(kernel_map, new_itt_va, itt_bytes);
		}
		return -NAMI_ITS_ENOSPC;
	}

	uint16_t icid = 0u; /* Target boot CPU / rdist 0 */
	uint64_t target = its_rd_target(its, icid);

	if (mapped_new_dev) {
		struct nami_its_cmd mcmds[2];
		nami_its_cmd_mapd(&mcmds[0], device_id, dev->itt_pa, dev->size_bits, true);
		nami_its_cmd_sync(&mcmds[1], target);
		rc = its_submit_cmds_locked(its, mcmds, 2u);
		if (rc != 0) {
			nami_its_lpi_free(g_lpi_bitmap, NAMI_ITS_MAX_LPIS, base_lpi, count);
			new_itt_va = dev->itt_va;
			itt_bytes = dev->itt_bytes;
			bzero(dev, sizeof(*dev));
			its_unlock_irqrestore(ie);
			kmem_free(kernel_map, new_itt_va, itt_bytes);
			return rc;
		}
	}

	uint8_t *prop_bytes = (uint8_t *)g_prop_va;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t lpi = base_lpi + i;
		uint32_t ev = base_ev + i;
		uint32_t slot_idx = lpi - NAMI_ITS_LPI_BASE;

		/* Leave LPI masked until nami_gic_its_msi_attach() installs a handler */
		prop_bytes[slot_idx] = NAMI_LPI_PROP_PRIO | NAMI_LPI_PROP_RES1;
		CleanPoC_DcacheRegion(g_prop_va + slot_idx, 1u);

		struct nami_lpi_slot *s = &g_lpi_slots[slot_idx];
		os_atomic_store(&s->fn, NULL, release);
		s->arg = NULL;
		s->its_idx = (uint32_t)its_idx;
		s->dev_id = device_id;
		s->event_id = ev;
		s->icid = icid;
		s->allocated = true;

		struct nami_its_cmd vcmds[3];
		nami_its_cmd_mapti(&vcmds[0], device_id, ev, lpi, icid);
		nami_its_cmd_inv(&vcmds[1], device_id, ev);
		nami_its_cmd_sync(&vcmds[2], target);
		rc = its_submit_cmds_locked(its, vcmds, 3u);
		if (rc != 0) {
			/* Roll back partial allocation */
			for (uint32_t j = 0; j < i; j++) {
				struct nami_its_cmd dcmds[2];
				nami_its_cmd_discard(&dcmds[0], device_id, base_ev + j);
				nami_its_cmd_sync(&dcmds[1], target);
				(void)its_submit_cmds_locked(its, dcmds, 2u);
				g_lpi_slots[(base_lpi + j) - NAMI_ITS_LPI_BASE].allocated = false;
			}
			s->allocated = false;
			nami_its_lpi_free(g_lpi_bitmap, NAMI_ITS_MAX_LPIS, base_lpi, count);
			uint64_t mask = (count == 64u) ? ~0ULL : (((1ULL << count) - 1ULL) << base_ev);
			dev->event_bitmap &= ~mask;
			if (dev->event_bitmap == 0ULL) {
				struct nami_its_cmd ucmds[2];
				nami_its_cmd_mapd(&ucmds[0], device_id, 0ULL, 0u, false);
				nami_its_cmd_sync(&ucmds[1], target);
				(void)its_submit_cmds_locked(its, ucmds, 2u);
				new_itt_va = dev->itt_va;
				itt_bytes = dev->itt_bytes;
				bzero(dev, sizeof(*dev));
			}
			its_unlock_irqrestore(ie);
			if (new_itt_va != 0) {
				kmem_free(kernel_map, new_itt_va, itt_bytes);
			}
			return rc;
		}

		out_msgs[i].doorbell_pa = its->phys_base + NAMI_ITS_TRANSLATER_OFF;
		out_msgs[i].data = ev;
		out_msgs[i].intid = lpi;
	}

	its_unlock_irqrestore(ie);
	if (new_itt_va != 0) {
		kmem_free(kernel_map, new_itt_va, itt_bytes);
	}
	return 0;
}

static void
its_set_lpi_enable_locked(struct nami_lpi_slot *s, uint32_t lpi, bool enable)
{
	uint32_t slot_idx = lpi - NAMI_ITS_LPI_BASE;
	uint8_t *prop_bytes = (uint8_t *)g_prop_va;
	uint8_t val = NAMI_LPI_PROP_PRIO | NAMI_LPI_PROP_RES1 | (enable ? NAMI_LPI_PROP_ENABLE : 0u);
	prop_bytes[slot_idx] = val;
	CleanPoC_DcacheRegion(g_prop_va + slot_idx, 1u);
	__builtin_arm_dsb(DSB_ISHST);

	struct nami_its_ctrl *its = &g_its[s->its_idx];
	uint64_t target = its_rd_target(its, s->icid);
	struct nami_its_cmd cmds[2];
	nami_its_cmd_inv(&cmds[0], s->dev_id, s->event_id);
	nami_its_cmd_sync(&cmds[1], target);
	(void)its_submit_cmds_locked(its, cmds, 2u);
}

int
nami_gic_its_msi_attach(uint32_t intid, void (*handler)(void *arg), void *arg)
{
	if (g_its_count == 0u) {
		return -NAMI_ITS_ENODEV;
	}
	if (handler == NULL || intid < NAMI_ITS_LPI_BASE ||
	    intid >= NAMI_ITS_LPI_BASE + NAMI_ITS_MAX_LPIS) {
		return -NAMI_ITS_EINVAL;
	}
	bool ie = its_lock_irqsave();
	struct nami_lpi_slot *s = &g_lpi_slots[intid - NAMI_ITS_LPI_BASE];
	if (!s->allocated) {
		its_unlock_irqrestore(ie);
		return -NAMI_ITS_EINVAL;
	}
	s->arg = arg;
	__builtin_arm_dmb(DMB_ISH);
	os_atomic_store(&s->fn, handler, release);
	its_set_lpi_enable_locked(s, intid, true);
	its_unlock_irqrestore(ie);
	return 0;
}

int
nami_gic_its_msi_detach(uint32_t intid)
{
	if (g_its_count == 0u) {
		return -NAMI_ITS_ENODEV;
	}
	if (intid < NAMI_ITS_LPI_BASE || intid >= NAMI_ITS_LPI_BASE + NAMI_ITS_MAX_LPIS) {
		return -NAMI_ITS_EINVAL;
	}
	bool ie = its_lock_irqsave();
	struct nami_lpi_slot *s = &g_lpi_slots[intid - NAMI_ITS_LPI_BASE];
	if (!s->allocated) {
		its_unlock_irqrestore(ie);
		return -NAMI_ITS_EINVAL;
	}
	its_set_lpi_enable_locked(s, intid, false);
	os_atomic_store(&s->fn, NULL, release);
	s->arg = NULL;
	its_unlock_irqrestore(ie);
	return 0;
}

void
nami_gic_its_msi_set_mask(uint32_t intid, bool masked)
{
	if (g_its_count == 0u || intid < NAMI_ITS_LPI_BASE ||
	    intid >= NAMI_ITS_LPI_BASE + NAMI_ITS_MAX_LPIS) {
		return;
	}
	bool ie = its_lock_irqsave();
	struct nami_lpi_slot *s = &g_lpi_slots[intid - NAMI_ITS_LPI_BASE];
	if (s->allocated) {
		its_set_lpi_enable_locked(s, intid, !masked);
	}
	its_unlock_irqrestore(ie);
}

void
nami_gic_its_free_msi(uint32_t its_phandle, uint32_t device_id,
    uint32_t count, const struct nami_its_msi_msg *msgs)
{
	if (count == 0u || msgs == NULL) {
		return;
	}
	int its_idx = its_find_ctrl(its_phandle);
	if (its_idx < 0) {
		return;
	}
	struct nami_its_ctrl *its = &g_its[its_idx];
	vm_offset_t free_itt_va = 0;
	size_t free_itt_bytes = 0;

	bool ie = its_lock_irqsave();
	int dev_slot = its_find_dev_locked((uint32_t)its_idx, device_id);
	struct nami_its_dev *dev = (dev_slot >= 0) ? &g_its_devs[dev_slot] : NULL;
	uint64_t target = its_rd_target(its, 0u);

	for (uint32_t i = 0; i < count; i++) {
		uint32_t lpi = msgs[i].intid;
		if (lpi < NAMI_ITS_LPI_BASE || lpi >= NAMI_ITS_LPI_BASE + NAMI_ITS_MAX_LPIS) {
			continue;
		}
		struct nami_lpi_slot *s = &g_lpi_slots[lpi - NAMI_ITS_LPI_BASE];
		if (!s->allocated || s->its_idx != (uint32_t)its_idx || s->dev_id != device_id) {
			continue;
		}
		its_set_lpi_enable_locked(s, lpi, false);
		os_atomic_store(&s->fn, NULL, release);
		s->arg = NULL;

		struct nami_its_cmd dcmds[2];
		nami_its_cmd_discard(&dcmds[0], device_id, s->event_id);
		nami_its_cmd_sync(&dcmds[1], its_rd_target(its, s->icid));
		(void)its_submit_cmds_locked(its, dcmds, 2u);

		if (dev != NULL && s->event_id < NAMI_ITS_MAX_DEV_EVENTS) {
			dev->event_bitmap &= ~(1ULL << s->event_id);
		}
		s->allocated = false;
		nami_its_lpi_free(g_lpi_bitmap, NAMI_ITS_MAX_LPIS, lpi, 1u);
	}

	if (dev != NULL && dev->event_bitmap == 0ULL) {
		struct nami_its_cmd ucmds[2];
		nami_its_cmd_mapd(&ucmds[0], device_id, 0ULL, 0u, false);
		nami_its_cmd_sync(&ucmds[1], target);
		(void)its_submit_cmds_locked(its, ucmds, 2u);
		free_itt_va = dev->itt_va;
		free_itt_bytes = dev->itt_bytes;
		bzero(dev, sizeof(*dev));
	}
	its_unlock_irqrestore(ie);

	if (free_itt_va != 0) {
		kmem_free(kernel_map, free_itt_va, free_itt_bytes);
	}
}

#endif /* KERNEL */
#endif /* !KERNEL || (ARM64_BOARD_CONFIG_NAMI && HAS_GIC_V3) */
