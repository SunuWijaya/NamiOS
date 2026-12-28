#pragma once
#include <stdint.h>

/*
 * Minimal, freestanding, unaligned-safe Apple Device Tree (ADT) reader and
 * /chosen/<child> property patcher for the NamiOS boot shim (SYS-51).
 *
 * All reads and writes are byte-wise volatile so this is safe both with the
 * MMU off (-mstrict-align, Device memory, unaligned initrd payloads) and in
 * host unit tests. Zero pointer tables (preserves 0 R_AARCH64_ABS64 relocs).
 */

/* Read a property from `/chosen/<child_name>` (e.g. "nami-board" or "memory-map"). Returns 1 if found. */
int adt_read_chosen_child_prop(uintptr_t adt, uint32_t adt_size,
			       const char *child_name, const char *prop_name,
			       void *out, uint32_t max_len, uint32_t *out_len);

/* Convenience readers for `/chosen/nami-board` integer properties (little-endian). */
int adt_board_u64(uintptr_t adt, uint32_t adt_size, const char *prop_name, uint64_t *out);
int adt_board_u32(uintptr_t adt, uint32_t adt_size, const char *prop_name, uint32_t *out);
int adt_board_u32_cells(uintptr_t adt, uint32_t adt_size, const char *prop_name,
			uint32_t *a, uint32_t *b);

/*
 * Update an existing property (in-place when aligned size matches) or insert a new
 * property in `/chosen/<child_name>` (e.g. "nami-board" or "memory-map").
 * Updates `*adt_size` on growth/shrink. Returns 1 on success, 0 on error.
 */
int adt_set_chosen_child_prop(uintptr_t adt, uint32_t *adt_size, uint32_t max_size,
			      const char *child_name, const char *prop_name,
			      const void *val, uint32_t val_len);
