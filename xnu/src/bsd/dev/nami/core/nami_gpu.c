/*
 * NamiOS GPU surface coherency, pool registry, and vendor-neutral GPU
 * hardware capability publication (SYS-12 step 6, SYS-18).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include "nami_sysctl.h"
#include "nami_gpu.h"

const struct nami_gpu_surface_ops *nami_gpu_surf_ops_ptr;
static const struct nami_gpu_pm_ops *nami_gpu_pm_ops_ptr;

int
nami_gpu_surface_register(const struct nami_gpu_surface_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_gpu_surface_ops", ops, NAMI_GPU_SURFACE_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	__atomic_store_n(&nami_gpu_surf_ops_ptr, ops, __ATOMIC_RELEASE);
	return 0;
}

int
nami_gpu_pm_register(const struct nami_gpu_pm_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_gpu_pm_ops", ops, NAMI_GPU_PM_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	__atomic_store_n(&nami_gpu_pm_ops_ptr, ops, __ATOMIC_RELEASE);
	return 0;
}

void
nami_gpu_bus_pm_tick(void)
{
	const struct nami_gpu_pm_ops *ops = __atomic_load_n(&nami_gpu_pm_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->bus_pm_tick != NULL) {
		ops->bus_pm_tick();
	}
}

void
nami_gpu_dcvs_boost(int why)
{
	const struct nami_gpu_pm_ops *ops = __atomic_load_n(&nami_gpu_pm_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->dcvs_boost != NULL) {
		ops->dcvs_boost(why);
	}
}

int
nami_gpu_level_cap(unsigned max_lvl)
{
	const struct nami_gpu_pm_ops *ops = __atomic_load_n(&nami_gpu_pm_ops_ptr, __ATOMIC_ACQUIRE);
	return (ops != NULL && ops->level_cap != NULL) ? ops->level_cap(max_lvl) : ENODEV;
}

void
nami_gpu_pool_free(uint64_t pa, uint64_t bytes)
{
	const struct nami_gpu_pm_ops *ops = __atomic_load_n(&nami_gpu_pm_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->pool_free != NULL) {
		ops->pool_free(pa, bytes);
	}
}

LCK_GRP_DECLARE(nami_gpu_caps_lck_grp, "nami_gpu_caps");
LCK_MTX_DECLARE(nami_gpu_caps_lck, &nami_gpu_caps_lck_grp);

static struct nami_gpu_caps nami_gpu_caps_cur;
static nami_gpu_caps_observer_t nami_gpu_caps_obs;

int
nami_gpu_caps_register(const struct nami_gpu_caps *caps)
{
	if (!NAMI_ABI_CHECK("nami_gpu_caps", caps, NAMI_GPU_CAPS_ABI_VERSION)) {
		return EINVAL;
	}
	struct nami_gpu_caps snap = *caps;
	snap.gpu_name[NAMI_GPU_NAME_MAX - 1] = '\0';
	snap.valid = 1;

	lck_mtx_lock(&nami_gpu_caps_lck);
	nami_gpu_caps_cur = snap;
	nami_gpu_caps_observer_t obs = nami_gpu_caps_obs;
	lck_mtx_unlock(&nami_gpu_caps_lck);

	if (obs != NULL) {
		obs(&snap);
	}
	return 0;
}

bool
nami_gpu_caps_get(struct nami_gpu_caps *out)
{
	lck_mtx_lock(&nami_gpu_caps_lck);
	bool valid = (nami_gpu_caps_cur.valid != 0);
	if (valid && out != NULL) {
		*out = nami_gpu_caps_cur;
	}
	lck_mtx_unlock(&nami_gpu_caps_lck);
	return valid;
}

void
nami_gpu_caps_set_observer(nami_gpu_caps_observer_t fn)
{
	struct nami_gpu_caps snap;
	bool valid = false;

	lck_mtx_lock(&nami_gpu_caps_lck);
	nami_gpu_caps_obs = fn;
	if (fn != NULL && nami_gpu_caps_cur.valid != 0) {
		snap = nami_gpu_caps_cur;
		valid = true;
	}
	lck_mtx_unlock(&nami_gpu_caps_lck);

	if (valid) {
		fn(&snap);
	}
}

void
nami_gpu_caps_format(const struct nami_gpu_caps *caps, char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	if (caps == NULL || caps->valid == 0) {
		snprintf(buf, len, "none");
		return;
	}
	char fl[96];
	fl[0] = '\0';
	static const struct {
		uint32_t bit;
		const char *name;
	} flag_names[] = {
		{ NAMI_GPU_CAP_UBWC,          "ubwc" },
		{ NAMI_GPU_CAP_XR10,          "xr10" },
		{ NAMI_GPU_CAP_ASTC,          "astc" },
		{ NAMI_GPU_CAP_NONUNIFORM_TG, "nonuniform_tg" },
		{ NAMI_GPU_CAP_3D,            "3d" },
		{ NAMI_GPU_CAP_AFBC,          "afbc" },
		{ NAMI_GPU_CAP_AFRC,          "afrc" },
		{ NAMI_GPU_CAP_DCC,           "dcc" },
		{ NAMI_GPU_CAP_COHERENT_DMA,  "coherent_dma" },
	};
	for (size_t i = 0; i < sizeof(flag_names) / sizeof(flag_names[0]); i++) {
		if ((caps->hw_feature_flags & flag_names[i].bit) != 0) {
			if (fl[0] != '\0') {
				strlcat(fl, ",", sizeof(fl));
			}
			strlcat(fl, flag_names[i].name, sizeof(fl));
		}
	}
	snprintf(buf, len,
	    "name=%s chip_id=0x%08x tg=%u shmem=%u align=%u msaa=0x%x buf=%lluMB gmem=%uKB vp=%u flags=0x%x(%s)",
	    caps->gpu_name[0] ? caps->gpu_name : "unknown",
	    caps->chip_id,
	    caps->max_threads_per_threadgroup,
	    caps->max_threadgroup_memory,
	    caps->min_linear_texture_alignment,
	    caps->sample_count_mask,
	    (unsigned long long)(caps->max_buffer_length >> 20),
	    caps->gmem_bytes >> 10,
	    caps->max_viewport_count,
	    caps->hw_feature_flags,
	    fl[0] ? fl : "none");
}

static int
sysctl_nami_gpu_caps SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct nami_gpu_caps caps;
	char buf[256];
	if (nami_gpu_caps_get(&caps)) {
		nami_gpu_caps_format(&caps, buf, sizeof(buf));
	} else {
		nami_gpu_caps_format(NULL, buf, sizeof(buf));
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_gpu, OID_AUTO, caps, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_gpu_caps, "A", "SYS-18: vendor-neutral GPU hardware capabilities");

#endif /* ARM64_BOARD_CONFIG_NAMI */
