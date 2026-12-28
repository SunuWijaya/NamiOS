/*
 * NamiOS kernel KPI bridge for drivers (AGENTS.md "Keep layers separable"; SYS-12, SYS-43).
 *
 * Every function here is a real (non-inline) wrapper around an internal Apple XNU symbol
 * that is absent from xnu/src/config/*.exports, with the reason documented beside it.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#define NAMI_KPI_INTERNAL_IMPL 1

#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/sysctl.h>
#include <sys/ubc_internal.h>
#include <sys/vnode_internal.h>
#include <kern/task.h>
#include <net/dlil.h>
#include <net/kpi_protocol.h>
#include <pexpert/pexpert.h>
#include <arm/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_shared_region.h>
#include <vm/vm_shared_region_xnu.h>
#include <kern/processor.h>
#include <os/atomic_private.h>
#include "nami_fdt.h"
#include "nami_pmem.h"
#include "nami_startup.h"
#include "nami_sysctl.h"
#include "nami_kpi.h"

extern kern_return_t clear_wait(thread_t thread, wait_result_t result);
extern struct processor *thread_bind(struct processor *processor);
extern vm_offset_t io_map(vm_offset_t phys_addr, vm_size_t size, unsigned int flags,
    vm_prot_t prot, bool unmappable);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern vm_map_address_t phystokv(uint64_t pa);
extern boolean_t pmap_valid_address(uint64_t pa);
extern uint64_t ml_get_hwclock(void);
extern char kernel_uuid_string[];
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
    void *parameter, integer_t priority, thread_t *new_thread);
extern unsigned int cpu_broadcast_xcall_simple(boolean_t self_xcall,
    void (*func)(void *), void *parm);
extern kern_return_t vm_shared_region_start_address(vm_shared_region_t, mach_vm_offset_t *);
struct sync_args;
extern int sync(proc_t p, struct sync_args *uap, int32_t *retval);

/* GICv3 IRQ backend in osfmk/platform/nami/nami_gic_spi.c */
extern int  nami_gic_irq_attach(uint32_t intid, uint32_t flags, void (*fn)(void *arg), void *arg);
extern int  nami_gic_irq_detach(uint32_t intid);
extern void nami_gic_irq_set_mask(uint32_t intid, bool masked);
extern int  nami_gic_irq_set_affinity(uint32_t intid, uint64_t mpidr_or_any);

/* GICv3 ITS/LPI backend in osfmk/platform/nami/nami_gic_its.c (SYS-50) */
extern void nami_gic_its_init(void);
extern bool nami_gic_its_available(void);
extern int  nami_gic_its_alloc_msi(uint32_t its_phandle, uint32_t device_id,
                uint32_t count, struct nami_msi_msg *out_msgs);
extern void nami_gic_its_free_msi(uint32_t its_phandle, uint32_t device_id,
                uint32_t count, const struct nami_msi_msg *msgs);
extern int  nami_gic_its_msi_attach(uint32_t intid, void (*handler)(void *arg), void *arg);
extern int  nami_gic_its_msi_detach(uint32_t intid);
extern void nami_gic_its_msi_set_mask(uint32_t intid, bool masked);

/*
 * nami_kpi_abi_version: runtime ABI handshake for separately-compiled drop-in
 * kexts to verify compatibility with the core/nami_kpi bridge (SYS-23).
 */
uint32_t
nami_kpi_abi_version(void)
{
	return NAMI_KPI_ABI_VERSION;
}

/*
 * clear_wait: assert_wait* and thread_block are exported in Mach.exports, but clear_wait
 * is not. Lockless IRQ/event wait loops in drivers must cancel a prepared wait when the
 * wakeup flag raced ahead of thread_block().
 */
kern_return_t
nami_kpi_clear_wait(thread_t thread, wait_result_t result)
{
	return clear_wait(thread, result);
}

/*
 * kernel_thread_start_priority: kernel_thread_start is exported, but real-time vsync,
 * audio, UFS/USB DMA, and haptic threads require explicit scheduling priority.
 */
kern_return_t
nami_kpi_kernel_thread_start_priority(thread_continue_t continuation,
    void *parameter, integer_t priority, thread_t *new_thread)
{
	return kernel_thread_start_priority(continuation, parameter, priority, new_thread);
}

/*
 * thread_bind: not in Mach.exports; display vsync/present threads bind to a specific core
 * when requested by display diagnostics/tuning.
 */
struct processor *
nami_kpi_thread_bind(struct processor *processor)
{
	return thread_bind(processor);
}

/*
 * nami_kpi_io_map / nami_kpi_io_unmap: consolidated multi-SoC MMIO and carveout mapping
 * (SYS-43). Apple only exports permanent Device-nGnRnE ml_io_map; drivers need explicit
 * memory attributes (Device/WCOMB/Posted/Cached/GRE), read-only protection, and unmappable
 * mappings for temporary firmware/carveout windows.
 */
vm_offset_t
nami_kpi_io_map(uint64_t phys_addr, vm_size_t size, uint32_t flags)
{
	unsigned int wimg;
	switch (flags & NAMI_IO_MAP_ATTR_MASK) {
	case NAMI_IO_MAP_DEVICE:
		wimg = VM_WIMG_IO;
		break;
	case NAMI_IO_MAP_WCOMB:
		wimg = VM_WIMG_WCOMB;
		break;
	case NAMI_IO_MAP_POSTED:
		wimg = VM_WIMG_POSTED;
		break;
	case NAMI_IO_MAP_CACHED:
		wimg = VM_WIMG_DEFAULT;
		break;
	case NAMI_IO_MAP_GRE:
		wimg = VM_WIMG_POSTED_COMBINED_REORDERED;
		break;
	default:
		return 0;
	}
	vm_prot_t prot = (flags & NAMI_IO_MAP_READONLY) != 0 ? VM_PROT_READ : VM_PROT_DEFAULT;
	bool unmappable = (flags & NAMI_IO_MAP_PERMANENT) == 0;
	return io_map((vm_offset_t)phys_addr, size, wimg, prot, unmappable);
}

void
nami_kpi_io_unmap(vm_offset_t addr, vm_size_t size)
{
	ml_io_unmap(addr, size);
}

/*
 * kvtophys / phystokv / pmap_valid_address: not in Mach.exports; DMA/GPU/SMMU drivers
 * translate kernel VAs to physical addresses and distinguish managed XNU RAM from
 * unmanaged carveouts before dereferencing the physmap.
 */
uint64_t
nami_kpi_kvtophys(vm_offset_t va)
{
	return kvtophys(va);
}

vm_offset_t
nami_kpi_phystokv(uint64_t pa)
{
	return (vm_offset_t)phystokv(pa);
}

boolean_t
nami_kpi_pmap_valid_address(uint64_t pa)
{
	return pmap_valid_address(pa);
}

/*
 * nami_kpi_dcache_op: consolidated multi-SoC cache maintenance (SYS-43).
 * Replaces 4 separate dcache wrappers with bounded 256 MiB chunking so XNU's
 * unsigned count never truncates size_t len, and supports hardware-coherent
 * DMA masters (ACE-Lite/CCI/CMN) via NAMI_DCACHE_DMA_COHERENT (DMB ISH only).
 */
#define NAMI_DCACHE_MAX_CHUNK (256ULL << 20)

void
nami_kpi_dcache_op(uint64_t addr, size_t len, uint32_t flags)
{
	if (len == 0) {
		return;
	}
	if ((flags & NAMI_DCACHE_DMA_COHERENT) != 0) {
		__builtin_arm_dmb(DMB_ISH);
		return;
	}
	uint32_t op = flags & NAMI_DCACHE_OP_MASK;
	bool is_phys = (flags & NAMI_DCACHE_PHYS) != 0;
	bool is_pou = (flags & NAMI_DCACHE_POU) != 0;
	bool is_force = (flags & NAMI_DCACHE_FORCE) != 0;

	uint64_t cur = addr;
	size_t rem = len;
	while (rem > 0) {
		size_t chunk = rem > NAMI_DCACHE_MAX_CHUNK ? (size_t)NAMI_DCACHE_MAX_CHUNK : rem;
		if (op == NAMI_DCACHE_ICACHE_INV) {
			if (is_phys) {
				size_t pchunk = (size_t)(PAGE_SIZE - (cur & PAGE_MASK));
				if (pchunk > chunk) {
					pchunk = chunk;
				}
				/* InvalidatePoU_IcacheRegion cleans D-cache to PoU before IC IVAU. */
				InvalidatePoU_IcacheRegion((vm_offset_t)phystokv(cur), pchunk);
				chunk = pchunk;
			} else {
				InvalidatePoU_IcacheRegion((vm_offset_t)cur, chunk);
			}
		} else if (op == NAMI_DCACHE_CLEAN) {
			if (is_phys) {
				if (is_pou || is_force) {
					size_t pchunk = (size_t)(PAGE_SIZE - (cur & PAGE_MASK));
					if (pchunk > chunk) {
						pchunk = chunk;
					}
					vm_offset_t va = (vm_offset_t)phystokv(cur);
					if (is_pou) {
						CleanPoU_DcacheRegion(va, pchunk);
					} else {
						CleanPoC_DcacheRegion_Force(va, pchunk);
					}
					chunk = pchunk;
				} else {
					clean_dcache64((addr64_t)cur, (unsigned)chunk, TRUE);
				}
			} else if (is_pou) {
				CleanPoU_DcacheRegion((vm_offset_t)cur, chunk);
			} else if (is_force) {
				CleanPoC_DcacheRegion_Force((vm_offset_t)cur, chunk);
			} else {
				CleanPoC_DcacheRegion((vm_offset_t)cur, chunk);
			}
		} else {
			/*
			 * NAMI_DCACHE_FLUSH or NAMI_DCACHE_INVALIDATE:
			 * Backed by DC CIVAC (clean+invalidate to PoC) so unaligned edge lines
			 * never discard adjacent dirty kernel data.
			 */
			if (is_phys) {
				flush_dcache64((addr64_t)cur, (unsigned)chunk, TRUE);
			} else {
				FlushPoC_DcacheRegion((vm_offset_t)cur, chunk);
			}
		}
		cur += chunk;
		rem -= chunk;
	}
}

/*
 * nami_kpi_smccc_call: generic ARM SMCCC v1.1+ call (SYS-43).
 * Auto-selects HVC #0 vs SMC #0 from FDT /psci method unless overridden.
 * Contains zero vendor retry loops (safe on Exynos/Tensor/MediaTek/pKVM/GenieZone).
 */
void
nami_kpi_smccc_call(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    uint32_t flags, struct nami_smccc_res *res)
{
	bool use_hvc = false;
	switch (flags & NAMI_SMCCC_CONDUIT_MASK) {
	case NAMI_SMCCC_CONDUIT_HVC:
		use_hvc = true;
		break;
	case NAMI_SMCCC_CONDUIT_SMC:
		use_hvc = false;
		break;
	case NAMI_SMCCC_CONDUIT_AUTO:
	default:
		use_hvc = nami_fdt_psci_is_hvc();
		break;
	}

	register uint64_t x0 __asm__("x0") = a0;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;
	register uint64_t x4 __asm__("x4") = a4;
	register uint64_t x5 __asm__("x5") = a5;
	register uint64_t x6 __asm__("x6") = a6;
	register uint64_t x7 __asm__("x7") = a7;

	if (use_hvc) {
		__asm__ volatile ("hvc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	} else {
		__asm__ volatile ("smc #0"
		    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	}

	if (res != NULL) {
		res->a0 = x0;
		res->a1 = x1;
		res->a2 = x2;
		res->a3 = x3;
		res->a4 = x4;
		res->a5 = x5;
		res->a6 = x6;
		res->a7 = x7;
	}
}

/*
 * Vendor SCM/TEE hook registration for /dev/pmem PMEM_SMC and v1 compat sweet_smc.
 */
static const struct nami_scm_ops * _Atomic g_nami_scm_ops;

int
nami_scm_register(const struct nami_scm_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_scm_ops", ops, NAMI_SCM_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&g_nami_scm_ops, ops, release);
	return 0;
}

void
nami_scm_dispatch(uint64_t x[8])
{
	const struct nami_scm_ops *ops = os_atomic_load(&g_nami_scm_ops, acquire);
	if (ops != NULL && ops->call != NULL) {
		ops->call(x);
		return;
	}
	struct nami_smccc_res res;
	nami_kpi_smccc_call(x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7],
	    NAMI_SMCCC_CONDUIT_AUTO, &res);
	x[0] = res.a0;
	x[1] = res.a1;
	x[2] = res.a2;
	x[3] = res.a3;
}

/*
 * Multi-SoC interrupt controller KPIs (SYS-43): delegate to osfmk/platform/nami/nami_gic_spi.c.
 */
int
nami_kpi_irq_attach(uint32_t intid, uint32_t flags, nami_irq_handler_t handler, void *arg)
{
	return nami_gic_irq_attach(intid, flags, handler, arg);
}

int
nami_kpi_irq_detach(uint32_t intid)
{
	return nami_gic_irq_detach(intid);
}

void
nami_kpi_irq_set_mask(uint32_t intid, bool masked)
{
	nami_gic_irq_set_mask(intid, masked);
}

int
nami_kpi_irq_set_affinity(uint32_t intid, uint64_t mpidr_or_any)
{
	return nami_gic_irq_set_affinity(intid, mpidr_or_any);
}

/*
 * GICv3 ITS / MSI-LPI KPIs (SYS-50): delegate to osfmk/platform/nami/nami_gic_its.c.
 */
static int g_nami_its_ready_sysctl;

static void
nami_kpi_its_startup(void)
{
	nami_gic_its_init();
	g_nami_its_ready_sysctl = nami_gic_its_available() ? 1 : 0;
}
NAMI_STARTUP_ENTRY(4, "gic-its", nami_kpi_its_startup);

SYSCTL_INT(_nami_board, OID_AUTO, its_ready, CTLFLAG_RD | CTLFLAG_LOCKED,
    &g_nami_its_ready_sysctl, 0, "GICv3 ITS LPI controller initialized (1=ready, 0=absent)");

bool
nami_kpi_its_available(void)
{
	return nami_gic_its_available();
}

int
nami_kpi_its_alloc_msi(uint32_t its_phandle, uint32_t device_id,
    uint32_t count, struct nami_msi_msg *out_msgs)
{
	return nami_gic_its_alloc_msi(its_phandle, device_id, count, out_msgs);
}

void
nami_kpi_its_free_msi(uint32_t its_phandle, uint32_t device_id,
    uint32_t count, const struct nami_msi_msg *msgs)
{
	nami_gic_its_free_msi(its_phandle, device_id, count, msgs);
}

int
nami_kpi_its_msi_attach(uint32_t intid, nami_irq_handler_t handler, void *arg)
{
	return nami_gic_its_msi_attach(intid, handler, arg);
}

int
nami_kpi_its_msi_detach(uint32_t intid)
{
	return nami_gic_its_msi_detach(intid);
}

void
nami_kpi_its_msi_set_mask(uint32_t intid, bool masked)
{
	nami_gic_its_msi_set_mask(intid, masked);
}

/*
 * PE_current_console: not in config/*.exports; display driver queries boot console
 * geometry handed off by the bootloader.
 */
int
nami_kpi_pe_current_console(struct PE_Video *info)
{
	return PE_current_console(info);
}

/*
 * ml_get_hwclock: not in Mach.exports; RTC alarm self-test in periph/nami_keys.c
 * schedules wake deadlines compared directly against raw ml_get_hwclock() in
 * osfmk/platform/nami/nami_power.c (mach_continuous_time() uses a shifted epoch).
 */
uint64_t
nami_kpi_hwclock(void)
{
	return ml_get_hwclock();
}

/*
 * sysctl_io_number / sysctl_io_string: not in BSDKernel.exports; driver SYSCTL_PROC
 * handlers need bounded copy-in/out with a `changed` indicator.
 */
int
nami_kpi_sysctl_io_number(struct sysctl_req *req, long long bigValue,
    size_t valueSize, void *pValue, int *changed)
{
	return sysctl_io_number(req, bigValue, valueSize, pValue, changed);
}

int
nami_kpi_sysctl_io_string(struct sysctl_req *req, char *pValue,
    size_t valueSize, int trunc, int *changed)
{
	return sysctl_io_string(req, pValue, valueSize, trunc, changed);
}

/*
 * kmem_alloc_contig: has no kext export in config/*.exports; DMA, SMMU/SYSMMU/M4U,
 * and PCIe drivers need physically contiguous buffers with alignment/address masks.
 */
kern_return_t
nami_kpi_kmem_alloc_contig(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
    vm_offset_t mask, ppnum_t max_pnum, ppnum_t pnum_mask,
    uint32_t flags, vm_tag_t tag)
{
	return kmem_alloc_contig(map, addrp, size, mask, max_pnum, pnum_mask, (kma_flags_t)flags, tag);
}

/*
 * vnode_readdir64: vnode_open/vn_rdwr/vnode_getattr/vnode_setattr are exported in
 * BSDKernel.exports, but directory enumeration is private; used by ADSP firmware loader.
 */
errno_t
nami_kpi_vnode_readdir64(vnode_t vp, struct uio *uio, int flags,
    int *eofflag, int *numdirent, vfs_context_t ctx)
{
	return vnode_readdir64(vp, uio, flags, eofflag, numdirent, ctx);
}

/*
 * dlil_post_msg / proto_plumb / sync: internal BSD network and VFS hooks not in
 * BSDKernel.exports, used by the USB-ECM debug/network interface for link-state events,
 * IPv4 plumbing, and bounded pre-reboot VFS flush.
 */
void
nami_kpi_dlil_post_link_event(ifnet_t ifp, boolean_t up)
{
	if (ifp != NULL) {
		dlil_post_msg(ifp, KEV_DL_SUBCLASS, up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF,
		    NULL, 0, FALSE);
	}
}

errno_t
nami_kpi_proto_plumb(protocol_family_t proto_family, ifnet_t ifp)
{
	return proto_plumb(proto_family, ifp);
}

void
nami_kpi_vfs_sync(void)
{
	int32_t rv = 0;
	(void)sync(kernproc, NULL, &rv);
}

/*
 * vm_shared_region_{get,start_address,deallocate}: private VM KPIs not in
 * config/*.exports; used by NFC debug logging to compute nfcd's dyld cache slide.
 */
kern_return_t
nami_kpi_task_shared_region_start(task_t task, mach_vm_offset_t *start_out)
{
	if (task == NULL || start_out == NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	vm_shared_region_t sr = vm_shared_region_get(task);
	if (sr == NULL) {
		return KERN_FAILURE;
	}
	kern_return_t kr = vm_shared_region_start_address(sr, start_out);
	vm_shared_region_deallocate(sr);
	return kr;
}

/*
 * AMFI/Sandbox/Quarantine MACF policy registration bridge (SYS-33): lets
 * bsd_init() invoke NamiAMFI (built-in or drop-in NamiAMFI.kext) without
 * calling a kext/driver symbol by name, and copes cleanly if absent.
 */
static void (*g_nami_amfi_policy_init_fn)(void);

void
nami_amfi_register_policy_init(void (*fn)(void))
{
	g_nami_amfi_policy_init_fn = fn;
}

void
nami_amfi_policy_init(void)
{
	if (g_nami_amfi_policy_init_fn != NULL) {
		g_nami_amfi_policy_init_fn();
	} else {
		printf("NAMI AMFI: no AMFI provider registered; MACF policies skipped\n");
	}
}

/*
 * p_responsible_pid / task_get_audit_token: neither is exported in
 * xnu/src/config/*.exports; used by NamiAMFI.kext's Quarantine responsibility
 * attribution handler for tccd.
 */
pid_t
nami_kpi_proc_responsible_pid(proc_t p)
{
	return p != NULL ? p->p_responsible_pid : 0;
}

void
nami_kpi_task_get_audit_token(task_t task, audit_token_t *out)
{
	if (out == NULL) {
		return;
	}
	if (task == NULL) {
		memset(out, 0, sizeof(*out));
		return;
	}
	task_get_audit_token(task, out);
}

/*
 * cs_blob->csb_ro_addr / csb_entitlements: struct cs_blob is defined in private
 * ubc_internal.h (requiring CONFIG_MAX_CLUSTERS); NamiAMFI.kext checks whether a
 * newly added signature blob is writable and lacks parsed entitlements yet.
 */
bool
nami_kpi_csblob_is_writable_unattached(struct cs_blob *blob)
{
	return blob != NULL && blob != blob->csb_ro_addr && blob->csb_entitlements == NULL;
}

/* ==========================================================================
 * DEPRECATED v1 compat shims (kept for NAMI_KPI_ABI_VERSION=1; drop on v2)
 * ========================================================================== */
#if NAMI_KPI_ABI_V1_COMPAT

vm_offset_t
nami_kpi_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags)
{
	return ml_io_map_unmappable(phys_addr, size, flags);
}

vm_offset_t
nami_kpi_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size)
{
	return ml_io_map_wcomb(phys_addr, size);
}

void
nami_kpi_clean_dcache(vm_offset_t addr, unsigned count, int phys)
{
	clean_dcache(addr, count, phys);
}

void
nami_kpi_clean_dcache64(addr64_t addr, unsigned count, int phys)
{
	clean_dcache64(addr, count, phys);
}

void
nami_kpi_clean_poc_dcache(vm_offset_t va, size_t length)
{
	CleanPoC_DcacheRegion(va, length);
}

void
nami_kpi_flush_poc_dcache(vm_offset_t va, size_t length)
{
	FlushPoC_DcacheRegion(va, length);
}

const char *
nami_kpi_kernel_uuid_string(void)
{
	return kernel_uuid_string;
}

void
sweet_smc(uint64_t x[8])
{
	nami_scm_dispatch(x);
}

kern_return_t
nami_kpi_kmem_alloc(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
    uint32_t flags, vm_tag_t tag)
{
	return kmem_alloc(map, addrp, size, (kma_flags_t)flags, tag);
}

void
nami_kpi_kmem_free(vm_map_t map, vm_offset_t addr, vm_size_t size)
{
	kmem_free(map, addr, size);
}

errno_t
nami_kpi_vnode_size(vnode_t vp, off_t *sizep, vfs_context_t ctx)
{
	return vnode_size(vp, sizep, ctx);
}

errno_t
nami_kpi_vnode_setsize(vnode_t vp, off_t size, int ioflag, vfs_context_t ctx)
{
	return vnode_setsize(vp, size, ioflag, ctx);
}

unsigned int
nami_kpi_cpu_broadcast_xcall_simple(boolean_t self_xcall,
    void (*func)(void *), void *parm)
{
	return cpu_broadcast_xcall_simple(self_xcall, func, parm);
}

#endif /* NAMI_KPI_ABI_V1_COMPAT */

#endif /* ARM64_BOARD_CONFIG_NAMI */
