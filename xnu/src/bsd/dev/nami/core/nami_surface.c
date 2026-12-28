/*
 * nami_surface.c — Vendor-neutral IOSurface backend dispatch table (SYS-43).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_surface.h"

static const struct nami_surface_ops * _Atomic g_nami_surface_ops;

int
nami_surface_register(const struct nami_surface_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_surface_ops", ops, NAMI_SURFACE_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&g_nami_surface_ops, ops, release);
	return 0;
}

static inline const struct nami_surface_ops *
nami_surface_ops_get(void)
{
	return os_atomic_load(&g_nami_surface_ops, acquire);
}

void *
nami_surface_retain_by_id(uint32_t id)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->retain_by_id != NULL) ? ops->retain_by_id(id) : NULL;
}

uint32_t
nami_surface_find_id_by_pa(uint64_t pa)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->find_id_by_pa != NULL) ? ops->find_id_by_pa(pa) : 0u;
}

uintptr_t
nami_surface_kernel_address(void *surf)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->kernel_address != NULL) ? ops->kernel_address(surf) : 0;
}

void *
nami_surface_pin_memory(void *surf)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->pin_memory != NULL) ? ops->pin_memory(surf) : NULL;
}

void
nami_surface_unpin_memory(void *surf, void *md)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->unpin_memory != NULL) {
		ops->unpin_memory(surf, md);
	}
}

void *
nami_surface_create_physical(uint64_t phys, uint32_t width, uint32_t height,
    uint32_t bytes_per_row, uint32_t pixel_format)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops == NULL || ops->create_physical == NULL) {
		return NULL;
	}
	return ops->create_physical(phys, width, height, bytes_per_row, pixel_format);
}

uint32_t
nami_surface_port_in_task(void *surf, void *task)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->port_in_task != NULL) ? ops->port_in_task(surf, task) : 0u;
}

void
nami_surface_publish_use(void *surf)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->publish_use != NULL) {
		ops->publish_use(surf);
	}
}

uint32_t
nami_surface_scan_mode(void)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->scan_mode != NULL) ? ops->scan_mode() : 0u;
}

uint32_t
nami_surface_scan_mod_boot(void)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->scan_mod_boot != NULL) ? ops->scan_mod_boot() : 0u;
}

void
nami_surface_scan_reserve(void)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->scan_reserve != NULL) {
		ops->scan_reserve();
	}
}

void *
nami_surface_scan_copy(uint32_t slot, uint64_t *pa_out)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops == NULL || ops->scan_copy == NULL) {
		if (pa_out != NULL) {
			*pa_out = 0;
		}
		return NULL;
	}
	return ops->scan_copy(slot, pa_out);
}

void *
nami_surface_scan_md(uint32_t slot, uint64_t *pa_out)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops == NULL || ops->scan_md == NULL) {
		if (pa_out != NULL) {
			*pa_out = 0;
		}
		return NULL;
	}
	return ops->scan_md(slot, pa_out);
}

void *
nami_surface_scan_find_pa(uint64_t pa)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->scan_find_pa != NULL) ? ops->scan_find_pa(pa) : NULL;
}

bool
nami_surface_get_mod_layout(void *surf, struct nami_surface_mod_layout *out)
{
	if (out != NULL) {
		bzero(out, sizeof(*out));
	}
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->get_mod_layout != NULL) ? ops->get_mod_layout(surf, out) : false;
}

bool
nami_surface_activate_mod(void *surf, uint32_t modifier)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->activate_mod != NULL) ? ops->activate_mod(surf, modifier) : false;
}

int
nami_surface_inuse_mode(void)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->inuse_mode != NULL) ? ops->inuse_mode() : 0;
}

int
nami_surface_inuse_set(int mode)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->inuse_set != NULL) ? ops->inuse_set(mode) : ENODEV;
}

int
nami_surface_coh_mode(void)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->coh_mode != NULL) ? ops->coh_mode() : 0;
}

void
nami_surface_gpu_hold(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
    uint32_t n, uint32_t queue_id, uint64_t fence, uint8_t *pend)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->gpu_hold != NULL) {
		ops->gpu_hold(ids, pas, writes, n, queue_id, fence, pend);
	}
}

void
nami_surface_gpu_kick(void)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->gpu_kick != NULL) {
		ops->gpu_kick();
	}
}

void
nami_surface_coh_before(const uint32_t *ids, const uint64_t *pas, uint32_t n, uint32_t coh_flags)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->coh_before != NULL) {
		ops->coh_before(ids, pas, n, coh_flags);
	}
}

void
nami_surface_coh_after(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
    uint32_t n, uint32_t queue_id, uint64_t fence, uint32_t coh_flags)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->coh_after != NULL) {
		ops->coh_after(ids, pas, writes, n, queue_id, fence, coh_flags);
	}
}

void
nami_surface_xqueue_wait(const uint32_t *ids, const uint64_t *pas, const uint8_t *writes,
    uint32_t n, uint32_t queue_id)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->xqueue_wait != NULL) {
		ops->xqueue_wait(ids, pas, writes, n, queue_id);
	}
}

void
nami_surface_import_stat(bool matched)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->import_stat != NULL) {
		ops->import_stat(matched);
	}
}

void
nami_surface_submit_stat(bool listed, uint32_t named, uint32_t held, bool overflow)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->submit_stat != NULL) {
		ops->submit_stat(listed, named, held, overflow);
	}
}

int
nami_surface_cpu_acquire(uint32_t id, struct nami_surface_cpu_view *out)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops == NULL || ops->cpu_acquire == NULL) {
		if (out != NULL) {
			bzero(out, sizeof(*out));
		}
		return ENODEV;
	}
	return ops->cpu_acquire(id, out);
}

void
nami_surface_cpu_lock(void *handle, bool read_only)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->cpu_lock != NULL) {
		ops->cpu_lock(handle, read_only);
	}
}

void
nami_surface_cpu_unlock(void *handle, bool read_only)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->cpu_unlock != NULL) {
		ops->cpu_unlock(handle, read_only);
	}
}

void
nami_surface_cpu_release(void *handle)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->cpu_release != NULL) {
		ops->cpu_release(handle);
	}
}

uint32_t
nami_surface_get_param(uint32_t key)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->get_param != NULL) ? ops->get_param(key) : 0u;
}

int
nami_surface_set_param(uint32_t key, uint32_t val)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	return (ops != NULL && ops->set_param != NULL) ? ops->set_param(key, val) : ENODEV;
}

uint32_t
nami_surface_retain_batch(const uint32_t *ids, const uint64_t *pas, uint32_t n, void **handles_out)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops == NULL || ops->retain_batch == NULL) {
		if (handles_out != NULL && n > 0) {
			bzero(handles_out, sizeof(void *) * n);
		}
		return 0u;
	}
	return ops->retain_batch(ids, pas, n, handles_out);
}

void
nami_surface_release_batch(void *const *handles, uint32_t n)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->release_batch != NULL) {
		ops->release_batch(handles, n);
	}
}

void
nami_surface_gpu_hold_handles(void *const *handles, const uint8_t *writes,
    uint32_t n, uint32_t queue_id, uint64_t fence, uint8_t *pend)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->gpu_hold_handles != NULL) {
		ops->gpu_hold_handles(handles, writes, n, queue_id, fence, pend);
	}
}

void
nami_surface_coh_before_handles(void *const *handles, uint32_t n, uint32_t coh_flags)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->coh_before_handles != NULL) {
		ops->coh_before_handles(handles, n, coh_flags);
	}
}

void
nami_surface_coh_after_handles(void *const *handles, const uint8_t *writes,
    uint32_t n, uint32_t queue_id, uint64_t fence, uint32_t coh_flags)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->coh_after_handles != NULL) {
		ops->coh_after_handles(handles, writes, n, queue_id, fence, coh_flags);
	}
}

void
nami_surface_xqueue_wait_handles(void *const *handles, const uint8_t *writes,
    uint32_t n, uint32_t queue_id)
{
	const struct nami_surface_ops *ops = nami_surface_ops_get();
	if (ops != NULL && ops->xqueue_wait_handles != NULL) {
		ops->xqueue_wait_handles(handles, writes, n, queue_id);
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
