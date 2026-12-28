/*
 * Milestone 4: act as iBoot for xnu.
 *
 * mkpayload.py already resolved the kernel's chained fixups and built the
 * ADT, so this only has to: find the payload in the ABL ramdisk (after the
 * vendor_boot ramdisk on redfin), copy the
 * segments to phys_base + (vmaddr - virt_base), place the ADT and
 * boot_args behind the kernel, and jump to the entry point with the MMU
 * and caches off, x0 = boot_args (physical).
 */
#include <stdint.h>
#include "copy.h"
#include "fdt.h"
#include "loader.h"
#include "ramlog.h"
#include "log.h"
#include "util.h"

#define BOOT_LINE_LENGTH	608
#define PAGE_16K		0x4000UL

struct payload_seg {
	uint64_t vmaddr, vmsize, file_off, file_size;
};

struct payload {
	char magic[8];
	uint32_t version, nsegs;
	uint64_t virt_base, entry_va, adt_off, adt_size, kernel_end;
	uint64_t phys_base, mem_size;
	char cmdline[BOOT_LINE_LENGTH];
	struct payload_seg segs[];
};

/* pexpert/pexpert/arm64/boot.h, Revision/Version 2 */
struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_args {
	uint16_t Revision, Version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};

_Static_assert(__builtin_offsetof(struct payload, segs) == 0x2a8, "payload header layout");
_Static_assert(__builtin_offsetof(struct boot_args, Video) == 40, "boot_args layout");
_Static_assert(__builtin_offsetof(struct boot_args, CommandLine) == 108, "boot_args layout");
_Static_assert(sizeof(struct boot_args) == 736, "boot_args layout");

#define MAX_SEGS	32
#define BOOTFLAG_QUIET	(1UL << 40)	/* kBootFlagsSweetQuiet, pexpert/arm64/boot.h */

/*
 * The shim's log for XNU (bsd/dev/nami/core/nami_shimlog.c): the last SHIMLOG_SIZE bytes
 * below topOfKernelData, which XNU never gives to the VM. A kernel that does not
 * know it wastes 64 KB; a kernel booted by an older shim finds no magic there.
 */
#define SHIMLOG_SIZE	0x10000UL
struct shimlog {
	char magic[8];			/* "SWEETSHL" / "NAMISHL\0" */
	uint32_t version, len;		/* 1; bytes of text that follow */
	uint64_t t_enter, t_jump;	/* cntpct */
	char text[];
};
_Static_assert(sizeof(struct shimlog) == 32, "bsd/dev/nami/core/nami_shimlog.c layout");

/*
 * ABL's live Linux FDT handed to XNU (bsd/dev/nami/core/nami_fdt.{c,h}): copied right
 * behind boot_args (page-aligned), with this 32-byte trailer placed immediately below
 * shimlog (topOfKernelData - SHIMLOG_SIZE - 32). Leaves boot_args and SWEETSHL intact.
 */
#define NAMI_FDT_MAX_SIZE	(2UL * 1024UL * 1024UL)
struct nami_fdt_handoff {
	char magic[8];			/* "NAMIFDT\0" */
	uint32_t version, fdt_size;	/* 1; totalsize */
	uint64_t fdt_pa, orig_fdt_pa;	/* copied PA; original ABL x0 PA */
};
_Static_assert(sizeof(struct nami_fdt_handoff) == 32, "bsd/dev/nami/core/nami_fdt.h layout");

static int magic_ok(const volatile char *m, const char *want)
{
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

typedef void (*xnu_entry_t)(uint64_t boot_args_pa);

/*
 * Android boot image v3/v4: the bootloader loads vendor_boot's ramdisk first,
 * appends boot/init_boot's ramdisk right after it (with no alignment guarantee),
 * and on v4 may append bootconfig (up to several KiB) at the very end.
 * mkpayload.py ends the payload with "SWEETEND"/"NAMIEND" + u64 payload size,
 * so searching backwards from initrd-end across TRAILER_SLACK finds it in O(1)
 * even with trailing v4 bootconfig or alignment padding.
 */
#define TRAILER_SLACK	65536	/* handles ABL rounding + Android v4 bootconfig trailer */

static uintptr_t found_pa;

static int is_payload_magic(const volatile char *m)
{
	char c = m[0];
	return (c == 'S' && magic_ok(m, "SWEETXNU")) ||
	       (c == 'N' && magic_ok(m, "NAMIXNU\0"));
}

static int is_trailer_magic(const volatile char *m)
{
	char c = m[0];
	return (c == 'S' && magic_ok(m, "SWEETEND")) ||
	       (c == 'N' && magic_ok(m, "NAMIEND\0"));
}

static uintptr_t find_by_trailer(uint64_t rd_start, uint64_t rd_end)
{
	for (uintptr_t a = rd_end - 16; a >= rd_start && rd_end - a <= TRAILER_SLACK; a--) {
		if (!is_trailer_magic((const volatile char *)a))
			continue;
		uint64_t size = 0;
		for (int i = 7; i >= 0; i--)
			size = size << 8 | *(volatile const uint8_t *)(a + 8 + i);
		if (size < 16 || size > a + 16 - rd_start)
			return 0;
		uintptr_t start = a + 16 - size;
		return is_payload_magic((const volatile char *)start) ? start : 0;
	}
	return 0;
}

static uintptr_t find_payload(uintptr_t dtb)
{
	uint64_t rd_start, rd_end;

	if (found_pa)
		return found_pa;
	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end) || rd_end <= rd_start + 16)
		return 0;
	found_pa = find_by_trailer(rd_start, rd_end);
	int scanned = !found_pa;
	for (uintptr_t a = rd_start; !found_pa && a + 8 <= rd_end; a++)
		if (is_payload_magic((const volatile char *)a))
			found_pa = a;
	log_printf("loader: payload at %lx (initrd +%lx) by %s, at %lu ms\n", found_pa,
		   found_pa ? found_pa - rd_start : 0, scanned ? "scan" : "trailer", ms_now());
	return found_pa;
}

int loader_has_payload(uintptr_t dtb)
{
	return find_payload(dtb) != 0;
}

int loader_peek_memory(uintptr_t dtb, uint64_t *phys_base, uint64_t *mem_size)
{
	uintptr_t pa = find_payload(dtb);
	if (!pa)
		return 0;
	static uint64_t hdr[(sizeof(struct payload) + 15) / 16 * 2] __attribute__((aligned(16)));
	copy_wide((uintptr_t)hdr, pa, sizeof(hdr));
	const struct payload *p = (const struct payload *)hdr;
	if (p->version != 1 || p->nsegs > MAX_SEGS || !p->mem_size)
		return 0;
	if (phys_base)
		*phys_base = p->phys_base;
	if (mem_size)
		*mem_size = p->mem_size;
	return 1;
}

int loader_peek_adt(uintptr_t dtb, uintptr_t *adt_pa, uint32_t *adt_size)
{
	uint64_t rd_start = 0, rd_end = 0;
	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end))
		return 0;
	uintptr_t pa = find_payload(dtb);
	if (!pa || pa < rd_start || pa >= rd_end)
		return 0;
	static uint64_t hdr[(sizeof(struct payload) + 15) / 16 * 2] __attribute__((aligned(16)));
	copy_wide((uintptr_t)hdr, pa, sizeof(hdr));
	const struct payload *p = (const struct payload *)hdr;
	if (p->version != 1 || p->nsegs > MAX_SEGS || p->adt_size < 8 ||
	    p->adt_size > (4ULL << 20) || p->adt_off > rd_end - pa ||
	    p->adt_size > (rd_end - pa) - p->adt_off)
		return 0;
	if (adt_pa)
		*adt_pa = pa + (uintptr_t)p->adt_off;
	if (adt_size)
		*adt_size = (uint32_t)p->adt_size;
	return 1;
}

/* Last, so that the log is complete; its newest part when it does not fit. */
static void shimlog_hand_over(uintptr_t at)
{
	volatile struct shimlog *h = (volatile struct shimlog *)at;
	uint32_t room = SHIMLOG_SIZE - sizeof(*h) - 16, len = log_len < room ? log_len : room;
	copy_wide(at + sizeof(*h), (uintptr_t)log_buf + log_len - len, len);
	for (uint32_t i = len; i & 15; i++)	/* what copy_wide rounded up */
		h->text[i] = 0;
	h->version = 1;
	h->len = len;
	h->t_enter = ticks_enter;
	h->t_jump = ticks_now();
	const char *m = "SWEETSHL";
	for (int i = 0; i < 8; i++)
		h->magic[i] = m[i];
}

const char *loader_boot(uintptr_t dtb, const struct loader_fb *fb)
{
	uint64_t rd_start, rd_end;

	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end))
		return "no initrd in /chosen";
	log_printf("loader: initrd %lx-%lx\n", rd_start, rd_end);

	uintptr_t pa = find_payload(dtb);
	if (!pa)
		return "no SWEETXNU payload";
	rd_start = pa;	/* segment offsets are relative to the payload header */
	static uint64_t hdr[(sizeof(struct payload) + MAX_SEGS * sizeof(struct payload_seg) + 15) / 16 * 2]
		__attribute__((aligned(16)));
	copy_wide((uintptr_t)hdr, pa, sizeof(hdr));
	const struct payload *p = (const struct payload *)hdr;
	if (p->version != 1 || p->nsegs > MAX_SEGS)
		return "bad payload header";

	uint64_t pa_of_va_base = p->phys_base - p->virt_base;	/* pa = va + this */
	log_printf("loader: phys %lx size %lx virt %lx entry %lx\n", p->phys_base, p->mem_size,
		   p->virt_base, p->entry_va);

	/* The payload must not overlap where the kernel goes. */
	if (rd_end > p->phys_base && rd_start < p->phys_base + p->mem_size)
		return "ramdisk overlaps kernel memory";

	uint64_t total_bytes = 0;
	for (uint32_t i = 0; i < p->nsegs; i++) {
		if (((p->segs[i].vmaddr | p->segs[i].vmsize) & 15) || p->segs[i].file_size > p->segs[i].vmsize)
			return "bad segment in the payload";
		total_bytes += p->segs[i].vmsize;
	}
	uint64_t t0 = ms_now();
	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uintptr_t dst = s->vmaddr + pa_of_va_base;
		uint64_t file = (s->file_size + 15) & ~15UL;	/* mkpayload.py pads with zeros to 16 */
		copy_wide(dst, pa + s->file_off, file);
		fill_wide(dst + file, 0, s->vmsize - file);
	}
	log_printf("loader: %u segments, end %lx, %lu bytes in %lu ms\n", p->nsegs,
		   p->kernel_end + pa_of_va_base, total_bytes, ms_now() - t0);

	/* ADT, boot_args, optional ABL FDT + trailer, then shimlog; everything below topOfKernelData is ours. */
	uintptr_t adt_pa = p->kernel_end + pa_of_va_base;
	uint32_t adt_size = (uint32_t)p->adt_size;
	copy_wide(adt_pa, pa + p->adt_off, adt_size);
	uint32_t max_adt_size = adt_size;
	if (p->phys_base + p->mem_size > adt_pa + PAGE_16K + SHIMLOG_SIZE) {
		uint64_t avail = (p->phys_base + p->mem_size) - adt_pa - PAGE_16K - SHIMLOG_SIZE;
		if (avail > 0x400000ULL)
			avail = 0x400000ULL;
		if ((uint32_t)avail > max_adt_size)
			max_adt_size = (uint32_t)avail;
	}
	if (ramlog_patch_adt(adt_pa, &adt_size, max_adt_size)) {
		log_printf("loader: adt ramlog mirror=%lx mailbox=%lx (adt %u -> %u B)\n",
			   ramlog_mirror_pa(), ramlog_mailbox_pa(),
			   (uint32_t)p->adt_size, adt_size);
	}
	uintptr_t ba_pa = (adt_pa + adt_size + PAGE_16K - 1) & ~(PAGE_16K - 1);
	uintptr_t fdt_pa = ba_pa + PAGE_16K;
	uint32_t fdt_size = fdt_totalsize(dtb, NAMI_FDT_MAX_SIZE);
	uintptr_t fdt_region = 0;
	if (fdt_size) {
		uintptr_t need = (fdt_size + sizeof(struct nami_fdt_handoff) + PAGE_16K - 1) & ~(PAGE_16K - 1);
		uintptr_t cand_top = fdt_pa + need + SHIMLOG_SIZE;
		int overlaps_src = (dtb + fdt_size > p->phys_base && dtb < cand_top);
		if (!overlaps_src && cand_top <= p->phys_base + p->mem_size) {
			fdt_region = need;
		} else {
			log_printf("loader: fdt skipped (dtb %lx size %u overlap=%d)\n",
				   (uint64_t)dtb, fdt_size, overlaps_src);
			fdt_size = 0;
		}
	}
	uintptr_t shl_pa = fdt_pa + fdt_region;
	uintptr_t top = shl_pa + SHIMLOG_SIZE;

	fill_wide(ba_pa, 0, PAGE_16K);
	fill_wide(shl_pa, 0, SHIMLOG_SIZE);
	if (fdt_size) {
		uint64_t tfdt = ms_now();
		copy_wide(fdt_pa, dtb, fdt_size);
		uintptr_t pad_start = (fdt_pa + fdt_size + 15UL) & ~15UL;
		if (pad_start < shl_pa)
			fill_wide(pad_start, 0, shl_pa - pad_start);
		volatile struct nami_fdt_handoff *fh =
			(volatile struct nami_fdt_handoff *)(shl_pa - sizeof(struct nami_fdt_handoff));
		const char *fm = "NAMIFDT";
		for (int i = 0; i < 8; i++)
			fh->magic[i] = fm[i];
		fh->version = 1;
		fh->fdt_size = fdt_size;
		fh->fdt_pa = fdt_pa;
		fh->orig_fdt_pa = dtb;
		log_printf("loader: fdt %lx -> %lx (%u bytes) in %lu ms\n",
			   (uint64_t)dtb, (uint64_t)fdt_pa, fdt_size, ms_now() - tfdt);
	}
	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = p->mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = fb->base;
	ba->Video.v_display = fb->base != 0;
	ba->Video.v_rowBytes = fb->stride;
	ba->Video.v_width = fb->width;
	ba->Video.v_height = fb->height;
	ba->Video.v_depth = 32;
	ba->deviceTreeP = adt_pa - pa_of_va_base;	/* xnu reads it with the MMU on: a VA */
	ba->deviceTreeLength = adt_size;
	for (int i = 0; i < BOOT_LINE_LENGTH; i++)
		ba->CommandLine[i] = i < BOOT_LINE_LENGTH - 16 ? p->cmdline[i] : 0;
	int verbose = fb->verbose;	/* Volume Up, or -v in the boot-args */
	for (int i = 0; i + 2 < BOOT_LINE_LENGTH - 16; i++)
		if ((!i || p->cmdline[i - 1] == ' ') && p->cmdline[i] == '-' && p->cmdline[i + 1] == 'v' &&
		    (!p->cmdline[i + 2] || p->cmdline[i + 2] == ' '))
			verbose = 1;
	ba->bootFlags = verbose ? 0 : BOOTFLAG_QUIET;
	ba->memSizeActual = p->mem_size;
	log_printf("loader: boot_args %lx top %lx\n", (uint64_t)ba_pa, (uint64_t)top);

	/* ring_va, total_va in the last 16 bytes of the cmdline field (mkpayload.py) */
	uint64_t ring_va, total_va;
	__builtin_memcpy(&ring_va, &p->cmdline[BOOT_LINE_LENGTH - 16], 8);
	__builtin_memcpy(&total_va, &p->cmdline[BOOT_LINE_LENGTH - 8], 8);
	if (ring_va && total_va)
		ramlog_arm(ring_va + pa_of_va_base, total_va + pa_of_va_base);

	uintptr_t entry_pa = p->entry_va + pa_of_va_base;
	log_printf("loader: jump %lx at %lu ms\n", (uint64_t)entry_pa, ms_now());
	if (fb->before_jump)
		fb->before_jump();
	shimlog_hand_over(shl_pa);

	/* Everything was written with the MMU and caches off; drop any stale I-cache lines too. */
	__asm__ volatile("msr sctlr_el1, %0; dsb sy; ic iallu; dsb sy; isb" :: "r"(sctlr_enter) : "memory");
	((xnu_entry_t)entry_pa)(ba_pa);
	return "xnu returned";
}
