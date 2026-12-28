#pragma once
#include <stdint.h>

#define FDT_MAX_MEM_REGIONS		16
#define FDT_MAX_RESERVED_REGIONS	128

struct fdt_mem_region {
	uint64_t base;
	uint64_t size;
};

struct fdt_fb_info {
	uint64_t base;
	uint64_t size;
	uint32_t width;
	uint32_t height;
	uint32_t stride;	/* bytes per row (0 if unknown) */
	uint32_t bpp;		/* bits per pixel (32 for supported formats) */
	int is_simple_fb;	/* 1 = simple-framebuffer, 0 = cont_splash_region */
};

struct fdt_spmi_info {
	uint64_t core;
	uint64_t chnls;
	uint64_t obsrvr;
	uint64_t cnfg;
	uint32_t ee;
};

struct fdt_gic_info {
	uint64_t gicd;
	uint64_t gicr;
	uint64_t gicr_size;
	uint64_t gicr_stride;
};

struct fdt_volup_info {
	uint32_t sid;
	uint32_t gpio_base;	/* e.g. 0xc400 for PM8150L GPIO5 */
	int active_low;
};

struct fdt_pmic_pon_info {
	uint32_t sid;
	uint32_t base;		/* e.g. 0x800 */
	uint32_t spare_reg;	/* e.g. 0x88f (base + 0x8f when store-hard-reset-reason set) */
	uint32_t pshold_ctl;	/* e.g. 0x85a (base + 0x5a when system-reset set) */
	uint32_t pshold_ctl2;	/* e.g. 0x85b (base + 0x5b when system-reset set) */
	int has_system_reset;
	int has_store_reason;
};

struct fdt_psci_info {
	int found;
	int use_hvc;
	uint32_t sys_reset_id;	/* optional PSCI 0.1 sys_reset property (0 = standard PSCI 0.2+) */
};

/* Return FDT header totalsize if `fdt` has valid magic and size <= max_size, else 0. */
uint32_t fdt_totalsize(uintptr_t fdt, uint32_t max_size);

#define FDT_APPENDED_NOT_FOUND	((uintptr_t)-1)

/*
 * Locate a raw FDT appended in a buffer at `base` of `len` bytes (for Android
 * boot header v0/v1 images where no dtb_addr field exists). Scans 4-byte
 * aligned offsets for a valid FDT header whose totalsize fits in the buffer
 * and returns its byte offset from `base`, or FDT_APPENDED_NOT_FOUND.
 */
uintptr_t fdt_find_appended_dtb(uintptr_t base, uintptr_t len);

/* Read a u32/u64 (cell-size agnostic) property of /chosen. Returns 0 if absent. */
int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out);

/*
 * Read 1 or 2 big-endian u32 cells from a /chosen property.
 * Returns number of cells read (1 or 2), or 0 if absent/invalid.
 */
int fdt_chosen_u32_cells(uintptr_t fdt, const char *prop, uint32_t *a, uint32_t *b);

/* Read root `model` string into `out` (NUL-terminated). Returns length, or 0 if absent. */
uint32_t fdt_root_model(uintptr_t fdt, char *out, uint32_t cap);

/*
 * Copy root `compatible` stringlist (NUL-separated strings) into `out` with an extra
 * trailing NUL. Returns total bytes copied (excluding the extra sentinel NUL), or 0.
 */
uint32_t fdt_root_compat(uintptr_t fdt, char *out, uint32_t cap);

/* Return 1 if any string in root `compatible` contains `substr` (case-sensitive). */
int fdt_root_compat_contains(uintptr_t fdt, const char *substr);

/* Read non-zero /memory ranges into `out[0..max_regions-1]`. Returns count. */
int fdt_memory_ranges(uintptr_t fdt, struct fdt_mem_region *out, int max_regions);

/*
 * Read non-zero reserved physical ranges from both the FDT header /memreserve/
 * block and fixed `reg` children of /reserved-memory into `out[0..max_regions-1]`.
 * Returns count.
 */
int fdt_reserved_ranges(uintptr_t fdt, struct fdt_mem_region *out, int max_regions);

/*
 * Find the first enabled node matching `compat` and resolve a `reg` entry (translated
 * through ancestor `ranges` to CPU PA).
 * If `reg_name` is non-NULL and `reg-names` exists, matches by name; otherwise uses
 * `reg_index` (pass 0xffffffffu to require an exact `reg-names` match).
 * Returns 1 on success, 0 if absent.
 */
int fdt_find_compat_reg(uintptr_t fdt, const char *compat, const char *reg_name,
			uint32_t reg_index, uint64_t *out_pa, uint64_t *out_size);

/* Find an enabled `simple-framebuffer` node (32-bpp). Returns 1 if found. */
int fdt_find_simple_fb(uintptr_t fdt, struct fdt_fb_info *out);

/* Find `/reserved-memory/cont_splash_region` (by name prefix or label). Returns 1 if found. */
int fdt_find_cont_splash(uintptr_t fdt, uint64_t *out_base, uint64_t *out_size);

/* Find framebuffer: prefers `simple-framebuffer`, falls back to `cont_splash_region`. */
int fdt_find_framebuffer(uintptr_t fdt, struct fdt_fb_info *out);

/* Find `qcom,spmi-pmic-arb` register bases and EE index. Returns 1 if found. */
int fdt_find_spmi(uintptr_t fdt, struct fdt_spmi_info *out);

/* Find `arm,gic-v3` distributor and redistributor bases. Returns 1 if found. */
int fdt_find_gic(uintptr_t fdt, struct fdt_gic_info *out);

/* Find PMIC-backed volume-up key via `gpio-keys` (linux,code = 115 / KEY_VOLUMEUP). */
int fdt_find_pmic_volup(uintptr_t fdt, struct fdt_volup_info *out);

/* Find Qualcomm SPMI PMIC PON node (`qcom,qpnp-power-on` / `qcom,pm*-pon`). Returns 1 if found. */
int fdt_find_pmic_pon(uintptr_t fdt, struct fdt_pmic_pon_info *out);

/* Find /psci (or compatible `arm,psci*`) conduit and optional PSCI 0.1 reset id. Returns 1 if found. */
int fdt_find_psci(uintptr_t fdt, struct fdt_psci_info *out);

/* Return 1 if /psci specifies `method = "hvc"`, 0 otherwise (default "smc"). */
int fdt_psci_is_hvc(uintptr_t fdt);
