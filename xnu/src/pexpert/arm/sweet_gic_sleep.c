/*
 * Multi-SoC system-sleep GICv3/GICv4 wake-IRQ priority & routing helpers (PWR-01, SYS-44).
 *
 * Driven dynamically by IRQs registered with NAMI_IRQ_WAKE_SOURCE (via
 * nami_kpi_irq_attach / nami_gic_irq_attach) — zero hardcoded SoC IRQ tables.
 *
 * Never disables normal driver SPIs in GICD_ICENABLER (disabling shared
 * interrupts breaks peripherals on wake). Instead, raises active wake-enabled
 * SPIs/ESPIs and the local vtimer to priority 0x40, routes them to the boot
 * CPU's MPIDR, and sets ICC_PMR_EL1 = 0x80 so normal-priority (0xA0) IRQs
 * stay enabled yet masked.
 */
#include <stdint.h>
#include <stdbool.h>
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_NAMI) && HAS_GIC_V3

#include <mach/vm_types.h>
#include <arm64/proc_reg.h>
#include <arm64/nami_gic_spi.h>
#include <machine/atomic.h>
#include <machine/machine_routines.h>

#define GICD_ISENABLER(n)       (0x0100 + 4 * (n))
#define GICD_IPRIORITYR(n)      (0x0400 + (n))
#define GICD_IROUTER(n)         (0x6000 + 8 * (n))
/* GICv3.1 Extended SPI registers (n = intid - 4096) */
#define GICD_ISENABLERE(n)      (0x1200 + 4 * (n))
#define GICD_IPRIORITYRE(n)     (0x2000 + (n))
#define GICD_IROUTERE(n)        (0x8000 + 8 * (n))

#define SWEET_SYSSLEEP_WAKE_PWRKEY  (1u << 0)
#define SWEET_SYSSLEEP_WAKE_MODEM   (1u << 2)
#define SWEET_SYSSLEEP_WAKE_USB     (1u << 3)
#define SWEET_SYSSLEEP_WAKE_WLAN    (1u << 4)

#define NAMI_SYSSLEEP_MAX_WAKE_IRQS 64u

static struct {
	uint32_t intid;
	uint8_t  prio;
	bool     masked_for_sleep;
	uint64_t route;
} nami_syssleep_saved[NAMI_SYSSLEEP_MAX_WAKE_IRQS];
static uint32_t nami_syssleep_saved_cnt;
static bool     nami_syssleep_gic_saved;

static inline bool
nami_gic_is_espi(uint32_t intid)
{
	return intid >= NAMI_GIC_ESPI_BASE && intid < NAMI_GIC_ESPI_MAX;
}

static inline uint8_t
nami_gic_read_prio(vm_offset_t gicd_base, uint32_t intid)
{
	if (nami_gic_is_espi(intid)) {
		return *(volatile uint8_t *)(gicd_base + GICD_IPRIORITYRE(intid - NAMI_GIC_ESPI_BASE));
	}
	return *(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid));
}

static inline void
nami_gic_write_prio(vm_offset_t gicd_base, uint32_t intid, uint8_t prio)
{
	if (nami_gic_is_espi(intid)) {
		*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYRE(intid - NAMI_GIC_ESPI_BASE)) = prio;
	} else {
		*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid)) = prio;
	}
}

static inline uint64_t
nami_gic_read_route(vm_offset_t gicd_base, uint32_t intid)
{
	if (nami_gic_is_espi(intid)) {
		return *(volatile uint64_t *)(gicd_base + GICD_IROUTERE(intid - NAMI_GIC_ESPI_BASE));
	}
	return *(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid));
}

static inline void
nami_gic_write_route(vm_offset_t gicd_base, uint32_t intid, uint64_t route)
{
	if (nami_gic_is_espi(intid)) {
		*(volatile uint64_t *)(gicd_base + GICD_IROUTERE(intid - NAMI_GIC_ESPI_BASE)) = route;
	} else {
		*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = route;
	}
}

static inline bool
nami_gic_is_enabled(vm_offset_t gicd_base, uint32_t intid)
{
	if (nami_gic_is_espi(intid)) {
		uint32_t n = intid - NAMI_GIC_ESPI_BASE;
		return (*(volatile uint32_t *)(gicd_base + GICD_ISENABLERE(n / 32u)) & (1u << (n % 32u))) != 0;
	}
	return (*(volatile uint32_t *)(gicd_base + GICD_ISENABLER(intid / 32u)) & (1u << (intid % 32u))) != 0;
}

static void
sweet_gicr_set_ppi_prio(uint32_t intid, uint8_t prio)
{
	vm_offset_t gicr_pe_base = sweet_gic_pe_base();
	if (!gicr_pe_base || intid >= 32) {
		return;
	}
	*(volatile uint8_t *)(gicr_pe_base + GICR_IPRIORITYR0 + intid) = prio;
	__builtin_arm_dsb(DSB_SY);
}

static bool
nami_wake_class_armed(uint8_t wake_class, uint32_t wake_mask)
{
	switch (wake_class) {
	case NAMI_GIC_WAKE_PWRKEY:
		return (wake_mask & (SWEET_SYSSLEEP_WAKE_PWRKEY | SWEET_SYSSLEEP_WAKE_USB)) != 0;
	case NAMI_GIC_WAKE_MODEM:
	case NAMI_GIC_WAKE_DATA:
		return (wake_mask & SWEET_SYSSLEEP_WAKE_MODEM) != 0;
	case NAMI_GIC_WAKE_USB:
		return (wake_mask & SWEET_SYSSLEEP_WAKE_USB) != 0;
	case NAMI_GIC_WAKE_WLAN:
		return (wake_mask & SWEET_SYSSLEEP_WAKE_WLAN) != 0;
	default:
		/* Generic / broadcast timer wake source: always armed for sleep wakeups. */
		return true;
	}
}

void sweet_gic_syssleep_enter(uint32_t wake_mask);
void
sweet_gic_syssleep_enter(uint32_t wake_mask)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (gicd_base) {
		uint64_t boot_mpidr = __builtin_arm_rsr64("MPIDR_EL1") & 0xFF00FFFFFFULL;
		struct nami_gic_wake_irq irqs[NAMI_SYSSLEEP_MAX_WAKE_IRQS];
		uint32_t count = nami_gic_collect_wake_irqs(irqs, NAMI_SYSSLEEP_MAX_WAKE_IRQS);
		nami_syssleep_saved_cnt = count;

		for (uint32_t i = 0; i < count; i++) {
			uint32_t id = irqs[i].intid;
			uint8_t cls = irqs[i].wake_class;
			nami_syssleep_saved[i].intid = id;
			nami_syssleep_saved[i].prio = nami_gic_read_prio(gicd_base, id);
			nami_syssleep_saved[i].route = nami_gic_read_route(gicd_base, id);
			nami_syssleep_saved[i].masked_for_sleep = false;

			bool arm = nami_wake_class_armed(cls, wake_mask);
			if (cls == NAMI_GIC_WAKE_USB && !arm) {
				/*
				 * PWR-20: a cabled phone always has a USB event pending, and a pending SPI
				 * keeps CPU0 out of deep sleep. Mask USB until wake when USB wake is off.
				 */
				if (nami_gic_is_enabled(gicd_base, id)) {
					nami_gic_irq_set_mask(id, true);
					nami_syssleep_saved[i].masked_for_sleep = true;
				}
			} else if (arm) {
				nami_gic_write_prio(gicd_base, id, 0x40);
				nami_gic_write_route(gicd_base, id, boot_mpidr);
			}
		}
		sweet_gicd_rwp_wait();
		nami_syssleep_gic_saved = true;
	}
	sweet_gicr_set_ppi_prio(sweet_vtimer_intid, 0x40);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0x80);
	__builtin_arm_isb(ISB_SY);
}

void sweet_gic_syssleep_cpu0_reinit(void);
void
sweet_gic_syssleep_cpu0_reinit(void)
{
	sweet_gic_cpu_resume();
	sweet_gicr_set_ppi_prio(sweet_vtimer_intid, 0x40);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0x80);
	__builtin_arm_isb(ISB_SY);
}

void sweet_gic_syssleep_exit(void);
void
sweet_gic_syssleep_exit(void)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (gicd_base && nami_syssleep_gic_saved) {
		for (uint32_t i = 0; i < nami_syssleep_saved_cnt; i++) {
			uint32_t id = nami_syssleep_saved[i].intid;
			if (id == 0) {
				continue;
			}
			nami_gic_write_prio(gicd_base, id, nami_syssleep_saved[i].prio);
			nami_gic_write_route(gicd_base, id, nami_syssleep_saved[i].route);
			if (nami_syssleep_saved[i].masked_for_sleep) {
				nami_gic_irq_set_mask(id, false);
			}
		}
		sweet_gicd_rwp_wait();
		nami_syssleep_saved_cnt = 0;
		nami_syssleep_gic_saved = false;
	}
	sweet_gicr_set_ppi_prio(sweet_vtimer_intid, 0xA0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xFF);
	__builtin_arm_isb(ISB_SY);
}

#endif /* ARM64_BOARD_CONFIG_NAMI && HAS_GIC_V3 */
