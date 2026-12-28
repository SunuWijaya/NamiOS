/*
 * nami_pcie.h — Vendor-neutral PCIe root-complex & endpoint bus broker in
 * core/ (SYS-50).
 *
 * Decouples PCIe endpoint client kexts (Wi-Fi, cellular modems, NVMe, virtio)
 * from SoC-specific root-complex drivers (QcomPCIe, ExynosPCIe, MtkPCIe, or
 * the built-in generic `pci-host-ecam-generic` backend).
 *
 * Pure C99/C11/C++20 header with zero XNU-private dependencies; exported into
 * `nami-kext-sdk` and dual-compiled in KERNEL and standalone host unit tests.
 */
#ifndef _NAMI_PCIE_H_
#define _NAMI_PCIE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Standard PCIe configuration-space constants
 * ========================================================================== */

#define NAMI_PCI_VENDOR_ID         0x00u
#define NAMI_PCI_DEVICE_ID         0x02u
#define NAMI_PCI_COMMAND           0x04u
#define NAMI_PCI_STATUS            0x06u
#define NAMI_PCI_REVISION_ID       0x08u
#define NAMI_PCI_CLASS_PROG        0x09u
#define NAMI_PCI_CLASS_DEVICE      0x0Au
#define NAMI_PCI_HEADER_TYPE       0x0Eu
#define NAMI_PCI_BAR0              0x10u
#define NAMI_PCI_BAR1              0x14u
#define NAMI_PCI_BAR2              0x18u
#define NAMI_PCI_BAR3              0x1Cu
#define NAMI_PCI_BAR4              0x20u
#define NAMI_PCI_BAR5              0x24u
#define NAMI_PCI_SUBSYS_VENDOR_ID  0x2Cu
#define NAMI_PCI_SUBSYS_DEVICE_ID  0x2Eu
#define NAMI_PCI_CAP_PTR           0x34u
#define NAMI_PCI_IRQ_LINE          0x3Cu
#define NAMI_PCI_IRQ_PIN           0x3Du

/* PCI_COMMAND bits */
#define NAMI_PCI_CMD_IO            (1u << 0)
#define NAMI_PCI_CMD_MEMORY        (1u << 1)
#define NAMI_PCI_CMD_MASTER        (1u << 2)
#define NAMI_PCI_CMD_INTX_DISABLE  (1u << 10)

/* PCI_STATUS bits */
#define NAMI_PCI_STATUS_CAP_LIST   (1u << 4)

/* PCI capability IDs */
#define NAMI_PCI_CAP_ID_PM         0x01u
#define NAMI_PCI_CAP_ID_MSI        0x05u
#define NAMI_PCI_CAP_ID_EXP        0x10u
#define NAMI_PCI_CAP_ID_MSIX       0x11u

/* Power states (PCI PMCSR D0..D3hot) */
#define NAMI_PCI_D0                0u
#define NAMI_PCI_D1                1u
#define NAMI_PCI_D2                2u
#define NAMI_PCI_D3HOT             3u

/* BDF / Requester-ID helpers */
#define NAMI_PCI_DEVFN(slot, func) ((uint8_t)((((slot) & 0x1Fu) << 3) | ((func) & 0x07u)))
#define NAMI_PCI_SLOT(devfn)       ((uint8_t)(((devfn) >> 3) & 0x1Fu))
#define NAMI_PCI_FUNC(devfn)       ((uint8_t)((devfn) & 0x07u))
#define NAMI_PCI_RID(bus, devfn)   ((uint16_t)(((uint16_t)(bus) << 8) | (uint16_t)(devfn)))

/* BAR flags & limits */
#define NAMI_PCIE_MAX_BARS         6u
#define NAMI_PCIE_BAR_IO           (1u << 0)
#define NAMI_PCIE_BAR_MEM64        (1u << 1)
#define NAMI_PCIE_BAR_PREFETCH     (1u << 2)

/* DMA mapping direction flags */
#define NAMI_PCIE_DMA_BIDIR        0u
#define NAMI_PCIE_DMA_TO_DEVICE    1u
#define NAMI_PCIE_DMA_FROM_DEVICE  2u

/* Wildcard IDs for struct nami_pcie_id */
#define NAMI_PCIE_ANY_ID           0xFFFFu
#define NAMI_PCIE_ANY_CLASS        0u

typedef struct nami_pcie_rc  nami_pcie_rc_t;
typedef struct nami_pcie_dev nami_pcie_dev_t;
typedef void (*nami_pcie_irq_fn_t)(void *arg);

struct nami_pcie_bar {
	uint64_t bus_addr;
	uint64_t cpu_pa;
	uint64_t size;
	uint32_t flags;
};

struct nami_pcie_msi_vector {
	uint64_t doorbell_pa; /* Physical address of MSI doorbell (e.g. GITS_TRANSLATER) */
	uint32_t data;        /* Message data (e.g. ITS EventID) */
	uint32_t intid;       /* System IRQ/LPI INTID */
	uint16_t index;       /* 0-based vector index on this endpoint */
	uint16_t flags;       /* 0=MSI, 1=MSI-X */
};

#define NAMI_PCIE_MSI_FLAG_MSIX    (1u << 0)

/* ==========================================================================
 * Root-complex controller ops (implemented by SoC kexts or generic ECAM)
 * ========================================================================== */

#define NAMI_PCIE_RC_OPS_ABI_VERSION 1u

struct nami_pcie_rc_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int  (*cfg_read)(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg,
	         uint8_t width, uint32_t *val_out);
	int  (*cfg_write)(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg,
	         uint8_t width, uint32_t val);
	bool (*link_up)(void *ctx); /* optional; default true */
	int  (*set_power_state)(void *ctx, uint8_t bus, uint8_t devfn, uint32_t dstate); /* optional */
	int  (*reset)(void *ctx, uint8_t bus, uint8_t devfn); /* optional */
	int  (*map_irq)(void *ctx, uint8_t bus, uint8_t devfn, uint8_t pin,
	         uint32_t *intid_out); /* optional INTx -> GIC SPI */
	int  (*alloc_msi)(void *ctx, uint8_t bus, uint8_t devfn, uint32_t count,
	         struct nami_pcie_msi_vector *out_vecs); /* optional; default uses core ITS */
	void (*free_msi)(void *ctx, uint8_t bus, uint8_t devfn, uint32_t count,
	         const struct nami_pcie_msi_vector *vecs); /* optional */
	int  (*dma_map)(void *ctx, uint8_t bus, uint8_t devfn, uint64_t phys_addr,
	         size_t size, uint32_t flags, uint64_t *iova_out); /* optional; default identity */
	void (*dma_unmap)(void *ctx, uint8_t bus, uint8_t devfn, uint64_t iova,
	         size_t size); /* optional */
};

struct nami_pcie_rc_config {
	uint16_t domain;
	uint8_t  bus_start;
	uint8_t  bus_end;
	bool     dma_coherent;
	uint32_t fdt_phandle;
	/* Optional FDT msi-map / ITS parameters for default core ITS MSI allocation */
	uint32_t its_phandle;
	uint32_t msi_rid_base;
	uint32_t msi_id_base;
	uint32_t msi_id_len;
	uint32_t msi_rid_mask; /* 0 defaults to 0xFFFF */
	/* Optional BAR address translation & firmware-less BAR assignment windows */
	uint64_t mmio32_bus_base;
	uint64_t mmio32_cpu_base;
	uint64_t mmio32_size;
	uint64_t mmio64_bus_base;
	uint64_t mmio64_cpu_base;
	uint64_t mmio64_size;
	uint64_t io_bus_base;
	uint64_t io_cpu_base;
	uint64_t io_size;
};

int             nami_pcie_register_controller(const struct nami_pcie_rc_ops *ops, void *ctx,
                    const struct nami_pcie_rc_config *cfg, nami_pcie_rc_t **rc_out);
int             nami_pcie_rescan_controller(nami_pcie_rc_t *rc);
uint32_t        nami_pcie_rc_count(void);
nami_pcie_rc_t *nami_pcie_rc_find_by_domain(uint16_t domain);

/* ==========================================================================
 * PCIe endpoint driver registration & matching
 * ========================================================================== */

#define NAMI_PCIE_DRIVER_ABI_VERSION 1u

struct nami_pcie_id {
	uint16_t  vendor_id;
	uint16_t  device_id;
	uint16_t  subvendor_id;
	uint16_t  subdevice_id;
	uint32_t  class_code;
	uint32_t  class_mask;
	uintptr_t driver_data;
};

struct nami_pcie_driver {
	NAMI_ABI_HEADER;
	const char                *name;
	const struct nami_pcie_id *id_table; /* terminated by all-zero entry */
	int  (*probe)(nami_pcie_dev_t *dev, const struct nami_pcie_id *id);
	void (*remove)(nami_pcie_dev_t *dev); /* optional */
	int  (*suspend)(nami_pcie_dev_t *dev); /* optional */
	int  (*resume)(nami_pcie_dev_t *dev); /* optional */
};

int  nami_pcie_register_driver(const struct nami_pcie_driver *drv);
void nami_pcie_unregister_driver(const struct nami_pcie_driver *drv);

/* ==========================================================================
 * Endpoint query, config space, BAR, power/reset, IRQ/MSI, and DMA APIs
 * ========================================================================== */

uint32_t         nami_pcie_device_count(void);
nami_pcie_dev_t *nami_pcie_get_device(uint32_t index);
nami_pcie_dev_t *nami_pcie_find_device(uint16_t vendor_id, uint16_t device_id,
                     nami_pcie_dev_t *from);
nami_pcie_dev_t *nami_pcie_find_bdf(uint16_t domain, uint8_t bus, uint8_t devfn);

uint16_t nami_pcie_dev_domain(const nami_pcie_dev_t *dev);
uint8_t  nami_pcie_dev_bus(const nami_pcie_dev_t *dev);
uint8_t  nami_pcie_dev_slot(const nami_pcie_dev_t *dev);
uint8_t  nami_pcie_dev_func(const nami_pcie_dev_t *dev);
uint8_t  nami_pcie_dev_devfn(const nami_pcie_dev_t *dev);
uint16_t nami_pcie_dev_vendor_id(const nami_pcie_dev_t *dev);
uint16_t nami_pcie_dev_device_id(const nami_pcie_dev_t *dev);
uint16_t nami_pcie_dev_subvendor_id(const nami_pcie_dev_t *dev);
uint16_t nami_pcie_dev_subdevice_id(const nami_pcie_dev_t *dev);
uint32_t nami_pcie_dev_class(const nami_pcie_dev_t *dev);
uint8_t  nami_pcie_dev_revision(const nami_pcie_dev_t *dev);
uint8_t  nami_pcie_dev_irq_pin(const nami_pcie_dev_t *dev);
bool     nami_pcie_dev_is_dma_coherent(const nami_pcie_dev_t *dev);
void     nami_pcie_dev_set_drvdata(nami_pcie_dev_t *dev, void *data);
void    *nami_pcie_dev_get_drvdata(const nami_pcie_dev_t *dev);

int      nami_pcie_cfg_read8(nami_pcie_dev_t *dev, uint16_t reg, uint8_t *val);
int      nami_pcie_cfg_read16(nami_pcie_dev_t *dev, uint16_t reg, uint16_t *val);
int      nami_pcie_cfg_read32(nami_pcie_dev_t *dev, uint16_t reg, uint32_t *val);
int      nami_pcie_cfg_write8(nami_pcie_dev_t *dev, uint16_t reg, uint8_t val);
int      nami_pcie_cfg_write16(nami_pcie_dev_t *dev, uint16_t reg, uint16_t val);
int      nami_pcie_cfg_write32(nami_pcie_dev_t *dev, uint16_t reg, uint32_t val);
uint8_t  nami_pcie_find_cap(nami_pcie_dev_t *dev, uint8_t cap_id);
uint16_t nami_pcie_find_ext_cap(nami_pcie_dev_t *dev, uint16_t ext_cap_id);

int      nami_pcie_enable_device(nami_pcie_dev_t *dev);
void     nami_pcie_disable_device(nami_pcie_dev_t *dev);
int      nami_pcie_set_master(nami_pcie_dev_t *dev, bool enable);
int      nami_pcie_set_power_state(nami_pcie_dev_t *dev, uint32_t dstate);
int      nami_pcie_reset_device(nami_pcie_dev_t *dev);

int       nami_pcie_get_bar(const nami_pcie_dev_t *dev, uint8_t bar_idx, struct nami_pcie_bar *out);
uintptr_t nami_pcie_map_bar(nami_pcie_dev_t *dev, uint8_t bar_idx, uint32_t map_flags,
              uint64_t *size_out);
void      nami_pcie_unmap_bar(uintptr_t va, uint64_t size);

/* Legacy INTx interrupt support */
int  nami_pcie_intx_irq(nami_pcie_dev_t *dev, uint32_t *intid_out);
int  nami_pcie_intx_attach(nami_pcie_dev_t *dev, nami_pcie_irq_fn_t fn, void *arg);
int  nami_pcie_intx_detach(nami_pcie_dev_t *dev);

/* MSI / MSI-X interrupt support */
int      nami_pcie_alloc_msi(nami_pcie_dev_t *dev, uint32_t min_vecs, uint32_t max_vecs,
             uint32_t *count_out);
void     nami_pcie_free_msi(nami_pcie_dev_t *dev);
uint32_t nami_pcie_msi_count(const nami_pcie_dev_t *dev);
int      nami_pcie_msi_get_vector(const nami_pcie_dev_t *dev, uint32_t vec_idx,
             struct nami_pcie_msi_vector *out);
int      nami_pcie_msi_attach(nami_pcie_dev_t *dev, uint32_t vec_idx,
             nami_pcie_irq_fn_t fn, void *arg);
int      nami_pcie_msi_detach(nami_pcie_dev_t *dev, uint32_t vec_idx);
void     nami_pcie_msi_set_mask(nami_pcie_dev_t *dev, uint32_t vec_idx, bool masked);

/* DMA address translation (IOMMU hook or identity) */
int  nami_pcie_dma_map(nami_pcie_dev_t *dev, uint64_t phys_addr, size_t size,
         uint32_t flags, uint64_t *iova_out);
void nami_pcie_dma_unmap(nami_pcie_dev_t *dev, uint64_t iova, size_t size);

#ifndef KERNEL
void nami_pcie_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_PCIE_H_ */
