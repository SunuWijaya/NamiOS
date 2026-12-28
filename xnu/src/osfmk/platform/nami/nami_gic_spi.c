/*
 * nami_gic_spi.c — NamiOS GICv3 SPI dispatch table, routing, CPU resume, and
 * Group 1 pe_init_fiq() setup extracted out of pexpert/arm/pe_fiq.c (SYS-42,
 * generalized for multi-SoC nami_kpi_irq_* in SYS-43).
 */
#include <stdint.h>
#include <stdbool.h>
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_NAMI) && HAS_GIC_V3

#include <libkern/section_keywords.h>
#include <arm64/proc_reg.h>
#include <arm64/nami_gic_spi.h>
#include <kern/debug.h>
#include <machine/atomic.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>

/* Overwritten from /arm-io/gic virtual-timer-intid in pe_init_fiq(); 27 is the ARMv8 default. */
SECURITY_READ_ONLY_LATE(uint32_t) sweet_vtimer_intid = 27;

#define GICD_TYPER              0x0004
#define GICD_TYPER_ESPI         (1u << 8)
#define GICD_TYPER_NO1N         (1u << 25)
#define GICD_TYPER_ESPI_RANGE(t) (((t) >> 27) & 0x1fu)
#define GICD_ISENABLER(n)       (0x0100 + 4 * (n))
#define GICD_ICENABLER(n)       (0x0180 + 4 * (n))
#define GICD_IPRIORITYR(n)      (0x0400 + (n))
#define GICD_ICFGR(n)           (0x0C00 + 4 * (n))
#define GICD_IROUTER(n)         (0x6000 + 8 * (n))
/* GICv3.1 Extended SPI registers (Arm IHI 0069G §12.9), indexed by n = intid - 4096 */
#define GICD_IGROUPRE(n)        (0x1000 + 4 * (n))
#define GICD_ISENABLERE(n)      (0x1200 + 4 * (n))
#define GICD_ICENABLERE(n)      (0x1400 + 4 * (n))
#define GICD_IPRIORITYRE(n)     (0x2000 + (n))
#define GICD_ICFGRE(n)          (0x3000 + 4 * (n))
#define GICD_IROUTERE(n)        (0x8000 + 8 * (n))

#define NAMI_SPI_MAX            1020u
#define NAMI_ESPI_COUNT         (NAMI_GIC_ESPI_MAX - NAMI_GIC_ESPI_BASE) /* 1024 */

/* Portable negative errno values (osfmk does not pull in bsd/sys/errno.h). */
#define NAMI_IRQ_ENODEV         19
#define NAMI_IRQ_EINVAL         22
#define NAMI_IRQ_ENOTSUP        45

static inline uint32_t
nami_gic_read32(vm_offset_t addr)
{
	return *((volatile uint32_t *)addr);
}

static inline void
nami_gic_write32(vm_offset_t addr, uint32_t value)
{
	*((volatile uint32_t *)addr) = value;
}

struct nami_irq_slot {
	void   (*fn)(void *arg);
	void    *arg;
	bool     wake;
	uint8_t  wake_class;
};

static struct nami_irq_slot nami_spi[NAMI_SPI_MAX];
static struct nami_irq_slot nami_espi[NAMI_ESPI_COUNT];
static bool (*_Atomic nami_lpi_dispatcher)(uint32_t intid);
static void (*_Atomic nami_gic_cpu_resume_hook)(vm_offset_t gicr_pe_base);
static uint32_t _Atomic nami_spi_lock;
static vm_offset_t nami_gicr_va_base;
static uint64_t nami_gicr_phys_base;
static vm_offset_t nami_gicr_region_size;
static vm_offset_t nami_gicr_region_stride;

void
nami_gic_set_gicr_info(vm_offset_t va_base, uint64_t phys_base, vm_offset_t size, vm_offset_t stride)
{
	nami_gicr_va_base = va_base;
	nami_gicr_phys_base = phys_base;
	nami_gicr_region_size = size;
	nami_gicr_region_stride = stride;
}

bool
nami_gic_get_gicr_info(vm_offset_t *va_base_out, uint64_t *phys_base_out, vm_offset_t *size_out, vm_offset_t *stride_out)
{
	if (nami_gicr_va_base == 0 || nami_gicr_region_size == 0) {
		return false;
	}
	if (va_base_out != NULL) {
		*va_base_out = nami_gicr_va_base;
	}
	if (phys_base_out != NULL) {
		*phys_base_out = nami_gicr_phys_base;
	}
	if (size_out != NULL) {
		*size_out = nami_gicr_region_size;
	}
	if (stride_out != NULL) {
		*stride_out = nami_gicr_region_stride;
	}
	return true;
}

void
nami_gic_register_cpu_resume_hook(void (*fn)(vm_offset_t gicr_pe_base))
{
	os_atomic_store(&nami_gic_cpu_resume_hook, fn, release);
}

static uint32_t
nami_gic_espi_limit(vm_offset_t gicd_base)
{
	if (gicd_base == 0) {
		return 0;
	}
	uint32_t typer = nami_gic_read32(gicd_base + GICD_TYPER);
	if ((typer & GICD_TYPER_ESPI) == 0) {
		return 0;
	}
	uint32_t count = 32u * (GICD_TYPER_ESPI_RANGE(typer) + 1u);
	if (count > NAMI_ESPI_COUNT) {
		count = NAMI_ESPI_COUNT;
	}
	return NAMI_GIC_ESPI_BASE + count;
}

static bool
nami_gic_is_valid_spi(vm_offset_t gicd_base, uint32_t intid, bool *is_espi)
{
	if (intid >= 32u && intid < NAMI_SPI_MAX) {
		if (is_espi != NULL) {
			*is_espi = false;
		}
		return true;
	}
	if (intid >= NAMI_GIC_ESPI_BASE && intid < NAMI_GIC_ESPI_MAX) {
		uint32_t lim = nami_gic_espi_limit(gicd_base);
		if (intid < lim) {
			if (is_espi != NULL) {
				*is_espi = true;
			}
			return true;
		}
	}
	return false;
}

static struct nami_irq_slot *
nami_gic_slot(uint32_t intid)
{
	if (intid >= 32u && intid < NAMI_SPI_MAX) {
		return &nami_spi[intid];
	}
	if (intid >= NAMI_GIC_ESPI_BASE && intid < NAMI_GIC_ESPI_MAX) {
		return &nami_espi[intid - NAMI_GIC_ESPI_BASE];
	}
	return NULL;
}

static bool
nami_spi_lock_irqsave(void)
{
	bool ie = ml_set_interrupts_enabled(FALSE);
	while (!os_atomic_cmpxchg(&nami_spi_lock, 0u, 1u, acquire)) {
		__builtin_arm_yield();
	}
	return ie;
}

static void
nami_spi_unlock_irqrestore(bool ie)
{
	os_atomic_store(&nami_spi_lock, 0u, release);
	ml_set_interrupts_enabled(ie);
}

static void
nami_gicd_rwp(vm_offset_t gicd_base)
{
	for (uint32_t i = 0; i < 1000000u; i++) {
		if (!(nami_gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP)) {
			return;
		}
		__builtin_arm_yield();
	}
	static uint32_t _Atomic rwp_logged;
	if (!os_atomic_cmpxchg(&rwp_logged, 0u, 1u, relaxed)) {
		kprintf("SWEET GIC: GICD_CTLR_RWP timeout\n");
	}
}

void
nami_gic_init_vtimer(DTEntry entry)
{
	void const *timer_prop;
	unsigned int timer_size;
	if (SecureDTGetProperty(entry, "virtual-timer-intid", &timer_prop, &timer_size) == kSuccess) {
		if (timer_size != sizeof(uint32_t)) {
			panic("%s: invalid virtual-timer-intid size %u", __func__, timer_size);
		}
		uint32_t intid = *(const uint32_t *)timer_prop;
		if (intid < 16 || intid >= 32) {
			panic("%s: virtual timer INTID %u is not a PPI", __func__, intid);
		}
		sweet_vtimer_intid = intid;
	}
	kprintf("SWEET GIC: virtual timer INTID %u\n", sweet_vtimer_intid);
}

void
nami_gic_pe_init_tail(vm_offset_t gicd_base, vm_offset_t gicr_pe_base)
{
	nami_gic_write32(gicr_pe_base + GICR_IGROUPR0, 0xFFFFFFFF);
	for (unsigned int i = 0; i < 32; i += 4) {
		nami_gic_write32(gicr_pe_base + GICR_IPRIORITYR0 + i, 0xA0A0A0A0);
	}
	nami_gic_write32(gicr_pe_base + GICR_ISENABLER0,
	    (1U << sweet_vtimer_intid) | (1U << SWEET_IPI_SGI));

	uint64_t icc_sre = __builtin_arm_rsr64("ICC_SRE_EL1");
	icc_sre |= ICC_SRE_SRE;
	__builtin_arm_wsr64("ICC_SRE_EL1", icc_sre);
	__builtin_arm_isb(ISB_SY);

	__builtin_arm_wsr64("ICC_BPR1_EL1", 0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xFF);

	uint64_t icc_ctlr = __builtin_arm_rsr64("ICC_CTLR_EL1");
	icc_ctlr &= ~ICC_CTLR_EOIMODE;
	__builtin_arm_wsr64("ICC_CTLR_EL1", icc_ctlr);

	uint32_t gicd_ctlr = nami_gic_read32(gicd_base + GICD_CTLR);
	gicd_ctlr |= GICD_CTLR_ARE_NS | GICD_CTLR_ENABLEGRP1A | GICD_CTLR_ENABLEGRP1;
	nami_gic_write32(gicd_base + GICD_CTLR, gicd_ctlr);
	while (nami_gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
		;
	}
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);
	__builtin_arm_isb(ISB_SY);
}

int
nami_gic_irq_attach(uint32_t intid, uint32_t flags, void (*fn)(void *arg), void *arg)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (gicd_base == 0) {
		return -NAMI_IRQ_ENODEV;
	}
	bool is_espi = false;
	if (!nami_gic_is_valid_spi(gicd_base, intid, &is_espi) || fn == NULL) {
		return -NAMI_IRQ_EINVAL;
	}
	struct nami_irq_slot *slot = nami_gic_slot(intid);
	bool edge = (flags & NAMI_GIC_IRQ_EDGE_RISING) != 0;
	bool route_any = (flags & NAMI_GIC_IRQ_ROUTE_ANY) != 0;
	bool wake = (flags & NAMI_GIC_IRQ_WAKE_SOURCE) != 0;
	uint8_t wake_class = wake ? (uint8_t)((flags >> NAMI_GIC_IRQ_WAKE_CLASS_SH) & NAMI_GIC_IRQ_WAKE_CLASS_MSK) : 0u;
	bool start_masked = (flags & NAMI_GIC_IRQ_START_MASKED) != 0;
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1") & 0xFF00FFFFFFULL;
	uint64_t route = mpidr;
	if (route_any && (nami_gic_read32(gicd_base + GICD_TYPER) & GICD_TYPER_NO1N) == 0) {
		route = 1ULL << 31;
	}

	bool ie = nami_spi_lock_irqsave();
	if (is_espi) {
		uint32_t n = intid - NAMI_GIC_ESPI_BASE;
		nami_gic_write32(gicd_base + GICD_ICENABLERE(n / 32u), 1u << (n % 32u));
		nami_gicd_rwp(gicd_base);
		slot->arg = arg;
		slot->fn = fn;
		slot->wake = wake;
		slot->wake_class = wake_class;
		__builtin_arm_dmb(DMB_ISH);
		uint32_t grp = nami_gic_read32(gicd_base + GICD_IGROUPRE(n / 32u));
		nami_gic_write32(gicd_base + GICD_IGROUPRE(n / 32u), grp | (1u << (n % 32u)));
		uint32_t cfg = nami_gic_read32(gicd_base + GICD_ICFGRE(n / 16u));
		uint32_t bit = 2u << (2u * (n % 16u));
		nami_gic_write32(gicd_base + GICD_ICFGRE(n / 16u), edge ? (cfg | bit) : (cfg & ~bit));
		*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYRE(n)) = 0xA0;
		*(volatile uint64_t *)(gicd_base + GICD_IROUTERE(n)) = route;
		if (!start_masked) {
			nami_gic_write32(gicd_base + GICD_ISENABLERE(n / 32u), 1u << (n % 32u));
		}
	} else {
		nami_gic_write32(gicd_base + GICD_ICENABLER(intid / 32u), 1u << (intid % 32u));
		nami_gicd_rwp(gicd_base);
		slot->arg = arg;
		slot->fn = fn;
		slot->wake = wake;
		slot->wake_class = wake_class;
		__builtin_arm_dmb(DMB_ISH);
		uint32_t cfg = nami_gic_read32(gicd_base + GICD_ICFGR(intid / 16u));
		uint32_t bit = 2u << (2u * (intid % 16u));
		nami_gic_write32(gicd_base + GICD_ICFGR(intid / 16u), edge ? (cfg | bit) : (cfg & ~bit));
		*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid)) = 0xA0;
		*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = route;
		if (!start_masked) {
			nami_gic_write32(gicd_base + GICD_ISENABLER(intid / 32u), 1u << (intid % 32u));
		}
	}
	nami_gicd_rwp(gicd_base);
	nami_spi_unlock_irqrestore(ie);
	kprintf("SWEET GIC: %s intid %u (%s%s) attached, routed to 0x%llx\n",
	    is_espi ? "ESPI" : "SPI", intid, edge ? "edge" : "level", wake ? ", wake" : "", route);
	return 0;
}

int
nami_gic_irq_detach(uint32_t intid)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (gicd_base == 0) {
		return -NAMI_IRQ_ENODEV;
	}
	bool is_espi = false;
	if (!nami_gic_is_valid_spi(gicd_base, intid, &is_espi)) {
		return -NAMI_IRQ_EINVAL;
	}
	struct nami_irq_slot *slot = nami_gic_slot(intid);
	bool ie = nami_spi_lock_irqsave();
	if (is_espi) {
		uint32_t n = intid - NAMI_GIC_ESPI_BASE;
		nami_gic_write32(gicd_base + GICD_ICENABLERE(n / 32u), 1u << (n % 32u));
	} else {
		nami_gic_write32(gicd_base + GICD_ICENABLER(intid / 32u), 1u << (intid % 32u));
	}
	nami_gicd_rwp(gicd_base);
	slot->fn = NULL;
	slot->arg = NULL;
	slot->wake = false;
	slot->wake_class = 0;
	__builtin_arm_dmb(DMB_ISH);
	nami_spi_unlock_irqrestore(ie);
	return 0;
}

void
nami_gic_irq_set_mask(uint32_t intid, bool masked)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	bool is_espi = false;
	if (gicd_base == 0 || !nami_gic_is_valid_spi(gicd_base, intid, &is_espi)) {
		return;
	}
	if (is_espi) {
		uint32_t n = intid - NAMI_GIC_ESPI_BASE;
		nami_gic_write32(gicd_base + (masked ? GICD_ICENABLERE(n / 32u) : GICD_ISENABLERE(n / 32u)),
		    1u << (n % 32u));
	} else {
		nami_gic_write32(gicd_base + (masked ? GICD_ICENABLER(intid / 32u) : GICD_ISENABLER(intid / 32u)),
		    1u << (intid % 32u));
	}
}

int
nami_gic_irq_set_affinity(uint32_t intid, uint64_t mpidr_or_any)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (gicd_base == 0) {
		return -NAMI_IRQ_ENODEV;
	}
	bool is_espi = false;
	if (!nami_gic_is_valid_spi(gicd_base, intid, &is_espi)) {
		return -NAMI_IRQ_EINVAL;
	}
	uint64_t route;
	if (mpidr_or_any == NAMI_GIC_IRQ_AFFINITY_ANY) {
		if ((nami_gic_read32(gicd_base + GICD_TYPER) & GICD_TYPER_NO1N) != 0) {
			return -NAMI_IRQ_ENOTSUP;
		}
		route = 1ULL << 31;
	} else {
		route = mpidr_or_any & 0xFF00FFFFFFULL;
	}
	bool ie = nami_spi_lock_irqsave();
	if (is_espi) {
		uint32_t n = intid - NAMI_GIC_ESPI_BASE;
		*(volatile uint64_t *)(gicd_base + GICD_IROUTERE(n)) = route;
	} else {
		*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = route;
	}
	nami_gicd_rwp(gicd_base);
	nami_spi_unlock_irqrestore(ie);
	return 0;
}

bool
nami_gic_irq_is_wake(uint32_t intid)
{
	struct nami_irq_slot *slot = nami_gic_slot(intid);
	return (slot != NULL) ? slot->wake : false;
}

uint8_t
nami_gic_irq_wake_class(uint32_t intid)
{
	struct nami_irq_slot *slot = nami_gic_slot(intid);
	return (slot != NULL && slot->wake) ? slot->wake_class : 0u;
}

uint32_t
nami_gic_collect_wake_irqs(struct nami_gic_wake_irq *out, uint32_t max_count)
{
	uint32_t n = 0;
	if (out == NULL || max_count == 0) {
		return 0;
	}
	for (uint32_t id = 32u; id < NAMI_SPI_MAX && n < max_count; id++) {
		if (nami_spi[id].wake && nami_spi[id].fn != NULL) {
			out[n].intid = id;
			out[n].wake_class = nami_spi[id].wake_class;
			n++;
		}
	}
	for (uint32_t i = 0; i < NAMI_ESPI_COUNT && n < max_count; i++) {
		if (nami_espi[i].wake && nami_espi[i].fn != NULL) {
			out[n].intid = NAMI_GIC_ESPI_BASE + i;
			out[n].wake_class = nami_espi[i].wake_class;
			n++;
		}
	}
	return n;
}

void
nami_gic_register_lpi_dispatcher(bool (*fn)(uint32_t intid))
{
	os_atomic_store(&nami_lpi_dispatcher, fn, release);
}

#if NAMI_KPI_ABI_V1_COMPAT
bool
sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg)
{
	uint32_t flags = edge ? NAMI_GIC_IRQ_EDGE_RISING : NAMI_GIC_IRQ_LEVEL_HIGH;
	return nami_gic_irq_attach(intid, flags, fn, arg) == 0;
}

bool
sweet_spi_route_any(uint32_t intid)
{
	return nami_gic_irq_set_affinity(intid, NAMI_GIC_IRQ_AFFINITY_ANY) == 0;
}

void
sweet_spi_mask(uint32_t intid, bool masked)
{
	nami_gic_irq_set_mask(intid, masked);
}
#endif /* NAMI_KPI_ABI_V1_COMPAT */

void
sweet_gic_cpu_resume(void)
{
	vm_offset_t gicr_pe_base = sweet_gic_pe_base();
	if (gicr_pe_base != 0) {
		uint32_t waker = nami_gic_read32(gicr_pe_base + GICR_WAKER);
		if ((waker & GICR_WAKER_CHILDRENASLEEP) != 0 ||
		    (nami_gic_read32(gicr_pe_base + GICR_ISENABLER0) & (1u << SWEET_IPI_SGI)) == 0) {
			if (waker & GICR_WAKER_CHILDRENASLEEP) {
				waker &= ~GICR_WAKER_PROCESSORSLEEP;
				nami_gic_write32(gicr_pe_base + GICR_WAKER, waker);
				while (nami_gic_read32(gicr_pe_base + GICR_WAKER) & GICR_WAKER_CHILDRENASLEEP) {}
			}
			nami_gic_write32(gicr_pe_base + GICR_IGROUPR0, 0xFFFFFFFF);
			for (unsigned int i = 0; i < 32; i += 4) {
				nami_gic_write32(gicr_pe_base + GICR_IPRIORITYR0 + i, 0xA0A0A0A0);
			}
			nami_gic_write32(gicr_pe_base + GICR_ISENABLER0,
			    (1U << sweet_vtimer_intid) | (1U << SWEET_IPI_SGI));
			__builtin_arm_dsb(DSB_SY);
		}
		void (*resume_hook)(vm_offset_t) = os_atomic_load(&nami_gic_cpu_resume_hook, acquire);
		if (resume_hook != NULL) {
			resume_hook(gicr_pe_base);
		}
	}
	__builtin_arm_wsr64("ICC_SRE_EL1", __builtin_arm_rsr64("ICC_SRE_EL1") | ICC_SRE_SRE);
	__builtin_arm_isb(ISB_SY);
	__builtin_arm_wsr64("ICC_BPR1_EL1", 0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xFF);
	__builtin_arm_wsr64("ICC_CTLR_EL1", __builtin_arm_rsr64("ICC_CTLR_EL1") & ~ICC_CTLR_EOIMODE);
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);
	__builtin_arm_isb(ISB_SY);
}

bool
sweet_spi_dispatch(uint32_t intid)
{
	if (intid >= NAMI_GIC_LPI_BASE) {
		bool (*lpi_fn)(uint32_t) = os_atomic_load(&nami_lpi_dispatcher, acquire);
		return (lpi_fn != NULL) ? lpi_fn(intid) : false;
	}
	struct nami_irq_slot *slot = nami_gic_slot(intid);
	if (slot == NULL || slot->fn == NULL) {
		return false;
	}
	slot->fn(slot->arg);
	return true;
}

void
sweet_gicd_rwp_wait(void)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (gicd_base != 0) {
		nami_gicd_rwp(gicd_base);
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI && HAS_GIC_V3 */
