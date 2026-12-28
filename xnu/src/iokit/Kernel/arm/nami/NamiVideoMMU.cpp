/*
 * NamiVideoMMU.cpp — Vendor-neutral DMA pinning (`nami_kpi_dma_*`) and
 * IOSurface CPU-view helpers backing `nami_surface_ops.cpu_*` (SYS-43).
 *
 * Uses IOMemoryDescriptor / IOBufferMemoryDescriptor directly:
 *   - user range: IOMemoryDescriptor::withAddressRange + prepare() in caller's task
 *   - IOSurface:  retained NamiSurface by id + pinned backing memory descriptor
 *   - physical:   non-managed carveout range (e.g. hyp-assigned window)
 *   - kbuf:       page-aligned zeroed kernel IOBufferMemoryDescriptor
 *
 * Legacy v1 compat shims (`sweet_vmmu_*`, `sweet_venus_surf_*`) are isolated
 * under `#if NAMI_KPI_ABI_V1_COMPAT`.
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "NamiSurface.h"
#include "nami_kpi.h"
#include "nami_surface.h"

struct nami_dma_pin {
	IOMemoryDescriptor *md;
	NamiSurface *surface;
	uint64_t offset;        /* surface byte 0 in md */
	bool prepared;
};

extern "C" nami_dma_pin_t
nami_kpi_dma_pin_user(task_t task, uint64_t addr, uint64_t len, int *err)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(addr, len, kIODirectionInOut, task);
	if (md != NULL && md->prepare() != kIOReturnSuccess) {
		md->release();
		md = IOMemoryDescriptor::withAddressRange(addr, len, kIODirectionOut, task);
		if (md != NULL && md->prepare() != kIOReturnSuccess) {
			md->release();
			md = NULL;
		}
	}
	if (md == NULL) {
		if (err) { *err = 14; } /* EFAULT */
		return NULL;
	}
	nami_dma_pin *p = IONew(nami_dma_pin, 1);
	if (p == NULL) {
		md->complete();
		md->release();
		if (err) { *err = 12; } /* ENOMEM */
		return NULL;
	}
	p->md = md;
	p->surface = NULL;
	p->offset = 0;
	p->prepared = true;
	return p;
}

extern "C" nami_dma_pin_t
nami_kpi_dma_pin_phys(uint64_t pa, uint64_t len, int *err)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)pa, (IOByteCount)len,
	    kIODirectionInOut);
	nami_dma_pin *p = md != NULL ? IONew(nami_dma_pin, 1) : NULL;
	if (p == NULL) {
		OSSafeReleaseNULL(md);
		if (err) { *err = 12; } /* ENOMEM */
		return NULL;
	}
	if (md->prepare() != kIOReturnSuccess) {
		md->release();
		IODelete(p, nami_dma_pin, 1);
		if (err) { *err = 14; } /* EFAULT */
		return NULL;
	}
	p->md = md;
	p->surface = NULL;
	p->offset = 0;
	p->prepared = true;
	return p;
}

extern "C" nami_dma_pin_t
nami_kpi_dma_pin_surface(uint32_t surface_id, uint64_t *len_out,
    struct nami_dma_surface_info *info_out, int *err)
{
	NamiSurface *s = sweet_surface_copy(surface_id);
	if (s == NULL) {
		if (err) { *err = 2; } /* ENOENT */
		return NULL;
	}
	IOMemoryDescriptor *md = sweet_surface_pin_memory(s);
	if (md == NULL) {
		s->release();
		if (err) { *err = 2; } /* ENOENT */
		return NULL;
	}
	nami_dma_pin *p = IONew(nami_dma_pin, 1);
	if (p == NULL) {
		md->release();
		OSDecrementAtomic(&s->pinCount);
		s->release();
		if (err) { *err = 12; } /* ENOMEM */
		return NULL;
	}
	if (md->prepare() != kIOReturnSuccess) {
		md->release();
		OSDecrementAtomic(&s->pinCount);
		s->release();
		IODelete(p, nami_dma_pin, 1);
		if (err) { *err = 14; } /* EFAULT */
		return NULL;
	}
	p->md = md;
	p->surface = s;
	p->offset = 0;
	p->prepared = true;
	if (len_out != NULL) {
		*len_out = p->md->getLength();
	}
	if (info_out != NULL) {
		info_out->width = s->width;
		info_out->height = s->height;
		info_out->bytes_per_row = s->bytesPerRow;
		info_out->pixel_format = s->pixelFormat;
	}
	return p;
}

extern "C" nami_dma_pin_t
nami_kpi_dma_alloc_kbuf(uint64_t len, void **kva_out, int *err)
{
	if (!len || len > (256ULL << 20)) {
		if (err) { *err = 22; } /* EINVAL */
		return NULL;
	}
	uint64_t alen = (len + 0x3fffULL) & ~0x3fffULL;
	IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
	    kernel_task, kIODirectionInOut, (mach_vm_size_t)alen, page_size);
	if (md == NULL) {
		if (err) { *err = 12; } /* ENOMEM */
		return NULL;
	}
	void *kva = md->getBytesNoCopy();
	if (kva == NULL) {
		md->release();
		if (err) { *err = 12; }
		return NULL;
	}
	bzero(kva, (size_t)alen);
	if (md->prepare() != kIOReturnSuccess) {
		md->release();
		if (err) { *err = 14; } /* EFAULT */
		return NULL;
	}
	nami_dma_pin *p = IONew(nami_dma_pin, 1);
	if (p == NULL) {
		md->complete();
		md->release();
		if (err) { *err = 12; }
		return NULL;
	}
	p->md = md;
	p->surface = NULL;
	p->offset = 0;
	p->prepared = true;
	if (kva_out != NULL) {
		*kva_out = kva;
	}
	return p;
}

extern "C" uint64_t
nami_kpi_dma_get_segment(nami_dma_pin_t pin, uint64_t offset, uint64_t *pa_out, uint64_t *len_out)
{
	if (pin == NULL || pin->md == NULL) {
		if (pa_out != NULL) { *pa_out = 0; }
		if (len_out != NULL) { *len_out = 0; }
		return 0;
	}
	IOByteCount seg = 0;
	addr64_t pa = pin->md->getPhysicalSegment(pin->offset + offset, &seg, kIOMemoryMapperNone);
	if (pa_out != NULL) {
		*pa_out = pa;
	}
	if (len_out != NULL) {
		*len_out = (uint64_t)seg;
	}
	return pa;
}

extern "C" void
nami_kpi_dma_unpin(nami_dma_pin_t pin)
{
	if (pin == NULL) {
		return;
	}
	if (pin->prepared) {
		pin->md->complete();
	}
	pin->md->release();
	if (pin->surface != NULL) {
		OSDecrementAtomic(&pin->surface->pinCount);
		pin->surface->release();
	}
	IODelete(pin, nami_dma_pin, 1);
}

/* --- CPU-view helpers registered into nami_surface_ops (SYS-43) --- */

extern "C" int
nami_surface_cpu_acquire_impl(uint32_t id, struct nami_surface_cpu_view *out)
{
	if (out == NULL || id == 0) {
		return 22;      /* EINVAL */
	}
	bzero(out, sizeof(*out));
	NamiSurface *s = sweet_surface_copy(id);
	if (s == NULL || s->memory == NULL) {
		OSSafeReleaseNULL(s);
		return 2;       /* ENOENT */
	}
	uintptr_t kva = s->kernelAddress();
	if (kva == 0) {
		s->release();
		return 12;      /* ENOMEM */
	}
	out->handle = s;
	out->kva = (uint8_t *)kva;
	out->width = s->width;
	out->height = s->height;
	out->pixel_format = s->pixelFormat;
	out->alloc_size = s->allocSize;
	out->plane_count = s->planeCount;
	for (uint32_t i = 0; i < 2 && i < s->planeCount; i++) {
		out->plane[i].width = s->planes[i].width;
		out->plane[i].height = s->planes[i].height;
		out->plane[i].bytes_per_row = s->planes[i].bytesPerRow;
		out->plane[i].offset = s->planes[i].offset;
		out->plane[i].size = s->planes[i].size;
	}
	return 0;
}

extern "C" void
nami_surface_cpu_lock_impl(void *handle, bool read_only)
{
	NamiSurface *s = (NamiSurface *)handle;
	if (s == NULL) {
		return;
	}
	sweet_surface_coh_lock(s, read_only ? 1u : 0u);
}

extern "C" void
nami_surface_cpu_unlock_impl(void *handle, bool read_only)
{
	NamiSurface *s = (NamiSurface *)handle;
	if (s == NULL) {
		return;
	}
	sweet_surface_coh_unlock_kernel(s, read_only);
	if (!read_only && s->state != NULL) {
		uint8_t *st = (uint8_t *)s->state->getBytesNoCopy();
		if (st != NULL) {
			OSIncrementAtomic((volatile SInt32 *)(st + 0xc));
		}
	}
}

extern "C" void
nami_surface_cpu_release_impl(void *handle)
{
	NamiSurface *s = (NamiSurface *)handle;
	if (s != NULL) {
		s->release();
	}
}

/* ==========================================================================
 * DEPRECATED v1 compat shims (kept for NAMI_KPI_ABI_VERSION=1; drop on v2)
 * ========================================================================== */
#if NAMI_KPI_ABI_V1_COMPAT

extern "C" void *
sweet_vmmu_pin_user(task_t task, uint64_t addr, uint64_t len, int *err)
{
	return (void *)nami_kpi_dma_pin_user(task, addr, len, err);
}

extern "C" void *
sweet_vmmu_pin_phys(uint64_t pa, uint64_t len, int *err)
{
	return (void *)nami_kpi_dma_pin_phys(pa, len, err);
}

extern "C" void *
sweet_vmmu_pin_surface(uint32_t id, uint64_t *len, uint32_t info[4], int *err)
{
	struct nami_dma_surface_info dinfo;
	nami_dma_pin_t p = nami_kpi_dma_pin_surface(id, len, &dinfo, err);
	if (p != NULL && info != NULL) {
		info[0] = dinfo.width;
		info[1] = dinfo.height;
		info[2] = dinfo.bytes_per_row;
		info[3] = dinfo.pixel_format;
	}
	return (void *)p;
}

extern "C" uint64_t
sweet_vmmu_pa(void *pin, uint64_t off)
{
	return nami_kpi_dma_get_segment((nami_dma_pin_t)pin, off, NULL, NULL);
}

extern "C" void
sweet_vmmu_unpin(void *pin)
{
	nami_kpi_dma_unpin((nami_dma_pin_t)pin);
}

extern "C" void *
sweet_vmmu_alloc_kbuf(uint64_t len, void **kva_out, int *err)
{
	return (void *)nami_kpi_dma_alloc_kbuf(len, kva_out, err);
}

struct sweet_venus_surf_info {
	void *handle;
	uint8_t *kva;
	uint32_t width, height, pixel_format, alloc_size, plane_count;
	struct {
		uint32_t width, height, bytes_per_row, offset, size;
	} plane[2];
};

extern "C" int
sweet_venus_surf_acquire(uint32_t id, struct sweet_venus_surf_info *out)
{
	if (out == NULL) {
		return 22;
	}
	struct nami_surface_cpu_view v;
	int rc = nami_surface_cpu_acquire_impl(id, &v);
	if (rc != 0) {
		bzero(out, sizeof(*out));
		return rc;
	}
	out->handle = v.handle;
	out->kva = v.kva;
	out->width = v.width;
	out->height = v.height;
	out->pixel_format = v.pixel_format;
	out->alloc_size = v.alloc_size;
	out->plane_count = v.plane_count;
	for (uint32_t i = 0; i < 2; i++) {
		out->plane[i].width = v.plane[i].width;
		out->plane[i].height = v.plane[i].height;
		out->plane[i].bytes_per_row = v.plane[i].bytes_per_row;
		out->plane[i].offset = v.plane[i].offset;
		out->plane[i].size = v.plane[i].size;
	}
	return 0;
}

extern "C" void
sweet_venus_surf_lock(void *handle, bool read_only)
{
	nami_surface_cpu_lock_impl(handle, read_only);
}

extern "C" void
sweet_venus_surf_unlock(void *handle, bool read_only)
{
	nami_surface_cpu_unlock_impl(handle, read_only);
}

extern "C" void
sweet_venus_surf_release(void *handle)
{
	nami_surface_cpu_release_impl(handle);
}

#endif /* NAMI_KPI_ABI_V1_COMPAT */
#endif /* ARM64_BOARD_CONFIG_NAMI */
