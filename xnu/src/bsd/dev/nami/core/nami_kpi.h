/*
 * NamiOS kernel KPI bridge for drivers (AGENTS.md "Keep layers separable"; SYS-12, SYS-43).
 *
 * Drivers in bsd/dev/nami/{qcom,periph}/ and iokit/Kernel/arm/nami/qcom/ use Apple's
 * exported kext KPIs (xnu/src/config/*.exports) first. For the small set of XNU internal
 * helpers that have no public kext export, consolidated multi-SoC wrapper functions live
 * here in core/ so drivers stay decoupled from XNU's private symbol surface.
 *
 * ABI v1 compatibility & v2 cutover (SYS-43):
 *   - NAMI_KPI_ABI_VERSION remains 1u so prebuilt v1 kexts keep prelinking cleanly.
 *   - All in-tree drivers use the active multi-SoC v2-standard KPIs below (0 deprecated imports).
 *   - Superseded v1 shims are isolated inside `#if NAMI_KPI_ABI_V1_COMPAT` with
 *     `__attribute__((deprecated(...)))`. Flipping NAMI_KPI_ABI_V1_COMPAT=0 +
 *     NAMI_KPI_ABI_VERSION=2u drops them in a single commit with zero driver edits.
 */
#ifndef _NAMI_KPI_H_
#define _NAMI_KPI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <mach/boolean.h>
#include <mach/kern_return.h>
#include <mach/mach_types.h>
#include <mach/vm_types.h>
#include <kern/thread.h>
#include <kern/waitq.h>
#include "nami_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

struct processor;
struct PE_Video;

/*
 * Version of the NamiOS kernel KPI bridge (SYS-23).
 * Kept at 1u while NAMI_KPI_ABI_V1_COMPAT=1 preserves legacy v1 shims.
 */
#define NAMI_KPI_ABI_VERSION 1u

#ifndef NAMI_KPI_ABI_V1_COMPAT
#define NAMI_KPI_ABI_V1_COMPAT 1
#endif

#if NAMI_KPI_ABI_V1_COMPAT
#ifndef NAMI_KPI_INTERNAL_IMPL
#define NAMI_KPI_DEPRECATED(msg) __attribute__((deprecated(msg)))
#else
#define NAMI_KPI_DEPRECATED(msg)
#endif
#endif

/* ==========================================================================
 * Active multi-SoC v2-standard KPI surface
 * ========================================================================== */

/* Runtime ABI handshake for separately-compiled drop-in kexts. */
uint32_t nami_kpi_abi_version(void);

/* Wait-queue cancellation: assert_wait* and thread_block are exported, clear_wait is not. */
kern_return_t nami_kpi_clear_wait(thread_t thread, wait_result_t result);

/* Thread priority & CPU affinity: kernel_thread_start is exported, these two are not. */
kern_return_t     nami_kpi_kernel_thread_start_priority(thread_continue_t continuation,
                      void *parameter, integer_t priority, thread_t *new_thread);
struct processor *nami_kpi_thread_bind(struct processor *processor);

/*
 * Consolidated multi-SoC MMIO & carveout mapping (SYS-43).
 * Default (flags without NAMI_IO_MAP_PERMANENT) produces an unmappable kernel_map
 * mapping suitable for nami_kpi_io_unmap().
 */
#define NAMI_IO_MAP_ATTR_MASK    0x0Fu
#define NAMI_IO_MAP_DEVICE       0x00u /* Device-nGnRnE (VM_WIMG_IO) */
#define NAMI_IO_MAP_WCOMB        0x01u /* Normal Non-Cacheable / write-combining (VM_WIMG_WCOMB) */
#define NAMI_IO_MAP_POSTED       0x02u /* Device-nGnRE posted writes for PCIe BARs/doorbells */
#define NAMI_IO_MAP_CACHED       0x03u /* Normal Write-Back Cacheable (VM_WIMG_DEFAULT) */
#define NAMI_IO_MAP_GRE          0x04u /* Device-GRE (VM_WIMG_POSTED_COMBINED_REORDERED) */

#define NAMI_IO_MAP_READONLY     (1u << 4) /* VM_PROT_READ only (default: READ | WRITE) */
#define NAMI_IO_MAP_PERMANENT    (1u << 5) /* Permanent io_submap mapping (cannot be unmapped) */

vm_offset_t nami_kpi_io_map(uint64_t phys_addr, vm_size_t size, uint32_t flags);
void        nami_kpi_io_unmap(vm_offset_t addr, vm_size_t size);

/* Physical address translation & RAM-range validation (not in config/*.exports). */
uint64_t    nami_kpi_kvtophys(vm_offset_t va);
vm_offset_t nami_kpi_phystokv(uint64_t pa);
boolean_t   nami_kpi_pmap_valid_address(uint64_t pa);

/*
 * Consolidated multi-SoC cache maintenance (SYS-43).
 * Uses bounded chunking (<= 256 MiB per XNU call) so `size_t len` never truncates.
 */
#define NAMI_DCACHE_OP_MASK      0x0Fu
#define NAMI_DCACHE_CLEAN        0x00u /* Clean to PoC/PoU (CPU -> DMA) */
#define NAMI_DCACHE_FLUSH        0x01u /* Clean + Invalidate to PoC */
#define NAMI_DCACHE_INVALIDATE   0x02u /* Invalidate to PoC (edge lines safely cleaned+invalidated) */
#define NAMI_DCACHE_ICACHE_INV   0x03u /* Clean D-cache to PoU + Invalidate I-cache to PoU */

#define NAMI_DCACHE_POC          (0u << 4) /* Point of Coherency (default) */
#define NAMI_DCACHE_POU          (1u << 4) /* Point of Unification */
#define NAMI_DCACHE_PHYS         (1u << 5) /* addr is physical address (default: kernel VA) */
#define NAMI_DCACHE_DMA_COHERENT (1u << 6) /* Hardware-coherent DMA (ACE-Lite/CCI/CMN): DMB ISH only */
#define NAMI_DCACHE_FORCE        (1u << 7) /* Force clean bypassing XNU coherent-IO skip */

void nami_kpi_dcache_op(uint64_t addr, size_t len, uint32_t flags);

/*
 * Generic ARM SMCCC v1.1+ call (SYS-43).
 * Issues a single SMC #0 or HVC #0 with full a0..a7 in/out and zero vendor retry loops.
 * Vendor-specific quirks (such as Qualcomm's QCOM_SCM_INTERRUPTED == 1) live in vendor drivers.
 */
#define NAMI_SMCCC_CONDUIT_MASK  0x03u
#define NAMI_SMCCC_CONDUIT_AUTO  0x00u /* Select HVC vs SMC from FDT /psci method */
#define NAMI_SMCCC_CONDUIT_SMC   0x01u /* Force SMC #0 */
#define NAMI_SMCCC_CONDUIT_HVC   0x02u /* Force HVC #0 */

struct nami_smccc_res {
	uint64_t a0;
	uint64_t a1;
	uint64_t a2;
	uint64_t a3;
	uint64_t a4;
	uint64_t a5;
	uint64_t a6;
	uint64_t a7;
};

void nami_kpi_smccc_call(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    uint32_t flags, struct nami_smccc_res *res);

/*
 * Multi-SoC interrupt controller registration & control (SYS-43).
 * Currently backed by GICv3 SPIs (32..1019); extensible to ESPIs (4096..5119)
 * and ITS/LPIs (>= 8192) without ABI change.
 */
#define NAMI_IRQ_LEVEL_HIGH      0x00u      /* Level-triggered active-high (default) */
#define NAMI_IRQ_EDGE_RISING     (1u << 0)  /* Edge-triggered rising */
#define NAMI_IRQ_ROUTE_ANY       (1u << 1)  /* GICv3 1-of-N routing (IROUTER.IRM=1) if supported */
#define NAMI_IRQ_WAKE_SOURCE     (1u << 2)  /* Register INTID as AP sleep wake source */
#define NAMI_IRQ_START_MASKED    (1u << 3)  /* Attach handler without unmasking in distributor */
/* Optional wake-source classification bits [7:4] paired with NAMI_IRQ_WAKE_SOURCE (SYS-44). */
#define NAMI_IRQ_WAKE_CLASS_MASK 0xF0u
#define NAMI_IRQ_WAKE_GENERIC    (0u << 4)  /* Generic / broadcast timer wake source */
#define NAMI_IRQ_WAKE_PWRKEY     (1u << 4)  /* PMIC / power-key wake source */
#define NAMI_IRQ_WAKE_MODEM      (2u << 4)  /* Baseband control/IPC wake source */
#define NAMI_IRQ_WAKE_DATA       (3u << 4)  /* Cellular data-plane wake source */
#define NAMI_IRQ_WAKE_USB        (4u << 4)  /* USB controller wake source */
#define NAMI_IRQ_WAKE_WLAN       (5u << 4)  /* WLAN wake source */
#define NAMI_IRQ_AFFINITY_ANY    (~0ULL)    /* Pass to nami_kpi_irq_set_affinity() for 1-of-N */

typedef void (*nami_irq_handler_t)(void *arg);

int  nami_kpi_irq_attach(uint32_t intid, uint32_t flags, nami_irq_handler_t handler, void *arg);
int  nami_kpi_irq_detach(uint32_t intid);
void nami_kpi_irq_set_mask(uint32_t intid, bool masked);
int  nami_kpi_irq_set_affinity(uint32_t intid, uint64_t mpidr_or_any);

/*
 * GICv3 ITS / MSI-LPI allocation and doorbell helpers (SYS-50).
 * Additive under NAMI_KPI_ABI_VERSION = 1; cleanly return false / -ENODEV
 * on SoCs without an `arm,gic-v3-its` node (e.g. Pixel 5 / SM7250).
 */
struct nami_msi_msg {
	uint64_t doorbell_pa; /* Physical address device writes to (GITS_TRANSLATER) */
	uint32_t data;        /* 32-bit payload device writes (EventID) */
	uint32_t intid;       /* Allocated LPI INTID (>= 8192) */
};

bool nami_kpi_its_available(void);
int  nami_kpi_its_alloc_msi(uint32_t its_phandle, uint32_t device_id,
         uint32_t count, struct nami_msi_msg *out_msgs);
void nami_kpi_its_free_msi(uint32_t its_phandle, uint32_t device_id,
         uint32_t count, const struct nami_msi_msg *msgs);
int  nami_kpi_its_msi_attach(uint32_t intid, nami_irq_handler_t handler, void *arg);
int  nami_kpi_its_msi_detach(uint32_t intid);
void nami_kpi_its_msi_set_mask(uint32_t intid, bool masked);

/*
 * Vendor-neutral DMA buffer / scatter-gather pinning (SYS-43).
 * Implemented by iokit/Kernel/arm/nami/NamiVideoMMU.cpp on IOMemoryDescriptor.
 */
typedef struct nami_dma_pin *nami_dma_pin_t;

struct nami_dma_surface_info {
	uint32_t width;
	uint32_t height;
	uint32_t bytes_per_row;
	uint32_t pixel_format;
};

nami_dma_pin_t nami_kpi_dma_pin_user(task_t task, uint64_t addr, uint64_t len, int *err);
nami_dma_pin_t nami_kpi_dma_pin_phys(uint64_t pa, uint64_t len, int *err);
nami_dma_pin_t nami_kpi_dma_pin_surface(uint32_t surface_id, uint64_t *len_out,
                   struct nami_dma_surface_info *info_out, int *err);
nami_dma_pin_t nami_kpi_dma_alloc_kbuf(uint64_t len, void **kva_out, int *err);
uint64_t       nami_kpi_dma_get_segment(nami_dma_pin_t pin, uint64_t offset,
                   uint64_t *pa_out, uint64_t *len_out);
void           nami_kpi_dma_unpin(nami_dma_pin_t pin);

/*
 * Boot console geometry & raw hardware clock (not in config/*.exports).
 * nami_kpi_hwclock() is retained because nami_power.c compares sleep wake deadlines
 * directly against raw ml_get_hwclock() ticks; mach_continuous_time() includes
 * rtclock_base_abstime + sleep offset and is not in the same epoch.
 */
int      nami_kpi_pe_current_console(struct PE_Video *info);
uint64_t nami_kpi_hwclock(void);

#ifdef BSD_KERNEL_PRIVATE
#include <mach/message.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <vm/vm_kern.h>

/*
 * Prototypes for Apple's exported kmem_alloc_external / kmem_free_external
 * (xnu/src/config/Unsupported.exports), which are hidden behind inline
 * *_guard wrappers when XNU_KERNEL_PRIVATE is defined.
 */
extern kern_return_t kmem_alloc_external(vm_map_t map, vm_offset_t *addrp, vm_size_t size);
extern void          kmem_free_external(vm_map_t map, vm_offset_t addr, vm_size_t size);

/* Sysctl read/write helpers with change detection (not in BSDKernel.exports). */
int nami_kpi_sysctl_io_number(struct sysctl_req *req, long long bigValue,
        size_t valueSize, void *pValue, int *changed);
int nami_kpi_sysctl_io_string(struct sysctl_req *req, char *pValue,
        size_t valueSize, int trunc, int *changed);

/* Contiguous aligned kernel allocations (kmem_alloc_contig is not exported; needed for SMMU/DMA). */
kern_return_t nami_kpi_kmem_alloc_contig(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
                  vm_offset_t mask, ppnum_t max_pnum, ppnum_t pnum_mask,
                  uint32_t flags, vm_tag_t tag);

/* Private VFS directory read helper (vnode_open/vn_rdwr/vnode_getattr/vnode_setattr are exported). */
errno_t nami_kpi_vnode_readdir64(vnode_t vp, struct uio *uio, int flags,
            int *eofflag, int *numdirent, vfs_context_t ctx);

/* USB Ethernet link-state / IPv4 plumb / pre-reboot VFS sync (not in BSDKernel.exports). */
void    nami_kpi_dlil_post_link_event(ifnet_t ifp, boolean_t up);
errno_t nami_kpi_proto_plumb(protocol_family_t proto_family, ifnet_t ifp);
void    nami_kpi_vfs_sync(void);

/* Shared region slide lookup (vm_shared_region_* are private VM KPIs, not exported). */
kern_return_t nami_kpi_task_shared_region_start(task_t task, mach_vm_offset_t *start_out);

/* AMFI/Quarantine MACF policy hooks & private proc/task/cs_blob accessors (not in config/*.exports). */
struct cs_blob;
void  nami_amfi_register_policy_init(void (*fn)(void));
void  nami_amfi_policy_init(void);
pid_t nami_kpi_proc_responsible_pid(proc_t p);
void  nami_kpi_task_get_audit_token(task_t task, audit_token_t *out);
bool  nami_kpi_csblob_is_writable_unattached(struct cs_blob *blob);
#endif /* BSD_KERNEL_PRIVATE */

/* ==========================================================================
 * DEPRECATED v1 compat shims (kept for NAMI_KPI_ABI_VERSION=1; drop on v2)
 * Zero in-tree kexts may reference any symbol in this section.
 * ========================================================================== */
#if NAMI_KPI_ABI_V1_COMPAT

NAMI_KPI_DEPRECATED("use nami_kpi_io_map(); removed in NAMI_KPI_ABI_VERSION 2")
vm_offset_t nami_kpi_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);

NAMI_KPI_DEPRECATED("use nami_kpi_io_map(..., NAMI_IO_MAP_WCOMB | NAMI_IO_MAP_PERMANENT); removed in NAMI_KPI_ABI_VERSION 2")
vm_offset_t nami_kpi_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);

NAMI_KPI_DEPRECATED("use nami_kpi_dcache_op(); removed in NAMI_KPI_ABI_VERSION 2")
void nami_kpi_clean_dcache(vm_offset_t addr, unsigned count, int phys);

NAMI_KPI_DEPRECATED("use nami_kpi_dcache_op(); removed in NAMI_KPI_ABI_VERSION 2")
void nami_kpi_clean_dcache64(addr64_t addr, unsigned count, int phys);

NAMI_KPI_DEPRECATED("use nami_kpi_dcache_op(..., NAMI_DCACHE_CLEAN | NAMI_DCACHE_POC); removed in NAMI_KPI_ABI_VERSION 2")
void nami_kpi_clean_poc_dcache(vm_offset_t va, size_t length);

NAMI_KPI_DEPRECATED("use nami_kpi_dcache_op(..., NAMI_DCACHE_FLUSH | NAMI_DCACHE_POC); removed in NAMI_KPI_ABI_VERSION 2")
void nami_kpi_flush_poc_dcache(vm_offset_t va, size_t length);

NAMI_KPI_DEPRECATED("unused by kexts; removed in NAMI_KPI_ABI_VERSION 2")
const char *nami_kpi_kernel_uuid_string(void);

NAMI_KPI_DEPRECATED("use nami_kpi_smccc_call() or vendor SCM helper; removed in NAMI_KPI_ABI_VERSION 2")
void sweet_smc(uint64_t x[8]);

#ifdef BSD_KERNEL_PRIVATE
NAMI_KPI_DEPRECATED("use Apple exported kmem_alloc_external() or nami_kpi_kmem_alloc_contig(); removed in NAMI_KPI_ABI_VERSION 2")
kern_return_t nami_kpi_kmem_alloc(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
                  uint32_t flags, vm_tag_t tag);

NAMI_KPI_DEPRECATED("use Apple exported kmem_free_external(); removed in NAMI_KPI_ABI_VERSION 2")
void          nami_kpi_kmem_free(vm_map_t map, vm_offset_t addr, vm_size_t size);

NAMI_KPI_DEPRECATED("use Apple exported vnode_getattr(); removed in NAMI_KPI_ABI_VERSION 2")
errno_t nami_kpi_vnode_size(vnode_t vp, off_t *sizep, vfs_context_t ctx);

NAMI_KPI_DEPRECATED("use Apple exported vnode_setattr(); removed in NAMI_KPI_ABI_VERSION 2")
errno_t nami_kpi_vnode_setsize(vnode_t vp, off_t size, int ioflag, vfs_context_t ctx);

NAMI_KPI_DEPRECATED("use Apple exported cpu_broadcast_xcall(); removed in NAMI_KPI_ABI_VERSION 2")
unsigned int nami_kpi_cpu_broadcast_xcall_simple(boolean_t self_xcall,
                 void (*func)(void *), void *parm);
#endif /* BSD_KERNEL_PRIVATE */

#endif /* NAMI_KPI_ABI_V1_COMPAT */

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_KPI_H_ */
