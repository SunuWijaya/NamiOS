/*
 * NamiOS display shared state, vendor-neutral scanout modifier caps, DPU
 * backend registry with warm linear framebuffer fallback, and pluggable
 * panel registry (SYS-12 step 6, SYS-22, SYS-26).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_sysctl.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#include "nami_display.h"

volatile int sweet_display_off;
uint32_t     sweet_pm_idle_flags = 0xff;
uint32_t     sweet_bl_nits = 1;
uint32_t     sweet_bl_fix = 59;     /* 1 + 2 + 8 + 16 (wake cached ALS) + 32 (True Tone); bit 4 keep-alive off */
uint32_t     sweet_fb_sleep_blank = 1;
uint32_t     sweet_pace_trace = 0;
int          sweet_ubwc_disp = 0;
int          sweet_display_fit_x, sweet_display_fit_y, sweet_display_fit_w, sweet_display_fit_h;

#ifdef KERNEL
LCK_GRP_DECLARE(nami_disp_caps_lck_grp, "nami_display_caps");
LCK_MTX_DECLARE(nami_disp_caps_lck, &nami_disp_caps_lck_grp);

#define NAMI_DISP_LOCK()   lck_mtx_lock(&nami_disp_caps_lck)
#define NAMI_DISP_UNLOCK() lck_mtx_unlock(&nami_disp_caps_lck)
#define NAMI_ATOMIC_QUAL   _Atomic
#define NAMI_ATOMIC_LOAD_ACQ(p)     os_atomic_load((p), acquire)
#define NAMI_ATOMIC_LOAD_RLX(p)     os_atomic_load((p), relaxed)
#define NAMI_ATOMIC_STORE_REL(p, v) os_atomic_store((p), (v), release)
#else
#define NAMI_DISP_LOCK()   ((void)0)
#define NAMI_DISP_UNLOCK() ((void)0)
#define NAMI_ATOMIC_QUAL
#define NAMI_ATOMIC_LOAD_ACQ(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define NAMI_ATOMIC_LOAD_RLX(p)     __atomic_load_n((p), __ATOMIC_RELAXED)
#define NAMI_ATOMIC_STORE_REL(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)

static size_t
nami_disp_strlcpy(char *dst, const char *src, size_t size)
{
	size_t slen = strlen(src);
	if (size > 0) {
		size_t copy = slen >= size ? size - 1u : slen;
		memcpy(dst, src, copy);
		dst[copy] = '\0';
	}
	return slen;
}

static size_t
nami_disp_strlcat(char *dst, const char *src, size_t size)
{
	size_t dlen = strlen(dst);
	if (dlen >= size) {
		return dlen + strlen(src);
	}
	return dlen + nami_disp_strlcpy(dst + dlen, src, size - dlen);
}

#define strlcpy nami_disp_strlcpy
#define strlcat nami_disp_strlcat
#endif

static const struct nami_display_ops *NAMI_ATOMIC_QUAL nami_disp_ops;
static struct nami_display_caps nami_disp_caps_cur;
static uint64_t NAMI_ATOMIC_QUAL nami_disp_frames_presented;

/* --------------------------------------------------------------------------
 * Pluggable panel driver registry (SYS-26: core/nami_panel.h)
 * -------------------------------------------------------------------------- */

static const struct nami_panel_ops *nami_panel_drivers[NAMI_PANEL_MAX_DRIVERS];
static uint32_t nami_panel_driver_count;
static const struct nami_panel_ops *NAMI_ATOMIC_QUAL nami_panel_cur;

int
nami_panel_register_ops(const struct nami_panel_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_panel_ops", ops, NAMI_PANEL_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->name == NULL || ops->name[0] == '\0') {
		return EINVAL;
	}
	NAMI_DISP_LOCK();
	for (uint32_t i = 0; i < nami_panel_driver_count; i++) {
		if (nami_panel_drivers[i] == ops ||
		    strcmp(nami_panel_drivers[i]->name, ops->name) == 0) {
			NAMI_DISP_UNLOCK();
			return EEXIST;
		}
	}
	if (nami_panel_driver_count >= NAMI_PANEL_MAX_DRIVERS) {
		NAMI_DISP_UNLOCK();
		return ENOMEM;
	}
	nami_panel_drivers[nami_panel_driver_count++] = ops;
	NAMI_DISP_UNLOCK();
	return 0;
}

uint32_t
nami_panel_registered_count(void)
{
	NAMI_DISP_LOCK();
	uint32_t n = nami_panel_driver_count;
	NAMI_DISP_UNLOCK();
	return n;
}

const struct nami_panel_ops *
nami_panel_active(void)
{
	return NAMI_ATOMIC_LOAD_ACQ(&nami_panel_cur);
}

const struct nami_panel_ops *
nami_panel_select(const struct nami_panel_probe_info *info)
{
	const struct nami_panel_ops *candidates[NAMI_PANEL_MAX_DRIVERS];
	uint32_t n = 0;

	NAMI_DISP_LOCK();
	n = nami_panel_driver_count;
	for (uint32_t i = 0; i < n; i++) {
		candidates[i] = nami_panel_drivers[i];
	}
	NAMI_DISP_UNLOCK();

	const struct nami_panel_ops *matched = NULL;
	for (uint32_t i = 0; i < n; i++) {
		const struct nami_panel_ops *ops = candidates[i];
		bool ok = false;
		if (ops->probe != NULL) {
			ok = ops->probe(info);
		} else if (info != NULL) {
			if (info->board_panel != NULL && info->board_panel[0] != '\0' &&
			    strcmp(info->board_panel, ops->name) == 0) {
				ok = true;
			} else if (ops->compatible != NULL && info->fdt_compat != NULL &&
			    strcmp(info->fdt_compat, ops->compatible) == 0) {
				ok = true;
			}
		}
		if (ok) {
			matched = ops;
			break;
		}
	}

	NAMI_ATOMIC_STORE_REL(&nami_panel_cur, matched);
	return matched;
}

bool
nami_panel_set_brightness(const struct nami_dsi_host *dsi, uint32_t level)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->set_brightness == NULL || dsi == NULL) {
		return false;
	}
	return ops->set_brightness(dsi, level);
}

bool
nami_panel_set_refresh_hz(const struct nami_dsi_host *dsi, uint32_t hz)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->set_refresh_hz == NULL || dsi == NULL) {
		return false;
	}
	return ops->set_refresh_hz(dsi, hz);
}

bool
nami_panel_blank(const struct nami_dsi_host *dsi, uint32_t flags)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->blank == NULL || dsi == NULL) {
		return false;
	}
	return ops->blank(dsi, flags);
}

bool
nami_panel_unblank(const struct nami_dsi_host *dsi, uint32_t hz, uint32_t flags)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->unblank == NULL || dsi == NULL) {
		return false;
	}
	return ops->unblank(dsi, hz, flags);
}

bool
nami_panel_set_te2(const struct nami_dsi_host *dsi, uint32_t hz,
    uint32_t rise_override, uint32_t fall_override)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->set_te2 == NULL || dsi == NULL) {
		return false;
	}
	return ops->set_te2(dsi, hz, rise_override, fall_override);
}

uint32_t
nami_panel_get_modes(struct nami_panel_mode *modes, uint32_t max_modes)
{
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops == NULL || ops->get_modes == NULL || modes == NULL || max_modes == 0) {
		return 0;
	}
	return ops->get_modes(modes, max_modes);
}

bool
nami_panel_get_backlight_caps(struct nami_panel_backlight_caps *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	const struct nami_panel_ops *ops = nami_panel_active();
	if (ops != NULL && ops->get_backlight_caps != NULL && ops->get_backlight_caps(out)) {
		if (out->max_level == 0) {
			out->max_level = 0x3ffu;
		}
		if (out->max_nits == 0) {
			out->max_nits = 500u;
		}
		return true;
	}
	/* Safe generic defaults when no panel driver is registered. */
	out->min_level           = 0x4u;
	out->max_level           = 0x3ffu;
	out->min_nits            = 2u;
	out->mid_nits_milli      = 155000u;
	out->max_nits            = 500u;
	out->current_max_ua      = 20000u;
	out->current_mid_ua      = 6200u;
	out->current_hw_limit_ua = 25000u;
	return false;
}

uint32_t
nami_panel_clamp_level(const struct nami_panel_backlight_caps *caps,
    uint32_t level, uint32_t min_floor)
{
	uint32_t min_l = (caps != NULL && caps->min_level > 0) ? caps->min_level : 0x4u;
	uint32_t max_l = (caps != NULL && caps->max_level > min_l) ? caps->max_level : 0x3ffu;
	uint32_t floor_l = min_floor < min_l ? min_l : (min_floor > max_l ? max_l : min_floor);
	if (level < floor_l) {
		return floor_l;
	}
	if (level > max_l) {
		return max_l;
	}
	return level;
}

uint32_t
nami_panel_nits_to_level(const struct nami_panel_backlight_caps *caps,
    uint64_t nits_q16, uint32_t max_nits_override)
{
	uint32_t min_l = (caps != NULL && caps->min_level > 0) ? caps->min_level : 0x4u;
	uint32_t max_l = (caps != NULL && caps->max_level > min_l) ? caps->max_level : 0x3ffu;
	uint32_t max_nits = max_nits_override != 0 ? max_nits_override :
	    ((caps != NULL && caps->max_nits != 0) ? caps->max_nits : 500u);
	uint64_t max_q16 = (uint64_t)max_nits << 16;

	if (nits_q16 == 0) {
		return 0;
	}
	if (nits_q16 >= max_q16) {
		return max_l;
	}
	return min_l + (uint32_t)((nits_q16 * (uint64_t)(max_l - min_l)) / max_q16);
}

/* --------------------------------------------------------------------------
 * DPU backend registry & warm linear framebuffer fallback (SYS-26)
 * -------------------------------------------------------------------------- */

struct nami_dpu_binding {
	const struct nami_dpu_ops *ops;
	void                      *ctx;
};

static struct nami_dpu_binding nami_dpu_slots[2];
static uint32_t nami_dpu_gen;
static const struct nami_dpu_binding *NAMI_ATOMIC_QUAL nami_dpu_cur;

struct nami_warm_fb {
	bool     valid;
	void    *kva;
	uint64_t pa;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint64_t vsync_seq;
};

static struct nami_warm_fb nami_warm_fb_state;

static bool
nami_warm_fb_ensure_geom_locked(void)
{
	if (nami_warm_fb_state.valid) {
		return true;
	}
#ifdef KERNEL
	uint64_t pa = 0;
	uint32_t w = 0, h = 0, stride = 0;
	if (nami_board_boot_video(&pa, &w, &h, &stride) &&
	    pa != 0 && w != 0 && h != 0 && stride >= w * 4u) {
		nami_warm_fb_state.pa     = pa;
		nami_warm_fb_state.width  = w;
		nami_warm_fb_state.height = h;
		nami_warm_fb_state.stride = stride;
		nami_warm_fb_state.valid  = true;
		return true;
	}
#endif
	return false;
}

void
nami_dpu_warm_fb_configure(void *fb_kva, uint64_t fb_pa,
    uint32_t width, uint32_t height, uint32_t stride)
{
	NAMI_DISP_LOCK();
	if ((fb_kva == NULL && fb_pa == 0) || width == 0 || height == 0 || stride < width * 4u) {
		memset(&nami_warm_fb_state, 0, sizeof(nami_warm_fb_state));
	} else {
		nami_warm_fb_state.valid  = true;
		nami_warm_fb_state.kva    = fb_kva;
		nami_warm_fb_state.pa     = fb_pa;
		nami_warm_fb_state.width  = width;
		nami_warm_fb_state.height = height;
		nami_warm_fb_state.stride = stride;
	}
	NAMI_DISP_UNLOCK();
}

int
nami_dpu_register(const struct nami_dpu_ops *ops, void *ctx)
{
	if (!NAMI_ABI_CHECK("nami_dpu_ops", ops, NAMI_DPU_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	NAMI_DISP_LOCK();
	uint32_t slot = ++nami_dpu_gen & 1u;
	nami_dpu_slots[slot].ops = ops;
	nami_dpu_slots[slot].ctx = ctx;
	NAMI_ATOMIC_STORE_REL(&nami_dpu_cur, &nami_dpu_slots[slot]);
	NAMI_DISP_UNLOCK();

	if (ops->get_caps != NULL) {
		struct nami_display_caps caps;
		memset(&caps, 0, sizeof(caps));
		NAMI_ABI_SET(&caps, NAMI_DISPLAY_CAPS_ABI_VERSION);
		if (ops->get_caps(ctx, &caps)) {
			(void)nami_display_caps_register(&caps);
		}
	}
	return 0;
}

bool
nami_dpu_is_fallback(void)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	return b == NULL || b->ops == NULL;
}

const char *
nami_dpu_driver_name(void)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->name != NULL && b->ops->name[0] != '\0') {
		return b->ops->name;
	}
	NAMI_DISP_LOCK();
	bool has_warm = nami_warm_fb_ensure_geom_locked();
	NAMI_DISP_UNLOCK();
	return has_warm ? "warm-linear-fb" : "none";
}

static int
nami_warm_fb_present(const struct nami_dpu_surface *surf)
{
	if (surf == NULL || surf->pixels == NULL || surf->width == 0 || surf->height == 0) {
		return EINVAL;
	}
	if (surf->modifier != 0 && surf->modifier != NAMI_DISP_MOD_LINEAR) {
		return ENOTSUP;
	}
	if (surf->stride < surf->width * 4u) {
		return EINVAL;
	}

	NAMI_DISP_LOCK();
	if (!nami_warm_fb_ensure_geom_locked()) {
		NAMI_DISP_UNLOCK();
		return ENODEV;
	}
#ifdef KERNEL
	if (nami_warm_fb_state.kva == NULL && nami_warm_fb_state.pa != 0) {
		size_t fb_bytes = (size_t)nami_warm_fb_state.stride * nami_warm_fb_state.height;
		nami_warm_fb_state.kva = (void *)ml_io_map((vm_offset_t)nami_warm_fb_state.pa, fb_bytes);
	}
#endif
	uint8_t *dst_base = (uint8_t *)nami_warm_fb_state.kva;
	uint32_t fb_w = nami_warm_fb_state.width;
	uint32_t fb_h = nami_warm_fb_state.height;
	uint32_t fb_stride = nami_warm_fb_state.stride;
	NAMI_DISP_UNLOCK();

	if (dst_base == NULL) {
		return ENODEV;
	}
	if (surf->dst_x >= fb_w || surf->dst_y >= fb_h) {
		return 0;
	}
	uint32_t copy_w = surf->width;
	uint32_t copy_h = surf->height;
	if (copy_w > fb_w - surf->dst_x) {
		copy_w = fb_w - surf->dst_x;
	}
	if (copy_h > fb_h - surf->dst_y) {
		copy_h = fb_h - surf->dst_y;
	}
	const uint8_t *src_base = (const uint8_t *)surf->pixels;
	size_t row_bytes = (size_t)copy_w * 4u;
	for (uint32_t y = 0; y < copy_h; y++) {
		uint8_t *dst = dst_base + (size_t)(surf->dst_y + y) * fb_stride + (size_t)surf->dst_x * 4u;
		const uint8_t *src = src_base + (size_t)y * surf->stride;
		memcpy(dst, src, row_bytes);
	}
#if defined(KERNEL) && defined(__aarch64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
	return 0;
}

int
nami_dpu_present_surface(const struct nami_dpu_surface *surf)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->present_surface != NULL) {
		return b->ops->present_surface(b->ctx, surf);
	}
	return nami_warm_fb_present(surf);
}

int
nami_dpu_wait_vsync(uint64_t *ts_abs_out, uint64_t *seq_out)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->wait_vsync != NULL) {
		return b->ops->wait_vsync(b->ctx, ts_abs_out, seq_out);
	}
	NAMI_DISP_LOCK();
	if (!nami_warm_fb_ensure_geom_locked()) {
		NAMI_DISP_UNLOCK();
		return ENODEV;
	}
	uint64_t seq = ++nami_warm_fb_state.vsync_seq;
	NAMI_DISP_UNLOCK();
	if (ts_abs_out != NULL) {
#ifdef KERNEL
		*ts_abs_out = mach_absolute_time();
#else
		*ts_abs_out = seq * 16666667ULL;
#endif
	}
	if (seq_out != NULL) {
		*seq_out = seq;
	}
	return 0;
}

int
nami_dpu_set_power(bool on)
{
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->set_power != NULL) {
		return b->ops->set_power(b->ctx, on);
	}
	NAMI_ATOMIC_STORE_REL(&sweet_display_off, on ? 0 : 1);
	if (!on) {
		NAMI_DISP_LOCK();
		void *kva = nami_warm_fb_state.kva;
		size_t bytes = nami_warm_fb_state.valid ?
		    (size_t)nami_warm_fb_state.stride * nami_warm_fb_state.height : 0;
		NAMI_DISP_UNLOCK();
		if (kva != NULL && bytes != 0) {
			memset(kva, 0, bytes);
		}
	}
	return 0;
}

int
nami_dpu_send_dsi_cmd(const struct nami_dsi_cmd *cmd)
{
	if (cmd == NULL || cmd->payload == NULL || cmd->len == 0 || cmd->len > 28u) {
		return EINVAL;
	}
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->send_dsi_cmd != NULL) {
		return b->ops->send_dsi_cmd(b->ctx, cmd);
	}
	return ENODEV;
}

bool
nami_dpu_get_caps(struct nami_display_caps *out)
{
	if (out == NULL) {
		return false;
	}
	const struct nami_dpu_binding *b = NAMI_ATOMIC_LOAD_ACQ(&nami_dpu_cur);
	if (b != NULL && b->ops != NULL && b->ops->get_caps != NULL && b->ops->get_caps(b->ctx, out)) {
		out->valid = 1;
		out->supported_mods |= NAMI_DISP_MOD_LINEAR;
		out->enabled_mods = (out->enabled_mods & out->supported_mods) | NAMI_DISP_MOD_LINEAR;
		return true;
	}
	if (nami_display_caps_get(out)) {
		return true;
	}
	NAMI_DISP_LOCK();
	bool has_warm = nami_warm_fb_ensure_geom_locked();
	if (has_warm) {
		memset(out, 0, sizeof(*out));
		NAMI_ABI_SET(out, NAMI_DISPLAY_CAPS_ABI_VERSION);
		out->valid          = 1;
		strlcpy(out->driver_name, "warm-linear-fb", sizeof(out->driver_name));
		out->panel_width    = nami_warm_fb_state.width;
		out->panel_height   = nami_warm_fb_state.height;
		out->logical_width  = nami_warm_fb_state.width;
		out->logical_height = nami_warm_fb_state.height;
		out->max_refresh_hz = 60u;
		out->supported_mods = NAMI_DISP_MOD_LINEAR;
		out->enabled_mods   = NAMI_DISP_MOD_LINEAR;
	}
	NAMI_DISP_UNLOCK();
	return has_warm;
}

/* --------------------------------------------------------------------------
 * Vendor-neutral scanout modifier caps (SYS-22)
 * -------------------------------------------------------------------------- */

static uint32_t
nami_disp_sync_enabled_locked(const struct nami_display_caps *caps)
{
	uint32_t sup = (caps->valid != 0) ? (caps->supported_mods | NAMI_DISP_MOD_LINEAR) : NAMI_DISP_MOD_LINEAR;
	uint32_t en = (caps->valid != 0) ? ((caps->enabled_mods & sup) | NAMI_DISP_MOD_LINEAR) : NAMI_DISP_MOD_LINEAR;
	if ((sup & NAMI_DISP_MOD_QCOM_UBWC) != 0) {
		if (NAMI_ATOMIC_LOAD_ACQ(&sweet_ubwc_disp) != 0) {
			en |= NAMI_DISP_MOD_QCOM_UBWC;
		} else {
			en &= ~NAMI_DISP_MOD_QCOM_UBWC;
		}
	}
	return en;
}

static void
nami_disp_fmt_mods(uint32_t mask, char *buf, size_t len)
{
	static const struct {
		uint32_t bit;
		const char *name;
	} mod_names[] = {
		{ NAMI_DISP_MOD_LINEAR,    "linear" },
		{ NAMI_DISP_MOD_QCOM_UBWC, "qcom_ubwc" },
		{ NAMI_DISP_MOD_ARM_AFBC,  "arm_afbc" },
		{ NAMI_DISP_MOD_NV_BLOCK,  "nv_block" },
		{ NAMI_DISP_MOD_ARM_AFRC,  "arm_afrc" },
		{ NAMI_DISP_MOD_AMD_DCC,   "amd_dcc" },
	};
	buf[0] = '\0';
	for (size_t i = 0; i < sizeof(mod_names) / sizeof(mod_names[0]); i++) {
		if ((mask & mod_names[i].bit) != 0) {
			if (buf[0] != '\0') {
				strlcat(buf, ",", len);
			}
			strlcat(buf, mod_names[i].name, len);
		}
	}
	if (buf[0] == '\0') {
		strlcpy(buf, "none", len);
	}
}

int
nami_display_caps_register(const struct nami_display_caps *caps)
{
	if (!NAMI_ABI_CHECK("nami_display_caps", caps, NAMI_DISPLAY_CAPS_ABI_VERSION)) {
		return EINVAL;
	}
	struct nami_display_caps snap = *caps;
	snap.driver_name[NAMI_DISP_NAME_MAX - 1] = '\0';
	snap.valid = 1;
	snap.supported_mods |= NAMI_DISP_MOD_LINEAR;
	snap.enabled_mods = (snap.enabled_mods & snap.supported_mods) | NAMI_DISP_MOD_LINEAR;

	NAMI_DISP_LOCK();
	if ((snap.supported_mods & NAMI_DISP_MOD_QCOM_UBWC) != 0 &&
	    NAMI_ATOMIC_LOAD_ACQ(&sweet_ubwc_disp) != 0) {
		snap.enabled_mods |= NAMI_DISP_MOD_QCOM_UBWC;
	}
	nami_disp_caps_cur = snap;
	NAMI_DISP_UNLOCK();
	return 0;
}

bool
nami_display_caps_get(struct nami_display_caps *out)
{
	NAMI_DISP_LOCK();
	bool valid = (nami_disp_caps_cur.valid != 0);
	if (valid && out != NULL) {
		*out = nami_disp_caps_cur;
		out->supported_mods |= NAMI_DISP_MOD_LINEAR;
		out->enabled_mods = nami_disp_sync_enabled_locked(&nami_disp_caps_cur);
	}
	NAMI_DISP_UNLOCK();
	return valid;
}

uint32_t
nami_display_supported_mods(void)
{
	NAMI_DISP_LOCK();
	uint32_t sup = (nami_disp_caps_cur.valid != 0) ?
	    (nami_disp_caps_cur.supported_mods | NAMI_DISP_MOD_LINEAR) :
	    NAMI_DISP_MOD_LINEAR;
	NAMI_DISP_UNLOCK();
	return sup;
}

uint32_t
nami_display_enabled_mods(void)
{
	NAMI_DISP_LOCK();
	uint32_t en = nami_disp_sync_enabled_locked(&nami_disp_caps_cur);
	NAMI_DISP_UNLOCK();
	return en;
}

bool
nami_display_mod_enabled(uint32_t mod)
{
	return (nami_display_enabled_mods() & mod) == mod && mod != 0;
}

int
nami_display_mod_set(uint32_t mod, bool on)
{
	if (mod == 0 || (!on && (mod & NAMI_DISP_MOD_LINEAR) != 0)) {
		return EINVAL;
	}
	NAMI_DISP_LOCK();
	uint32_t sup = (nami_disp_caps_cur.valid != 0) ?
	    (nami_disp_caps_cur.supported_mods | NAMI_DISP_MOD_LINEAR) :
	    NAMI_DISP_MOD_LINEAR;
	if (on && (sup & mod) != mod) {
		NAMI_DISP_UNLOCK();
		return ENOTSUP;
	}
	if (nami_disp_caps_cur.valid != 0) {
		if (on) {
			nami_disp_caps_cur.enabled_mods |= mod;
		} else {
			nami_disp_caps_cur.enabled_mods &= ~mod;
		}
		nami_disp_caps_cur.enabled_mods |= NAMI_DISP_MOD_LINEAR;
	}
	if ((mod & NAMI_DISP_MOD_QCOM_UBWC) != 0) {
		NAMI_ATOMIC_STORE_REL(&sweet_ubwc_disp, on ? 1 : 0);
	}
	NAMI_DISP_UNLOCK();
	return 0;
}

void
nami_display_caps_format(const struct nami_display_caps *caps, char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	char sm[64], em[64];
	if (caps == NULL || caps->valid == 0) {
		nami_disp_fmt_mods(NAMI_DISP_MOD_LINEAR, sm, sizeof(sm));
		snprintf(buf, len, "driver=none mods=0x%x(%s) enabled=0x%x(%s)",
		    NAMI_DISP_MOD_LINEAR, sm, NAMI_DISP_MOD_LINEAR, sm);
		return;
	}
	nami_disp_fmt_mods(caps->supported_mods, sm, sizeof(sm));
	nami_disp_fmt_mods(caps->enabled_mods, em, sizeof(em));
	snprintf(buf, len,
	    "driver=%s panel=%ux%u logical=%ux%u hz=%u mods=0x%x(%s) enabled=0x%x(%s)",
	    caps->driver_name[0] ? caps->driver_name : "unknown",
	    caps->panel_width, caps->panel_height,
	    caps->logical_width, caps->logical_height,
	    caps->max_refresh_hz,
	    caps->supported_mods, sm,
	    caps->enabled_mods, em);
}

void
nami_panel_format(char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	const struct nami_panel_ops *ops = nami_panel_active();
	const char *dpu = nami_dpu_driver_name();
	if (ops == NULL) {
		snprintf(buf, len, "panel=none(warm) dpu=%s registered=%u",
		    dpu, nami_panel_registered_count());
		return;
	}
	struct nami_panel_mode modes[NAMI_PANEL_MAX_MODES];
	uint32_t nmodes = nami_panel_get_modes(modes, NAMI_PANEL_MAX_MODES);
	char mbuf[64];
	mbuf[0] = '\0';
	for (uint32_t i = 0; i < nmodes; i++) {
		char tok[16];
		snprintf(tok, sizeof(tok), "%s%u", i ? "," : "", modes[i].refresh_hz);
		strlcat(mbuf, tok, sizeof(mbuf));
	}
	if (mbuf[0] == '\0') {
		strlcpy(mbuf, "warm", sizeof(mbuf));
	}
	struct nami_panel_backlight_caps bcaps;
	(void)nami_panel_get_backlight_caps(&bcaps);
	snprintf(buf, len, "panel=%s compat=%s dpu=%s modes=%sHz bl=%u..%u(%u..%units)",
	    ops->name ? ops->name : "unknown",
	    (ops->compatible && ops->compatible[0]) ? ops->compatible : "none",
	    dpu, mbuf,
	    bcaps.min_level, bcaps.max_level,
	    bcaps.min_nits, bcaps.max_nits);
}

#ifdef KERNEL
static int
sysctl_nami_ubwc_disp SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = NAMI_ATOMIC_LOAD_RLX(&sweet_ubwc_disp);
	int changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e != 0 || !changed) {
		return e;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	NAMI_DISP_LOCK();
	if (v != 0 && nami_disp_caps_cur.valid != 0 &&
	    (nami_disp_caps_cur.supported_mods & NAMI_DISP_MOD_QCOM_UBWC) == 0) {
		NAMI_DISP_UNLOCK();
		return ENOTSUP;
	}
	NAMI_ATOMIC_STORE_REL(&sweet_ubwc_disp, v);
	if (nami_disp_caps_cur.valid != 0) {
		if (v != 0) {
			nami_disp_caps_cur.enabled_mods |= NAMI_DISP_MOD_QCOM_UBWC;
		} else {
			nami_disp_caps_cur.enabled_mods &= ~NAMI_DISP_MOD_QCOM_UBWC;
		}
	}
	NAMI_DISP_UNLOCK();
	return 0;
}
SYSCTL_PROC(_nami_display, OID_AUTO, ubwc_disp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_ubwc_disp, "I",
    "SWEET SURF: new display surfaces UBWC-ready, compressed once hakios-metal asks (1111, needs boot-arg sweetubwc; default 0)");

static int
sysctl_nami_display_caps SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct nami_display_caps caps;
	char buf[256];
	if (nami_dpu_get_caps(&caps)) {
		nami_display_caps_format(&caps, buf, sizeof(buf));
	} else {
		nami_display_caps_format(NULL, buf, sizeof(buf));
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_display, OID_AUTO, caps, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_display_caps, "A", "SYS-22/26: vendor-neutral display capabilities and scanout modifiers");

static int
sysctl_nami_display_panel SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[256];
	nami_panel_format(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_display, OID_AUTO, panel, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_display_panel, "A", "SYS-26: active pluggable display panel and DPU backend");
#endif /* KERNEL */

int
nami_display_register(const struct nami_display_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_display_ops", ops, NAMI_DISPLAY_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	NAMI_ATOMIC_STORE_REL(&nami_disp_ops, ops);
	return 0;
}

void
nami_display_logical_size(uint32_t *w, uint32_t *h)
{
	const struct nami_display_ops *ops = NAMI_ATOMIC_LOAD_ACQ(&nami_disp_ops);
	if (ops != NULL && ops->logical_size != NULL) {
		ops->logical_size(w, h);
		return;
	}
	struct nami_display_caps caps;
	if (nami_dpu_get_caps(&caps) && caps.logical_width != 0 && caps.logical_height != 0) {
		if (w != NULL) {
			*w = caps.logical_width;
		}
		if (h != NULL) {
			*h = caps.logical_height;
		}
		return;
	}
	if (w != NULL) {
		*w = 1080;
	}
	if (h != NULL) {
		*h = 2340;
	}
}

void
nami_display_pace_trace_touch(int finger, bool down, bool was, uint64_t now)
{
	const struct nami_display_ops *ops = NAMI_ATOMIC_LOAD_ACQ(&nami_disp_ops);
	if (ops != NULL && ops->pace_trace_touch != NULL) {
		ops->pace_trace_touch(finger, down, was, now);
	}
}

void
nami_display_touch_trace_event(uint64_t irq, uint64_t hid)
{
	const struct nami_display_ops *ops = NAMI_ATOMIC_LOAD_ACQ(&nami_disp_ops);
	if (ops != NULL && ops->touch_trace_event != NULL) {
		ops->touch_trace_event(irq, hid);
	}
}

void
nami_display_notify_frame_presented(void)
{
#ifdef KERNEL
	os_atomic_inc(&nami_disp_frames_presented, relaxed);
#else
	__atomic_fetch_add(&nami_disp_frames_presented, 1ULL, __ATOMIC_RELAXED);
#endif
}

uint64_t
nami_display_frame_count(void)
{
	return NAMI_ATOMIC_LOAD_ACQ(&nami_disp_frames_presented);
}

#ifndef KERNEL
void
nami_panel_reset_for_test(void)
{
	memset(nami_panel_drivers, 0, sizeof(nami_panel_drivers));
	nami_panel_driver_count = 0;
	NAMI_ATOMIC_STORE_REL(&nami_panel_cur, NULL);
}

void
nami_display_reset_for_test(void)
{
	nami_panel_reset_for_test();
	NAMI_ATOMIC_STORE_REL(&nami_disp_ops, NULL);
	NAMI_ATOMIC_STORE_REL(&nami_dpu_cur, NULL);
	NAMI_ATOMIC_STORE_REL(&nami_disp_frames_presented, 0ULL);
	memset(&nami_disp_caps_cur, 0, sizeof(nami_disp_caps_cur));
	memset(&nami_warm_fb_state, 0, sizeof(nami_warm_fb_state));
	memset(nami_dpu_slots, 0, sizeof(nami_dpu_slots));
	nami_dpu_gen = 0;
	sweet_display_off = 0;
	sweet_ubwc_disp = 0;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
