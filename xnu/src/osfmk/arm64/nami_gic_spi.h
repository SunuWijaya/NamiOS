/*
 * nami_gic_spi.h — NamiOS GICv3 SPI dispatch, CPU resume, and pe_init_fiq
 * helpers extracted out of pexpert/arm/pe_fiq.c (SYS-42, extended in SYS-43).
 */
#ifndef _ARM64_NAMI_GIC_SPI_H_
#define _ARM64_NAMI_GIC_SPI_H_

#include <stdbool.h>
#include <stdint.h>
#include <mach/vm_types.h>
#include <pexpert/device_tree.h>

#if defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef __cplusplus
extern "C" {
#endif

/* Tiny accessors provided by pexpert/arm/pe_fiq.c */
vm_offset_t sweet_gic_gicd_base(void);
vm_offset_t sweet_gic_pe_base(void);
void nami_gic_set_gicr_info(vm_offset_t va_base, uint64_t phys_base, vm_offset_t size, vm_offset_t stride);
bool nami_gic_get_gicr_info(vm_offset_t *va_base_out, uint64_t *phys_base_out, vm_offset_t *size_out, vm_offset_t *stride_out);
void nami_gic_register_cpu_resume_hook(void (*fn)(vm_offset_t gicr_pe_base));

/* pe_init_fiq() hooks implemented in osfmk/platform/nami/nami_gic_spi.c */
void nami_gic_init_vtimer(DTEntry entry);
void nami_gic_pe_init_tail(vm_offset_t gicd_base, vm_offset_t gicr_pe_base);

/* Multi-SoC IRQ flags matching core/nami_kpi.h NAMI_IRQ_* (SYS-43, SYS-44). */
#define NAMI_GIC_IRQ_LEVEL_HIGH     0x00u
#define NAMI_GIC_IRQ_EDGE_RISING    (1u << 0)
#define NAMI_GIC_IRQ_ROUTE_ANY      (1u << 1)
#define NAMI_GIC_IRQ_WAKE_SOURCE    (1u << 2)
#define NAMI_GIC_IRQ_START_MASKED   (1u << 3)
#define NAMI_GIC_IRQ_WAKE_CLASS_SH  4u
#define NAMI_GIC_IRQ_WAKE_CLASS_MSK 0x0Fu
#define NAMI_GIC_WAKE_GENERIC       0u
#define NAMI_GIC_WAKE_PWRKEY        1u
#define NAMI_GIC_WAKE_MODEM         2u
#define NAMI_GIC_WAKE_DATA          3u
#define NAMI_GIC_WAKE_USB           4u
#define NAMI_GIC_WAKE_WLAN          5u
#define NAMI_GIC_IRQ_AFFINITY_ANY   (~0ULL)

struct nami_gic_wake_irq {
	uint32_t intid;
	uint8_t  wake_class; /* NAMI_GIC_WAKE_* */
};

/* Consolidated GICv3/GICv4 IRQ backend (backs core/nami_kpi.c nami_kpi_irq_*).
 * Supports standard SPIs (32..1019), GICv3.1 Extended SPIs (4096..5119 when
 * GICD_TYPER.ESPI=1), and an LPI dispatcher hook (>= 8192) for future ITS kexts. */
#define NAMI_GIC_ESPI_BASE         4096u
#define NAMI_GIC_ESPI_MAX          5120u
#define NAMI_GIC_LPI_BASE          8192u

extern uint32_t sweet_vtimer_intid;
int  nami_gic_irq_attach(uint32_t intid, uint32_t flags, void (*fn)(void *arg), void *arg);
int  nami_gic_irq_detach(uint32_t intid);
void nami_gic_irq_set_mask(uint32_t intid, bool masked);
int  nami_gic_irq_set_affinity(uint32_t intid, uint64_t mpidr_or_any);
bool nami_gic_irq_is_wake(uint32_t intid);
uint8_t  nami_gic_irq_wake_class(uint32_t intid);
uint32_t nami_gic_collect_wake_irqs(struct nami_gic_wake_irq *out, uint32_t max_count);
void nami_gic_register_lpi_dispatcher(bool (*fn)(uint32_t intid));

bool sweet_spi_dispatch(uint32_t intid);
void sweet_gic_cpu_resume(void);
void sweet_gicd_rwp_wait(void);

#ifndef NAMI_KPI_ABI_V1_COMPAT
#define NAMI_KPI_ABI_V1_COMPAT 1
#endif

#if NAMI_KPI_ABI_V1_COMPAT
/* Deprecated v1 compat shims (kept for NAMI_KPI_ABI_VERSION=1; drop on v2). */
bool sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg);
bool sweet_spi_route_any(uint32_t intid);
void sweet_spi_mask(uint32_t intid, bool masked);
#endif

#ifdef __cplusplus
}
#endif

#endif /* ARM64_BOARD_CONFIG_NAMI */

#endif /* _ARM64_NAMI_GIC_SPI_H_ */
