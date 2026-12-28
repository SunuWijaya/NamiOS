#pragma once
#include <stdint.h>

struct mmu_info {
	uint64_t img_lo, img_hi, ttbr;
	uint64_t sctlr_before, sctlr_after;
	uint64_t mmfr0, tcr;
	uint32_t pa_bits, t0sz, ips_enc;
	int tgran16_ok;
	int n_l2, n_l3;
};

/* Pure ID_AA64MMFR0_EL1 helpers (also dual-compiled in host unit tests). */
int mmu_tgran16_supported(uint64_t mmfr0);
int mmu_select_tcr_params(uint64_t mmfr0, uint64_t max_pa,
			  uint32_t *out_t0sz, uint32_t *out_ips_enc, uint32_t *out_pa_bits);

/* Enable EL1 stage-1 MMU; optionally maps [fb_base, fb_base + fb_size) as Normal NC
 * and extends VA/IPS beyond 64 GiB when `max_pa` exceeds 64 GiB. */
int mmu_enable_ex(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size, uint64_t max_pa);
int mmu_enable(struct mmu_info *info, uintptr_t fb_base, uint64_t fb_size);
uint64_t mmu_probe(uintptr_t va);
