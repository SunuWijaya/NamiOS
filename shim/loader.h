#pragma once
#include <stdint.h>

/* What XNU gets as Boot_Video (the scanned-out splash/simple framebuffer). */
struct loader_fb {
	uint64_t base, stride, width, height;
	void (*before_jump)(void);	/* last chance to save the log */
	int verbose;			/* XNU draws its console on the screen */
};

int loader_has_payload(uintptr_t dtb);

/* Inspect the payload header's (phys_base, mem_size) without loading it. Returns 1 if valid. */
int loader_peek_memory(uintptr_t dtb, uint64_t *phys_base, uint64_t *mem_size);

/* Locate the raw ADT inside the ramdisk payload without loading it. Returns 1 if valid. */
int loader_peek_adt(uintptr_t dtb, uintptr_t *adt_pa, uint32_t *adt_size);

/* Boot the SWEETXNU payload found in the ABL ramdisk; returns only on error. */
const char *loader_boot(uintptr_t dtb, const struct loader_fb *fb);
