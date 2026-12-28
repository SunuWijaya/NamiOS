/*
 * NamiPanelL11R — Xiaomi L11R 38_08_0a OLED DSI panel driver (munch / POCO F4).
 *
 * Command-mode AMOLED, 1080x2400, 60/120 Hz, MIPI DCS 0x51 2-byte brightness
 * (11-bit DBV 1..2047, MSB first).  The 11-bit DBV range is unlocked with the
 * vendor long-write sequence before the first brightness update.
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Layer: periph/ (a panel IC on the board; selected by devices/munch/device.toml).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <kern/clock.h>
#ifndef NAMI_BUILD_KEXT
#include <kern/startup.h>
#endif
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/systm.h>
#else
#include <stdio.h>
#include <string.h>
#endif

#include "nami_fdt.h"
#include "nami_panel.h"

#ifdef NAMI_BUILD_KEXT
#include "nami_kext.h"
NAMI_KEXT_META("nami_panel_l11r", "1.0.0");
#endif

#define NAMI_PANEL_L11R_WIDTH             1080u
#define NAMI_PANEL_L11R_HEIGHT            2400u
#define NAMI_PANEL_L11R_WIDTH_MM          68u
#define NAMI_PANEL_L11R_HEIGHT_MM         151u
#define NAMI_PANEL_L11R_BL_MIN_DEFAULT    1u
#define NAMI_PANEL_L11R_BL_MAX_DEFAULT    2047u
#define NAMI_PANEL_L11R_BL_MIN_NITS       2u
#define NAMI_PANEL_L11R_BL_MID_NITS_MILLI 150000u
#define NAMI_PANEL_L11R_BL_MAX_NITS       500u
#define NAMI_PANEL_L11R_CURR_MAX_UA       20000u
#define NAMI_PANEL_L11R_CURR_MID_UA       6200u
#define NAMI_PANEL_L11R_CURR_LIMIT_UA     25000u

static uint32_t l11r_bl_min = NAMI_PANEL_L11R_BL_MIN_DEFAULT;
static uint32_t l11r_bl_max = NAMI_PANEL_L11R_BL_MAX_DEFAULT;
static bool l11r_11bit_unlocked;
static uint32_t l11r_last_level = 1024u;	/* default mid-range DBV restored after blank */

static const struct nami_panel_mode l11r_modes[] = {
	{
		.width = NAMI_PANEL_L11R_WIDTH,
		.height = NAMI_PANEL_L11R_HEIGHT,
		.refresh_hz = 60u,
		.nominal_period_ns = 16666667ULL,
		.width_mm = NAMI_PANEL_L11R_WIDTH_MM,
		.height_mm = NAMI_PANEL_L11R_HEIGHT_MM,
		.bpc = 10u,
		.dsc_bpp = 0u,
		.flags = 0u,
	},
	{
		.width = NAMI_PANEL_L11R_WIDTH,
		.height = NAMI_PANEL_L11R_HEIGHT,
		.refresh_hz = 120u,
		.nominal_period_ns = 8333333ULL,
		.width_mm = NAMI_PANEL_L11R_WIDTH_MM,
		.height_mm = NAMI_PANEL_L11R_HEIGHT_MM,
		.bpc = 10u,
		.dsc_bpp = 0u,
		.flags = 0u,
	},
};

static void
l11r_sleep_ms(const struct nami_dsi_host *dsi, uint32_t ms)
{
	if (ms == 0u) {
		return;
	}
	if (dsi != NULL && dsi->sleep_ms != NULL) {
		dsi->sleep_ms(dsi->ctx, ms);
		return;
	}
#ifdef KERNEL
	delay_for_interval(ms, NSEC_PER_MSEC);
#endif
}

static bool
l11r_dcs_short0(const struct nami_dsi_host *dsi, uint8_t opcode)
{
	if (dsi == NULL || dsi->send_cmd == NULL) {
		return false;
	}
	const struct nami_dsi_cmd cmd = {
		.dtype = NAMI_DSI_DCS_SHORT_WRITE,
		.flags = 0u,
		.len = 1u,
		.payload = &opcode,
	};
	return dsi->send_cmd(dsi->ctx, &cmd);
}

static bool
l11r_dcs_short1(const struct nami_dsi_host *dsi, uint8_t opcode, uint8_t param)
{
	if (dsi == NULL || dsi->send_cmd == NULL) {
		return false;
	}
	uint8_t payload[2] = { opcode, param };
	const struct nami_dsi_cmd cmd = {
		.dtype = NAMI_DSI_DCS_SHORT_WRITE_PARAM,
		.flags = 0u,
		.len = sizeof(payload),
		.payload = payload,
	};
	return dsi->send_cmd(dsi->ctx, &cmd);
}

static bool
l11r_dcs_long(const struct nami_dsi_host *dsi, const uint8_t *payload, uint16_t len)
{
	if (dsi == NULL || dsi->send_cmd == NULL || payload == NULL || len == 0u || len > 28u) {
		return false;
	}
	const struct nami_dsi_cmd cmd = {
		.dtype = NAMI_DSI_DCS_LONG_WRITE,
		.flags = 0u,
		.len = len,
		.payload = payload,
	};
	return dsi->send_cmd(dsi->ctx, &cmd);
}

static bool
l11r_contains(const char *hay, const char *needle)
{
	if (hay == NULL || needle == NULL) {
		return false;
	}
	size_t nlen = strlen(needle);
	if (nlen == 0u) {
		return true;
	}
	for (const char *p = hay; *p != '\0'; p++) {
		if (strncmp(p, needle, nlen) == 0) {
			return true;
		}
	}
	return false;
}

static bool
l11r_str_matches(const char *s)
{
	if (s == NULL || s[0] == '\0') {
		return false;
	}
	if (strcmp(s, "l11r") == 0 || strcmp(s, "l11r_38_08_0a") == 0 ||
	    strcmp(s, "qcom,mdss_dsi_l11r_38_08_0a") == 0 ||
	    strcmp(s, "qcom,mdss_dsi_l11r_38_08_0a_dsc_cmd") == 0) {
		return true;
	}
	return l11r_contains(s, "l11r");
}

static bool
l11r_fdt_node_matches(nami_fdt_node_t node)
{
	if (node == NAMI_FDT_NODE_INVALID || !nami_fdt_node_enabled(node)) {
		return false;
	}
	if (nami_fdt_node_is_compatible(node, "qcom,mdss_dsi_l11r_38_08_0a_dsc_cmd") ||
	    nami_fdt_node_is_compatible(node, "qcom,mdss_dsi_l11r_38_08_0a") ||
	    nami_fdt_node_is_compatible(node, "qcom,mdss_dsi_l11r") ||
	    nami_fdt_node_name_has_prefix(node, "qcom,mdss_dsi_l11r")) {
		return true;
	}
	const char *pname = nami_fdt_get_string(node, "qcom,mdss-dsi-panel-name");
	return l11r_str_matches(pname);
}

static void
l11r_read_fdt_bounds(nami_fdt_node_t node)
{
	l11r_bl_min = NAMI_PANEL_L11R_BL_MIN_DEFAULT;
	l11r_bl_max = NAMI_PANEL_L11R_BL_MAX_DEFAULT;
	if (node == NAMI_FDT_NODE_INVALID) {
		return;
	}
	uint32_t bl_min = 0, bl_max = 0;
	if (nami_fdt_get_u32(node, "qcom,mdss-dsi-bl-min-level", &bl_min) &&
	    bl_min >= 1u && bl_min < NAMI_PANEL_L11R_BL_MAX_DEFAULT) {
		l11r_bl_min = bl_min;
	}
	if (nami_fdt_get_u32(node, "qcom,mdss-dsi-bl-max-level", &bl_max) &&
	    bl_max > l11r_bl_min && bl_max <= NAMI_PANEL_L11R_BL_MAX_DEFAULT) {
		l11r_bl_max = bl_max;
	}
}

static nami_fdt_node_t
l11r_find_fdt_node(bool *explicit_other_bound)
{
	if (explicit_other_bound != NULL) {
		*explicit_other_bound = false;
	}
	if (!nami_fdt_available()) {
		return NAMI_FDT_NODE_INVALID;
	}

	nami_fdt_node_t disp = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "qcom,dsi-display-primary");
	if (disp == NAMI_FDT_NODE_INVALID) {
		disp = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,dsi-display");
	}
	if (disp != NAMI_FDT_NODE_INVALID) {
		uint32_t ph = 0;
		if (nami_fdt_get_u32(disp, "qcom,dsi-panel", &ph) && ph != 0u) {
			nami_fdt_node_t pnode = nami_fdt_find_phandle(ph);
			if (l11r_fdt_node_matches(pnode)) {
				return pnode;
			}
			if (explicit_other_bound != NULL) {
				*explicit_other_bound = true;
			}
			return NAMI_FDT_NODE_INVALID;
		}
	}

	for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,mdss_dsi_l11r_38_08_0a_dsc_cmd");
	    n != NAMI_FDT_NODE_INVALID; n = nami_fdt_find_compatible(n, "qcom,mdss_dsi_l11r_38_08_0a_dsc_cmd")) {
		if (l11r_fdt_node_matches(n)) {
			return n;
		}
	}
	for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,mdss_dsi_l11r_38_08_0a");
	    n != NAMI_FDT_NODE_INVALID; n = nami_fdt_find_compatible(n, "qcom,mdss_dsi_l11r_38_08_0a")) {
		if (l11r_fdt_node_matches(n)) {
			return n;
		}
	}
	for (nami_fdt_node_t n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "qcom,mdss_dsi_l11r");
	    n != NAMI_FDT_NODE_INVALID; n = nami_fdt_find_by_name_prefix(n, "qcom,mdss_dsi_l11r")) {
		if (l11r_fdt_node_matches(n)) {
			return n;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

static bool
l11r_probe(const struct nami_panel_probe_info *info)
{
	if (info != NULL && info->board_panel != NULL && info->board_panel[0] != '\0') {
		if (!l11r_str_matches(info->board_panel)) {
			return false;
		}
		l11r_read_fdt_bounds(l11r_find_fdt_node(NULL));
		return true;
	}
	if (info != NULL && info->fdt_compat != NULL && info->fdt_compat[0] != '\0') {
		if (!l11r_str_matches(info->fdt_compat)) {
			return false;
		}
		l11r_read_fdt_bounds(l11r_find_fdt_node(NULL));
		return true;
	}
	if (nami_fdt_available()) {
		bool other_bound = false;
		nami_fdt_node_t fn = l11r_find_fdt_node(&other_bound);
		if (fn != NAMI_FDT_NODE_INVALID) {
			l11r_read_fdt_bounds(fn);
			return true;
		}
		if (other_bound) {
			return false;
		}
	}
	const char *codename = (info != NULL) ? info->board_codename : NULL;
#ifdef KERNEL
	if (codename == NULL || codename[0] == '\0') {
		codename = nami_board_codename();
	}
#endif
	if (codename != NULL && strcmp(codename, "munch") == 0) {
		if (info != NULL && info->panel_width != 0u && info->panel_height != 0u &&
		    (info->panel_width != NAMI_PANEL_L11R_WIDTH || info->panel_height != NAMI_PANEL_L11R_HEIGHT)) {
			return false;
		}
		l11r_read_fdt_bounds(NAMI_FDT_NODE_INVALID);
		return true;
	}
	return false;
}

static bool
l11r_unlock_11bit(const struct nami_dsi_host *dsi)
{
	static const uint8_t unlock1[] = { 0xf0, 0x5a, 0x5a };
	static const uint8_t unlock2[] = { 0xb0, 0x01 };
	static const uint8_t unlock3[] = { 0xb7, 0x4f };
	static const uint8_t unlock4[] = { 0xf0, 0xa5, 0xa5 };

	if (!l11r_dcs_long(dsi, unlock1, sizeof(unlock1))) {
		return false;
	}
	if (!l11r_dcs_long(dsi, unlock2, sizeof(unlock2))) {
		return false;
	}
	if (!l11r_dcs_long(dsi, unlock3, sizeof(unlock3))) {
		return false;
	}
	return l11r_dcs_long(dsi, unlock4, sizeof(unlock4));
}

static bool
l11r_set_brightness(const struct nami_dsi_host *dsi, uint32_t level)
{
	if (dsi == NULL) {
		return false;
	}
	if (!l11r_11bit_unlocked) {
		if (!l11r_unlock_11bit(dsi)) {
			return false;
		}
		l11r_11bit_unlocked = true;
	}
	if (level > 0x7ffu) {
		level = 0x7ffu;
	}
	uint8_t payload[3] = { 0x51, (uint8_t)((level >> 8) & 0x07u), (uint8_t)(level & 0xffu) };
	bool ok = l11r_dcs_long(dsi, payload, sizeof(payload));

	if (ok && level != 0u) {
		l11r_last_level = level;
	}
	return ok;
}

static bool
l11r_set_refresh_hz(const struct nami_dsi_host *dsi, uint32_t hz)
{
	if (dsi == NULL) {
		return false;
	}
	if (hz == 60u) {
		return true;
	}
	if (hz != 120u) {
		return false;
	}
	/* L11R 120 Hz switch sequence (Xiaomi dsi-panel-l11r-38-08-0a-dsc-cmd). */
	static const uint8_t cmd1[] = { 0x60, 0x10 };
	static const uint8_t cmd2[] = { 0xf0, 0x5a, 0x5a };
	static const uint8_t cmd3[] = { 0xfc, 0x5a, 0x5a };
	static const uint8_t cmd4[] = { 0xb0, 0x16 };
	static const uint8_t cmd5[] = { 0xd1, 0x2e };
	static const uint8_t cmd6[] = { 0xfc, 0xa5, 0xa5 };
	static const uint8_t cmd7[] = { 0xf0, 0xa5, 0xa5 };

	if (!l11r_dcs_long(dsi, cmd1, sizeof(cmd1))) {
		return false;
	}
	if (!l11r_dcs_long(dsi, cmd2, sizeof(cmd2))) {
		return false;
	}
	if (!l11r_dcs_long(dsi, cmd3, sizeof(cmd3))) {
		return false;
	}
	if (!l11r_dcs_long(dsi, cmd4, sizeof(cmd4))) {
		return false;
	}
	if (!l11r_dcs_long(dsi, cmd5, sizeof(cmd5))) {
		return false;
	}
	if (!l11r_dcs_long(dsi, cmd6, sizeof(cmd6))) {
		return false;
	}
	return l11r_dcs_long(dsi, cmd7, sizeof(cmd7));
}

static bool
l11r_set_te2(const struct nami_dsi_host *dsi, uint32_t hz, uint32_t rise_override, uint32_t fall_override)
{
	(void)dsi;
	(void)rise_override;
	(void)fall_override;
	return hz == 60u || hz == 120u;
}

static bool
l11r_blank(const struct nami_dsi_host *dsi, uint32_t flags)
{
	bool ok = true;
	if ((flags & NAMI_PANEL_BLANK_DISPLAY_OFF) != 0u) {
		ok = l11r_dcs_short0(dsi, 0x28u) && ok;
		l11r_sleep_ms(dsi, 10u);
		ok = l11r_set_brightness(dsi, 0u) && ok;
	}
	if ((flags & NAMI_PANEL_BLANK_SLEEP_IN) != 0u) {
		ok = l11r_dcs_short0(dsi, 0x10u) && ok;
		l11r_sleep_ms(dsi, 120u);
	}
	return ok;
}

static bool
l11r_unblank(const struct nami_dsi_host *dsi, uint32_t hz, uint32_t flags)
{
	bool ok = true;
	if ((flags & NAMI_PANEL_UNBLANK_SLEEP_OUT) != 0u) {
		ok = l11r_dcs_short0(dsi, 0x11u) && ok;
		l11r_sleep_ms(dsi, 120u);
		(void)l11r_set_refresh_hz(dsi, hz == 120u ? 120u : 60u);
	}
	if ((flags & NAMI_PANEL_UNBLANK_DISPLAY_ON) != 0u) {
		ok = l11r_dcs_short0(dsi, 0x29u) && ok;
		/* sleepBlankSend(false) only sends 0x29; restore the last non-zero DBV. */
		ok = l11r_set_brightness(dsi, l11r_last_level) && ok;
	}
	if ((flags & NAMI_PANEL_UNBLANK_POST_TE2) != 0u) {
		ok = l11r_set_te2(dsi, hz == 120u ? 120u : 60u, 0u, 0u) && ok;
	}
	return ok;
}

static uint32_t
l11r_get_modes(struct nami_panel_mode *modes, uint32_t max_modes)
{
	if (modes == NULL || max_modes == 0u) {
		return 0u;
	}
	uint32_t count = (uint32_t)(sizeof(l11r_modes) / sizeof(l11r_modes[0]));
	if (count > max_modes) {
		count = max_modes;
	}
	for (uint32_t i = 0; i < count; i++) {
		modes[i] = l11r_modes[i];
	}
	return count;
}

static bool
l11r_get_backlight_caps(struct nami_panel_backlight_caps *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->min_level = l11r_bl_min;
	out->max_level = l11r_bl_max;
	out->min_nits = NAMI_PANEL_L11R_BL_MIN_NITS;
	out->mid_nits_milli = NAMI_PANEL_L11R_BL_MID_NITS_MILLI;
	out->max_nits = NAMI_PANEL_L11R_BL_MAX_NITS;
	out->current_max_ua = NAMI_PANEL_L11R_CURR_MAX_UA;
	out->current_mid_ua = NAMI_PANEL_L11R_CURR_MID_UA;
	out->current_hw_limit_ua = NAMI_PANEL_L11R_CURR_LIMIT_UA;
	out->aab.valid = false;
	out->marketing_table = NULL;
	out->marketing_table_len = 0u;
	return true;
}

static const struct nami_panel_ops nami_panel_l11r_ops = {
	NAMI_OPS_INIT(NAMI_PANEL_OPS_ABI_VERSION, struct nami_panel_ops),
	.name = "l11r",
	.compatible = "qcom,mdss_dsi_l11r_38_08_0a",
	.probe = l11r_probe,
	.set_brightness = l11r_set_brightness,
	.set_refresh_hz = l11r_set_refresh_hz,
	.blank = l11r_blank,
	.unblank = l11r_unblank,
	.set_te2 = l11r_set_te2,
	.get_modes = l11r_get_modes,
	.get_backlight_caps = l11r_get_backlight_caps,
};

int
nami_panel_l11r_register(void)
{
	return nami_panel_register_ops(&nami_panel_l11r_ops);
}

#ifdef KERNEL
#ifdef NAMI_BUILD_KEXT
__attribute__((constructor))
static void
nami_panel_l11r_register_early(void)
{
	(void)nami_panel_l11r_register();
}
#else
static void
nami_panel_l11r_register_early(void)
{
	(void)nami_panel_l11r_register();
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, nami_panel_l11r_register_early);
#endif
#endif

#endif /* !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI) */
