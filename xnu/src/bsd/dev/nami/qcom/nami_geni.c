/*
 * nami_geni.c — Shared Qualcomm QUPv3 GENI bus driver (I2C, SPI, UART helpers) (SYS-14, SYS-46).
 *
 * Data-driven SE discovery:
 *   1. Locates the enabled FDT SE node by physical address + protocol (`qcom,i2c-geni` /
 *      `qcom,geni-i2c` or `qcom,spi-geni` / `qcom,geni-spi`).
 *   2. Parses `pinctrl-0` phandle chains (supporting both single-node upstream Linux
 *      bindings and Qualcomm child `mux`/`config` subnodes) to discover GPIO pins,
 *      mux functions (via `nami_tlmm_resolve_func()`), and drive strength dynamically.
 *   3. Parses `clocks` GCC clock IDs against compact per-SoC wrapper tables covering
 *      SM7250 (`lito`), SM7150 (`sdmmagpie` / `sm7150`), and SM8150 (`msmnile` / `sm8150`),
 *      with optional `/chosen/nami-board` overrides (`geni-clk-<pa>` / `geni-clk-override`)
 *      and graceful warm-clock fallback when ABL already enabled the SE clock.
 *
 * Dual-compiles its FDT/clock/pinctrl resolver for host unit tests (`#ifndef KERNEL`)
 * and the full MMIO/FIFO/bus-broker driver in XNU (`KERNEL`).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_startup.h"
#include "nami_tlmm.h"
#include "nami_geni.h"
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nami_fdt.h"
#include "nami_tlmm.h"
#include "nami_geni.h"
#endif

/* =========================================================================
 * 1. Compact per-SoC GCC QUPv3 clock tables + FDT pinctrl/clock resolver
 * ========================================================================= */

#define GENI_WRAP_MAX_SES      8u
#define GENI_WRAP_MAX_BR       4u

enum geni_gcc_abi {
	GENI_GCC_ANY = 0,
	GENI_GCC_AOSP_SDMMAGPIE = 1,
	GENI_GCC_UPSTREAM_SM7150 = 2,
};

struct geni_wrap_clk_table {
	const char *soc_name;
	const char *soc_alias;
	const char *gcc_compats[3];
	uint8_t     se_count;
	uint8_t     se_bit_base;
	uint8_t     nwrap_branches;
	uint8_t     reserved;
	uint32_t    se_base_pa;
	uint32_t    vote_off;
	uint32_t    wrap_vote_bits;
	uint32_t    rcg_base;
	uint32_t    halt_base;
	uint32_t    se_stride;
	uint32_t    wrap_branches[GENI_WRAP_MAX_BR];
	uint16_t    clk_ids_aosp[GENI_WRAP_MAX_SES];
	uint16_t    clk_ids_mainline[GENI_WRAP_MAX_SES];
};

/*
 * Per-SoC QUPv3 wrapper clock layouts (from mainline/AOSP gcc-{lito,sdmmagpie,sm7150,sm8150}.c).
 * Every SE i in a wrapper sits at se_base_pa + i*0x4000, rcg_base + i*0x130, halt_base + i*0x130,
 * and vote bit (se_bit_base + i).
 */
static const struct geni_wrap_clk_table geni_wrap_tables[] = {
	/* SM7250 (lito) Wrapper 0: SE0..SE5 (0x880000..0x894000) */
	{
		.soc_name        = "sm7250",
		.soc_alias       = "lito",
		.gcc_compats     = { "qcom,gcc-lito", "qcom,sm7250-gcc", "qcom,gcc-sm7250" },
		.se_count        = 6u,
		.se_bit_base     = 10u,
		.nwrap_branches  = 2u,
		.se_base_pa      = 0x00880000u,
		.vote_off        = 0x52008u,
		.wrap_vote_bits  = 0xfu << 6, /* m_ahb(6), s_ahb(7), core(8), core_2x(9) */
		.rcg_base        = 0x17010u,
		.halt_base       = 0x1700cu,
		.se_stride       = 0x130u,
		.wrap_branches   = { 0x17004u, 0x17008u },
		.clk_ids_aosp    = { 59u, 61u, 63u, 65u, 67u, 69u },
		.clk_ids_mainline = { 59u, 61u, 63u, 65u, 67u, 69u },
	},
	/* SM7250 (lito) Wrapper 1: SE6..SE11 (0x980000..0x994000) */
	{
		.soc_name        = "sm7250",
		.soc_alias       = "lito",
		.gcc_compats     = { "qcom,gcc-lito", "qcom,sm7250-gcc", "qcom,gcc-sm7250" },
		.se_count        = 6u,
		.se_bit_base     = 22u,
		.nwrap_branches  = 4u,
		.se_base_pa      = 0x00980000u,
		.vote_off        = 0x52008u,
		.wrap_vote_bits  = 0xfu << 18, /* core_2x(18), core(19), m_ahb(20), s_ahb(21) */
		.rcg_base        = 0x18010u,
		.halt_base       = 0x1800cu,
		.se_stride       = 0x130u,
		.wrap_branches   = { 0x18004u, 0x18008u, 0x23138u, 0x23140u },
		.clk_ids_aosp    = { 73u, 75u, 77u, 79u, 81u, 83u },
		.clk_ids_mainline = { 73u, 75u, 77u, 79u, 81u, 83u },
	},
	/* SM7150 (sdmmagpie) Wrapper 0: SE0..SE7 (0x880000..0x89c000) */
	{
		.soc_name        = "sm7150",
		.soc_alias       = "sdmmagpie",
		.gcc_compats     = { "qcom,gcc-sdmmagpie", "qcom,sm7150-gcc", "qcom,gcc-sm7150" },
		.se_count        = 8u,
		.se_bit_base     = 10u,
		.nwrap_branches  = 4u,
		.se_base_pa      = 0x00880000u,
		.vote_off        = 0x5200cu,
		.wrap_vote_bits  = 0xfu << 6, /* m_ahb(6), s_ahb(7), core(8), core_2x(9) */
		.rcg_base        = 0x17034u,
		.halt_base       = 0x17030u,
		.se_stride       = 0x130u,
		.wrap_branches   = { 0x17004u, 0x17008u, 0x1700cu, 0x17014u },
		.clk_ids_aosp    = { 68u, 70u, 72u, 74u, 76u, 79u, 81u, 83u },
		.clk_ids_mainline = { 59u, 61u, 63u, 65u, 67u, 69u, 71u, 73u },
	},
	/* SM7150 (sdmmagpie) Wrapper 1: SE8..SE15 (0x980000..0x99c000) */
	{
		.soc_name        = "sm7150",
		.soc_alias       = "sdmmagpie",
		.gcc_compats     = { "qcom,gcc-sdmmagpie", "qcom,sm7150-gcc", "qcom,gcc-sm7150" },
		.se_count        = 8u,
		.se_bit_base     = 22u,
		.nwrap_branches  = 4u,
		.se_base_pa      = 0x00980000u,
		.vote_off        = 0x5200cu,
		.wrap_vote_bits  = 0xfu << 18, /* core_2x(18), core(19), m_ahb(20), s_ahb(21) */
		.rcg_base        = 0x18018u,
		.halt_base       = 0x18014u,
		.se_stride       = 0x130u,
		.wrap_branches   = { 0x1800cu, 0x18010u, 0x18008u, 0x18004u },
		.clk_ids_aosp    = { 87u, 89u, 91u, 93u, 95u, 97u, 99u, 101u },
		.clk_ids_mainline = { 77u, 79u, 81u, 83u, 85u, 87u, 89u, 91u },
	},
	/* SM8150 (msmnile) Wrapper 0: SE0..SE7 (0x880000..0x89c000) */
	{
		.soc_name        = "sm8150",
		.soc_alias       = "msmnile",
		.gcc_compats     = { "qcom,gcc-sm8150", "qcom,sm8150-gcc", "qcom,gcc-msmnile" },
		.se_count        = 8u,
		.se_bit_base     = 10u,
		.nwrap_branches  = 2u,
		.se_base_pa      = 0x00880000u,
		.vote_off        = 0x5200cu,
		.wrap_vote_bits  = 0x3u << 6, /* m_ahb(6), s_ahb(7) */
		.rcg_base        = 0x17148u,
		.halt_base       = 0x17144u,
		.se_stride       = 0x130u,
		.wrap_branches   = { 0x17004u, 0x17008u },
		.clk_ids_aosp    = { 81u, 83u, 85u, 87u, 89u, 91u, 93u, 95u },
		.clk_ids_mainline = { 81u, 83u, 85u, 87u, 89u, 91u, 93u, 95u },
	},
	/* SM8150 (msmnile) Wrapper 1: SE8..SE13 (0xa80000..0xa94000) */
	{
		.soc_name        = "sm8150",
		.soc_alias       = "msmnile",
		.gcc_compats     = { "qcom,gcc-sm8150", "qcom,sm8150-gcc", "qcom,gcc-msmnile" },
		.se_count        = 6u,
		.se_bit_base     = 22u,
		.nwrap_branches  = 2u,
		.se_base_pa      = 0x00a80000u,
		.vote_off        = 0x5200cu,
		.wrap_vote_bits  = 0x3u << 20, /* m_ahb(20), s_ahb(21) */
		.rcg_base        = 0x18148u,
		.halt_base       = 0x18144u,
		.se_stride       = 0x130u,
		.wrap_branches   = { 0x18004u, 0x18008u },
		.clk_ids_aosp    = { 97u, 99u, 101u, 103u, 105u, 107u },
		.clk_ids_mainline = { 97u, 99u, 101u, 103u, 105u, 107u },
	},
	/* SM8150 (msmnile) Wrapper 2: SE14..SE19 (0xc80000..0xc94000) */
	{
		.soc_name        = "sm8150",
		.soc_alias       = "msmnile",
		.gcc_compats     = { "qcom,gcc-sm8150", "qcom,sm8150-gcc", "qcom,gcc-msmnile" },
		.se_count        = 6u,
		.se_bit_base     = 4u,
		.nwrap_branches  = 2u,
		.se_base_pa      = 0x00c80000u,
		.vote_off        = 0x52014u,
		.wrap_vote_bits  = (1u << 1) | (1u << 2), /* s_ahb(1), m_ahb(2) */
		.rcg_base        = 0x1e148u,
		.halt_base       = 0x1e144u,
		.se_stride       = 0x130u,
		.wrap_branches   = { 0x1e004u, 0x1e008u },
		.clk_ids_aosp    = { 109u, 111u, 113u, 115u, 117u, 119u },
		.clk_ids_mainline = { 109u, 111u, 113u, 115u, 117u, 119u },
	},
};

#ifndef KERNEL
static char geni_host_soc[64];
static char geni_host_clk_override[256];
static char geni_host_per_se_key[64];
static char geni_host_per_se_val[128];

void
nami_geni_host_reset(void)
{
	geni_host_soc[0] = '\0';
	geni_host_clk_override[0] = '\0';
	geni_host_per_se_key[0] = '\0';
	geni_host_per_se_val[0] = '\0';
}

void
nami_geni_host_set_board(const char *soc, const char *clk_override,
    const char *per_se_key, const char *per_se_val)
{
	geni_host_soc[0] = '\0';
	geni_host_clk_override[0] = '\0';
	geni_host_per_se_key[0] = '\0';
	geni_host_per_se_val[0] = '\0';
	if (soc) {
		snprintf(geni_host_soc, sizeof(geni_host_soc), "%s", soc);
	}
	if (clk_override) {
		snprintf(geni_host_clk_override, sizeof(geni_host_clk_override), "%s", clk_override);
	}
	if (per_se_key && per_se_val) {
		snprintf(geni_host_per_se_key, sizeof(geni_host_per_se_key), "%s", per_se_key);
		snprintf(geni_host_per_se_val, sizeof(geni_host_per_se_val), "%s", per_se_val);
	}
}

static const char *
geni_get_board_soc(void)
{
	return geni_host_soc[0] ? geni_host_soc : NULL;
}

static bool
geni_get_board_str(const char *key, char *buf, size_t cap)
{
	if (!key || !buf || cap == 0) {
		return false;
	}
	if (strcmp(key, "geni-clk-override") == 0 && geni_host_clk_override[0]) {
		snprintf(buf, cap, "%s", geni_host_clk_override);
		return true;
	}
	if (geni_host_per_se_key[0] && strcmp(key, geni_host_per_se_key) == 0) {
		snprintf(buf, cap, "%s", geni_host_per_se_val);
		return true;
	}
	return false;
}
#else
static const char *
geni_get_board_soc(void)
{
	return nami_board_soc();
}

static bool
geni_get_board_str(const char *key, char *buf, size_t cap)
{
	return nami_board_prop_str(key, buf, cap);
}
#endif

static void
geni_copy_cstr(char *dst, size_t cap, const char *src)
{
	if (cap == 0) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= cap) {
		n = cap - 1;
	}
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static bool
geni_parse_u64_token(const char **pp, uint64_t *out)
{
	const char *p = *pp;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (*p == '\0') {
		return false;
	}
	unsigned base = 10u;
	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
		base = 16u;
		p += 2;
	}
	uint64_t val = 0;
	bool any = false;
	while (*p != '\0') {
		unsigned d = 0;
		if (*p >= '0' && *p <= '9') {
			d = (unsigned)(*p - '0');
		} else if (base == 16u && *p >= 'a' && *p <= 'f') {
			d = 10u + (unsigned)(*p - 'a');
		} else if (base == 16u && *p >= 'A' && *p <= 'F') {
			d = 10u + (unsigned)(*p - 'A');
		} else {
			break;
		}
		val = val * base + d;
		any = true;
		p++;
	}
	if (!any) {
		return false;
	}
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	*pp = p;
	*out = val;
	return true;
}

/* Parse "vote_off,vote_bits,rcg_off[,br0,br1,...]" into struct nami_geni_clk_desc. */
static bool
geni_parse_clk_csv(const char *s, struct nami_geni_clk_desc *out)
{
	const char *p = s;
	uint64_t vote_off = 0, vote_bits = 0, rcg_off = 0;
	if (!geni_parse_u64_token(&p, &vote_off) || *p != ',') {
		return false;
	}
	p++;
	if (!geni_parse_u64_token(&p, &vote_bits) || *p != ',') {
		return false;
	}
	p++;
	if (!geni_parse_u64_token(&p, &rcg_off)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->vote_off = (uint32_t)vote_off;
	out->vote_bits = (uint32_t)vote_bits;
	out->rcg_off = (uint32_t)rcg_off;
	while (*p == ',' && out->nbranches < NAMI_GENI_MAX_BRANCHES) {
		p++;
		uint64_t br = 0;
		if (!geni_parse_u64_token(&p, &br)) {
			return false;
		}
		out->branches[out->nbranches++] = (uint32_t)br;
	}
	return (*p == '\0' || *p == ';');
}

static bool
geni_try_board_clk_override(uint64_t se_pa, struct nami_geni_clk_desc *out)
{
	char key[32];
	snprintf(key, sizeof(key), "geni-clk-%llx", (unsigned long long)se_pa);
	char buf[256];
	if (geni_get_board_str(key, buf, sizeof(buf))) {
		if (geni_parse_clk_csv(buf, out)) {
			return true;
		}
	}
	if (geni_get_board_str("geni-clk-override", buf, sizeof(buf))) {
		const char *p = buf;
		while (*p != '\0') {
			while (*p == ' ' || *p == '\t' || *p == ';') {
				p++;
			}
			if (*p == '\0') {
				break;
			}
			uint64_t pa = 0;
			const char *q = p;
			if (geni_parse_u64_token(&q, &pa) && *q == ':') {
				q++;
				if (pa == se_pa && geni_parse_clk_csv(q, out)) {
					return true;
				}
			}
			while (*p != '\0' && *p != ';') {
				p++;
			}
		}
	}
	return false;
}

static void
geni_fill_clk_from_wrap(const struct geni_wrap_clk_table *w, unsigned se_idx,
    struct nami_geni_clk_desc *out)
{
	memset(out, 0, sizeof(*out));
	out->vote_off = w->vote_off;
	out->vote_bits = w->wrap_vote_bits | (1u << (w->se_bit_base + se_idx));
	out->rcg_off = w->rcg_base + se_idx * w->se_stride;
	for (unsigned i = 0; i < w->nwrap_branches && out->nbranches < NAMI_GENI_MAX_BRANCHES; i++) {
		out->branches[out->nbranches++] = w->wrap_branches[i];
	}
	if (out->nbranches < NAMI_GENI_MAX_BRANCHES) {
		out->branches[out->nbranches++] = w->halt_base + se_idx * w->se_stride;
	}
}

static bool
geni_wrap_matches_gcc_node(const struct geni_wrap_clk_table *w, nami_fdt_node_t gcc_node)
{
	if (gcc_node == NAMI_FDT_NODE_INVALID) {
		return false;
	}
	for (unsigned i = 0; i < 3u; i++) {
		if (w->gcc_compats[i] != NULL &&
		    nami_fdt_node_is_compatible(gcc_node, w->gcc_compats[i])) {
			return true;
		}
	}
	return false;
}

static bool
geni_wrap_matches_soc_name(const struct geni_wrap_clk_table *w, const char *soc)
{
	if (soc == NULL || soc[0] == '\0') {
		return false;
	}
	return strcmp(soc, w->soc_name) == 0 ||
	       (w->soc_alias != NULL && strcmp(soc, w->soc_alias) == 0);
}

static bool
geni_lookup_clk_by_fdt_clocks(nami_fdt_node_t se_node, uint64_t se_pa,
    struct nami_geni_clk_desc *out)
{
	int clk_idx = nami_fdt_stringlist_index(se_node, "clock-names", "se-clk");
	if (clk_idx < 0) {
		clk_idx = nami_fdt_stringlist_index(se_node, "clock-names", "se");
	}
	if (clk_idx < 0) {
		clk_idx = 0;
	}
	uint32_t ncells = nami_fdt_u32_count(se_node, "clocks");
	if (ncells < 2u) {
		return false;
	}
	/* Walk (phandle, #clock-cells...) tuples to reach clk_idx. */
	uint32_t pos = 0;
	int cur = 0;
	nami_fdt_node_t gcc_node = NAMI_FDT_NODE_INVALID;
	uint32_t clk_id = 0;
	bool found_tuple = false;
	while (pos < ncells) {
		uint32_t ph = 0;
		if (!nami_fdt_get_u32_index(se_node, "clocks", pos, &ph)) {
			break;
		}
		nami_fdt_node_t prov = nami_fdt_find_phandle(ph);
		uint32_t pcells = 1u;
		if (prov != NAMI_FDT_NODE_INVALID) {
			(void)nami_fdt_get_u32(prov, "#clock-cells", &pcells);
		}
		if (pos + 1u + pcells > ncells) {
			break;
		}
		if (cur == clk_idx) {
			gcc_node = prov;
			if (pcells >= 1u) {
				(void)nami_fdt_get_u32_index(se_node, "clocks", pos + 1u, &clk_id);
				found_tuple = true;
			}
			break;
		}
		pos += 1u + pcells;
		cur++;
	}
	if (!found_tuple || clk_id == 0) {
		return false;
	}

	const char *board_soc = geni_get_board_soc();
	bool gcc_is_aosp_magpie = (gcc_node != NAMI_FDT_NODE_INVALID &&
	    nami_fdt_node_is_compatible(gcc_node, "qcom,gcc-sdmmagpie"));
	bool gcc_is_upstream_7150 = (gcc_node != NAMI_FDT_NODE_INVALID &&
	    nami_fdt_node_is_compatible(gcc_node, "qcom,sm7150-gcc"));

	/* Two passes: first prefer wrapper matching se_pa range, then any matching wrapper. */
	for (unsigned pass = 0; pass < 2u; pass++) {
		for (unsigned wi = 0; wi < (unsigned)(sizeof(geni_wrap_tables) / sizeof(geni_wrap_tables[0])); wi++) {
			const struct geni_wrap_clk_table *w = &geni_wrap_tables[wi];
			if (gcc_node != NAMI_FDT_NODE_INVALID) {
				if (!geni_wrap_matches_gcc_node(w, gcc_node)) {
					continue;
				}
			} else if (!geni_wrap_matches_soc_name(w, board_soc)) {
				continue;
			}
			if (pass == 0) {
				if (se_pa < w->se_base_pa ||
				    se_pa >= (uint64_t)w->se_base_pa + (uint64_t)w->se_count * 0x4000ULL) {
					continue;
				}
			}
			for (unsigned si = 0; si < w->se_count; si++) {
				bool match = false;
				if (gcc_is_aosp_magpie) {
					match = (w->clk_ids_aosp[si] == clk_id);
				} else if (gcc_is_upstream_7150) {
					match = (w->clk_ids_mainline[si] == clk_id);
				} else {
					match = (w->clk_ids_aosp[si] == clk_id ||
					         w->clk_ids_mainline[si] == clk_id);
				}
				if (match) {
					geni_fill_clk_from_wrap(w, si, out);
					return true;
				}
			}
		}
	}
	return false;
}

static bool
geni_lookup_clk_by_pa(const char *soc, uint64_t se_pa, struct nami_geni_clk_desc *out)
{
	if (soc == NULL || soc[0] == '\0' || se_pa == 0) {
		return false;
	}
	for (unsigned wi = 0; wi < (unsigned)(sizeof(geni_wrap_tables) / sizeof(geni_wrap_tables[0])); wi++) {
		const struct geni_wrap_clk_table *w = &geni_wrap_tables[wi];
		if (!geni_wrap_matches_soc_name(w, soc)) {
			continue;
		}
		if (se_pa >= w->se_base_pa && ((se_pa - w->se_base_pa) & 0x3fffULL) == 0) {
			uint64_t idx = (se_pa - w->se_base_pa) / 0x4000ULL;
			if (idx < w->se_count) {
				geni_fill_clk_from_wrap(w, (unsigned)idx, out);
				return true;
			}
		}
	}
	return false;
}

static bool
geni_parse_gpio_pin_name(const char *s, unsigned *out_pin)
{
	if (s == NULL || strncmp(s, "gpio", 4) != 0 || s[4] < '0' || s[4] > '9') {
		return false;
	}
	unsigned v = 0;
	for (const char *p = s + 4; *p != '\0'; p++) {
		if (*p < '0' || *p > '9') {
			return false;
		}
		v = v * 10u + (unsigned)(*p - '0');
	}
	if (v >= 256u) {
		return false;
	}
	*out_pin = v;
	return true;
}

static unsigned
geni_drive_ma_to_code(uint32_t ma)
{
	if (ma <= 2u) {
		return NAMI_GPIO_DRV_2MA;
	}
	unsigned steps = (ma - 2u) / 2u;
	return steps > NAMI_GPIO_DRV_16MA ? NAMI_GPIO_DRV_16MA : steps;
}

static void
geni_record_pin(struct nami_geni_resolved_se *out, unsigned pin, bool has_func, unsigned func)
{
	for (unsigned i = 0; i < out->npins; i++) {
		if (out->pins[i] == pin) {
			if (has_func && (out->pin_funcs[i] == 0 || func != 0)) {
				out->pin_funcs[i] = func;
			}
			return;
		}
	}
	if (out->npins < 4u) {
		unsigned idx = out->npins++;
		out->pins[idx] = pin;
		out->pin_funcs[idx] = has_func ? func : 0u;
	}
}

static void
geni_collect_pinctrl_props(nami_fdt_node_t node, struct nami_geni_resolved_se *out,
    bool *have_drive)
{
	uint32_t drv_ma = 0;
	if (nami_fdt_get_u32(node, "drive-strength", &drv_ma) && drv_ma > 0) {
		out->pin_drive = geni_drive_ma_to_code(drv_ma);
		*have_drive = true;
	}

	uint32_t plen = 0;
	const char *pins_raw = (const char *)nami_fdt_get_prop(node, "pins", &plen);
	if (pins_raw == NULL || plen == 0) {
		return;
	}
	const char *func_str = nami_fdt_get_string(node, "function");
	uint32_t off = 0;
	while (off < plen) {
		const char *tok = pins_raw + off;
		uint32_t tlen = 0;
		while (off + tlen < plen && pins_raw[off + tlen] != '\0') {
			tlen++;
		}
		if (tlen > 0) {
			unsigned pin = 0;
			if (geni_parse_gpio_pin_name(tok, &pin)) {
				unsigned mux = 0;
				bool has_func = (func_str != NULL &&
				    nami_tlmm_resolve_func(pin, func_str, &mux));
				geni_record_pin(out, pin, has_func, mux);
			}
		}
		off += tlen + 1u;
	}
}

/*
 * Parse a pinctrl state target node: supports BOTH single-node bindings
 * (`pins`/`function`/`drive-strength` directly on the target node) AND
 * Qualcomm child-node bindings (`mux { ... }` / `config { ... }` or named subnodes).
 */
static void
geni_collect_pinctrl_tree(nami_fdt_node_t root, struct nami_geni_resolved_se *out,
    bool *have_drive)
{
	geni_collect_pinctrl_props(root, out, have_drive);
	for (nami_fdt_node_t ch = nami_fdt_first_child(root);
	     ch != NAMI_FDT_NODE_INVALID; ch = nami_fdt_next_sibling(ch)) {
		geni_collect_pinctrl_props(ch, out, have_drive);
		for (nami_fdt_node_t gc = nami_fdt_first_child(ch);
		     gc != NAMI_FDT_NODE_INVALID; gc = nami_fdt_next_sibling(gc)) {
			geni_collect_pinctrl_props(gc, out, have_drive);
		}
	}
}

static bool
geni_resolve_fdt_pinctrl(nami_fdt_node_t se_node, struct nami_geni_resolved_se *out)
{
	int p_idx = nami_fdt_stringlist_index(se_node, "pinctrl-names", "default");
	if (p_idx < 0) {
		p_idx = nami_fdt_stringlist_index(se_node, "pinctrl-names", "active");
	}
	if (p_idx < 0) {
		p_idx = 0;
	}
	char prop[24];
	snprintf(prop, sizeof(prop), "pinctrl-%d", p_idx);

	uint32_t nph = nami_fdt_u32_count(se_node, prop);
	if (nph == 0 && p_idx != 0) {
		snprintf(prop, sizeof(prop), "pinctrl-0");
		nph = nami_fdt_u32_count(se_node, prop);
	}
	if (nph == 0) {
		return false;
	}

	bool have_drive = false;
	for (uint32_t i = 0; i < nph; i++) {
		uint32_t ph = 0;
		if (!nami_fdt_get_u32_index(se_node, prop, i, &ph) || ph == 0) {
			continue;
		}
		nami_fdt_node_t pn = nami_fdt_find_phandle(ph);
		if (pn != NAMI_FDT_NODE_INVALID) {
			geni_collect_pinctrl_tree(pn, out, &have_drive);
		}
	}
	return out->npins > 0;
}

static bool
geni_node_matches_proto(nami_fdt_node_t n, unsigned proto)
{
	if (proto == NAMI_GENI_PROTO_I2C) {
		return nami_fdt_node_is_compatible(n, "qcom,i2c-geni") ||
		       nami_fdt_node_is_compatible(n, "qcom,geni-i2c");
	}
	if (proto == NAMI_GENI_PROTO_SPI) {
		return nami_fdt_node_is_compatible(n, "qcom,spi-geni") ||
		       nami_fdt_node_is_compatible(n, "qcom,geni-spi");
	}
	if (proto == NAMI_GENI_PROTO_UART) {
		return nami_fdt_node_compatible_contains(n, "geni-serial") ||
		       nami_fdt_node_compatible_contains(n, "geni-uart") ||
		       nami_fdt_node_compatible_contains(n, "geni-console");
	}
	return nami_fdt_node_compatible_contains(n, "geni");
}

static nami_fdt_node_t
geni_find_se_fdt_node(uint64_t se_pa, unsigned proto)
{
	if (!nami_fdt_available() || se_pa == 0) {
		return NAMI_FDT_NODE_INVALID;
	}
	nami_fdt_node_t fallback = NAMI_FDT_NODE_INVALID;
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n != NAMI_FDT_NODE_INVALID; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n)) {
			continue;
		}
		uint64_t pa = 0;
		if (!nami_fdt_get_reg(n, 0, &pa, NULL) || pa != se_pa) {
			continue;
		}
		if (geni_node_matches_proto(n, proto)) {
			return n;
		}
		if (fallback == NAMI_FDT_NODE_INVALID &&
		    nami_fdt_node_compatible_contains(n, "geni")) {
			fallback = n;
		}
	}
	return fallback;
}

bool
nami_geni_resolve_se_config(uint64_t se_pa, unsigned proto, struct nami_geni_resolved_se *out)
{
	if (se_pa == 0 || out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	geni_copy_cstr(out->name, sizeof(out->name),
	    proto == NAMI_GENI_PROTO_SPI ? "spi" :
	    (proto == NAMI_GENI_PROTO_I2C ? "i2c" : "geni"));
	out->pin_drive = (proto == NAMI_GENI_PROTO_SPI) ? NAMI_GPIO_DRV_6MA : NAMI_GPIO_DRV_2MA;
	out->clk_src = "warm-fallback";

#ifdef KERNEL
	/* Ensure TLMM SoC table is probed so nami_tlmm_resolve_func() knows the active SoC. */
	(void)nami_tlmm_init();
#endif

	/* 1. Highest precedence: explicit /chosen/nami-board clock override (SYS-44 / SYS-46). */
	if (geni_try_board_clk_override(se_pa, &out->clk)) {
		out->clk_found = true;
		out->clk_src = "board-override";
	}

	/* 2. Live FDT SE discovery: node name, pinctrl-0 pins/mux/drive, and clocks GCC ID. */
	nami_fdt_node_t se_node = geni_find_se_fdt_node(se_pa, proto);
	if (se_node != NAMI_FDT_NODE_INVALID) {
		const char *nname = nami_fdt_node_name(se_node);
		if (nname != NULL && nname[0] != '\0') {
			geni_copy_cstr(out->name, sizeof(out->name), nname);
		}
		if (geni_resolve_fdt_pinctrl(se_node, out)) {
			out->pins_from_fdt = true;
		}
		if (!out->clk_found && geni_lookup_clk_by_fdt_clocks(se_node, se_pa, &out->clk)) {
			out->clk_found = true;
			out->clk_src = "fdt-clocks";
		}
	}

	/* 3. PA-based fallback from per-SoC wrapper table when FDT or clocks property is absent. */
	if (!out->clk_found && geni_lookup_clk_by_pa(geni_get_board_soc(), se_pa, &out->clk)) {
		out->clk_found = true;
		out->clk_src = "soc-pa-fallback";
	}

	return true;
}

/* =========================================================================
 * 2. Kernel MMIO / FIFO / Mutex / Bus-Broker implementation
 * ========================================================================= */
#ifdef KERNEL

#define GENI_MAX_BUSES   8u
#define GENI_MAX_FILTERS 4u
#define GENI_PACK0_BYTE  0x0007f8feu
#define GENI_PACK1_BYTE  0x000ffefeu

#define GENI_I2C_NACK    (1u << 10)
#define GENI_I2C_ERRORS  (0x3eu | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13) | (3u << 24) | (3u << 28))
#define GENI_I2C_EVENTS  (NAMI_GENI_CMD_DONE | GENI_I2C_ERRORS | NAMI_GENI_RX_WM_IRQ | \
                          NAMI_GENI_RX_LAST_IRQ | NAMI_GENI_TX_WM_IRQ)

#define GENI_SPI_ERRORS  (0x3eu | (3u << 28))
#define GENI_SPI_EVENTS  (NAMI_GENI_CMD_DONE | GENI_SPI_ERRORS | NAMI_GENI_RX_WM_IRQ | \
                          NAMI_GENI_RX_LAST_IRQ | NAMI_GENI_TX_WM_IRQ)
#define GENI_SPI_TX_ONLY   1u
#define GENI_SPI_RX_ONLY   2u
#define GENI_SPI_TX_AND_RX 3u

struct geni_tx_filter {
	uint8_t                    addr;
	bool                       required;
	nami_geni_i2c_tx_filter_t  fn;
};

struct nami_geni_bus {
	uint64_t      se_pa;
	char          name_buf[32];
	const char   *name;
	unsigned      proto;
	vm_offset_t   se;
	lck_mtx_t     mtx;
	bool          mtx_inited;
	bool          ready;
	bool          dead;
	uint32_t      khz;
	uint32_t      tx_depth;
	uint32_t      rx_depth;
	uint32_t      fifo_words;
	uint32_t      irq_last;
	struct geni_tx_filter filters[GENI_MAX_FILTERS];
	unsigned      nfilters;
};

static LCK_GRP_DECLARE(geni_grp, "nami_geni");
static LCK_MTX_DECLARE(geni_pool_mtx, &geni_grp);
static struct nami_geni_bus geni_buses[GENI_MAX_BUSES];
static unsigned geni_bus_n;
static vm_offset_t geni_gcc_va;

static vm_offset_t
geni_gcc_map(void)
{
	vm_offset_t va = __atomic_load_n(&geni_gcc_va, __ATOMIC_ACQUIRE);
	if (va != 0) {
		return va;
	}
	uint64_t gcc_pa = 0;
	if (!nami_soc_pa(NAMI_PA_GCC, &gcc_pa)) {
		return 0;
	}
	va = ml_io_map((vm_offset_t)gcc_pa, 0x60000);
	if (va != 0) {
		__atomic_store_n(&geni_gcc_va, va, __ATOMIC_RELEASE);
	}
	return va;
}

static bool
geni_wait_clear(vm_offset_t base, uint32_t off, uint32_t mask, unsigned loops)
{
	for (unsigned i = 0; i < loops; ++i) {
		if (!(nami_geni_rd(base, off) & mask)) {
			return true;
		}
		delay(1);
	}
	return false;
}

bool
nami_geni_se_wait(vm_offset_t se_va, uint32_t off, uint32_t mask, bool set, unsigned us)
{
	for (unsigned i = 0; i <= us; i += 10) {
		if (!!(nami_geni_rd(se_va, off) & mask) == set) {
			return true;
		}
		delay(10);
	}
	return false;
}

bool
nami_geni_clocks_enable(const struct nami_geni_clk_desc *clk, const char *tag)
{
	if (!clk || (clk->vote_off == 0 && clk->rcg_off == 0 && clk->nbranches == 0)) {
		return true;
	}
	vm_offset_t gcc = geni_gcc_map();
	if (!gcc) {
		printf("NAMI GENI (%s): missing GCC mapping\n", tag ? tag : "?");
		return false;
	}
	if (clk->vote_off != 0 && clk->vote_bits != 0) {
		uint32_t cur = nami_geni_rd(gcc, clk->vote_off);
		if ((cur & clk->vote_bits) != clk->vote_bits) {
			nami_geni_wr(gcc, clk->vote_off, cur | clk->vote_bits);
		}
	}
	if (clk->rcg_off != 0) {
		uint32_t cfg = nami_geni_rd(gcc, clk->rcg_off + 4u);
		uint32_t dfs = nami_geni_rd(gcc, clk->rcg_off + 0x14u);
		if (dfs & 1u) {
			uint32_t dcfg = nami_geni_rd(gcc, clk->rcg_off + 0x1cu);
			if ((dcfg & 0x371fu) != 1u) {
				printf("NAMI GENI (%s): DFS level 0 %#x is not XO/1\n", tag ? tag : "?", dcfg);
				return false;
			}
		} else if ((cfg & 0x371fu) != 1u || (cfg & (1u << 20)) != 0) {
			/* Skip RCG update if already running at XO/1 (19.2 MHz). */
			cfg = (cfg & ~(0x371fu | (1u << 20))) | 1u;
			nami_geni_wr(gcc, clk->rcg_off + 4u, cfg);
			nami_geni_wr(gcc, clk->rcg_off, nami_geni_rd(gcc, clk->rcg_off) | 1u);
			if (!geni_wait_clear(gcc, clk->rcg_off, 1u, 5000)) {
				printf("NAMI GENI (%s): RCG update timeout\n", tag ? tag : "?");
				return false;
			}
		}
	}
	for (unsigned i = 0; i < clk->nbranches && i < NAMI_GENI_MAX_BRANCHES; ++i) {
		uint32_t br = clk->branches[i];
		uint32_t cbcr = nami_geni_rd(gcc, br);
		if (cbcr & 2u) {
			continue; /* hardware clock-gated branch reads CLK_OFF=1 while idle */
		}
		if (!geni_wait_clear(gcc, br, 1u << 31, 5000)) {
			printf("NAMI GENI (%s): GCC branch %#x halted (%#x)\n",
			    tag ? tag : "?", br, nami_geni_rd(gcc, br));
			return false;
		}
	}
	return true;
}

bool
nami_geni_se_probe(uint64_t se_pa, uint64_t wrap_pa, unsigned want_proto,
    const char *tag, struct nami_geni_se_info *out)
{
	if (!se_pa || !out) {
		return false;
	}
	vm_offset_t se = ml_io_map((vm_offset_t)se_pa, 0x4000);
	vm_offset_t wrap = wrap_pa ? ml_io_map((vm_offset_t)wrap_pa, 0x1000) : 0;
	if (!se || (wrap_pa && !wrap)) {
		printf("NAMI GENI (%s): MMIO mapping failed\n", tag ? tag : "?");
		return false;
	}
	uint32_t fw = nami_geni_rd(se, NAMI_GENI_FW_REVISION);
	uint32_t ifd = nami_geni_rd(se, NAMI_GENI_IF_DISABLE_RO);
	uint32_t p0 = nami_geni_rd(se, NAMI_GENI_HW_PARAM_0);
	uint32_t p1 = nami_geni_rd(se, NAMI_GENI_HW_PARAM_1);
	unsigned proto = (fw >> 8) & 0xffu;
	uint32_t tx_w = (p0 >> 24) & 0x3fu, rx_w = (p1 >> 24) & 0x3fu;
	uint32_t tx_d = (p0 >> 16) & 0x3fu, rx_d = (p1 >> 16) & 0x3fu;

	if (proto != want_proto || (ifd & 1u) || tx_w != 32u || rx_w != 32u || tx_d < 2u || rx_d < 2u) {
		printf("NAMI GENI (%s): bad FW/FIFO (fw=%#x proto=%u want=%u ifd=%#x tx=%ux%u rx=%ux%u)\n",
		    tag ? tag : "?", fw, proto, want_proto, ifd, tx_d, tx_w, rx_d, rx_w);
		return false;
	}
	out->se_va = se;
	out->wrap_va = wrap;
	out->fw_rev = fw;
	out->qup_ver = wrap ? nami_geni_rd(wrap, 0x4) : 0;
	out->tx_depth = tx_d;
	out->tx_width = tx_w;
	out->rx_depth = rx_d;
	out->rx_width = rx_w;
	return true;
}

void
nami_geni_se_fifo_common_init(vm_offset_t se)
{
	nami_geni_wr(se, NAMI_GENI_GSI_EVENT_EN, 0);
	nami_geni_wr(se, NAMI_GENI_SE_IRQ_EN, 0);
	nami_geni_wr(se, NAMI_GENI_S_IRQ_EN, 0);
	nami_geni_wr(se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
	nami_geni_wr(se, NAMI_GENI_S_IRQ_CLEAR, 0xffffffffu);
	nami_geni_wr(se, NAMI_GENI_DMA_TX_IRQ_CLR, 0xffffffffu);
	nami_geni_wr(se, NAMI_GENI_DMA_RX_IRQ_CLR, 0xffffffffu);
	nami_geni_wr(se, NAMI_GENI_DMA_MODE_EN, 0);
	nami_geni_wr(se, NAMI_GENI_CGC_CTRL, nami_geni_rd(se, NAMI_GENI_CGC_CTRL) | 0x7fu);
	nami_geni_wr(se, NAMI_GENI_DMA_GEN_CFG, nami_geni_rd(se, NAMI_GENI_DMA_GEN_CFG) | 0x0fu);
	nami_geni_wr(se, NAMI_GENI_OUTPUT_CTRL, 0x7fu);
	nami_geni_wr(se, NAMI_GENI_FORCE_DEFAULT, 1u);
}

void
nami_geni_se_cancel_abort_m(vm_offset_t se)
{
	nami_geni_wr(se, NAMI_GENI_M_CMD_CTRL, 1u << 2);
	if (!nami_geni_se_wait(se, NAMI_GENI_M_IRQ_STATUS, NAMI_GENI_CMD_CANCEL, true, 2000)) {
		nami_geni_wr(se, NAMI_GENI_M_CMD_CTRL, 1u << 1);
		(void)nami_geni_se_wait(se, NAMI_GENI_M_IRQ_STATUS, NAMI_GENI_CMD_ABORT, true, 2000);
	}
	nami_geni_wr(se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
}

void
nami_geni_se_cancel_abort_s(vm_offset_t se)
{
	if (nami_geni_rd(se, NAMI_GENI_STATUS) & NAMI_GENI_S_ACTIVE) {
		nami_geni_wr(se, NAMI_GENI_S_CMD_CTRL, 1u << 2);
		if (!nami_geni_se_wait(se, NAMI_GENI_S_IRQ_STATUS, NAMI_GENI_CMD_CANCEL, true, 2000)) {
			nami_geni_wr(se, NAMI_GENI_S_CMD_CTRL, 1u << 1);
			(void)nami_geni_se_wait(se, NAMI_GENI_S_CMD_CTRL, 1u << 1, false, 2000);
			nami_geni_wr(se, NAMI_GENI_FORCE_DEFAULT, 1u);
		}
	}
	nami_geni_wr(se, NAMI_GENI_S_IRQ_CLEAR, 0xffffffffu);
}

static struct nami_geni_bus *
geni_bus_find_or_alloc(uint64_t se_pa, const char *name, unsigned proto)
{
	lck_mtx_lock(&geni_pool_mtx);
	for (unsigned i = 0; i < geni_bus_n; ++i) {
		if (geni_buses[i].se_pa == se_pa) {
			struct nami_geni_bus *b = &geni_buses[i];
			if (name && (!b->name || !strcmp(b->name, "geni") || !strcmp(b->name, "i2c") ||
			    !strcmp(b->name, "spi"))) {
				geni_copy_cstr(b->name_buf, sizeof(b->name_buf), name);
				b->name = b->name_buf;
			}
			lck_mtx_unlock(&geni_pool_mtx);
			return b;
		}
	}
	if (geni_bus_n >= GENI_MAX_BUSES) {
		lck_mtx_unlock(&geni_pool_mtx);
		printf("NAMI GENI: bus pool full (%u)\n", GENI_MAX_BUSES);
		return NULL;
	}
	struct nami_geni_bus *b = &geni_buses[geni_bus_n++];
	bzero(b, sizeof(*b));
	b->se_pa = se_pa;
	geni_copy_cstr(b->name_buf, sizeof(b->name_buf), name ? name : "geni");
	b->name = b->name_buf;
	b->proto = proto;
	lck_mtx_init(&b->mtx, &geni_grp, LCK_ATTR_NULL);
	b->mtx_inited = true;
	lck_mtx_unlock(&geni_pool_mtx);
	return b;
}

static void
geni_i2c_apply_khz_locked(struct nami_geni_bus *b, uint32_t khz)
{
	/* Linux drivers/i2c/busses/i2c-qcom-geni.c timing table for 19.2 MHz SE clock */
	if (khz >= 400u) {
		nami_geni_wr(b->se, NAMI_GENI_M_CLK_CFG, (2u << 4) | 1u);
		nami_geni_wr(b->se, NAMI_GENI_I2C_SCL, (5u << 20) | (12u << 10) | 24u);
		b->khz = 400u;
	} else {
		nami_geni_wr(b->se, NAMI_GENI_M_CLK_CFG, (7u << 4) | 1u);
		nami_geni_wr(b->se, NAMI_GENI_I2C_SCL, (10u << 20) | (11u << 10) | 26u);
		b->khz = 100u;
	}
}

static void
geni_abort_locked(struct nami_geni_bus *b)
{
	nami_geni_wr(b->se, NAMI_GENI_M_CMD_CTRL, 2u);
	bool done = false;
	for (unsigned i = 0; i < 5000; ++i) {
		if (nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS) & NAMI_GENI_CMD_ABORT) {
			done = true;
			break;
		}
		delay(1);
	}
	for (unsigned i = 0; i < 64 && (nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu); ++i) {
		(void)nami_geni_rd(b->se, NAMI_GENI_RX_FIFO);
	}
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
	if (!done || !geni_wait_clear(b->se, NAMI_GENI_STATUS, NAMI_GENI_M_ACTIVE, 5000)) {
		b->dead = true;
		printf("NAMI GENI (%s): abort failed status=%#x irq=%#x; stopping\n",
		    b->name, nami_geni_rd(b->se, NAMI_GENI_STATUS),
		    nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS));
	}
}

struct nami_geni_bus *
nami_geni_i2c_open(const struct nami_geni_i2c_cfg *cfg)
{
	if (!cfg || cfg->se_pa == 0) {
		return NULL;
	}
	struct nami_geni_bus *b = geni_bus_find_or_alloc(cfg->se_pa, cfg->name, NAMI_GENI_PROTO_I2C);
	if (!b) {
		return NULL;
	}
	lck_mtx_lock(&b->mtx);
	if (b->ready) {
		lck_mtx_unlock(&b->mtx);
		return b;
	}
	if (b->dead) {
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	if (!nami_geni_clocks_enable(&cfg->clk, b->name)) {
		if (cfg->latch_fail) {
			b->dead = true;
		}
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	unsigned sda_func = cfg->pin_sda_func ? cfg->pin_sda_func : cfg->pin_func;
	unsigned scl_func = cfg->pin_scl_func ? cfg->pin_scl_func : cfg->pin_func;
	if (sda_func != 0) {
		(void)nami_gpio_cfg(cfg->pin_sda, sda_func, NAMI_GPIO_PULL_NONE, cfg->pin_drive, false, false);
	}
	if (scl_func != 0) {
		(void)nami_gpio_cfg(cfg->pin_scl, scl_func, NAMI_GPIO_PULL_NONE, cfg->pin_drive, false, false);
	}
	struct nami_geni_se_info info;
	if (!nami_geni_se_probe(cfg->se_pa, 0, NAMI_GENI_PROTO_I2C, b->name, &info)) {
		if (cfg->latch_fail) {
			b->dead = true;
		}
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	b->se = info.se_va;
	b->tx_depth = info.tx_depth;
	b->rx_depth = info.rx_depth;
	if (nami_geni_rd(b->se, NAMI_GENI_STATUS) & 0x1001u) {
		printf("NAMI GENI (%s): SE busy (another EE?)\n", b->name);
		if (cfg->latch_fail) {
			b->dead = true;
		}
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	nami_geni_se_fifo_common_init(b->se);
	nami_geni_wr(b->se, NAMI_GENI_CLK_SEL, 0);
	geni_i2c_apply_khz_locked(b, cfg->khz ? cfg->khz : 100u);
	nami_geni_wr(b->se, NAMI_GENI_BYTE_GRAN, 0);
	nami_geni_wr(b->se, NAMI_GENI_TX_PACK0, GENI_PACK0_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_TX_PACK1, GENI_PACK1_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_RX_PACK0, GENI_PACK0_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_RX_PACK1, GENI_PACK1_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_TX_WM, 0);
	nami_geni_wr(b->se, NAMI_GENI_RX_WM, 0);
	nami_geni_wr(b->se, NAMI_GENI_RX_RFR_WM, b->rx_depth - 1u);
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_EN, GENI_I2C_EVENTS);
	b->ready = nami_geni_rd(b->se, NAMI_GENI_TX_PACK0) == GENI_PACK0_BYTE &&
	    nami_geni_rd(b->se, NAMI_GENI_RX_PACK0) == GENI_PACK0_BYTE &&
	    !(nami_geni_rd(b->se, NAMI_GENI_TX_FIFO_STATUS) & 0xfffffffu) &&
	    !(nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu);
	if (!b->ready && cfg->latch_fail) {
		b->dead = true;
	}
	printf("NAMI GENI (%s): I2C %s (%u kHz, fw=%#x tx=%u rx=%u pins=%u/%u func=%u/%u)\n",
	    b->name, b->ready ? "ready" : "FAILED", b->khz, info.fw_rev, b->tx_depth, b->rx_depth,
	    cfg->pin_sda, cfg->pin_scl, sda_func, scl_func);
	bool ok = b->ready;
	lck_mtx_unlock(&b->mtx);
	return ok ? b : NULL;
}

static bool
geni_i2c_tx_check_locked(struct nami_geni_bus *b, uint8_t addr, const uint8_t *tx, unsigned nt)
{
	for (unsigned i = 0; i < b->nfilters; ++i) {
		if (b->filters[i].addr == addr) {
			if (!b->filters[i].fn) {
				return !b->filters[i].required;
			}
			return b->filters[i].fn(tx, nt);
		}
	}
	return true;
}

int
nami_geni_i2c_set_filter(struct nami_geni_bus *b, uint8_t addr, nami_geni_i2c_tx_filter_t fn)
{
	if (!b) {
		return EINVAL;
	}
	lck_mtx_lock(&b->mtx);
	for (unsigned i = 0; i < b->nfilters; ++i) {
		if (b->filters[i].addr == addr) {
			b->filters[i].fn = fn;
			b->filters[i].required = (fn != NULL);
			lck_mtx_unlock(&b->mtx);
			return 0;
		}
	}
	if (b->nfilters >= GENI_MAX_FILTERS) {
		lck_mtx_unlock(&b->mtx);
		return ENOSPC;
	}
	b->filters[b->nfilters].addr = addr;
	b->filters[b->nfilters].fn = fn;
	b->filters[b->nfilters].required = (fn != NULL);
	b->nfilters++;
	lck_mtx_unlock(&b->mtx);
	return 0;
}

int
nami_geni_i2c_require_filter_pa(uint64_t se_pa, uint8_t addr, nami_geni_i2c_tx_filter_t fn)
{
	if (se_pa == 0) {
		return ENODEV;
	}
	struct nami_geni_bus *b = geni_bus_find_or_alloc(se_pa, "i2c", NAMI_GENI_PROTO_I2C);
	if (!b) {
		return ENOMEM;
	}
	return nami_geni_i2c_set_filter(b, addr, fn);
}

int
nami_geni_i2c_require_filter(nami_pa_id_t se_id, uint8_t addr, nami_geni_i2c_tx_filter_t fn)
{
	uint64_t se_pa = 0;
	if (!nami_soc_pa(se_id, &se_pa) || se_pa == 0) {
		return ENODEV;
	}
	return nami_geni_i2c_require_filter_pa(se_pa, addr, fn);
}

int
nami_geni_i2c_set_khz(struct nami_geni_bus *b, uint32_t khz)
{
	if (!b || (khz != 100u && khz != 400u)) {
		return EINVAL;
	}
	lck_mtx_lock(&b->mtx);
	if (b->ready && !b->dead && b->se != 0 && geni_wait_clear(b->se, NAMI_GENI_STATUS, NAMI_GENI_M_ACTIVE, 5000)) {
		geni_i2c_apply_khz_locked(b, khz);
	} else {
		b->khz = khz;
	}
	lck_mtx_unlock(&b->mtx);
	return 0;
}

uint32_t
nami_geni_i2c_get_khz(struct nami_geni_bus *b)
{
	return b ? b->khz : 0;
}

uint32_t
nami_geni_bus_last_irq(struct nami_geni_bus *b)
{
	return b ? b->irq_last : 0;
}

bool
nami_geni_bus_ready(struct nami_geni_bus *b)
{
	return b && b->ready && !b->dead;
}

static int
geni_i2c_msg_locked(struct nami_geni_bus *b, uint8_t addr, const uint8_t *tx, unsigned nt,
    uint8_t *rx, unsigned nr, bool stretch)
{
	if (!b->ready || b->dead || nt > 64u || nr > 64u || (nt && nr) || (!nt && !nr)) {
		return EIO;
	}
	if (!geni_wait_clear(b->se, NAMI_GENI_STATUS, NAMI_GENI_M_ACTIVE, 5000)) {
		b->dead = true;
		return EBUSY;
	}
	unsigned sent = 0, got = 0;
	int err = ETIMEDOUT;
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
	nami_geni_wr(b->se, NAMI_GENI_TX_WM, nt ? 1u : 0u);
	nami_geni_wr(b->se, nr ? NAMI_GENI_RX_LEN : NAMI_GENI_TX_LEN, nr ? nr : nt);
	nami_geni_wr(b->se, NAMI_GENI_M_CMD0, ((nr ? 2u : 1u) << 27) | ((uint32_t)addr << 9) | (stretch ? 4u : 0u));

	for (unsigned i = 0; i < 20000; ++i) {
		uint32_t irq = b->irq_last = nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS);
		if (irq & GENI_I2C_ERRORS) {
			err = (irq & GENI_I2C_NACK) ? ENXIO : EIO;
			for (unsigned j = 0; j < 5000 && !(irq & NAMI_GENI_CMD_DONE); ++j) {
				delay(1);
				irq = nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS);
			}
			if ((irq & NAMI_GENI_CMD_DONE) && !(nami_geni_rd(b->se, NAMI_GENI_STATUS) & NAMI_GENI_M_ACTIVE)) {
				nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, irq);
				return err;
			}
			break;
		}
		if (nt && !sent && (irq & NAMI_GENI_TX_WM_IRQ)) {
			for (unsigned w = 0; w * 4u < nt; ++w) {
				uint32_t word = 0;
				for (unsigned j = 0; j < 4 && w * 4u + j < nt; ++j) {
					word |= (uint32_t)tx[w * 4u + j] << (8u * j);
				}
				nami_geni_wr(b->se, NAMI_GENI_TX_FIFO, word);
			}
			sent = nt;
			nami_geni_wr(b->se, NAMI_GENI_TX_WM, 0);
		}
		uint32_t count = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu;
		if (count > (nr > 8u ? b->rx_depth : 4u)) {
			err = EIO;
			break;
		}
		while (count--) {
			uint32_t word = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO);
			for (unsigned j = 0; j < 4 && got < nr; ++j) {
				rx[got++] = (uint8_t)(word >> (8u * j));
			}
		}
		if (irq & NAMI_GENI_CMD_DONE) {
			irq = nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS);
			if (irq & GENI_I2C_ERRORS) {
				continue;
			}
			nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, irq);
			return (got == nr && sent == nt) ? 0 : EIO;
		}
		nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR,
		    irq & (NAMI_GENI_RX_WM_IRQ | NAMI_GENI_RX_LAST_IRQ | NAMI_GENI_TX_WM_IRQ));
		delay(1);
	}
	geni_abort_locked(b);
	return err;
}

int
nami_geni_i2c_xfer(struct nami_geni_bus *b, uint8_t addr, const uint8_t *tx, unsigned nt,
    uint8_t *rx, unsigned nr)
{
	if (!b || (!nt && !nr) || nt > 64u || nr > 64u) {
		return EINVAL;
	}
	lck_mtx_lock(&b->mtx);
	if (!b->ready || b->dead) {
		lck_mtx_unlock(&b->mtx);
		return ENXIO;
	}
	if (nt && !geni_i2c_tx_check_locked(b, addr, tx, nt)) {
		lck_mtx_unlock(&b->mtx);
		return EPERM;
	}
	int err = 0;
	if (nt) {
		err = geni_i2c_msg_locked(b, addr, tx, nt, NULL, 0, nr != 0);
	}
	if (!err && nr) {
		err = geni_i2c_msg_locked(b, addr, NULL, 0, rx, nr, false);
	}
	lck_mtx_unlock(&b->mtx);
	return err;
}

/* ---- SPI bus ---- */

struct nami_geni_bus *
nami_geni_spi_open(const struct nami_geni_spi_cfg *cfg)
{
	if (!cfg || cfg->se_pa == 0) {
		return NULL;
	}
	struct nami_geni_bus *b = geni_bus_find_or_alloc(cfg->se_pa, cfg->name, NAMI_GENI_PROTO_SPI);
	if (!b) {
		return NULL;
	}
	lck_mtx_lock(&b->mtx);
	if (b->ready) {
		lck_mtx_unlock(&b->mtx);
		return b;
	}
	if (b->dead) {
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	if (!nami_geni_clocks_enable(&cfg->clk, b->name)) {
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	for (unsigned i = 0; i < cfg->npins && i < 4u; ++i) {
		unsigned fn = cfg->pin_funcs[i] ? cfg->pin_funcs[i] : cfg->pin_func;
		(void)nami_gpio_cfg(cfg->pins[i], fn, NAMI_GPIO_PULL_NONE, cfg->pin_drive, false, false);
	}
	struct nami_geni_se_info info;
	if (!nami_geni_se_probe(cfg->se_pa, 0, NAMI_GENI_PROTO_SPI, b->name, &info) ||
	    info.tx_depth < 4u || info.rx_depth < 4u) {
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	b->se = info.se_va;
	b->tx_depth = info.tx_depth;
	b->rx_depth = info.rx_depth;
	b->fifo_words = info.tx_depth < info.rx_depth ? info.tx_depth : info.rx_depth;
	if (nami_geni_rd(b->se, NAMI_GENI_STATUS) & 0x1001u) {
		printf("NAMI GENI (%s): SPI SE busy\n", b->name);
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	nami_geni_se_fifo_common_init(b->se);
	nami_geni_wr(b->se, NAMI_GENI_LOOPBACK, nami_geni_rd(b->se, NAMI_GENI_LOOPBACK) & ~3u);
	nami_geni_wr(b->se, NAMI_GENI_SPI_DEMUX, cfg->cs & 3u);
	uint32_t cpha = nami_geni_rd(b->se, NAMI_GENI_SPI_CPHA);
	nami_geni_wr(b->se, NAMI_GENI_SPI_CPHA, cfg->cpha ? (cpha | 1u) : (cpha & ~1u));
	uint32_t cpol = nami_geni_rd(b->se, NAMI_GENI_SPI_CPOL);
	nami_geni_wr(b->se, NAMI_GENI_SPI_CPOL, cfg->cpol ? (cpol | 4u) : (cpol & ~4u));
	nami_geni_wr(b->se, NAMI_GENI_SPI_INV, 0);
	nami_geni_wr(b->se, NAMI_GENI_CLK_SEL, 0);
	uint32_t div = cfg->mclk_div ? cfg->mclk_div : 4u;
	nami_geni_wr(b->se, NAMI_GENI_M_CLK_CFG, (div << 4) | 1u);
	nami_geni_wr(b->se, NAMI_GENI_SPI_DELAY, 0);
	unsigned wbits = cfg->word_bits >= 4u ? cfg->word_bits : 8u;
	nami_geni_wr(b->se, NAMI_GENI_TX_WORD_LEN,
	    (nami_geni_rd(b->se, NAMI_GENI_TX_WORD_LEN) & ~0x3ffu) | (wbits - 4u));
	nami_geni_wr(b->se, NAMI_GENI_TX_TRANS_CFG, nami_geni_rd(b->se, NAMI_GENI_TX_TRANS_CFG) & ~1u);
	nami_geni_wr(b->se, NAMI_GENI_RX_WORD_LEN,
	    (nami_geni_rd(b->se, NAMI_GENI_RX_WORD_LEN) & ~0x3ffu) | (wbits - 4u));
	nami_geni_wr(b->se, NAMI_GENI_RX_TRANS_CFG, nami_geni_rd(b->se, NAMI_GENI_RX_TRANS_CFG) & ~1u);
	nami_geni_wr(b->se, NAMI_GENI_BYTE_GRAN, 0);
	nami_geni_wr(b->se, NAMI_GENI_TX_PACK0, GENI_PACK0_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_TX_PACK1, GENI_PACK1_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_RX_PACK0, GENI_PACK0_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_RX_PACK1, GENI_PACK1_BYTE);
	nami_geni_wr(b->se, NAMI_GENI_TX_WM, 0);
	nami_geni_wr(b->se, NAMI_GENI_RX_WM, 0);
	nami_geni_wr(b->se, NAMI_GENI_RX_RFR_WM, b->rx_depth - 2u);
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_EN, GENI_SPI_EVENTS);
	if ((nami_geni_rd(b->se, NAMI_GENI_TX_FIFO_STATUS) & 0xfffffffu) ||
	    (nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu)) {
		printf("NAMI GENI (%s): inherited SPI FIFO data\n", b->name);
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return NULL;
	}
	b->ready = true;
	printf("NAMI GENI (%s): SPI ready (fw=%#x fifo=%u words div=%u npins=%u)\n",
	    b->name, info.fw_rev, b->fifo_words, div, cfg->npins);
	lck_mtx_unlock(&b->mtx);
	return b;
}

unsigned
nami_geni_spi_fifo_words(struct nami_geni_bus *b)
{
	return b ? b->fifo_words : 0;
}

int
nami_geni_spi_xfer_duplex(struct nami_geni_bus *b, const uint8_t *tx, uint8_t *rx,
    size_t len, uint32_t flags)
{
	(void)flags;
	if (!b || (!tx && !rx) || len == 0 || len > 0xffffffu) {
		return EINVAL;
	}
	bool do_tx = (tx != NULL);
	bool do_rx = (rx != NULL);
	unsigned total_words = (unsigned)((len + 3u) / 4u);
	lck_mtx_lock(&b->mtx);
	if (!b->ready || b->dead) {
		lck_mtx_unlock(&b->mtx);
		return EIO;
	}
	if (!geni_wait_clear(b->se, NAMI_GENI_STATUS, NAMI_GENI_M_ACTIVE, 5000)) {
		b->dead = true;
		lck_mtx_unlock(&b->mtx);
		return EBUSY;
	}
	unsigned tx_words_sent = 0;
	size_t got = 0;
	unsigned op = (do_tx && do_rx) ? GENI_SPI_TX_AND_RX
	    : (do_tx ? GENI_SPI_TX_ONLY : GENI_SPI_RX_ONLY);
	nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, 0xffffffffu);
	nami_geni_wr(b->se, NAMI_GENI_TX_LEN, do_tx ? (uint32_t)len : 0u);
	nami_geni_wr(b->se, NAMI_GENI_RX_LEN, do_rx ? (uint32_t)len : 0u);
	nami_geni_wr(b->se, NAMI_GENI_TX_WM, do_tx ? 1u : 0u);
	nami_geni_wr(b->se, NAMI_GENI_M_CMD0, op << 27);

	for (unsigned i = 0; i < 40000; ++i) {
		uint32_t irq = b->irq_last = nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS);
		if (irq & GENI_SPI_ERRORS) {
			printf("NAMI GENI (%s): SPI xfer error op=%u irq=%#x\n", b->name, op, irq);
			break;
		}
		if (do_tx && tx_words_sent < total_words) {
			uint32_t tx_used = nami_geni_rd(b->se, NAMI_GENI_TX_FIFO_STATUS) & 0xfffffffu;
			while (tx_words_sent < total_words && tx_used < b->tx_depth) {
				uint32_t word = 0;
				size_t base = (size_t)tx_words_sent * 4u;
				for (unsigned j = 0; j < 4 && base + j < len; ++j) {
					word |= (uint32_t)tx[base + j] << (8u * j);
				}
				nami_geni_wr(b->se, NAMI_GENI_TX_FIFO, word);
				tx_words_sent++;
				tx_used++;
			}
			if (tx_words_sent >= total_words) {
				nami_geni_wr(b->se, NAMI_GENI_TX_WM, 0);
			}
		}
		if (do_rx) {
			uint32_t count = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu;
			while (count-- && got < len) {
				uint32_t word = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO);
				for (unsigned j = 0; j < 4 && got < len; ++j) {
					rx[got++] = (uint8_t)(word >> (8u * j));
				}
			}
		}
		if (irq & NAMI_GENI_CMD_DONE) {
			if (do_rx && got < len) {
				uint32_t count = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO_STATUS) & 0x1ffffffu;
				while (count-- && got < len) {
					uint32_t word = nami_geni_rd(b->se, NAMI_GENI_RX_FIFO);
					for (unsigned j = 0; j < 4 && got < len; ++j) {
						rx[got++] = (uint8_t)(word >> (8u * j));
					}
				}
			}
			nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR, irq);
			if ((!do_tx || tx_words_sent == total_words) && (!do_rx || got == len)) {
				lck_mtx_unlock(&b->mtx);
				return 0;
			}
			if (do_rx && got < len) {
				continue; /* final RX words may land right after DONE */
			}
			break;
		}
		nami_geni_wr(b->se, NAMI_GENI_M_IRQ_CLEAR,
		    irq & (NAMI_GENI_RX_WM_IRQ | NAMI_GENI_RX_LAST_IRQ | NAMI_GENI_TX_WM_IRQ));
		delay(1);
	}
	printf("NAMI GENI (%s): SPI xfer op=%u len=%zu txw=%u/%u got=%zu irq=%#x status=%#x\n",
	    b->name, op, len, tx_words_sent, total_words, got,
	    nami_geni_rd(b->se, NAMI_GENI_M_IRQ_STATUS),
	    nami_geni_rd(b->se, NAMI_GENI_STATUS));
	geni_abort_locked(b);
	lck_mtx_unlock(&b->mtx);
	return EIO;
}

int
nami_geni_spi_xfer(struct nami_geni_bus *b, bool is_tx, uint8_t *buf, unsigned len)
{
	if (!b || !buf || len == 0) {
		return EINVAL;
	}
	unsigned words = (len + 3u) / 4u;
	if (words > b->fifo_words) {
		return EIO;
	}
	return nami_geni_spi_xfer_duplex(b, is_tx ? buf : NULL, is_tx ? NULL : buf, len, 0u);
}

/*
 * Data-driven SE open helpers (SYS-46): resolve clocks, pins, mux functions,
 * and drive strength from live FDT (`pinctrl-0` + `clocks`), per-SoC GCC wrapper
 * tables (SM7250/SM7150/SM8150), and optional `/chosen/nami-board` overrides.
 */
struct nami_geni_bus *
nami_geni_i2c_open_pa(uint64_t se_pa, uint32_t khz, bool latch_fail)
{
	if (se_pa == 0) {
		return NULL;
	}
	struct nami_geni_resolved_se res;
	if (!nami_geni_resolve_se_config(se_pa, NAMI_GENI_PROTO_I2C, &res)) {
		return NULL;
	}

	struct nami_geni_i2c_cfg cfg;
	bzero(&cfg, sizeof(cfg));
	cfg.se_pa = se_pa;
	cfg.khz = khz;
	cfg.latch_fail = latch_fail;
	cfg.name = res.name;
	cfg.clk = res.clk;
	cfg.pin_drive = res.pin_drive;
	if (res.npins >= 2u) {
		cfg.pin_sda = res.pins[0];
		cfg.pin_scl = res.pins[1];
		cfg.pin_sda_func = res.pin_funcs[0];
		cfg.pin_scl_func = res.pin_funcs[1];
		cfg.pin_func = res.pin_funcs[0];
	}
	printf("NAMI GENI (%s): FDT/table resolve clk=%s pins=%s(%u)\n",
	    res.name, res.clk_src, res.pins_from_fdt ? "fdt-pinctrl" : "warm", res.npins);
	return nami_geni_i2c_open(&cfg);
}

struct nami_geni_bus *
nami_geni_i2c_open_se(nami_pa_id_t se_id, uint32_t khz, bool latch_fail)
{
	uint64_t se_pa = 0;
	if (!nami_soc_pa(se_id, &se_pa) || se_pa == 0) {
		return NULL;
	}
	return nami_geni_i2c_open_pa(se_pa, khz, latch_fail);
}

static struct nami_geni_bus *
geni_spi_open_pa_ex(uint64_t se_pa, unsigned cs, uint32_t mclk_div, bool cpol, bool cpha,
    unsigned word_bits)
{
	if (se_pa == 0) {
		return NULL;
	}
	struct nami_geni_resolved_se res;
	if (!nami_geni_resolve_se_config(se_pa, NAMI_GENI_PROTO_SPI, &res)) {
		return NULL;
	}

	struct nami_geni_spi_cfg cfg;
	bzero(&cfg, sizeof(cfg));
	cfg.se_pa = se_pa;
	cfg.mclk_div = mclk_div ? mclk_div : 4u;
	cfg.cpol = cpol;
	cfg.cpha = cpha;
	cfg.cs = cs;
	cfg.word_bits = word_bits >= 4u ? word_bits : 8u;
	cfg.name = res.name;
	cfg.clk = res.clk;
	cfg.npins = res.npins;
	cfg.pin_drive = res.pin_drive;
	for (unsigned i = 0; i < res.npins && i < 4u; i++) {
		cfg.pins[i] = res.pins[i];
		cfg.pin_funcs[i] = res.pin_funcs[i];
	}
	cfg.pin_func = res.npins ? res.pin_funcs[0] : 0u;

	printf("NAMI GENI (%s): FDT/table resolve clk=%s pins=%s(%u)\n",
	    res.name, res.clk_src, res.pins_from_fdt ? "fdt-pinctrl" : "warm", res.npins);
	return nami_geni_spi_open(&cfg);
}

struct nami_geni_bus *
nami_geni_spi_open_pa(uint64_t se_pa, unsigned cs, bool cpol, bool cpha)
{
	return geni_spi_open_pa_ex(se_pa, cs, 4u, cpol, cpha, 8u);
}

struct nami_geni_bus *
nami_geni_spi_open_se(nami_pa_id_t se_id)
{
	uint64_t se_pa = 0;
	if (!nami_soc_pa(se_id, &se_pa) || se_pa == 0) {
		return NULL;
	}
	return nami_geni_spi_open_pa(se_pa, 0u, true, true);
}

/* ---- Interrupt-driven UART registry (SYS-15) ---- */

extern int      sweet_btuart_open_k(void);
extern void     sweet_btuart_close_k(void);
extern int      sweet_btuart_set_baud_k(uint32_t baud);
extern int      sweet_btuart_set_os_k(uint32_t os);
extern void     sweet_btuart_set_flow_k(bool on);
extern int      sweet_btuart_drain_k(uint32_t ms);
extern void     sweet_btuart_flush_k(void);
extern int      sweet_btuart_read_k(uint8_t *buf, unsigned cap, unsigned *n, unsigned ms, bool nonblock);
extern int      sweet_btuart_write_k(const uint8_t *buf, unsigned n);
extern uint32_t sweet_btuart_os_k(void);
extern uint32_t sweet_btuart_baud_k(void);
extern int      sweet_btuart_sw_ctrl_k(void);

static const struct nami_geni_uart_ops geni_btuart_default_ops = {
	.open         = sweet_btuart_open_k,
	.close        = sweet_btuart_close_k,
	.set_baud     = sweet_btuart_set_baud_k,
	.set_os       = sweet_btuart_set_os_k,
	.set_flow     = sweet_btuart_set_flow_k,
	.drain        = sweet_btuart_drain_k,
	.flush        = sweet_btuart_flush_k,
	.read         = sweet_btuart_read_k,
	.write        = sweet_btuart_write_k,
	.get_os       = sweet_btuart_os_k,
	.get_baud     = sweet_btuart_baud_k,
	.read_sw_ctrl = sweet_btuart_sw_ctrl_k,
};

#define GENI_MAX_UARTS 4u
static struct {
	nami_pa_id_t                     se_id;
	const struct nami_geni_uart_ops *ops;
} geni_uarts[GENI_MAX_UARTS];
static unsigned geni_uart_n;

int
nami_geni_uart_register(nami_pa_id_t se_id, const struct nami_geni_uart_ops *ops)
{
	if (ops == NULL) {
		return EINVAL;
	}
	lck_mtx_lock(&geni_pool_mtx);
	for (unsigned i = 0; i < geni_uart_n; i++) {
		if (geni_uarts[i].se_id == se_id) {
			geni_uarts[i].ops = ops;
			lck_mtx_unlock(&geni_pool_mtx);
			return 0;
		}
	}
	if (geni_uart_n >= GENI_MAX_UARTS) {
		lck_mtx_unlock(&geni_pool_mtx);
		return ENOMEM;
	}
	geni_uarts[geni_uart_n].se_id = se_id;
	geni_uarts[geni_uart_n].ops = ops;
	geni_uart_n++;
	lck_mtx_unlock(&geni_pool_mtx);
	return 0;
}

const struct nami_geni_uart_ops *
nami_geni_uart_get(nami_pa_id_t se_id)
{
	uint64_t se_pa = 0;
	if (!nami_soc_pa(se_id, &se_pa) || se_pa == 0) {
		return NULL;
	}
	lck_mtx_lock(&geni_pool_mtx);
	for (unsigned i = 0; i < geni_uart_n; i++) {
		if (geni_uarts[i].se_id == se_id) {
			const struct nami_geni_uart_ops *ops = geni_uarts[i].ops;
			lck_mtx_unlock(&geni_pool_mtx);
			return ops;
		}
	}
	lck_mtx_unlock(&geni_pool_mtx);
	if (se_id == NAMI_PA_BT_UART_SE) {
		return &geni_btuart_default_ops;
	}
	return NULL;
}

/* ---- Vendor-neutral core/nami_bus.h I2C & SPI providers (SYS-45) ---- */

static void *
geni_bus_i2c_open(uint64_t ctrl_pa, uint32_t khz, uint32_t flags)
{
	return nami_geni_i2c_open_pa(ctrl_pa, khz, (flags & NAMI_I2C_OPEN_LATCH_FAIL) != 0);
}

static int
geni_bus_i2c_xfer(void *bus_ptr, uint16_t addr, const struct nami_i2c_msg *msgs, unsigned nmsgs)
{
	struct nami_geni_bus *b = (struct nami_geni_bus *)bus_ptr;
	if (!b || addr > 0x7fu || !msgs || nmsgs == 0) {
		return EINVAL;
	}
	lck_mtx_lock(&b->mtx);
	if (!b->ready || b->dead) {
		lck_mtx_unlock(&b->mtx);
		return ENXIO;
	}
	for (unsigned i = 0; i < nmsgs; ++i) {
		if (msgs[i].len == 0 || msgs[i].len > 64u || msgs[i].buf == NULL) {
			lck_mtx_unlock(&b->mtx);
			return EINVAL;
		}
		if (!(msgs[i].flags & NAMI_I2C_M_RD)) {
			if (!geni_i2c_tx_check_locked(b, (uint8_t)addr, msgs[i].buf, msgs[i].len)) {
				lck_mtx_unlock(&b->mtx);
				return EPERM;
			}
		}
	}
	int err = 0;
	for (unsigned i = 0; i < nmsgs && !err; ++i) {
		bool is_rd = (msgs[i].flags & NAMI_I2C_M_RD) != 0;
		bool stretch = (i + 1u < nmsgs) || ((msgs[i].flags & NAMI_I2C_M_NOSTOP) != 0);
		if (is_rd) {
			err = geni_i2c_msg_locked(b, (uint8_t)addr, NULL, 0, msgs[i].buf, msgs[i].len, stretch);
		} else {
			err = geni_i2c_msg_locked(b, (uint8_t)addr, msgs[i].buf, msgs[i].len, NULL, 0, stretch);
		}
	}
	lck_mtx_unlock(&b->mtx);
	return err;
}

static bool
geni_bus_ready(void *bus_ptr)
{
	return nami_geni_bus_ready((struct nami_geni_bus *)bus_ptr);
}

static int
geni_bus_i2c_set_khz(void *bus_ptr, uint32_t khz)
{
	return nami_geni_i2c_set_khz((struct nami_geni_bus *)bus_ptr, khz);
}

static uint32_t
geni_bus_i2c_get_khz(void *bus_ptr)
{
	return nami_geni_i2c_get_khz((struct nami_geni_bus *)bus_ptr);
}

static uint32_t
geni_bus_last_status(void *bus_ptr)
{
	return nami_geni_bus_last_irq((struct nami_geni_bus *)bus_ptr);
}

static int
geni_bus_i2c_require_filter(uint64_t ctrl_pa, uint16_t addr, nami_i2c_tx_filter_t fn)
{
	if (addr > 0x7fu) {
		return EINVAL;
	}
	return nami_geni_i2c_require_filter_pa(ctrl_pa, (uint8_t)addr, fn);
}

static const struct nami_i2c_ops qcom_geni_i2c_ops = {
	NAMI_OPS_INIT(NAMI_I2C_OPS_ABI_VERSION, struct nami_i2c_ops),
	.name              = "qcom-geni-i2c",
	.open_by_fdt_pa    = geni_bus_i2c_open,
	.close             = NULL,
	.xfer              = geni_bus_i2c_xfer,
	.ready             = geni_bus_ready,
	.set_khz           = geni_bus_i2c_set_khz,
	.get_khz           = geni_bus_i2c_get_khz,
	.last_status       = geni_bus_last_status,
	.require_tx_filter = geni_bus_i2c_require_filter,
};

static void *
geni_bus_spi_open(uint64_t ctrl_pa, uint32_t cs, uint32_t hz, uint32_t mode_flags)
{
	if (ctrl_pa == 0) {
		return NULL;
	}
	bool cpol = (mode_flags & NAMI_SPI_CPOL) != 0;
	bool cpha = (mode_flags & NAMI_SPI_CPHA) != 0;
	unsigned wbits = NAMI_SPI_GET_BITS(mode_flags);
	uint32_t div = 4u;
	if (hz > 0) {
		div = (19200000u + hz - 1u) / hz;
		if (div < 1u) {
			div = 1u;
		} else if (div > 0xfffu) {
			div = 0xfffu;
		}
	}
	return geni_spi_open_pa_ex(ctrl_pa, cs, div, cpol, cpha, wbits >= 4u ? wbits : 8u);
}

static int
geni_bus_spi_xfer(void *bus_ptr, const void *tx, void *rx, size_t len, uint32_t flags)
{
	return nami_geni_spi_xfer_duplex((struct nami_geni_bus *)bus_ptr,
	    (const uint8_t *)tx, (uint8_t *)rx, len, flags);
}

static size_t
geni_bus_spi_max_xfer_bytes(void *bus_ptr)
{
	return (size_t)nami_geni_spi_fifo_words((struct nami_geni_bus *)bus_ptr) * 4u;
}

static const struct nami_spi_ops qcom_geni_spi_ops = {
	NAMI_OPS_INIT(NAMI_SPI_OPS_ABI_VERSION, struct nami_spi_ops),
	.name           = "qcom-geni-spi",
	.open_by_fdt_pa = geni_bus_spi_open,
	.close          = NULL,
	.xfer           = geni_bus_spi_xfer,
	.ready          = geni_bus_ready,
	.max_xfer_bytes = geni_bus_spi_max_xfer_bytes,
};

static void
nami_geni_bus_startup(void)
{
	(void)nami_i2c_register(&qcom_geni_i2c_ops);
	(void)nami_spi_register(&qcom_geni_spi_ops);
}
NAMI_STARTUP_ENTRY(6, "qcom-geni-bus", nami_geni_bus_startup);

#endif /* KERNEL */
#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
