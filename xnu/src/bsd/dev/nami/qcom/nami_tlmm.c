/*
 * nami_tlmm.c — Shared Qualcomm TLMM v2 GPIO & summary-IRQ driver (SYS-14, SYS-46).
 *
 * Data-driven tile & pin discovery:
 *   1. Reads multi-region `reg` + `reg-names` ("west", "east", "north", "south")
 *      and summary IRQ directly from the live FDT pinctrl node.
 *   2. Uses compact 2-bit-per-pin silicon tile tables for SM7250 (lito),
 *      SM7150 (sdmmagpie), and SM8150 (msmnile), with flat single-tile fallback
 *      for SM8350+ / generic TLMM controllers.
 *   3. Supports an optional dynamic `/chosen/nami-board` `tlmm-pin-tiles`
 *      override via SYS-44's `nami_board_prop_str()` so future Snapdragon SoCs
 *      can bring up without recompiling QcomSoC.kext.
 *
 * Dual-compiles its FDT/table/override resolution logic for host unit tests
 * (`#ifndef KERNEL`) and full MMIO/IRQ/bus-broker driver in XNU (`KERNEL`).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_startup.h"
#include "nami_tlmm.h"
#include "nami_stall.h"
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#include "nami_kpi.h"
/* Uses nami_kpi_irq_* from core/nami_kpi.h (SYS-43). */
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nami_fdt.h"
#endif

#define TLMM_MAX_PINS   256u
#define TLMM_PIN_STRIDE 0x1000u

/* Standard Qualcomm TLMM v2 per-pin register offsets */
#define TLMM_REG_CFG      0x0u
#define TLMM_REG_IO       0x4u
#define TLMM_REG_INTR_CFG 0x8u
#define TLMM_REG_INTR_ST  0xcu

/* INTR_CFG fields: [0] en, [1] pol, [3:2] detect, [4] raw_en, [7:5] target (3 = APPS) */
#define TLMM_INTR_APPS_RAW ((3u << 5) | (1u << 4))

enum tlmm_tile {
	TILE_FLAT = 0,
	TILE_SOUTH = 1,
	TILE_WEST  = 2,
	TILE_EAST  = 3,
	TILE_NORTH = 4,
	TILE_COUNT = 5
};

/* 2-bit packed tile code -> enum tlmm_tile (0=S, 1=W, 2=E, 3=N) */
static const uint8_t tlmm_2b_to_tile[4] = {
	TILE_SOUTH,
	TILE_WEST,
	TILE_EAST,
	TILE_NORTH,
};

struct tlmm_func_exc {
	uint8_t     pin;
	uint8_t     mux;
	const char *func;
};

struct tlmm_soc_desc {
	const char                 *soc_name;
	const char                 *soc_alias;
	const char                 *compats[3];
	unsigned                    npins;
	uint32_t                    tile_off[TILE_COUNT];
	const uint8_t              *pin_tiles_2b;
	const struct tlmm_func_exc *qup_exc;
	unsigned                    nqup_exc;
};

/*
 * Compact 2-bit-per-pin tile tables (4 pins/byte: 0=SOUTH, 1=WEST, 2=EAST, 3=NORTH).
 * Hardware silicon facts derived from mainline/AOSP Qualcomm pinctrl tables:
 *   - SM7250 (lito):      146 pins (0..145), SOUTH +0x100000, WEST +0x500000, EAST +0x900000
 *   - SM7150 (sdmmagpie): 119 pins (0..118), WEST +0x100000, NORTH +0x500000, SOUTH +0x900000
 *   - SM8150 (msmnile):   175 pins (0..174), WEST +0x100000, EAST +0x500000, NORTH +0x900000, SOUTH +0xd00000
 */
static const uint8_t tlmm_tiles_sm7250[37] = {
	0xaau, 0x5au, 0x95u, 0xaau, 0xaau, 0xaau, 0xaau, 0xaau, 0xa6u, 0xaau, 0xaau, 0x5au,
	0x55u, 0x55u, 0x55u, 0x55u, 0xaau, 0x5au, 0x19u, 0x00u, 0x40u, 0x80u, 0x0au, 0x00u,
	0x00u, 0x00u, 0x8au, 0xa5u, 0x55u, 0x55u, 0x55u, 0x55u, 0x55u, 0x55u, 0x55u, 0x55u,
	0x05u,
};

static const struct tlmm_func_exc tlmm_qup_exc_sm7250[] = {
	{  12u, 3u, "qup01" },
	{  37u, 2u, "qup01" },
	{  49u, 2u, "qup12" },
	{  50u, 2u, "qup12" },
	{  51u, 2u, "qup12" },
	{  52u, 2u, "qup12" },
	{  53u, 2u, "qup14" },
	{  54u, 2u, "qup14" },
	{  55u, 2u, "qup14" },
	{  56u, 2u, "qup14" },
	{  57u, 2u, "qup12" },
	{  58u, 2u, "qup12" },
	{  63u, 3u, "qup10" },
	{  70u, 2u, "qup10" },
	{  71u, 2u, "qup10" },
};

static const uint8_t tlmm_tiles_sm7150[30] = {
	0x00u, 0xffu, 0xffu, 0x00u, 0x00u, 0x00u, 0x00u, 0x4cu, 0x0fu, 0x00u, 0xf0u, 0xffu,
	0x55u, 0x55u, 0xd5u, 0xffu, 0xffu, 0xffu, 0x5fu, 0x55u, 0x55u, 0xf5u, 0xffu, 0x4fu,
	0x55u, 0xfdu, 0x7du, 0xf0u, 0xffu, 0x3fu,
};

static const struct tlmm_func_exc tlmm_qup_exc_sm7150[] = {
	{  12u, 3u, "qup01" },
	{  49u, 2u, "qup00" },
	{  50u, 2u, "qup00" },
	{  51u, 2u, "qup00" },
	{  52u, 2u, "qup00" },
	{  53u, 2u, "qup04" },
	{  54u, 2u, "qup04" },
	{  55u, 2u, "qup04" },
	{  56u, 2u, "qup04" },
	{  57u, 2u, "qup00" },
	{  58u, 2u, "qup00" },
	{  63u, 3u, "qup10" },
	{  64u, 3u, "qup10" },
	{  65u, 3u, "qup10" },
	{  92u, 3u, "qup15" },
	{ 101u, 3u, "qup15" },
	{ 102u, 3u, "qup15" },
	{ 103u, 2u, "qup15" },
	{ 110u, 3u, "qup14" },
	{ 111u, 3u, "qup14" },
	{ 112u, 2u, "qup14" },
	{ 113u, 2u, "qup14" },
};

static const uint8_t tlmm_tiles_sm8150[44] = {
	0x00u, 0x00u, 0xffu, 0xffu, 0xffu, 0xabu, 0xaau, 0xeau, 0xffu, 0xcfu, 0xbfu, 0xaau,
	0x2au, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xc0u, 0xbfu, 0xffu, 0xffu,
	0x0fu, 0xf0u, 0x57u, 0x55u, 0x05u, 0x00u, 0x00u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u,
	0x00u, 0x00u, 0x40u, 0x55u, 0x55u, 0x55u, 0xfdu, 0x3fu,
};

static const struct tlmm_func_exc tlmm_qup_exc_sm8150[] = {
	{   6u, 3u, "qup_l6" },
	{   7u, 3u, "qup_l5" },
	{   9u, 3u, "qup10" },
	{  10u, 4u, "qup10" },
	{  23u, 2u, "qup18" },
	{  24u, 3u, "qup18" },
	{  25u, 3u, "qup18" },
	{  26u, 2u, "qup18" },
	{  33u, 2u, "qup_l5" },
	{  34u, 2u, "qup_l6" },
	{  55u, 2u, "qup19" },
	{  56u, 2u, "qup19" },
	{  57u, 2u, "qup19" },
	{  58u, 2u, "qup19" },
	{  59u, 2u, "qup_l4" },
	{  81u, 6u, "qup_l4" },
	{  82u, 6u, "qup_l5" },
	{  83u, 2u, "qup16" },
	{  84u, 2u, "qup16" },
	{  85u, 2u, "qup16" },
	{  86u, 2u, "qup16" },
	{  88u, 2u, "qup8" },
	{  89u, 2u, "qup8" },
	{  90u, 2u, "qup8" },
	{  91u, 2u, "qup8" },
	{  92u, 2u, "qup11" },
	{  93u, 2u, "qup11" },
	{  94u, 2u, "qup11" },
	{  95u, 2u, "qup11" },
	{  95u, 4u, "qup_l4" },
	{  96u, 2u, "qup_l5" },
	{  97u, 3u, "qup_l6" },
	{ 123u, 2u, "qup_l6" },
	{ 126u, 2u, "qup2" },
	{ 127u, 2u, "qup2" },
	{ 128u, 2u, "qup2" },
	{ 129u, 2u, "qup2" },
	{ 144u, 2u, "qup3" },
	{ 145u, 2u, "qup3" },
	{ 146u, 2u, "qup3" },
	{ 147u, 2u, "qup3" },
};

static const struct tlmm_soc_desc tlmm_socs[] = {
	{
		.soc_name     = "sm7250",
		.soc_alias    = "lito",
		.compats      = { "qcom,lito-pinctrl", "qcom,sm7250-pinctrl", "qcom,sm7250-tlmm" },
		.npins        = 146u,
		.tile_off     = {
			[TILE_SOUTH] = 0x100000u,
			[TILE_WEST]  = 0x500000u,
			[TILE_EAST]  = 0x900000u,
		},
		.pin_tiles_2b = tlmm_tiles_sm7250,
		.qup_exc      = tlmm_qup_exc_sm7250,
		.nqup_exc     = (unsigned)(sizeof(tlmm_qup_exc_sm7250) / sizeof(tlmm_qup_exc_sm7250[0])),
	},
	{
		.soc_name     = "sm7150",
		.soc_alias    = "sdmmagpie",
		.compats      = { "qcom,sdmmagpie-pinctrl", "qcom,sm7150-tlmm", "qcom,sm7150-pinctrl" },
		.npins        = 119u,
		.tile_off     = {
			[TILE_WEST]  = 0x100000u,
			[TILE_NORTH] = 0x500000u,
			[TILE_SOUTH] = 0x900000u,
		},
		.pin_tiles_2b = tlmm_tiles_sm7150,
		.qup_exc      = tlmm_qup_exc_sm7150,
		.nqup_exc     = (unsigned)(sizeof(tlmm_qup_exc_sm7150) / sizeof(tlmm_qup_exc_sm7150[0])),
	},
	{
		.soc_name     = "sm8150",
		.soc_alias    = "msmnile",
		.compats      = { "qcom,sm8150-pinctrl", "qcom,msmnile-pinctrl", "qcom,sm8150-tlmm" },
		.npins        = 175u,
		.tile_off     = {
			[TILE_WEST]  = 0x100000u,
			[TILE_EAST]  = 0x500000u,
			[TILE_NORTH] = 0x900000u,
			[TILE_SOUTH] = 0xd00000u,
		},
		.pin_tiles_2b = tlmm_tiles_sm8150,
		.qup_exc      = tlmm_qup_exc_sm8150,
		.nqup_exc     = (unsigned)(sizeof(tlmm_qup_exc_sm8150) / sizeof(tlmm_qup_exc_sm8150[0])),
	},
};

static bool tlmm_inited;
static bool tlmm_ready;
static const struct tlmm_soc_desc *tlmm_soc;
static uint64_t tlmm_tile_pa[TILE_COUNT];
static uint32_t tlmm_summary_intid;
static uint8_t tlmm_override_tiles[TLMM_MAX_PINS];
static unsigned tlmm_override_npins;
static bool tlmm_used_fdt_reg_names;

#ifndef KERNEL
/* Host unit-test board injection shims */
static char     tlmm_host_soc[64];
static char     tlmm_host_pin_tiles[300];
static uint64_t tlmm_host_board_pa[TILE_COUNT];
static uint32_t tlmm_host_board_irq;

void
nami_tlmm_host_reset(void)
{
	tlmm_inited = false;
	tlmm_ready = false;
	tlmm_soc = NULL;
	memset(tlmm_tile_pa, 0, sizeof(tlmm_tile_pa));
	tlmm_summary_intid = 0;
	memset(tlmm_override_tiles, 0, sizeof(tlmm_override_tiles));
	tlmm_override_npins = 0;
	tlmm_used_fdt_reg_names = false;
	tlmm_host_soc[0] = '\0';
	tlmm_host_pin_tiles[0] = '\0';
	memset(tlmm_host_board_pa, 0, sizeof(tlmm_host_board_pa));
	tlmm_host_board_irq = 0;
}

void
nami_tlmm_host_set_board(const char *soc, const char *pin_tiles_override,
    uint64_t base_pa, uint64_t south_pa, uint64_t west_pa, uint64_t east_pa, uint64_t north_pa,
    uint32_t irq)
{
	if (soc != NULL) {
		size_t n = strlen(soc);
		if (n >= sizeof(tlmm_host_soc)) {
			n = sizeof(tlmm_host_soc) - 1;
		}
		memcpy(tlmm_host_soc, soc, n);
		tlmm_host_soc[n] = '\0';
	} else {
		tlmm_host_soc[0] = '\0';
	}
	if (pin_tiles_override != NULL) {
		size_t n = strlen(pin_tiles_override);
		if (n >= sizeof(tlmm_host_pin_tiles)) {
			n = sizeof(tlmm_host_pin_tiles) - 1;
		}
		memcpy(tlmm_host_pin_tiles, pin_tiles_override, n);
		tlmm_host_pin_tiles[n] = '\0';
	} else {
		tlmm_host_pin_tiles[0] = '\0';
	}
	tlmm_host_board_pa[TILE_FLAT]  = base_pa;
	tlmm_host_board_pa[TILE_SOUTH] = south_pa;
	tlmm_host_board_pa[TILE_WEST]  = west_pa;
	tlmm_host_board_pa[TILE_EAST]  = east_pa;
	tlmm_host_board_pa[TILE_NORTH] = north_pa;
	tlmm_host_board_irq = irq;
}

static const char *
tlmm_get_board_soc(void)
{
	return tlmm_host_soc[0] ? tlmm_host_soc : NULL;
}

static bool
tlmm_get_board_pin_tiles(char *buf, size_t cap)
{
	if (!tlmm_host_pin_tiles[0] || cap == 0) {
		return false;
	}
	size_t n = strlen(tlmm_host_pin_tiles);
	if (n >= cap) {
		n = cap - 1;
	}
	memcpy(buf, tlmm_host_pin_tiles, n);
	buf[n] = '\0';
	return true;
}

static bool
tlmm_get_board_tile_pa(enum tlmm_tile t, uint64_t *out)
{
	if (t >= TILE_COUNT || tlmm_host_board_pa[t] == 0) {
		return false;
	}
	*out = tlmm_host_board_pa[t];
	return true;
}

static bool
tlmm_get_board_irq(uint32_t *out)
{
	if (tlmm_host_board_irq == 0) {
		return false;
	}
	*out = tlmm_host_board_irq;
	return true;
}
#else
static const char *
tlmm_get_board_soc(void)
{
	return nami_board_soc();
}

static bool
tlmm_get_board_pin_tiles(char *buf, size_t cap)
{
	return nami_board_prop_str("tlmm-pin-tiles", buf, cap);
}

static bool
tlmm_get_board_tile_pa(enum tlmm_tile t, uint64_t *out)
{
	switch (t) {
	case TILE_FLAT:  return nami_soc_pa(NAMI_PA_TLMM, out);
	case TILE_SOUTH: return nami_soc_pa(NAMI_PA_TLMM_SOUTH, out);
	case TILE_WEST:  return nami_soc_pa(NAMI_PA_TLMM_WEST, out);
	case TILE_EAST:  return nami_soc_pa(NAMI_PA_TLMM_EAST, out);
	case TILE_NORTH: return nami_board_prop_u64("tlmm_north", out) ||
		                nami_board_prop_u64("tlmm-north", out);
	default:         return false;
	}
}

static bool
tlmm_get_board_irq(uint32_t *out)
{
	return nami_soc_irq(NAMI_IRQ_TOUCH, out);
}
#endif

static int
tlmm_hex_nibble(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return 10 + (c - 'a');
	}
	if (c >= 'A' && c <= 'F') {
		return 10 + (c - 'A');
	}
	return -1;
}

/*
 * Parse `/chosen/nami-board` `tlmm-pin-tiles` override string:
 *   - "hex:<hex-bytes>": packed 2-bit-per-pin (4 pins/byte: 0=S, 1=W, 2=E, 3=N)
 *   - char-per-pin string: 'S'/'W'/'E'/'N'/'F' (case-insensitive; ignores spaces/commas)
 */
static unsigned
tlmm_parse_override_str(const char *s, uint8_t *out, unsigned cap)
{
	if (s == NULL || s[0] == '\0' || out == NULL || cap == 0) {
		return 0;
	}
	if (strncmp(s, "hex:", 4) == 0) {
		const char *p = s + 4;
		unsigned n = 0;
		while (*p != '\0' && n < cap) {
			while (*p == ' ' || *p == ',' || *p == '\t') {
				p++;
			}
			if (*p == '\0') {
				break;
			}
			int hi = tlmm_hex_nibble(p[0]);
			int lo = (p[1] != '\0') ? tlmm_hex_nibble(p[1]) : -1;
			if (hi < 0 || lo < 0) {
				return 0;
			}
			uint8_t byte = (uint8_t)((hi << 4) | lo);
			for (unsigned j = 0; j < 4u && n < cap; j++) {
				out[n++] = tlmm_2b_to_tile[(byte >> (j * 2u)) & 3u];
			}
			p += 2;
		}
		return n;
	}
	unsigned n = 0;
	for (const char *p = s; *p != '\0' && n < cap; p++) {
		char c = *p;
		if (c == ' ' || c == ',' || c == '\t' || c == '\n' || c == '\r') {
			continue;
		}
		switch (c) {
		case 'S': case 's': out[n++] = TILE_SOUTH; break;
		case 'W': case 'w': out[n++] = TILE_WEST;  break;
		case 'E': case 'e': out[n++] = TILE_EAST;  break;
		case 'N': case 'n': out[n++] = TILE_NORTH; break;
		case 'F': case 'f': out[n++] = TILE_FLAT;  break;
		default: return 0;
		}
	}
	return n;
}

static bool
tlmm_is_main_pinctrl_node(nami_fdt_node_t n)
{
	if (!nami_fdt_node_enabled(n)) {
		return false;
	}
	if (nami_fdt_get_prop(n, "gpio-controller", NULL) == NULL) {
		return false;
	}
	if (nami_fdt_node_compatible_contains(n, "lpi-pinctrl") ||
	    nami_fdt_node_compatible_contains(n, "cdc-pinctrl") ||
	    nami_fdt_node_compatible_contains(n, "spmi-gpio")) {
		return false;
	}
	return nami_fdt_node_compatible_contains(n, "-pinctrl") ||
	       nami_fdt_node_compatible_contains(n, "-tlmm");
}

static const struct tlmm_soc_desc *
tlmm_match_soc_fdt(nami_fdt_node_t pn)
{
	if (pn == NAMI_FDT_NODE_INVALID) {
		return NULL;
	}
	for (unsigned i = 0; i < (unsigned)(sizeof(tlmm_socs) / sizeof(tlmm_socs[0])); i++) {
		for (unsigned c = 0; c < 3u; c++) {
			if (tlmm_socs[i].compats[c] != NULL &&
			    nami_fdt_node_is_compatible(pn, tlmm_socs[i].compats[c])) {
				return &tlmm_socs[i];
			}
		}
	}
	return NULL;
}

static const struct tlmm_soc_desc *
tlmm_match_soc_name(const char *soc)
{
	if (soc == NULL || soc[0] == '\0') {
		return NULL;
	}
	for (unsigned i = 0; i < (unsigned)(sizeof(tlmm_socs) / sizeof(tlmm_socs[0])); i++) {
		if (strcmp(soc, tlmm_socs[i].soc_name) == 0 ||
		    (tlmm_socs[i].soc_alias != NULL && strcmp(soc, tlmm_socs[i].soc_alias) == 0)) {
			return &tlmm_socs[i];
		}
	}
	return NULL;
}

static enum tlmm_tile
tlmm_pin_tile(unsigned pin)
{
	if (pin < tlmm_override_npins) {
		return (enum tlmm_tile)tlmm_override_tiles[pin];
	}
	if (tlmm_soc != NULL && tlmm_soc->pin_tiles_2b != NULL && pin < tlmm_soc->npins) {
		uint8_t code = (tlmm_soc->pin_tiles_2b[pin >> 2] >> ((pin & 3u) * 2u)) & 3u;
		return (enum tlmm_tile)tlmm_2b_to_tile[code];
	}
	return TILE_FLAT;
}

static uint64_t
tlmm_compute_pin_pa(unsigned pin)
{
	if (!tlmm_ready || pin >= TLMM_MAX_PINS) {
		return 0;
	}
	enum tlmm_tile t = tlmm_pin_tile(pin);
	uint64_t tile_base = tlmm_tile_pa[t];
	if (tile_base == 0) {
		tile_base = tlmm_tile_pa[TILE_FLAT];
	}
	return tile_base ? (tile_base + (uint64_t)pin * TLMM_PIN_STRIDE) : 0;
}

static void
tlmm_probe_locked(void)
{
	if (tlmm_inited) {
		return;
	}
	tlmm_inited = true;
	tlmm_soc = NULL;
	tlmm_override_npins = 0;
	tlmm_used_fdt_reg_names = false;
	tlmm_summary_intid = 0;
	for (unsigned t = 0; t < TILE_COUNT; t++) {
		tlmm_tile_pa[t] = 0;
	}

	nami_fdt_node_t pn = NAMI_FDT_NODE_INVALID;
	uint64_t base_pa = 0;
	bool have_fdt_node = false;

	if (nami_fdt_available()) {
		int depth = 0;
		nami_fdt_node_t n = NAMI_FDT_NODE_INVALID;
		while ((n = nami_fdt_next_node(n, &depth)) != NAMI_FDT_NODE_INVALID) {
			if (tlmm_is_main_pinctrl_node(n)) {
				pn = n;
				have_fdt_node = true;
				break;
			}
		}
		if (have_fdt_node) {
			static const struct {
				const char    *name;
				enum tlmm_tile tile;
			} tile_names[] = {
				{ "south", TILE_SOUTH },
				{ "west",  TILE_WEST  },
				{ "east",  TILE_EAST  },
				{ "north", TILE_NORTH },
			};
			for (unsigned i = 0; i < (unsigned)(sizeof(tile_names) / sizeof(tile_names[0])); i++) {
				uint64_t tpa = 0;
				if (nami_fdt_get_reg_by_name(pn, tile_names[i].name, &tpa, NULL) && tpa != 0) {
					tlmm_tile_pa[tile_names[i].tile] = tpa;
					tlmm_used_fdt_reg_names = true;
				}
			}
			(void)nami_fdt_get_reg(pn, 0, &base_pa, NULL);
			(void)nami_fdt_get_irq(pn, 0, &tlmm_summary_intid);
			tlmm_soc = tlmm_match_soc_fdt(pn);
		}
	}

	if (base_pa == 0) {
		(void)tlmm_get_board_tile_pa(TILE_FLAT, &base_pa);
	}
	if (base_pa == 0) {
		for (unsigned t = TILE_SOUTH; t < TILE_COUNT; t++) {
			if (tlmm_tile_pa[t] != 0) {
				base_pa = tlmm_tile_pa[t];
				break;
			}
		}
	}
	if (base_pa == 0) {
		printf("NAMI TLMM: missing tlmm address (board/FDT), skipping\n");
		return;
	}
	tlmm_tile_pa[TILE_FLAT] = base_pa;

	/* Fill any tile bases supplied explicitly by /chosen/nami-board when FDT lacked reg-names. */
	for (unsigned t = TILE_SOUTH; t < TILE_COUNT; t++) {
		if (tlmm_tile_pa[t] == 0) {
			(void)tlmm_get_board_tile_pa((enum tlmm_tile)t, &tlmm_tile_pa[t]);
		}
	}

	if (tlmm_soc == NULL) {
		tlmm_soc = tlmm_match_soc_name(tlmm_get_board_soc());
	}

	/* Optional dynamic /chosen/nami-board tlmm-pin-tiles override (SYS-44 / SYS-46). */
	{
		char ov[300];
		if (tlmm_get_board_pin_tiles(ov, sizeof(ov))) {
			tlmm_override_npins = tlmm_parse_override_str(ov, tlmm_override_tiles, TLMM_MAX_PINS);
		}
	}

	/* Single-region FDT fallback: derive tile bases from reg[0] + SoC tile_off[] when absent. */
	if (tlmm_soc != NULL && !tlmm_used_fdt_reg_names) {
		for (unsigned t = TILE_SOUTH; t < TILE_COUNT; t++) {
			if (tlmm_tile_pa[t] == 0 && tlmm_soc->tile_off[t] != 0) {
				tlmm_tile_pa[t] = base_pa + (uint64_t)tlmm_soc->tile_off[t];
			}
		}
	}

	if (tlmm_summary_intid == 0) {
		(void)tlmm_get_board_irq(&tlmm_summary_intid);
	}

	tlmm_ready = true;
	const char *layout = tlmm_override_npins ? "board-override"
	    : (tlmm_soc ? tlmm_soc->soc_name : "flat");
	const char *src = tlmm_used_fdt_reg_names ? "fdt-reg-names"
	    : (have_fdt_node ? "fdt-single" : "board");
	printf("NAMI TLMM: base=%#llx layout=%s src=%s summary_irq=%u (S=%#llx W=%#llx E=%#llx N=%#llx)\n",
	    (unsigned long long)base_pa, layout, src, tlmm_summary_intid,
	    (unsigned long long)tlmm_tile_pa[TILE_SOUTH],
	    (unsigned long long)tlmm_tile_pa[TILE_WEST],
	    (unsigned long long)tlmm_tile_pa[TILE_EAST],
	    (unsigned long long)tlmm_tile_pa[TILE_NORTH]);
}

bool
nami_tlmm_resolve_func(unsigned pin, const char *func_name, unsigned *out_func)
{
	if (func_name == NULL || func_name[0] == '\0' || out_func == NULL) {
		return false;
	}
	if (strcmp(func_name, "gpio") == 0) {
		*out_func = 0u;
		return true;
	}
	if (strncmp(func_name, "func", 4) == 0 && func_name[4] >= '0' && func_name[4] <= '9') {
		unsigned v = 0;
		for (const char *p = func_name + 4; *p != '\0'; p++) {
			if (*p < '0' || *p > '9') {
				return false;
			}
			v = v * 10u + (unsigned)(*p - '0');
		}
		if (v <= 15u) {
			*out_func = v;
			return true;
		}
		return false;
	}
	if (tlmm_soc != NULL && tlmm_soc->qup_exc != NULL) {
		for (unsigned i = 0; i < tlmm_soc->nqup_exc; i++) {
			if (tlmm_soc->qup_exc[i].pin == pin &&
			    strcmp(tlmm_soc->qup_exc[i].func, func_name) == 0) {
				*out_func = tlmm_soc->qup_exc[i].mux;
				return true;
			}
		}
	}
	if (strncmp(func_name, "qup", 3) == 0) {
		*out_func = 1u;
		return true;
	}
	return false;
}

#ifndef KERNEL
bool
nami_tlmm_host_probe(void)
{
	tlmm_probe_locked();
	return tlmm_ready;
}

uint64_t
nami_tlmm_host_pin_pa(unsigned pin)
{
	return tlmm_compute_pin_pa(pin);
}

uint32_t
nami_tlmm_host_summary_irq(void)
{
	return tlmm_summary_intid;
}

uint64_t
nami_tlmm_host_tile_pa(unsigned tile)
{
	return tile < TILE_COUNT ? tlmm_tile_pa[tile] : 0;
}

bool
nami_tlmm_host_used_fdt_reg_names(void)
{
	return tlmm_used_fdt_reg_names;
}
#endif /* !KERNEL */

#ifdef KERNEL

static LCK_GRP_DECLARE(tlmm_grp, "nami_tlmm");
static LCK_MTX_DECLARE(tlmm_mtx, &tlmm_grp);

static vm_offset_t tlmm_pin_va[TLMM_MAX_PINS];
static uint64_t tlmm_pin_pa_cache[TLMM_MAX_PINS];

static uint32_t
tlmm_rd(vm_offset_t va, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(va + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
tlmm_wr(vm_offset_t va, uint32_t off, uint32_t v)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(va + off) = v;
	__asm__ volatile ("dsb osh" ::: "memory");
}

bool
nami_tlmm_init(void)
{
	if (__atomic_load_n(&tlmm_ready, __ATOMIC_ACQUIRE)) {
		return true;
	}
	lck_mtx_lock(&tlmm_mtx);
	tlmm_probe_locked();
	bool ok = tlmm_ready;
	lck_mtx_unlock(&tlmm_mtx);
	return ok;
}

static vm_offset_t
tlmm_pin_va_get(unsigned pin, bool may_map)
{
	if (pin >= TLMM_MAX_PINS) {
		return 0;
	}
	vm_offset_t va = __atomic_load_n(&tlmm_pin_va[pin], __ATOMIC_ACQUIRE);
	if (va != 0 || !may_map) {
		return va;
	}
	if (!nami_tlmm_init()) {
		return 0;
	}
	lck_mtx_lock(&tlmm_mtx);
	va = tlmm_pin_va[pin];
	if (va == 0) {
		uint64_t pa = tlmm_compute_pin_pa(pin);
		if (pa != 0) {
			va = ml_io_map((vm_offset_t)pa, TLMM_PIN_STRIDE);
			if (va != 0) {
				tlmm_pin_pa_cache[pin] = pa;
				__atomic_store_n(&tlmm_pin_va[pin], va, __ATOMIC_RELEASE);
			}
		}
	}
	lck_mtx_unlock(&tlmm_mtx);
	return va;
}

bool
nami_tlmm_pin_ready(unsigned pin)
{
	return tlmm_pin_va_get(pin, true) != 0;
}

uint64_t
nami_tlmm_pin_pa(unsigned pin)
{
	if (!tlmm_pin_va_get(pin, true)) {
		return 0;
	}
	return tlmm_pin_pa_cache[pin];
}

uint32_t
nami_gpio_cfg_raw_read(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	return va ? tlmm_rd(va, TLMM_REG_CFG) : 0;
}

void
nami_gpio_cfg_raw_write(unsigned pin, uint32_t cfg)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	if (va) {
		tlmm_wr(va, TLMM_REG_CFG, cfg);
	}
}

uint32_t
nami_gpio_io_raw_read(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	return va ? tlmm_rd(va, TLMM_REG_IO) : 0;
}

uint32_t
nami_gpio_irq_cfg_raw_read(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	return va ? tlmm_rd(va, TLMM_REG_INTR_CFG) : 0;
}

void
nami_gpio_irq_cfg_raw_write(unsigned pin, uint32_t intr_cfg)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	if (va) {
		tlmm_wr(va, TLMM_REG_INTR_CFG, intr_cfg);
	}
}

bool
nami_gpio_cfg(unsigned pin, unsigned func, unsigned pull, unsigned drive, bool out, bool high)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	if (!va) {
		return false;
	}
	if (out) {
		uint32_t io = (tlmm_rd(va, TLMM_REG_IO) & ~2u) | (high ? 2u : 0u);
		tlmm_wr(va, TLMM_REG_IO, io);
	}
	uint32_t cfg = tlmm_rd(va, TLMM_REG_CFG) & ~0x3ffu;
	cfg |= (pull & 3u) | ((func & 0xfu) << 2) | ((drive & 7u) << 6) | (out ? (1u << 9) : 0u);
	tlmm_wr(va, TLMM_REG_CFG, cfg);
	return true;
}

unsigned
nami_tlmm_gpio_read(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	return va ? (tlmm_rd(va, TLMM_REG_IO) & 1u) : 0u;
}

void
nami_tlmm_gpio_write(unsigned pin, bool high)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	if (!va) {
		return;
	}
	uint32_t io = (tlmm_rd(va, TLMM_REG_IO) & ~2u) | (high ? 2u : 0u);
	tlmm_wr(va, TLMM_REG_IO, io);
}

static uint32_t
tlmm_trigger_bits(unsigned trigger)
{
	switch (trigger) {
	case NAMI_GPIO_IRQ_LEVEL_LOW:    return TLMM_INTR_APPS_RAW;
	case NAMI_GPIO_IRQ_LEVEL_HIGH:   return TLMM_INTR_APPS_RAW | (1u << 1);
	case NAMI_GPIO_IRQ_EDGE_RISING:  return TLMM_INTR_APPS_RAW | (1u << 2) | (1u << 1);
	case NAMI_GPIO_IRQ_EDGE_FALLING: return TLMM_INTR_APPS_RAW | (2u << 2);
	case NAMI_GPIO_IRQ_EDGE_BOTH:    return TLMM_INTR_APPS_RAW | (3u << 2);
	default:                         return TLMM_INTR_APPS_RAW;
	}
}

bool
nami_gpio_irq_cfg(unsigned pin, unsigned trigger, bool enable)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	if (!va) {
		return false;
	}
	uint32_t v = tlmm_trigger_bits(trigger) | (enable ? 1u : 0u);
	tlmm_wr(va, TLMM_REG_INTR_CFG, v);
	return true;
}

void
nami_gpio_irq_enable(unsigned pin, bool enable)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		return;
	}
	uint32_t v = tlmm_rd(va, TLMM_REG_INTR_CFG);
	v = enable ? (v | 1u) : (v & ~1u);
	tlmm_wr(va, TLMM_REG_INTR_CFG, v);
}

bool
nami_gpio_irq_status(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	return va != 0 && (tlmm_rd(va, TLMM_REG_INTR_ST) & 1u) != 0;
}

void
nami_gpio_irq_clear(unsigned pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (va) {
		tlmm_wr(va, TLMM_REG_INTR_ST, 0);
	}
}

/* ---- Shared TLMM summary GIC interrupt dispatcher ---- */

#define TLMM_MAX_HANDLERS 8u
struct tlmm_irq_slot {
	unsigned           pin;
	bool               active;
	bool               has_saved_intr;
	uint32_t           saved_intr_cfg;
	nami_tlmm_irq_fn_t fn;
	nami_gpio_irq_fn_t bus_fn;
	void              *arg;
};

static struct tlmm_irq_slot tlmm_handlers[TLMM_MAX_HANDLERS];
static unsigned tlmm_handler_n;
static bool tlmm_summary_attached;
static volatile uint32_t tlmm_unclaimed;

static void
tlmm_summary_isr(__unused void *arg)
{
	unsigned n = __atomic_load_n(&tlmm_handler_n, __ATOMIC_ACQUIRE);
	bool handled = false;
	for (unsigned i = 0; i < n; i++) {
		if (!__atomic_load_n(&tlmm_handlers[i].active, __ATOMIC_ACQUIRE)) {
			continue;
		}
		nami_gpio_irq_fn_t bus_fn = tlmm_handlers[i].bus_fn;
		if (bus_fn != NULL) {
			unsigned pin = tlmm_handlers[i].pin;
			if (nami_gpio_irq_status(pin)) {
				nami_gpio_irq_clear(pin);
				bus_fn(tlmm_handlers[i].arg);
				/* If callback masked the pin (e.g. level-low touch or storm guard),
				 * clear INTR_ST once more so no latched level lingers while masked. */
				vm_offset_t va = tlmm_pin_va_get(pin, false);
				if (va != 0 && !(tlmm_rd(va, TLMM_REG_INTR_CFG) & 1u)) {
					nami_gpio_irq_clear(pin);
				}
				handled = true;
			}
			continue;
		}
		nami_tlmm_irq_fn_t fn = tlmm_handlers[i].fn;
		if (fn && fn(tlmm_handlers[i].arg)) {
			handled = true;
		}
	}
	if (!handled && ++tlmm_unclaimed > 1000u && tlmm_summary_intid != 0) {
		nami_kpi_irq_set_mask(tlmm_summary_intid, true);
	}
}

bool
nami_tlmm_irq_register(unsigned pin, nami_tlmm_irq_fn_t fn, void *arg)
{
	if (!fn || !nami_tlmm_pin_ready(pin)) {
		return false;
	}
	lck_mtx_lock(&tlmm_mtx);
	for (unsigned i = 0; i < tlmm_handler_n; i++) {
		if (tlmm_handlers[i].active && tlmm_handlers[i].pin == pin && tlmm_handlers[i].fn == fn) {
			tlmm_handlers[i].arg = arg;
			lck_mtx_unlock(&tlmm_mtx);
			return true;
		}
	}
	unsigned idx = tlmm_handler_n;
	for (unsigned i = 0; i < tlmm_handler_n; i++) {
		if (!tlmm_handlers[i].active) {
			idx = i;
			break;
		}
	}
	if (idx >= TLMM_MAX_HANDLERS) {
		lck_mtx_unlock(&tlmm_mtx);
		printf("NAMI TLMM: IRQ handler table full (%u)\n", TLMM_MAX_HANDLERS);
		return false;
	}
	tlmm_handlers[idx].pin = pin;
	tlmm_handlers[idx].arg = arg;
	tlmm_handlers[idx].bus_fn = NULL;
	tlmm_handlers[idx].fn = fn;
	tlmm_handlers[idx].has_saved_intr = false;
	__atomic_store_n(&tlmm_handlers[idx].active, true, __ATOMIC_RELEASE);
	if (idx == tlmm_handler_n) {
		__atomic_store_n(&tlmm_handler_n, idx + 1u, __ATOMIC_RELEASE);
	}
	lck_mtx_unlock(&tlmm_mtx);
	return true;
}

bool
nami_tlmm_summary_attach(void)
{
	if (!nami_tlmm_init()) {
		return false;
	}
	lck_mtx_lock(&tlmm_mtx);
	if (!tlmm_summary_attached) {
		if (tlmm_summary_intid != 0) {
			tlmm_summary_attached = (nami_kpi_irq_attach(tlmm_summary_intid, NAMI_IRQ_LEVEL_HIGH,
			    tlmm_summary_isr, NULL) == 0);
		}
	}
	bool ok = tlmm_summary_attached;
	lck_mtx_unlock(&tlmm_mtx);
	return ok;
}

/* ---- Vendor-neutral core/nami_bus.h GPIO provider (SYS-45) ---- */

static bool
tlmm_bus_ready(__unused void *ctx)
{
	return nami_tlmm_init();
}

static bool
tlmm_bus_pin_ready(__unused void *ctx, uint32_t pin)
{
	return nami_tlmm_pin_ready(pin);
}

static int
tlmm_bus_config(__unused void *ctx, uint32_t pin, uint32_t dir_flags, uint32_t pull,
    uint32_t drive_ma, uint32_t func)
{
	unsigned drv = NAMI_GPIO_DRV_2MA;
	if (drive_ma >= 4u) {
		unsigned steps = (drive_ma - 2u) / 2u;
		drv = steps > NAMI_GPIO_DRV_16MA ? NAMI_GPIO_DRV_16MA : steps;
	}
	bool out = (dir_flags & NAMI_GPIO_DIR_OUT) != 0;
	bool high = (dir_flags & NAMI_GPIO_OUT_HIGH) != 0;
	return nami_gpio_cfg(pin, func, pull, drv, out, high) ? 0 : ENODEV;
}

static int
tlmm_bus_read(__unused void *ctx, uint32_t pin)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	if (!va) {
		return -ENODEV;
	}
	return (int)(tlmm_rd(va, TLMM_REG_IO) & 1u);
}

static int
tlmm_bus_write(__unused void *ctx, uint32_t pin, int val)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		va = tlmm_pin_va_get(pin, true);
	}
	if (!va) {
		return ENODEV;
	}
	uint32_t io = (tlmm_rd(va, TLMM_REG_IO) & ~2u) | (val ? 2u : 0u);
	tlmm_wr(va, TLMM_REG_IO, io);
	return 0;
}

static int
tlmm_bus_irq_attach(__unused void *ctx, uint32_t pin, uint32_t trigger_flags,
    nami_gpio_irq_fn_t fn, void *arg)
{
	if (fn == NULL || !nami_tlmm_pin_ready(pin)) {
		return ENODEV;
	}
	if (!nami_tlmm_summary_attach()) {
		return ENODEV;
	}
	uint32_t trig = trigger_flags & NAMI_GPIO_IRQ_TRIGGER_MASK;
	bool start_masked = (trigger_flags & NAMI_GPIO_IRQ_START_MASKED) != 0;

	lck_mtx_lock(&tlmm_mtx);
	unsigned idx = tlmm_handler_n;
	bool found = false;
	for (unsigned i = 0; i < tlmm_handler_n; i++) {
		if (tlmm_handlers[i].active && tlmm_handlers[i].pin == pin && tlmm_handlers[i].bus_fn != NULL) {
			idx = i;
			found = true;
			break;
		}
	}
	if (!found) {
		for (unsigned i = 0; i < tlmm_handler_n; i++) {
			if (!tlmm_handlers[i].active) {
				idx = i;
				break;
			}
		}
	}
	if (idx >= TLMM_MAX_HANDLERS) {
		lck_mtx_unlock(&tlmm_mtx);
		printf("NAMI TLMM: IRQ handler table full (%u)\n", TLMM_MAX_HANDLERS);
		return ENOSPC;
	}
	if (!found) {
		tlmm_handlers[idx].saved_intr_cfg = nami_gpio_irq_cfg_raw_read(pin);
		tlmm_handlers[idx].has_saved_intr = true;
	}
	/* Configure trigger masked and clear any stale pending status before publishing handler. */
	(void)nami_gpio_irq_cfg(pin, trig, false);
	nami_gpio_irq_clear(pin);

	tlmm_handlers[idx].pin = pin;
	tlmm_handlers[idx].fn = NULL;
	tlmm_handlers[idx].arg = arg;
	tlmm_handlers[idx].bus_fn = fn;
	__atomic_store_n(&tlmm_handlers[idx].active, true, __ATOMIC_RELEASE);
	if (idx == tlmm_handler_n) {
		__atomic_store_n(&tlmm_handler_n, idx + 1u, __ATOMIC_RELEASE);
	}
	if (!start_masked) {
		nami_gpio_irq_enable(pin, true);
	}
	lck_mtx_unlock(&tlmm_mtx);
	return 0;
}

static int
tlmm_bus_irq_detach(__unused void *ctx, uint32_t pin)
{
	if (!nami_tlmm_pin_ready(pin)) {
		return ENODEV;
	}
	lck_mtx_lock(&tlmm_mtx);
	bool found = false;
	for (unsigned i = 0; i < tlmm_handler_n; i++) {
		if (tlmm_handlers[i].active && tlmm_handlers[i].pin == pin && tlmm_handlers[i].bus_fn != NULL) {
			uint32_t saved = tlmm_handlers[i].saved_intr_cfg;
			bool has_saved = tlmm_handlers[i].has_saved_intr;
			nami_gpio_irq_enable(pin, false);
			nami_gpio_irq_clear(pin);
			__atomic_store_n(&tlmm_handlers[i].active, false, __ATOMIC_RELEASE);
			tlmm_handlers[i].bus_fn = NULL;
			tlmm_handlers[i].arg = NULL;
			if (has_saved) {
				nami_gpio_irq_cfg_raw_write(pin, saved & ~1u);
				nami_gpio_irq_clear(pin);
				nami_gpio_irq_cfg_raw_write(pin, saved);
			}
			found = true;
			break;
		}
	}
	lck_mtx_unlock(&tlmm_mtx);
	return found ? 0 : ENOENT;
}

static int
tlmm_bus_irq_set_mask(__unused void *ctx, uint32_t pin, bool masked)
{
	vm_offset_t va = tlmm_pin_va_get(pin, false);
	if (!va) {
		return ENODEV;
	}
	if (masked) {
		nami_gpio_irq_enable(pin, false);
		nami_gpio_irq_clear(pin);
	} else {
		nami_gpio_irq_clear(pin);
		nami_gpio_irq_enable(pin, true);
	}
	return 0;
}

static int
tlmm_bus_get_info(__unused void *ctx, uint32_t pin, struct nami_gpio_info *out)
{
	vm_offset_t va = tlmm_pin_va_get(pin, true);
	if (!va) {
		return ENODEV;
	}
	uint32_t cfg = tlmm_rd(va, TLMM_REG_CFG);
	uint32_t io = tlmm_rd(va, TLMM_REG_IO);
	uint32_t intr = tlmm_rd(va, TLMM_REG_INTR_CFG);
	out->reg_pa = tlmm_pin_pa_cache[pin];
	out->raw_cfg = cfg;
	out->raw_io = io;
	out->raw_irq = intr;
	out->in_val = (uint8_t)(io & 1u);
	out->out_val = (uint8_t)((io >> 1) & 1u);
	out->is_output = (uint8_t)((cfg >> 9) & 1u);
	out->irq_enabled = (uint8_t)(intr & 1u);
	return 0;
}

static const struct nami_gpio_ops qcom_tlmm_gpio_ops = {
	NAMI_OPS_INIT(NAMI_GPIO_OPS_ABI_VERSION, struct nami_gpio_ops),
	.name         = "qcom-tlmm",
	.ready        = tlmm_bus_ready,
	.pin_ready    = tlmm_bus_pin_ready,
	.config       = tlmm_bus_config,
	.read         = tlmm_bus_read,
	.write        = tlmm_bus_write,
	.irq_attach   = tlmm_bus_irq_attach,
	.irq_detach   = tlmm_bus_irq_detach,
	.irq_set_mask = tlmm_bus_irq_set_mask,
	.get_info     = tlmm_bus_get_info,
};

static void
nami_tlmm_bus_startup(void)
{
	(void)nami_gpio_register(&qcom_tlmm_gpio_ops);
}
NAMI_STARTUP_ENTRY(5, "qcom-tlmm-bus", nami_tlmm_bus_startup);

#endif /* KERNEL */
#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
