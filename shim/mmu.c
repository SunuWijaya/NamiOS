/*
 * EL1 stage-1 MMU with the 16K granule XNU uses (SYS-44: TGran16 probe +
 * dynamic IPS / >64 GiB PA support).
 *
 * When max PA <= 64 GiB:
 *   T0SZ=28 (36-bit VA) starts at level 2: one 16K table of 2048 x 32MB blocks
 *   covers 64GB, identity mapped (VA == PA).
 * When max PA > 64 GiB (e.g. 40-bit or 44-bit DRAM/MMIO on Tensor/Exynos/MTK):
 *   T0SZ=24 (40-bit) or T0SZ=20 (44-bit) starts at level 1: one 16K L1 table
 *   points to up to MAX_L2 64 GiB L2 tables covering active windows.
 *
 * Qualcomm XPUs fault on speculative reads of protected carve-outs (TZ,
 * hyp, modem...), so nothing is mapped cacheable except our own image:
 *   - default: Device-nGnRnE, execute-never (same as MMU off)
 *   - the 32MB block(s) holding the image get an L3 table: image pages are
 *     Normal write-back, the rest of the block stays Device
 *   - the runtime-discovered framebuffer block(s), if any, are Normal
 *     non-cacheable (write-combining)
 */
#include <stdint.h>
#include "mmu.h"

#ifndef HOST_TEST
#include "log.h"
#endif

#define PG_SHIFT	14
#define PG_SIZE		(1UL << PG_SHIFT)		/* 16K */
#define BLK_SHIFT	25
#define BLK_SIZE	(1UL << BLK_SHIFT)		/* 32MB level-2 block */
#define L1_SHIFT	36				/* 64GB per level-1 entry */
#define L1_SIZE		(1ULL << L1_SHIFT)
#define NENT		2048
#define MAX_L2		8				/* up to 8 x 64GB windows when >64GB */

#define ATTR_DEV	0	/* MAIR attr0 = 0x00 Device-nGnRnE */
#define ATTR_WB		1	/* MAIR attr1 = 0xff Normal WB RW-alloc */
#define ATTR_NC		2	/* MAIR attr2 = 0x44 Normal non-cacheable */
#define MAIR_VAL	0x44ff00UL

#define D_BLOCK		1UL
#define D_TABLE		3UL
#define D_PAGE		3UL
#define D_ATTR(i)	((uint64_t)(i) << 2)
#define D_SH_OUTER	(2UL << 8)
#define D_SH_INNER	(3UL << 8)
#define D_AF		(1UL << 10)
#define D_PXN		(1UL << 53)
#define D_UXN		(1UL << 54)

#define DEV_FLAGS	(D_ATTR(ATTR_DEV) | D_AF | D_PXN | D_UXN)
#define WB_FLAGS	(D_ATTR(ATTR_WB) | D_SH_INNER | D_AF | D_UXN)
#define NC_FLAGS	(D_ATTR(ATTR_NC) | D_SH_OUTER | D_AF | D_PXN | D_UXN)

/* TCR base: IRGN0/ORGN0=WBWA, SH0=inner, TG0=16K, EPD1=1, TG1=16K. */
#define TCR_MAKE(t0sz, ips_enc) \
	((uint64_t)(t0sz) | (1UL << 8) | (1UL << 10) | (3UL << 12) | (2UL << 14) | \
	 ((uint64_t)(t0sz) << 16) | (1UL << 23) | (1UL << 30) | ((uint64_t)(ips_enc) << 32))

#define SCTLR_M		(1UL << 0)
#define SCTLR_A		(1UL << 1)
#define SCTLR_C		(1UL << 2)
#define SCTLR_I		(1UL << 12)
#define SCTLR_WXN	(1UL << 19)

/*
 * Check ID_AA64MMFR0_EL1.TGran16 [23:20]:
 *   0x1 = 16 KiB granule supported
 *   0x2 = 16 KiB granule + 52-bit OA (FEAT_LPA2) supported
 *   0x0 / 0xf = not supported
 */
int mmu_tgran16_supported(uint64_t mmfr0)
{
	uint32_t tg16 = (uint32_t)((mmfr0 >> 20) & 0xfU);
	return (tg16 == 1U || tg16 == 2U) ? 1 : 0;
}

static uint32_t parange_to_bits(uint32_t parange)
{
	switch (parange) {
	case 0U: return 32U;
	case 1U: return 36U;
	case 2U: return 40U;
	case 3U: return 42U;
	case 4U: return 44U;
	case 5U: return 48U;
	case 6U: return 52U;
	default: return 36U;
	}
}

/*
 * Choose TCR_EL1.{T0SZ, IPS} from ID_AA64MMFR0_EL1.PARange and required `max_pa`.
 * Returns 0 on success, -3 if `max_pa` exceeds the CPU's physical address range.
 */
int mmu_select_tcr_params(uint64_t mmfr0, uint64_t max_pa,
			  uint32_t *out_t0sz, uint32_t *out_ips_enc, uint32_t *out_pa_bits)
{
	uint32_t parange = (uint32_t)(mmfr0 & 0xfU);
	uint32_t hw_bits = parange_to_bits(parange);
	uint32_t t0sz, ips_enc, pa_bits;

	if (max_pa <= (1ULL << 36)) {
		t0sz = 28U;	/* 36-bit VA (starts at L2) */
		if (parange == 0U) {
			if (max_pa > (1ULL << 32))
				return -3;
			ips_enc = 0U;
			pa_bits = 32U;
		} else {
			ips_enc = 1U;
			pa_bits = 36U;
		}
	} else if (max_pa <= (1ULL << 40)) {
		if (hw_bits < 40U)
			return -3;
		t0sz = 24U;	/* 40-bit VA (starts at L1) */
		ips_enc = 2U;
		pa_bits = 40U;
	} else if (max_pa <= (1ULL << 44)) {
		if (hw_bits < 44U)
			return -3;
		t0sz = 20U;	/* 44-bit VA (starts at L1) */
		ips_enc = 4U;
		pa_bits = 44U;
	} else {
		if (hw_bits < 48U)
			return -3;
		t0sz = 16U;	/* 48-bit VA (starts at L1) */
		ips_enc = 5U;
		pa_bits = 48U;
	}

	if (out_t0sz)
		*out_t0sz = t0sz;
	if (out_ips_enc)
		*out_ips_enc = ips_enc;
	if (out_pa_bits)
		*out_pa_bits = pa_bits;
	return 0;
}

#ifndef HOST_TEST

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " r : "=r"(_v)); _v; })
#define wsr(r, v) __asm__ volatile("msr " r ", %0" : : "r"((uint64_t)(v)))

extern char _head[], _end[];

/* Up to 1 L1 + MAX_L2 L2 + 2 L3 tables, plus 1 page slack to align to 16K at runtime. */
static uint64_t pt_pool[(1 + MAX_L2 + 2 + 1) * NENT] __attribute__((aligned(4096)));

static void dcache_inval_range(uintptr_t start, uintptr_t end)
{
	uint64_t line = 4UL << ((rsr("ctr_el0") >> 16) & 0xf);

	for (uintptr_t a = start & ~(line - 1); a < end; a += line)
		__asm__ volatile("dc ivac, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static void zero_table(uint64_t *t)
{
	for (int i = 0; i < NENT; i++)
		t[i] = 0;
}

static void fill_l2_window(uint64_t *l2, uint64_t win_idx, uint64_t max_blk_in_win)
{
	uint64_t base = win_idx << L1_SHIFT;
	if (max_blk_in_win > NENT)
		max_blk_in_win = NENT;
	zero_table(l2);
	for (uint64_t i = 0; i < max_blk_in_win; i++)
		l2[i] = (base + (i << BLK_SHIFT)) | DEV_FLAGS | D_BLOCK;
}

static uint64_t *l1_get_or_alloc_l2(uint64_t *l1, uint64_t win_idx, uintptr_t pool_base,
				    int *next_page, int *n_l2, uint64_t max_blk_in_win)
{
	if (win_idx >= NENT)
		return 0;
	if (l1[win_idx] & D_TABLE)
		return (uint64_t *)(uintptr_t)(l1[win_idx] & ~((uint64_t)PG_SIZE - 1ULL));
	if (*n_l2 >= MAX_L2)
		return 0;
	uint64_t *l2 = (uint64_t *)(pool_base + (uintptr_t)(*next_page) * PG_SIZE);
	(*next_page)++;
	(*n_l2)++;
	fill_l2_window(l2, win_idx, max_blk_in_win);
	l1[win_idx] = (uintptr_t)l2 | D_TABLE;
	return l2;
}

int mmu_enable_ex(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size, uint64_t max_pa)
{
	uintptr_t img_lo = (uintptr_t)_head & ~(PG_SIZE - 1);
	uintptr_t img_hi = ((uintptr_t)_end + PG_SIZE - 1) & ~(PG_SIZE - 1);
	uintptr_t pool = ((uintptr_t)pt_pool + PG_SIZE - 1) & ~(PG_SIZE - 1);
	uint64_t mmfr0 = rsr("id_aa64mmfr0_el1");
	uint32_t t0sz = 28U, ips_enc = 1U, pa_bits = 36U;
	int n_l2 = 0, n_l3 = 0;

	info->img_lo = img_lo;
	info->img_hi = img_hi;
	info->ttbr = pool;
	info->mmfr0 = mmfr0;
	info->tgran16_ok = mmu_tgran16_supported(mmfr0);
	info->n_l2 = 0;
	info->n_l3 = 0;

	if (!info->tgran16_ok) {
		log_printf("mmu: ERROR: CPU lacks 16 KiB granule (ID_AA64MMFR0_EL1=%lx TGran16=%lx)\n",
			   mmfr0, (mmfr0 >> 20) & 0xfUL);
		return -2;
	}
	if (((img_hi - 1) >> BLK_SHIFT) - (img_lo >> BLK_SHIFT) > 1)
		return -1;	/* only room for two L3 tables */

	/* Determine required identity-map ceiling (at least 8 GiB for low MMIO + RAM). */
	uint64_t req_max = (8ULL << 30);
	if (max_pa > req_max)
		req_max = max_pa;
	if ((uint64_t)img_hi > req_max)
		req_max = (uint64_t)img_hi;
	if (fb_base && fb_size && (uint64_t)fb_base + fb_size > req_max)
		req_max = (uint64_t)fb_base + fb_size;

	if (mmu_select_tcr_params(mmfr0, req_max, &t0sz, &ips_enc, &pa_bits) != 0) {
		log_printf("mmu: ERROR: max_pa %lx exceeds CPU PARange (mmfr0=%lx)\n", req_max, mmfr0);
		return -3;
	}
	uint64_t tcr_val = TCR_MAKE(t0sz, ips_enc);
	info->tcr = tcr_val;
	info->pa_bits = pa_bits;
	info->t0sz = t0sz;
	info->ips_enc = ips_enc;

	int next_page = 1;
	uint64_t *root = (uint64_t *)pool;

	if (t0sz == 28U) {
		/* <= 64 GiB: walk starts at L2 (one 16 KiB L2 table). */
		uint64_t max_blk = (req_max + BLK_SIZE - 1ULL) >> BLK_SHIFT;
		if (max_blk > NENT)
			max_blk = NENT;
		fill_l2_window(root, 0, max_blk);
		n_l2 = 1;

		if (fb_base && fb_size) {
			uint64_t b0 = (uint64_t)fb_base >> BLK_SHIFT;
			uint64_t b1 = ((uint64_t)fb_base + fb_size - 1ULL) >> BLK_SHIFT;
			for (uint64_t b = b0; b <= b1 && b < NENT; b++)
				root[b] = (b << BLK_SHIFT) | NC_FLAGS | D_BLOCK;
		}

		for (uint64_t blk = (uint64_t)img_lo >> BLK_SHIFT; blk <= ((uint64_t)img_hi - 1ULL) >> BLK_SHIFT; blk++) {
			uint64_t *l3 = (uint64_t *)(pool + (uintptr_t)next_page++ * PG_SIZE);
			n_l3++;
			uint64_t base = blk << BLK_SHIFT;
			for (int i = 0; i < NENT; i++) {
				uint64_t pa = base + ((uint64_t)i << PG_SHIFT);
				int ours = pa >= img_lo && pa < img_hi;
				l3[i] = pa | (ours ? WB_FLAGS : DEV_FLAGS) | D_PAGE;
			}
			root[blk] = (uintptr_t)l3 | D_TABLE;
		}
	} else {
		/* > 64 GiB: walk starts at L1; populate L2 tables for active 64 GiB windows. */
		zero_table(root);
		uint64_t top_win = (req_max - 1ULL) >> L1_SHIFT;
		/* Always map window 0 (low MMIO/RAM) and each window covering [0..req_max) up to MAX_L2. */
		if (!l1_get_or_alloc_l2(root, 0, pool, &next_page, &n_l2, NENT))
			return -4;
		if (top_win > 0 && top_win < MAX_L2) {
			for (uint64_t w = 1; w <= top_win; w++) {
				uint64_t blks = (w == top_win)
					? (((req_max - (w << L1_SHIFT)) + BLK_SIZE - 1ULL) >> BLK_SHIFT)
					: NENT;
				if (!l1_get_or_alloc_l2(root, w, pool, &next_page, &n_l2, blks))
					return -4;
			}
		} else if (top_win >= MAX_L2) {
			/* Sparse high PA: map window containing top_win, image, and fb. */
			if (!l1_get_or_alloc_l2(root, top_win, pool, &next_page, &n_l2, NENT))
				return -4;
		}

		if (fb_base && fb_size) {
			uint64_t b0 = (uint64_t)fb_base >> BLK_SHIFT;
			uint64_t b1 = ((uint64_t)fb_base + fb_size - 1ULL) >> BLK_SHIFT;
			for (uint64_t b = b0; b <= b1; b++) {
				uint64_t w = b / NENT;
				uint64_t idx = b % NENT;
				uint64_t *l2 = l1_get_or_alloc_l2(root, w, pool, &next_page, &n_l2, NENT);
				if (!l2)
					return -4;
				l2[idx] = (b << BLK_SHIFT) | NC_FLAGS | D_BLOCK;
			}
		}

		for (uint64_t blk = (uint64_t)img_lo >> BLK_SHIFT; blk <= ((uint64_t)img_hi - 1ULL) >> BLK_SHIFT; blk++) {
			uint64_t w = blk / NENT;
			uint64_t idx = blk % NENT;
			uint64_t *l2 = l1_get_or_alloc_l2(root, w, pool, &next_page, &n_l2, NENT);
			if (!l2)
				return -4;
			uint64_t *l3 = (uint64_t *)(pool + (uintptr_t)next_page++ * PG_SIZE);
			n_l3++;
			uint64_t base = blk << BLK_SHIFT;
			for (int i = 0; i < NENT; i++) {
				uint64_t pa = base + ((uint64_t)i << PG_SHIFT);
				int ours = pa >= img_lo && pa < img_hi;
				l3[i] = pa | (ours ? WB_FLAGS : DEV_FLAGS) | D_PAGE;
			}
			l2[idx] = (uintptr_t)l3 | D_TABLE;
		}
	}

	info->n_l2 = n_l2;
	info->n_l3 = n_l3;

	/* Image lines may be stale in the cache from bootloader; we wrote memory directly. */
	dcache_inval_range(img_lo, img_hi);
	__asm__ volatile("ic iallu; dsb sy; isb" ::: "memory");

	wsr("mair_el1", MAIR_VAL);
	wsr("tcr_el1", tcr_val);
	wsr("ttbr0_el1", pool);
	__asm__ volatile("isb; tlbi vmalle1; dsb nsh; isb" ::: "memory");

	uint64_t sctlr = rsr("sctlr_el1");
	info->sctlr_before = sctlr;
	sctlr &= ~(SCTLR_A | SCTLR_WXN);
	sctlr |= SCTLR_M | SCTLR_C | SCTLR_I;
	wsr("sctlr_el1", sctlr);
	__asm__ volatile("isb" ::: "memory");
	info->sctlr_after = rsr("sctlr_el1");
	return 0;
}

int mmu_enable(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size)
{
	return mmu_enable_ex(info, fb_base, fb_size, 0);
}

/* Translate a VA with AT S1E1R; returns PAR_EL1. */
uint64_t mmu_probe(uintptr_t va)
{
	__asm__ volatile("at s1e1r, %0; isb" : : "r"(va) : "memory");
	return rsr("par_el1");
}

#endif /* !HOST_TEST */
