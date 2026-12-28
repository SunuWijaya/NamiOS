#pragma once
#include <stdint.h>
#include "fdt.h"

#define RAMLOG_RING_SIZE	(4ULL << 20)
#define RAMLOG_MIRROR_SIZE	(RAMLOG_RING_SIZE + 0x1000ULL)
#define RAMLOG_MAILBOX_SIZE	0x1000ULL

struct ramlog_placement {
	int enabled;
	uint64_t mirror_pa;
	uint64_t mailbox_pa;
};

/*
 * Pure, host-testable allocator: given FDT /memory regions, FDT /reserved-memory
 * + /memreserve/ regions, optional runtime exclusions (shim/dtb/initrd), and
 * optional XNU managed DRAM [xnu_base, xnu_base + xnu_size), select the highest
 * safe non-overlapping aligned mirror and mailbox addresses.
 *
 * Returns 1 if a safe placement was found (populating *out), 0 if disabled.
 */
int ramlog_select_regions(const struct fdt_mem_region *mem, int n_mem,
			  const struct fdt_mem_region *rsv, int n_rsv,
			  const struct fdt_mem_region *extra_excl, int n_extra,
			  uint64_t xnu_base, uint64_t xnu_size,
			  struct ramlog_placement *out);

/*
 * Configure RAM log stash addresses from FDT /memory, /reserved-memory +
 * /memreserve/, runtime exclusions, and optional XNU payload DRAM bounds.
 * Returns 1 if a safe stash region exists, 0 if disabled.
 */
int ramlog_init(const struct fdt_mem_region *mem, int n_mem,
		const struct fdt_mem_region *rsv, int n_rsv,
		const struct fdt_mem_region *extra_excl, int n_extra,
		uint64_t xnu_base, uint64_t xnu_size);

/* Query the selected mirror/mailbox physical addresses (0 if disabled). */
uint64_t ramlog_mirror_pa(void);
uint64_t ramlog_mailbox_pa(void);

/*
 * Write chosen mirror/mailbox addresses into the copied ADT:
 *   - /chosen/nami-board: "klog_mirror" (u64 LE) and "ramlog-mailbox" (u64 LE)
 *   - /chosen/memory-map: "NamiRamlogMirror" and "NamiRamlogMailbox" (DTMemoryMapRange)
 *     when enabled (when disabled, sets klog_mirror=0 and ramlog-mailbox=0 so XNU skips).
 */
int ramlog_patch_adt(uintptr_t adt, uint32_t *adt_size, uint32_t max_size);

#ifndef HOST_TEST
/* Rescue the previous kernel's console ring from RAM (before loading a new one). */
void ramlog_rescue(void);
/* Tell the next boot where this kernel's console ring is. */
void ramlog_arm(uint64_t ring_pa, uint64_t total_pa);
#endif
