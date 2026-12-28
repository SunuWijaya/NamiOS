/*
 * RAM log rescue (SYS-51: FDT /reserved-memory + /memreserve/-aware allocator).
 *
 * XNU keeps its console in a 4 MiB ring in its BSS (core/nami_log.c) and
 * mirrors it uncached to `mirror_pa`; a crash or hang that resets the device
 * preserves DRAM across warm resets, so the shim arms a mailbox at `mailbox_pa`
 * before jumping to XNU and rescues the previous boot's tail to UFS on the
 * next boot.
 *
 * Placement algorithm:
 *   1. Normalize (sort + coalesce) FDT /memory banks.
 *   2. Subtract every FDT /reserved-memory fixed `reg` region, every FDT
 *      /memreserve/ block, XNU's managed DRAM + pram (when a payload is
 *      present), runtime shim/DTB/initrd exclusions, and a 4 MiB top-of-RAM
 *      guard below the highest DRAM address.
 *   3. Select the highest safe non-overlapping aligned region:
 *      - Pass 1 (canonical 2 MiB-aligned 10 MiB top window): mirror at
 *        align_down(hi, 2M) - 10 MiB, mailbox at mirror + 6 MiB. On Pixel 5
 *        (RAM top 0x280000000, top guard 4 MiB -> hi 0x27fc00000, XNU ends
 *        0x27ec00000, pram 0x27f000000..0x27f080000), this lands on the exact
 *        historical addresses mirror=0x27f200000 and mailbox=0x27f800000 for
 *        both XNU boots and probe-only boots.
 *      - Pass 2 (compact combined window, 4 MiB + 32 KiB): fits tight gaps
 *        below top-of-DRAM TZ/modem carveouts (2 MiB aligned when possible,
 *        else 16 KiB aligned).
 *      - Pass 3 (split placement): places mirror (4 MiB + 16 KiB) and mailbox
 *        (4 KiB) in separate free fragments if no single fragment fits both.
 *      - Otherwise disables ramlog cleanly (mirror=0, mailbox=0).
 *   4. Patches the chosen addresses into the ADT (/chosen/nami-board and
 *      /chosen/memory-map) so XNU never has to re-guess them.
 */
#include "adt.h"
#include "ramlog.h"

#ifndef HOST_TEST
#include "log.h"
#include "ufs.h"
#include "util.h"
#else
#define log_printf(...) ((void)0)
#endif

#define RING_SIZE		((uint32_t)RAMLOG_RING_SIZE)
#define MIRROR_SIZE		RAMLOG_MIRROR_SIZE
#define MAILBOX_SIZE		RAMLOG_MAILBOX_SIZE
#define ALIGN_2M		0x200000ULL
#define ALIGN_16K		0x4000ULL

/* Canonical 10 MiB top window (matching Pixel 5: mirror=top-14M, mailbox=top-8M, guard=4M). */
#define TOP_GUARD_BYTES		0x0400000ULL
#define CANON_WINDOW_SIZE	0x0a00000ULL
#define CANON_MAILBOX_GAP	0x0600000ULL

/* Compact fallback: 4 MiB + 16 KiB mirror slot + 16 KiB mailbox slot = 4 MiB + 32 KiB. */
#define COMPACT_MIRROR_SPAN	0x0404000ULL
#define COMPACT_TOTAL_SIZE	0x0408000ULL

/* Panic log (pram) sits at xnu_end + 4 MiB, 512 KiB (tools/mkadt.py). */
#define PRAM_OFF_ABOVE_XNU	0x0400000ULL
#define PRAM_SIZE		0x0080000ULL

#define MAX_FREE_INTERVALS	256

struct mem_interval {
	uint64_t base;
	uint64_t end;
};

static int ramlog_enabled;
static uint64_t mirror_pa, mailbox_pa;
static uint64_t valid_lo, valid_hi;
static struct fdt_mem_region saved_mem[FDT_MAX_MEM_REGIONS];
static int saved_n_mem;

static void sort_and_coalesce(struct mem_interval *segs, int *n_segs)
{
	int n = *n_segs;
	/* Insertion sort by base ascending (small array, zero recursion). */
	for (int i = 1; i < n; i++) {
		struct mem_interval key = segs[i];
		int j = i - 1;
		while (j >= 0 && (segs[j].base > key.base ||
				  (segs[j].base == key.base && segs[j].end > key.end))) {
			segs[j + 1] = segs[j];
			j--;
		}
		segs[j + 1] = key;
	}
	int out = 0;
	for (int i = 0; i < n; i++) {
		if (segs[i].end <= segs[i].base)
			continue;
		if (out > 0 && segs[i].base <= segs[out - 1].end) {
			if (segs[i].end > segs[out - 1].end)
				segs[out - 1].end = segs[i].end;
		} else {
			segs[out++] = segs[i];
		}
	}
	*n_segs = out;
}

static void subtract_interval(struct mem_interval *segs, int *n_segs,
			      uint64_t excl_base, uint64_t excl_end)
{
	if (excl_end <= excl_base)
		return;
	int n = *n_segs;
	int i = 0;
	while (i < n) {
		uint64_t a = segs[i].base;
		uint64_t b = segs[i].end;
		if (excl_end <= a || excl_base >= b) {
			i++;
			continue;
		}
		if (excl_base <= a && excl_end >= b) {
			/* Fully covered: drop segs[i]. */
			for (int k = i; k + 1 < n; k++)
				segs[k] = segs[k + 1];
			n--;
			continue;
		}
		if (excl_base <= a) {
			/* Left trim. */
			segs[i].base = excl_end;
			i++;
			continue;
		}
		if (excl_end >= b) {
			/* Right trim. */
			segs[i].end = excl_base;
			i++;
			continue;
		}
		/* Middle split into [a, excl_base) and [excl_end, b). */
		segs[i].end = excl_base;
		if (n < MAX_FREE_INTERVALS) {
			for (int k = n; k > i + 1; k--)
				segs[k] = segs[k - 1];
			segs[i + 1].base = excl_end;
			segs[i + 1].end = b;
			n++;
			i += 2;
		} else {
			/* Table full: keep whichever half is larger (prefer higher half on tie). */
			if (b - excl_end >= excl_base - a) {
				segs[i].base = excl_end;
				segs[i].end = b;
			}
			i++;
		}
	}
	*n_segs = n;
}

static void subtract_regions(struct mem_interval *segs, int *n_segs,
			     const struct fdt_mem_region *r, int count)
{
	if (!r || count <= 0)
		return;
	for (int i = 0; i < count; i++) {
		uint64_t base = r[i].base;
		uint64_t size = r[i].size;
		if (size == 0)
			continue;
		uint64_t end = base + size;
		if (end < base)
			end = ~0ULL;
		subtract_interval(segs, n_segs, base, end);
	}
}

int ramlog_select_regions(const struct fdt_mem_region *mem, int n_mem,
			  const struct fdt_mem_region *rsv, int n_rsv,
			  const struct fdt_mem_region *extra_excl, int n_extra,
			  uint64_t xnu_base, uint64_t xnu_size,
			  struct ramlog_placement *out)
{
	if (out) {
		out->enabled = 0;
		out->mirror_pa = 0;
		out->mailbox_pa = 0;
	}
	if (!mem || n_mem <= 0)
		return 0;

	struct mem_interval free_segs[MAX_FREE_INTERVALS];
	int n_free = 0;

	for (int i = 0; i < n_mem && n_free < MAX_FREE_INTERVALS; i++) {
		if (mem[i].size == 0)
			continue;
		uint64_t end = mem[i].base + mem[i].size;
		if (end <= mem[i].base)
			continue;
		free_segs[n_free].base = mem[i].base;
		free_segs[n_free].end = end;
		n_free++;
	}
	if (n_free == 0)
		return 0;

	sort_and_coalesce(free_segs, &n_free);
	if (n_free == 0)
		return 0;

	uint64_t ram_top = free_segs[n_free - 1].end;

	/* Subtract FDT /reserved-memory + /memreserve/ blocks. */
	subtract_regions(free_segs, &n_free, rsv, n_rsv);
	/* Subtract optional runtime exclusions (shim image, live DTB, initrd). */
	subtract_regions(free_segs, &n_free, extra_excl, n_extra);
	/* Subtract XNU managed DRAM + pram (when payload is present). */
	if (xnu_size != 0 && xnu_base + xnu_size > xnu_base) {
		uint64_t xnu_end = xnu_base + xnu_size;
		subtract_interval(free_segs, &n_free, xnu_base, xnu_end);
		if (xnu_end + PRAM_OFF_ABOVE_XNU > xnu_end &&
		    xnu_end + PRAM_OFF_ABOVE_XNU + PRAM_SIZE > xnu_end + PRAM_OFF_ABOVE_XNU) {
			subtract_interval(free_segs, &n_free,
					  xnu_end + PRAM_OFF_ABOVE_XNU,
					  xnu_end + PRAM_OFF_ABOVE_XNU + PRAM_SIZE);
		}
	}
	/* Subtract top-of-RAM guard (never touch top 4 MiB of physical DRAM). */
	if (ram_top > TOP_GUARD_BYTES)
		subtract_interval(free_segs, &n_free, ram_top - TOP_GUARD_BYTES, ram_top);

	if (n_free == 0)
		return 0;

	/* Pass 1: Canonical 2 MiB-aligned 10 MiB window from highest safe region down. */
	for (int i = n_free - 1; i >= 0; i--) {
		uint64_t lo = free_segs[i].base;
		uint64_t hi = free_segs[i].end;
		uint64_t top_2m = hi & ~(ALIGN_2M - 1ULL);
		if (top_2m < CANON_WINDOW_SIZE)
			continue;
		uint64_t mir = top_2m - CANON_WINDOW_SIZE;
		uint64_t mb = mir + CANON_MAILBOX_GAP;
		if (mir != 0 && mir >= lo && mb + MAILBOX_SIZE <= hi) {
			if (out) {
				out->enabled = 1;
				out->mirror_pa = mir;
				out->mailbox_pa = mb;
			}
			return 1;
		}
	}

	/* Pass 2: Compact combined window (4 MiB + 32 KiB) in highest fitting region. */
	for (int i = n_free - 1; i >= 0; i--) {
		uint64_t lo = free_segs[i].base;
		uint64_t hi = free_segs[i].end;
		if (hi < COMPACT_TOTAL_SIZE || hi - lo < COMPACT_TOTAL_SIZE)
			continue;
		/* Prefer 2 MiB-aligned mirror if it fits in [lo, hi). */
		uint64_t mir_2m = (hi - COMPACT_TOTAL_SIZE) & ~(ALIGN_2M - 1ULL);
		if (mir_2m != 0 && mir_2m >= lo && mir_2m + COMPACT_TOTAL_SIZE <= hi) {
			if (out) {
				out->enabled = 1;
				out->mirror_pa = mir_2m;
				out->mailbox_pa = mir_2m + COMPACT_MIRROR_SPAN;
			}
			return 1;
		}
		/* Else 16 KiB-aligned from top of free region. */
		uint64_t end_16k = hi & ~(ALIGN_16K - 1ULL);
		if (end_16k >= COMPACT_TOTAL_SIZE && end_16k - COMPACT_TOTAL_SIZE >= lo) {
			uint64_t mir = end_16k - COMPACT_TOTAL_SIZE;
			if (mir != 0) {
				if (out) {
					out->enabled = 1;
					out->mirror_pa = mir;
					out->mailbox_pa = mir + COMPACT_MIRROR_SPAN;
				}
				return 1;
			}
		}
	}

	/* Pass 3: Split placement across fragmented banks (mirror in one, mailbox in another). */
	uint64_t split_mir = 0;
	for (int i = n_free - 1; i >= 0; i--) {
		uint64_t lo = free_segs[i].base;
		uint64_t hi = free_segs[i].end;
		uint64_t end_16k = hi & ~(ALIGN_16K - 1ULL);
		if (end_16k >= COMPACT_MIRROR_SPAN && end_16k - COMPACT_MIRROR_SPAN >= lo) {
			uint64_t cand = end_16k - COMPACT_MIRROR_SPAN;
			if (cand != 0) {
				split_mir = cand;
				break;
			}
		}
	}
	if (split_mir != 0) {
		subtract_interval(free_segs, &n_free, split_mir, split_mir + COMPACT_MIRROR_SPAN);
		for (int i = n_free - 1; i >= 0; i--) {
			uint64_t lo = free_segs[i].base;
			uint64_t hi = free_segs[i].end;
			uint64_t end_16k = hi & ~(ALIGN_16K - 1ULL);
			if (end_16k >= ALIGN_16K && end_16k - ALIGN_16K >= lo) {
				uint64_t mb = end_16k - ALIGN_16K;
				if (mb != 0 && mb + MAILBOX_SIZE <= hi) {
					if (out) {
						out->enabled = 1;
						out->mirror_pa = split_mir;
						out->mailbox_pa = mb;
					}
					return 1;
				}
			}
		}
	}

	return 0;
}

int ramlog_init(const struct fdt_mem_region *mem, int n_mem,
		const struct fdt_mem_region *rsv, int n_rsv,
		const struct fdt_mem_region *extra_excl, int n_extra,
		uint64_t xnu_base, uint64_t xnu_size)
{
	ramlog_enabled = 0;
	mirror_pa = 0;
	mailbox_pa = 0;
	valid_lo = 0;
	valid_hi = 0;
	saved_n_mem = 0;

	if (!mem || n_mem <= 0) {
		log_printf("ramlog: no FDT /memory ranges, skipped\n");
		return 0;
	}
	int copy_n = n_mem < FDT_MAX_MEM_REGIONS ? n_mem : FDT_MAX_MEM_REGIONS;
	for (int i = 0; i < copy_n; i++)
		saved_mem[i] = mem[i];
	saved_n_mem = copy_n;

	if (xnu_size != 0 && xnu_base + xnu_size > xnu_base) {
		valid_lo = xnu_base;
		valid_hi = xnu_base + xnu_size;
	}

	struct ramlog_placement pl;
	if (!ramlog_select_regions(mem, n_mem, rsv, n_rsv, extra_excl, n_extra,
				   xnu_base, xnu_size, &pl)) {
		log_printf("ramlog: no safe region in FDT /memory (excluded %d reserved), disabled\n",
			   n_rsv);
		return 0;
	}

	mirror_pa = pl.mirror_pa;
	mailbox_pa = pl.mailbox_pa;
	ramlog_enabled = 1;
	log_printf("ramlog: mirror %lx mailbox %lx (excluded %d reserved)\n",
		   mirror_pa, mailbox_pa, n_rsv);
	return 1;
}

uint64_t ramlog_mirror_pa(void)
{
	return ramlog_enabled ? mirror_pa : 0ULL;
}

uint64_t ramlog_mailbox_pa(void)
{
	return ramlog_enabled ? mailbox_pa : 0ULL;
}

static void encode_le64(uint8_t *dst, uint64_t v)
{
	for (int i = 0; i < 8; i++)
		dst[i] = (uint8_t)((v >> (8 * i)) & 0xffU);
}

int ramlog_patch_adt(uintptr_t adt, uint32_t *adt_size, uint32_t max_size)
{
	if (!adt || !adt_size)
		return 0;
	uint64_t mir = ramlog_enabled ? mirror_pa : 0ULL;
	uint64_t mb = ramlog_enabled ? mailbox_pa : 0ULL;
	uint8_t b_mir[8], b_mb[8];
	encode_le64(b_mir, mir);
	encode_le64(b_mb, mb);

	int ok = 1;
	if (!adt_set_chosen_child_prop(adt, adt_size, max_size, "nami-board", "klog_mirror", b_mir, 8U))
		ok = 0;
	if (!adt_set_chosen_child_prop(adt, adt_size, max_size, "nami-board", "ramlog-mailbox", b_mb, 8U))
		ok = 0;
	if (ramlog_enabled) {
		uint8_t mm_mir[16], mm_mb[16];
		encode_le64(mm_mir, mir);
		encode_le64(mm_mir + 8, MIRROR_SIZE);
		encode_le64(mm_mb, mb);
		encode_le64(mm_mb + 8, MAILBOX_SIZE);
		if (!adt_set_chosen_child_prop(adt, adt_size, max_size, "memory-map",
					       "NamiRamlogMirror", mm_mir, 16U))
			ok = 0;
		if (!adt_set_chosen_child_prop(adt, adt_size, max_size, "memory-map",
					       "NamiRamlogMailbox", mm_mb, 16U))
			ok = 0;
	}
	return ok;
}

#ifndef HOST_TEST

#define RESCUE_DATA	((UFS_RESCUE_BLOCKS - 1) * 4096u)

struct mailbox {
	char magic[8];			/* "SWEETRAM" */
	uint64_t ring_pa, total_pa, ring_size;
};

static uint8_t rescue_buf[16 * 4096];	/* written in 16-block chunks */

static int in_mem_regions(const struct fdt_mem_region *mem, int n_mem, uint64_t addr, uint64_t len)
{
	if (len == 0 || addr + len < addr)
		return 0;
	for (int i = 0; i < n_mem; i++) {
		uint64_t r0 = mem[i].base;
		uint64_t r1 = r0 + mem[i].size;
		if (r1 < r0)
			continue;
		if (addr >= r0 && addr + len <= r1)
			return 1;
	}
	return 0;
}

static int ring_ptr_valid(uint64_t addr, uint64_t len)
{
	if ((addr & 7ULL) || addr + len < addr)
		return 0;
	if (valid_hi > valid_lo)
		return addr >= valid_lo && addr + len <= valid_hi;
	return in_mem_regions(saved_mem, saved_n_mem, addr, len);
}

static int magic_ok(const volatile char *m, const char *want)
{
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

void ramlog_arm(uint64_t ring_pa, uint64_t total_pa)
{
	if (!ramlog_enabled || !mailbox_pa)
		return;
	volatile struct mailbox *mb = (volatile struct mailbox *)(uintptr_t)mailbox_pa;
	mb->ring_pa = ring_pa;
	mb->total_pa = total_pa;
	mb->ring_size = RING_SIZE;
	const char *m = "SWEETRAM";
	for (int i = 0; i < 8; i++)
		mb->magic[i] = m[i];
	__asm__ volatile("dsb sy" ::: "memory");
	log_printf("ramlog: armed @%lx, ring %lx total %lx\n", mailbox_pa, ring_pa, total_pa);
}

static int rescue_from(uint64_t ring, uint64_t total, const char *what);

void ramlog_rescue(void)
{
	if (!ramlog_enabled || !mirror_pa || !mailbox_pa)
		return;
	volatile char *mh = (volatile char *)(uintptr_t)mirror_pa;
	if ((magic_ok(mh, "SWEETMIR") || magic_ok(mh, "NAMIMIR\0")) &&
	    *(volatile uint32_t *)(uintptr_t)(mirror_pa + 16) == RING_SIZE) {
		uint64_t total = *(volatile uint64_t *)(uintptr_t)(mirror_pa + 8);
		mh[0] = 0;
		rescue_from(mirror_pa + 0x1000, total, "uncached mirror");
		return;
	}
	volatile struct mailbox *mb = (volatile struct mailbox *)(uintptr_t)mailbox_pa;
	if (!magic_ok(mb->magic, "SWEETRAM") && !magic_ok(mb->magic, "NAMIRAM\0")) {
		log_printf("ramlog: no mailbox\n");
		return;
	}
	uint64_t ring = mb->ring_pa, totp = mb->total_pa;
	mb->magic[0] = 0;	/* one rescue per kernel run */
	if (mb->ring_size != RING_SIZE || !ring_ptr_valid(ring, RING_SIZE) ||
	    !ring_ptr_valid(totp, sizeof(uint64_t))) {
		log_printf("ramlog: bad mailbox ring %lx total %lx\n", ring, totp);
		return;
	}
	rescue_from(ring, *(volatile uint64_t *)(uintptr_t)totp,
		    "cached ring (stale where caches were dirty)");
}

static int rescue_from(uint64_t ring, uint64_t total, const char *what)
{
	uint32_t n = total < RESCUE_DATA ? (uint32_t)total : RESCUE_DATA;
	uint64_t start = total - n;
	/* Block 0: header "SWEETRSC", u64 total, u32 bytes; then the bytes. */
	uint32_t blocks = 1 + (n + 4095) / 4096;
	for (uint32_t b = 0; b < blocks; b += 16) {
		uint32_t c = blocks - b < 16 ? blocks - b : 16;
		for (uint32_t i = 0; i < c * 4096; i++) {
			uint64_t at = (uint64_t)b * 4096 + i;	/* byte offset in the rescue area */
			uint8_t v = 0;
			if (at >= 4096 && at - 4096 < n)
				v = *(volatile uint8_t *)(uintptr_t)(ring + (start + at - 4096) % RING_SIZE);
			rescue_buf[i] = v;
		}
		if (b == 0) {
			const char *m = "SWEETRSC";
			for (int i = 0; i < 8; i++)
				rescue_buf[i] = (uint8_t)m[i];
			for (int i = 0; i < 8; i++)
				rescue_buf[8 + i] = (uint8_t)(total >> (8 * i));
			for (int i = 0; i < 4; i++)
				rescue_buf[16 + i] = (uint8_t)(n >> (8 * i));
		}
		if (ufs_rescue_write(b, c, rescue_buf)) {
			log_printf("ramlog: rescue write failed\n");
			return -1;
		}
	}
	log_printf("ramlog: rescued %u bytes of %lu from the previous kernel (%s)\n", n, total, what);
	return 0;
}
#endif /* !HOST_TEST */
