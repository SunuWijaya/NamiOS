/*
 * nami_pcie.c — Vendor-neutral PCIe root-complex & endpoint bus broker +
 * built-in `pci-host-ecam-generic` controller backend in core/ (SYS-50).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Cleanly no-ops (single log line, zero allocation, zero panic) when no
 * PCIe host bridge exists in FDT (e.g. Pixel 5 / SM7250).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"
#include "nami_sysctl.h"
#define NAMI_PCIE_LOG(...) printf(__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef NAMI_PCIE_HOST_LOG
#define NAMI_PCIE_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define NAMI_PCIE_LOG(...) ((void)0)
#endif
#endif

#include "nami_pcie.h"

#define NAMI_PCIE_MAX_RCS      8u
#define NAMI_PCIE_MAX_DEVS     64u
#define NAMI_PCIE_MAX_DRVS     32u
#define NAMI_PCIE_MAX_DEV_MSIS 32u

/* PCI Express FLR capability offsets */
#define PCI_EXP_DEVCAP         0x04u
#define PCI_EXP_DEVCAP_FLR     (1u << 28)
#define PCI_EXP_DEVCTL         0x08u
#define PCI_EXP_DEVCTL_FLR     (1u << 15)

/* PCI PM capability offsets */
#define PCI_PM_CTRL            0x04u
#define PCI_PM_CTRL_STATE_MASK 0x0003u

/* PCI MSI capability offsets & bits */
#define PCI_MSI_FLAGS          0x02u
#define PCI_MSI_FLAGS_ENABLE   (1u << 0)
#define PCI_MSI_FLAGS_QMASK    (7u << 1)
#define PCI_MSI_FLAGS_QSIZE    (7u << 4)
#define PCI_MSI_FLAGS_64BIT    (1u << 7)
#define PCI_MSI_ADDR_LO        0x04u
#define PCI_MSI_ADDR_HI        0x08u
#define PCI_MSI_DATA_32        0x08u
#define PCI_MSI_DATA_64        0x0Cu

/* PCI MSI-X capability offsets & bits */
#define PCI_MSIX_FLAGS         0x02u
#define PCI_MSIX_FLAGS_QSIZE   0x07FFu
#define PCI_MSIX_FLAGS_MASKALL (1u << 14)
#define PCI_MSIX_FLAGS_ENABLE  (1u << 15)
#define PCI_MSIX_TABLE         0x04u
#define PCI_MSIX_TABLE_BIR     0x00000007u
#define PCI_MSIX_TABLE_OFFSET  0xFFFFFFF8u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_pcie_lck_grp, "nami_pcie");
static LCK_MTX_DECLARE(nami_pcie_mtx, &nami_pcie_lck_grp);
#define PCIE_LOCK()   lck_mtx_lock(&nami_pcie_mtx)
#define PCIE_UNLOCK() lck_mtx_unlock(&nami_pcie_mtx)
#else
#define PCIE_LOCK()   ((void)0)
#define PCIE_UNLOCK() ((void)0)
#endif

struct nami_pcie_rc {
	bool                       used;
	const struct nami_pcie_rc_ops *ops;
	void                      *ctx;
	struct nami_pcie_rc_config cfg;
	uint64_t                   mmio32_cur;
	uint64_t                   mmio64_cur;
	uint64_t                   io_cur;
};

struct nami_pcie_dev {
	bool                         used;
	struct nami_pcie_rc         *rc;
	uint8_t                      bus;
	uint8_t                      devfn;
	uint8_t                      header_type;
	uint8_t                      revision;
	uint8_t                      irq_pin;
	uint16_t                     vendor_id;
	uint16_t                     device_id;
	uint16_t                     subvendor_id;
	uint16_t                     subdevice_id;
	uint32_t                     class_code;
	struct nami_pcie_bar         bars[NAMI_PCIE_MAX_BARS];
	const struct nami_pcie_driver *driver;
	void                        *drvdata;
	/* INTx state */
	bool                         intx_attached;
	uint32_t                     intx_intid;
	/* MSI / MSI-X state */
	uint32_t                     msi_count;
	bool                         msi_is_msix;
	bool                         msi_from_rc_ops;
	uint8_t                      msi_cap_off;
	uint32_t                     msi_its_dev_id;
	uintptr_t                    msix_tbl_va;
	uint64_t                     msix_tbl_size;
	struct nami_pcie_msi_vector  msi_vecs[NAMI_PCIE_MAX_DEV_MSIS];
	bool                         msi_attached[NAMI_PCIE_MAX_DEV_MSIS];
};

static struct nami_pcie_rc         g_rcs[NAMI_PCIE_MAX_RCS];
static uint32_t                    g_rc_count;
static struct nami_pcie_dev        g_devs[NAMI_PCIE_MAX_DEVS];
static uint32_t                    g_dev_count;
static const struct nami_pcie_driver *g_drvs[NAMI_PCIE_MAX_DRVS];
static uint32_t                    g_drv_count;

#ifdef KERNEL
static int g_pcie_dev_count_sysctl;
SYSCTL_INT(_nami_board, OID_AUTO, pcie_devices, CTLFLAG_RD | CTLFLAG_LOCKED,
    &g_pcie_dev_count_sysctl, 0, "Number of enumerated PCIe devices");
#endif

static uint64_t
align_up_u64(uint64_t val, uint64_t align)
{
	if (align <= 1ULL) {
		return val;
	}
	return (val + align - 1ULL) & ~(align - 1ULL);
}

static bool
pcie_id_is_sentinel(const struct nami_pcie_id *id)
{
	return id->vendor_id == 0u && id->device_id == 0u &&
	       id->subvendor_id == 0u && id->subdevice_id == 0u &&
	       id->class_code == 0u && id->class_mask == 0u;
}

static const struct nami_pcie_id *
pcie_match_device(const struct nami_pcie_driver *drv, const struct nami_pcie_dev *dev)
{
	if (drv == NULL || drv->id_table == NULL || dev == NULL) {
		return NULL;
	}
	for (const struct nami_pcie_id *id = drv->id_table; !pcie_id_is_sentinel(id); id++) {
		if (id->vendor_id != NAMI_PCIE_ANY_ID && id->vendor_id != dev->vendor_id) {
			continue;
		}
		if (id->device_id != NAMI_PCIE_ANY_ID && id->device_id != dev->device_id) {
			continue;
		}
		if (id->subvendor_id != 0u && id->subvendor_id != NAMI_PCIE_ANY_ID &&
		    id->subvendor_id != dev->subvendor_id) {
			continue;
		}
		if (id->subdevice_id != 0u && id->subdevice_id != NAMI_PCIE_ANY_ID &&
		    id->subdevice_id != dev->subdevice_id) {
			continue;
		}
		if (id->class_mask != 0u &&
		    ((dev->class_code ^ id->class_code) & id->class_mask) != 0u) {
			continue;
		}
		return id;
	}
	return NULL;
}

static uint64_t
pcie_translate_bar_pa(const struct nami_pcie_rc *rc, uint64_t bus_addr, uint32_t bar_flags)
{
	if (rc == NULL) {
		return bus_addr;
	}
	if ((bar_flags & NAMI_PCIE_BAR_IO) != 0u) {
		if (rc->cfg.io_size > 0u &&
		    bus_addr >= rc->cfg.io_bus_base &&
		    (bus_addr - rc->cfg.io_bus_base) < rc->cfg.io_size) {
			return rc->cfg.io_cpu_base + (bus_addr - rc->cfg.io_bus_base);
		}
		return bus_addr;
	}
	if ((bar_flags & NAMI_PCIE_BAR_MEM64) != 0u && rc->cfg.mmio64_size > 0u &&
	    bus_addr >= rc->cfg.mmio64_bus_base &&
	    (bus_addr - rc->cfg.mmio64_bus_base) < rc->cfg.mmio64_size) {
		return rc->cfg.mmio64_cpu_base + (bus_addr - rc->cfg.mmio64_bus_base);
	}
	if (rc->cfg.mmio32_size > 0u &&
	    bus_addr >= rc->cfg.mmio32_bus_base &&
	    (bus_addr - rc->cfg.mmio32_bus_base) < rc->cfg.mmio32_size) {
		return rc->cfg.mmio32_cpu_base + (bus_addr - rc->cfg.mmio32_bus_base);
	}
	return bus_addr;
}

static bool
pcie_alloc_bar_space(struct nami_pcie_rc *rc, uint64_t size, uint32_t bar_flags,
    uint64_t *bus_out, uint64_t *cpu_out)
{
	if (rc == NULL || size == 0u) {
		return false;
	}
	uint64_t align = size < 4096ULL ? 4096ULL : size;

	if ((bar_flags & NAMI_PCIE_BAR_IO) != 0u) {
		if (rc->cfg.io_size == 0u) {
			return false;
		}
		uint64_t a = align_up_u64(rc->io_cur, size < 16ULL ? 16ULL : size);
		if (a < rc->cfg.io_bus_base ||
		    (a - rc->cfg.io_bus_base) + size > rc->cfg.io_size) {
			return false;
		}
		rc->io_cur = a + size;
		*bus_out = a;
		*cpu_out = rc->cfg.io_cpu_base + (a - rc->cfg.io_bus_base);
		return true;
	}

	if ((bar_flags & NAMI_PCIE_BAR_MEM64) != 0u && rc->cfg.mmio64_size > 0u) {
		uint64_t a = align_up_u64(rc->mmio64_cur, align);
		if (a >= rc->cfg.mmio64_bus_base &&
		    (a - rc->cfg.mmio64_bus_base) + size <= rc->cfg.mmio64_size) {
			rc->mmio64_cur = a + size;
			*bus_out = a;
			*cpu_out = rc->cfg.mmio64_cpu_base + (a - rc->cfg.mmio64_bus_base);
			return true;
		}
	}

	if (rc->cfg.mmio32_size > 0u) {
		uint64_t a = align_up_u64(rc->mmio32_cur, align);
		if (a >= rc->cfg.mmio32_bus_base &&
		    (a - rc->cfg.mmio32_bus_base) + size <= rc->cfg.mmio32_size) {
			rc->mmio32_cur = a + size;
			*bus_out = a;
			*cpu_out = rc->cfg.mmio32_cpu_base + (a - rc->cfg.mmio32_bus_base);
			return true;
		}
	}
	return false;
}

static void
pcie_probe_bars(struct nami_pcie_dev *dev)
{
	if ((dev->header_type & 0x7Fu) != 0u) {
		return; /* Only Type 0 endpoints have 6 BARs */
	}
	uint16_t orig_cmd = 0;
	if (nami_pcie_cfg_read16(dev, NAMI_PCI_COMMAND, &orig_cmd) != 0) {
		return;
	}
	uint16_t quiet_cmd = (uint16_t)(orig_cmd & ~(NAMI_PCI_CMD_IO | NAMI_PCI_CMD_MEMORY));
	if (quiet_cmd != orig_cmd) {
		(void)nami_pcie_cfg_write16(dev, NAMI_PCI_COMMAND, quiet_cmd);
	}

	for (uint8_t i = 0u; i < NAMI_PCIE_MAX_BARS; i++) {
		uint16_t reg = (uint16_t)(NAMI_PCI_BAR0 + 4u * i);
		uint32_t orig = 0, mask = 0;
		if (nami_pcie_cfg_read32(dev, reg, &orig) != 0) {
			break;
		}
		(void)nami_pcie_cfg_write32(dev, reg, 0xFFFFFFFFu);
		if (nami_pcie_cfg_read32(dev, reg, &mask) != 0) {
			(void)nami_pcie_cfg_write32(dev, reg, orig);
			break;
		}
		(void)nami_pcie_cfg_write32(dev, reg, orig);

		if (mask == 0u || mask == 0xFFFFFFFFu) {
			continue;
		}

		struct nami_pcie_bar *b = &dev->bars[i];
		if ((orig & 1u) != 0u) {
			uint32_t sz_mask = mask & ~0x3u;
			if (sz_mask == 0u) {
				continue;
			}
			b->flags = NAMI_PCIE_BAR_IO;
			b->size = (uint64_t)(~sz_mask + 1u);
			b->bus_addr = (uint64_t)(orig & ~0x3u);
			if (b->bus_addr == 0u) {
				uint64_t ba = 0, pa = 0;
				if (pcie_alloc_bar_space(dev->rc, b->size, b->flags, &ba, &pa)) {
					b->bus_addr = ba;
					b->cpu_pa = pa;
					(void)nami_pcie_cfg_write32(dev, reg, (uint32_t)ba | 1u);
				}
			} else {
				b->cpu_pa = pcie_translate_bar_pa(dev->rc, b->bus_addr, b->flags);
			}
			continue;
		}

		uint32_t mem_type = (orig >> 1) & 3u;
		uint32_t flags = ((orig & (1u << 3)) != 0u) ? NAMI_PCIE_BAR_PREFETCH : 0u;
		if (mem_type == 2u && (i + 1u) < NAMI_PCIE_MAX_BARS) {
			flags |= NAMI_PCIE_BAR_MEM64;
			uint16_t reg_hi = (uint16_t)(NAMI_PCI_BAR0 + 4u * (i + 1u));
			uint32_t orig_hi = 0, mask_hi = 0;
			(void)nami_pcie_cfg_read32(dev, reg_hi, &orig_hi);
			(void)nami_pcie_cfg_write32(dev, reg_hi, 0xFFFFFFFFu);
			(void)nami_pcie_cfg_read32(dev, reg_hi, &mask_hi);
			(void)nami_pcie_cfg_write32(dev, reg_hi, orig_hi);

			uint64_t mask64 = ((uint64_t)mask_hi << 32) | (uint64_t)(mask & ~0xFu);
			if (mask64 != 0ULL) {
				b->flags = flags;
				b->size = (~mask64) + 1ULL;
				b->bus_addr = ((uint64_t)orig_hi << 32) | (uint64_t)(orig & ~0xFu);
				if (b->bus_addr == 0ULL) {
					uint64_t ba = 0, pa = 0;
					if (pcie_alloc_bar_space(dev->rc, b->size, b->flags, &ba, &pa)) {
						b->bus_addr = ba;
						b->cpu_pa = pa;
						(void)nami_pcie_cfg_write32(dev, reg,
						    (uint32_t)(ba & 0xFFFFFFF0ULL) | (orig & 0xFu));
						(void)nami_pcie_cfg_write32(dev, reg_hi, (uint32_t)(ba >> 32));
					}
				} else {
					b->cpu_pa = pcie_translate_bar_pa(dev->rc, b->bus_addr, b->flags);
				}
			}
			i++; /* 64-bit BAR consumes next BAR register */
		} else {
			uint32_t sz_mask = mask & ~0xFu;
			if (sz_mask == 0u) {
				continue;
			}
			b->flags = flags;
			b->size = (uint64_t)(~sz_mask + 1u);
			b->bus_addr = (uint64_t)(orig & ~0xFu);
			if (b->bus_addr == 0ULL) {
				uint64_t ba = 0, pa = 0;
				if (pcie_alloc_bar_space(dev->rc, b->size, b->flags, &ba, &pa)) {
					b->bus_addr = ba;
					b->cpu_pa = pa;
					(void)nami_pcie_cfg_write32(dev, reg,
					    (uint32_t)(ba & 0xFFFFFFF0ULL) | (orig & 0xFu));
				}
			} else {
				b->cpu_pa = pcie_translate_bar_pa(dev->rc, b->bus_addr, b->flags);
			}
		}
	}

	if (quiet_cmd != orig_cmd) {
		(void)nami_pcie_cfg_write16(dev, NAMI_PCI_COMMAND, orig_cmd);
	}
}

static void
pcie_try_bind_dev(struct nami_pcie_dev *dev)
{
	if (dev == NULL || !dev->used || dev->driver != NULL) {
		return;
	}
	const struct nami_pcie_driver *drvs[NAMI_PCIE_MAX_DRVS];
	uint32_t ndrv = 0;

	PCIE_LOCK();
	ndrv = g_drv_count;
	for (uint32_t i = 0; i < ndrv; i++) {
		drvs[i] = g_drvs[i];
	}
	PCIE_UNLOCK();

	for (uint32_t i = 0; i < ndrv; i++) {
		if (drvs[i] == NULL || drvs[i]->probe == NULL) {
			continue;
		}
		const struct nami_pcie_id *match = pcie_match_device(drvs[i], dev);
		if (match == NULL) {
			continue;
		}
		PCIE_LOCK();
		if (dev->driver != NULL) {
			PCIE_UNLOCK();
			return;
		}
		dev->driver = drvs[i];
		PCIE_UNLOCK();

		int rc = drvs[i]->probe(dev, match);
		if (rc == 0) {
			NAMI_PCIE_LOG("NAMI PCIE: %04x:%02x:%02x.%u (%04x:%04x) bound to '%s'\n",
			    dev->rc->cfg.domain, dev->bus, NAMI_PCI_SLOT(dev->devfn),
			    NAMI_PCI_FUNC(dev->devfn), dev->vendor_id, dev->device_id,
			    drvs[i]->name ? drvs[i]->name : "?");
			return;
		}
		PCIE_LOCK();
		dev->driver = NULL;
		dev->drvdata = NULL;
		PCIE_UNLOCK();
	}
}

static void
pcie_scan_bus(struct nami_pcie_rc *rc, uint8_t bus)
{
	if (rc == NULL || rc->ops == NULL) {
		return;
	}
	if (rc->ops->link_up != NULL && !rc->ops->link_up(rc->ctx)) {
		NAMI_PCIE_LOG("NAMI PCIE: controller '%s' domain=%u link down\n",
		    rc->ops->name ? rc->ops->name : "?", rc->cfg.domain);
		return;
	}

	for (uint8_t slot = 0u; slot < 32u; slot++) {
		uint8_t max_func = 1u;
		for (uint8_t func = 0u; func < max_func; func++) {
			uint8_t devfn = NAMI_PCI_DEVFN(slot, func);
			uint32_t id_reg = 0;
			if (rc->ops->cfg_read(rc->ctx, bus, devfn, NAMI_PCI_VENDOR_ID, 4u, &id_reg) != 0) {
				break;
			}
			uint16_t vid = (uint16_t)(id_reg & 0xFFFFu);
			uint16_t did = (uint16_t)(id_reg >> 16);
			if (vid == 0xFFFFu || vid == 0x0000u) {
				if (func == 0u) {
					break;
				}
				continue;
			}

			uint32_t hdr_val = 0;
			(void)rc->ops->cfg_read(rc->ctx, bus, devfn, NAMI_PCI_HEADER_TYPE, 1u, &hdr_val);
			if (func == 0u && (hdr_val & 0x80u) != 0u) {
				max_func = 8u;
			}

			/* Skip already-recorded BDF on rescan */
			if (nami_pcie_find_bdf(rc->cfg.domain, bus, devfn) != NULL) {
				continue;
			}

			PCIE_LOCK();
			if (g_dev_count >= NAMI_PCIE_MAX_DEVS) {
				PCIE_UNLOCK();
				return;
			}
			struct nami_pcie_dev *dev = &g_devs[g_dev_count++];
			memset(dev, 0, sizeof(*dev));
			dev->used = true;
			dev->rc = rc;
			dev->bus = bus;
			dev->devfn = devfn;
			dev->vendor_id = vid;
			dev->device_id = did;
			dev->header_type = (uint8_t)(hdr_val & 0xFFu);

			uint32_t cls_rev = 0;
			if (rc->ops->cfg_read(rc->ctx, bus, devfn, NAMI_PCI_REVISION_ID, 4u, &cls_rev) == 0) {
				dev->revision = (uint8_t)(cls_rev & 0xFFu);
				dev->class_code = cls_rev >> 8;
			}
			if ((dev->header_type & 0x7Fu) == 0u) {
				uint32_t sub = 0;
				if (rc->ops->cfg_read(rc->ctx, bus, devfn, NAMI_PCI_SUBSYS_VENDOR_ID, 4u, &sub) == 0) {
					dev->subvendor_id = (uint16_t)(sub & 0xFFFFu);
					dev->subdevice_id = (uint16_t)(sub >> 16);
				}
			}
			uint32_t pin = 0;
			if (rc->ops->cfg_read(rc->ctx, bus, devfn, NAMI_PCI_IRQ_PIN, 1u, &pin) == 0) {
				dev->irq_pin = (uint8_t)(pin & 0xFFu);
			}
#ifdef KERNEL
			g_pcie_dev_count_sysctl = (int)g_dev_count;
#endif
			PCIE_UNLOCK();

			pcie_probe_bars(dev);

			NAMI_PCIE_LOG("NAMI PCIE: found %04x:%02x:%02x.%u id=%04x:%04x class=%06x bar0=%#llx(%#llx)\n",
			    rc->cfg.domain, bus, slot, func, vid, did, dev->class_code,
			    (unsigned long long)dev->bars[0].cpu_pa,
			    (unsigned long long)dev->bars[0].size);

			pcie_try_bind_dev(dev);
		}
	}
}

int
nami_pcie_register_controller(const struct nami_pcie_rc_ops *ops, void *ctx,
    const struct nami_pcie_rc_config *cfg, nami_pcie_rc_t **rc_out)
{
	if (!NAMI_ABI_CHECK("nami_pcie_rc_ops", ops, NAMI_PCIE_RC_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->cfg_read == NULL || ops->cfg_write == NULL || cfg == NULL) {
		return EINVAL;
	}

	PCIE_LOCK();
	for (uint32_t i = 0; i < g_rc_count; i++) {
		if (g_rcs[i].used && g_rcs[i].cfg.domain == cfg->domain) {
			PCIE_UNLOCK();
			return EEXIST;
		}
	}
	if (g_rc_count >= NAMI_PCIE_MAX_RCS) {
		PCIE_UNLOCK();
		return ENOSPC;
	}
	struct nami_pcie_rc *rc = &g_rcs[g_rc_count++];
	memset(rc, 0, sizeof(*rc));
	rc->used = true;
	rc->ops = ops;
	rc->ctx = ctx;
	rc->cfg = *cfg;
	rc->mmio32_cur = cfg->mmio32_bus_base;
	rc->mmio64_cur = cfg->mmio64_bus_base;
	rc->io_cur = cfg->io_bus_base;
	PCIE_UNLOCK();

	if (rc_out != NULL) {
		*rc_out = rc;
	}
	NAMI_PCIE_LOG("NAMI PCIE: registered RC '%s' domain=%u bus=[%u..%u] coherent=%u\n",
	    ops->name ? ops->name : "?", cfg->domain, cfg->bus_start, cfg->bus_end,
	    cfg->dma_coherent ? 1u : 0u);

	/* Enumerate root bus (bus_start) immediately */
	pcie_scan_bus(rc, cfg->bus_start);
	return 0;
}

int
nami_pcie_rescan_controller(nami_pcie_rc_t *rc)
{
	if (rc == NULL || !rc->used) {
		return EINVAL;
	}
	pcie_scan_bus(rc, rc->cfg.bus_start);
	return 0;
}

uint32_t
nami_pcie_rc_count(void)
{
	return g_rc_count;
}

nami_pcie_rc_t *
nami_pcie_rc_find_by_domain(uint16_t domain)
{
	for (uint32_t i = 0; i < g_rc_count; i++) {
		if (g_rcs[i].used && g_rcs[i].cfg.domain == domain) {
			return &g_rcs[i];
		}
	}
	return NULL;
}

int
nami_pcie_register_driver(const struct nami_pcie_driver *drv)
{
	if (!NAMI_ABI_CHECK("nami_pcie_driver", drv, NAMI_PCIE_DRIVER_ABI_VERSION)) {
		return EINVAL;
	}
	if (drv->id_table == NULL || drv->probe == NULL) {
		return EINVAL;
	}

	PCIE_LOCK();
	for (uint32_t i = 0; i < g_drv_count; i++) {
		if (g_drvs[i] == drv) {
			PCIE_UNLOCK();
			return 0;
		}
	}
	if (g_drv_count >= NAMI_PCIE_MAX_DRVS) {
		PCIE_UNLOCK();
		return ENOSPC;
	}
	g_drvs[g_drv_count++] = drv;
	uint32_t ndevs = g_dev_count;
	PCIE_UNLOCK();

	NAMI_PCIE_LOG("NAMI PCIE: registered driver '%s'\n", drv->name ? drv->name : "?");

	for (uint32_t i = 0; i < ndevs; i++) {
		pcie_try_bind_dev(&g_devs[i]);
	}
	return 0;
}

void
nami_pcie_unregister_driver(const struct nami_pcie_driver *drv)
{
	if (drv == NULL) {
		return;
	}
	for (uint32_t i = 0; i < g_dev_count; i++) {
		if (g_devs[i].used && g_devs[i].driver == drv) {
			if (drv->remove != NULL) {
				drv->remove(&g_devs[i]);
			}
			PCIE_LOCK();
			g_devs[i].driver = NULL;
			g_devs[i].drvdata = NULL;
			PCIE_UNLOCK();
		}
	}
	PCIE_LOCK();
	for (uint32_t i = 0; i < g_drv_count; i++) {
		if (g_drvs[i] == drv) {
			for (uint32_t j = i + 1u; j < g_drv_count; j++) {
				g_drvs[j - 1u] = g_drvs[j];
			}
			g_drv_count--;
			break;
		}
	}
	PCIE_UNLOCK();
}

/* ==========================================================================
 * Endpoint query & config-space helpers
 * ========================================================================== */

uint32_t
nami_pcie_device_count(void)
{
	return g_dev_count;
}

nami_pcie_dev_t *
nami_pcie_get_device(uint32_t index)
{
	if (index >= g_dev_count || !g_devs[index].used) {
		return NULL;
	}
	return &g_devs[index];
}

nami_pcie_dev_t *
nami_pcie_find_device(uint16_t vendor_id, uint16_t device_id, nami_pcie_dev_t *from)
{
	uint32_t start = 0u;
	if (from != NULL) {
		for (uint32_t i = 0; i < g_dev_count; i++) {
			if (&g_devs[i] == from) {
				start = i + 1u;
				break;
			}
		}
	}
	for (uint32_t i = start; i < g_dev_count; i++) {
		if (!g_devs[i].used) {
			continue;
		}
		if (vendor_id != NAMI_PCIE_ANY_ID && g_devs[i].vendor_id != vendor_id) {
			continue;
		}
		if (device_id != NAMI_PCIE_ANY_ID && g_devs[i].device_id != device_id) {
			continue;
		}
		return &g_devs[i];
	}
	return NULL;
}

nami_pcie_dev_t *
nami_pcie_find_bdf(uint16_t domain, uint8_t bus, uint8_t devfn)
{
	for (uint32_t i = 0; i < g_dev_count; i++) {
		if (g_devs[i].used && g_devs[i].rc != NULL &&
		    g_devs[i].rc->cfg.domain == domain &&
		    g_devs[i].bus == bus && g_devs[i].devfn == devfn) {
			return &g_devs[i];
		}
	}
	return NULL;
}

uint16_t nami_pcie_dev_domain(const nami_pcie_dev_t *d) { return (d && d->rc) ? d->rc->cfg.domain : 0u; }
uint8_t  nami_pcie_dev_bus(const nami_pcie_dev_t *d) { return d ? d->bus : 0u; }
uint8_t  nami_pcie_dev_slot(const nami_pcie_dev_t *d) { return d ? NAMI_PCI_SLOT(d->devfn) : 0u; }
uint8_t  nami_pcie_dev_func(const nami_pcie_dev_t *d) { return d ? NAMI_PCI_FUNC(d->devfn) : 0u; }
uint8_t  nami_pcie_dev_devfn(const nami_pcie_dev_t *d) { return d ? d->devfn : 0u; }
uint16_t nami_pcie_dev_vendor_id(const nami_pcie_dev_t *d) { return d ? d->vendor_id : 0xFFFFu; }
uint16_t nami_pcie_dev_device_id(const nami_pcie_dev_t *d) { return d ? d->device_id : 0xFFFFu; }
uint16_t nami_pcie_dev_subvendor_id(const nami_pcie_dev_t *d) { return d ? d->subvendor_id : 0u; }
uint16_t nami_pcie_dev_subdevice_id(const nami_pcie_dev_t *d) { return d ? d->subdevice_id : 0u; }
uint32_t nami_pcie_dev_class(const nami_pcie_dev_t *d) { return d ? d->class_code : 0u; }
uint8_t  nami_pcie_dev_revision(const nami_pcie_dev_t *d) { return d ? d->revision : 0u; }
uint8_t  nami_pcie_dev_irq_pin(const nami_pcie_dev_t *d) { return d ? d->irq_pin : 0u; }
bool     nami_pcie_dev_is_dma_coherent(const nami_pcie_dev_t *d) { return (d && d->rc) ? d->rc->cfg.dma_coherent : false; }
void     nami_pcie_dev_set_drvdata(nami_pcie_dev_t *d, void *data) { if (d) d->drvdata = data; }
void    *nami_pcie_dev_get_drvdata(const nami_pcie_dev_t *d) { return d ? d->drvdata : NULL; }

int
nami_pcie_cfg_read8(nami_pcie_dev_t *dev, uint16_t reg, uint8_t *val)
{
	if (dev == NULL || dev->rc == NULL || dev->rc->ops == NULL || val == NULL || reg >= 4096u) {
		return EINVAL;
	}
	uint32_t v = 0;
	int rc = dev->rc->ops->cfg_read(dev->rc->ctx, dev->bus, dev->devfn, reg, 1u, &v);
	if (rc == 0) {
		*val = (uint8_t)(v & 0xFFu);
	}
	return rc;
}

int
nami_pcie_cfg_read16(nami_pcie_dev_t *dev, uint16_t reg, uint16_t *val)
{
	if (dev == NULL || dev->rc == NULL || dev->rc->ops == NULL || val == NULL ||
	    reg >= 4096u || (reg & 1u) != 0u) {
		return EINVAL;
	}
	uint32_t v = 0;
	int rc = dev->rc->ops->cfg_read(dev->rc->ctx, dev->bus, dev->devfn, reg, 2u, &v);
	if (rc == 0) {
		*val = (uint16_t)(v & 0xFFFFu);
	}
	return rc;
}

int
nami_pcie_cfg_read32(nami_pcie_dev_t *dev, uint16_t reg, uint32_t *val)
{
	if (dev == NULL || dev->rc == NULL || dev->rc->ops == NULL || val == NULL ||
	    reg >= 4096u || (reg & 3u) != 0u) {
		return EINVAL;
	}
	return dev->rc->ops->cfg_read(dev->rc->ctx, dev->bus, dev->devfn, reg, 4u, val);
}

int
nami_pcie_cfg_write8(nami_pcie_dev_t *dev, uint16_t reg, uint8_t val)
{
	if (dev == NULL || dev->rc == NULL || dev->rc->ops == NULL || reg >= 4096u) {
		return EINVAL;
	}
	return dev->rc->ops->cfg_write(dev->rc->ctx, dev->bus, dev->devfn, reg, 1u, val);
}

int
nami_pcie_cfg_write16(nami_pcie_dev_t *dev, uint16_t reg, uint16_t val)
{
	if (dev == NULL || dev->rc == NULL || dev->rc->ops == NULL ||
	    reg >= 4096u || (reg & 1u) != 0u) {
		return EINVAL;
	}
	return dev->rc->ops->cfg_write(dev->rc->ctx, dev->bus, dev->devfn, reg, 2u, val);
}

int
nami_pcie_cfg_write32(nami_pcie_dev_t *dev, uint16_t reg, uint32_t val)
{
	if (dev == NULL || dev->rc == NULL || dev->rc->ops == NULL ||
	    reg >= 4096u || (reg & 3u) != 0u) {
		return EINVAL;
	}
	return dev->rc->ops->cfg_write(dev->rc->ctx, dev->bus, dev->devfn, reg, 4u, val);
}

uint8_t
nami_pcie_find_cap(nami_pcie_dev_t *dev, uint8_t cap_id)
{
	if (dev == NULL) {
		return 0u;
	}
	uint16_t status = 0;
	if (nami_pcie_cfg_read16(dev, NAMI_PCI_STATUS, &status) != 0 ||
	    (status & NAMI_PCI_STATUS_CAP_LIST) == 0u) {
		return 0u;
	}
	uint8_t ptr = 0;
	if (nami_pcie_cfg_read8(dev, NAMI_PCI_CAP_PTR, &ptr) != 0) {
		return 0u;
	}
	ptr &= 0xFCu;
	for (uint32_t ttl = 0; ttl < 48u && ptr >= 0x40u; ttl++) {
		uint16_t hdr = 0;
		if (nami_pcie_cfg_read16(dev, ptr, &hdr) != 0) {
			break;
		}
		uint8_t id = (uint8_t)(hdr & 0xFFu);
		if (id == cap_id) {
			return ptr;
		}
		ptr = (uint8_t)((hdr >> 8) & 0xFCu);
	}
	return 0u;
}

uint16_t
nami_pcie_find_ext_cap(nami_pcie_dev_t *dev, uint16_t ext_cap_id)
{
	if (dev == NULL) {
		return 0u;
	}
	uint16_t pos = 0x100u;
	for (uint32_t ttl = 0; ttl < 96u && pos >= 0x100u && pos <= 0xFFCu; ttl++) {
		uint32_t hdr = 0;
		if (nami_pcie_cfg_read32(dev, pos, &hdr) != 0 || hdr == 0u || hdr == 0xFFFFFFFFu) {
			break;
		}
		if ((uint16_t)(hdr & 0xFFFFu) == ext_cap_id) {
			return pos;
		}
		uint16_t next = (uint16_t)((hdr >> 20) & 0xFFCu);
		if (next == 0u || next == pos) {
			break;
		}
		pos = next;
	}
	return 0u;
}

/* ==========================================================================
 * Enable / Bus-Master / Power / Reset / BAR mapping
 * ========================================================================== */

int
nami_pcie_enable_device(nami_pcie_dev_t *dev)
{
	if (dev == NULL) {
		return EINVAL;
	}
	uint16_t cmd = 0;
	int rc = nami_pcie_cfg_read16(dev, NAMI_PCI_COMMAND, &cmd);
	if (rc != 0) {
		return rc;
	}
	bool need_io = false, need_mem = false;
	for (uint8_t i = 0; i < NAMI_PCIE_MAX_BARS; i++) {
		if (dev->bars[i].size > 0u) {
			if ((dev->bars[i].flags & NAMI_PCIE_BAR_IO) != 0u) {
				need_io = true;
			} else {
				need_mem = true;
			}
		}
	}
	if (need_io) {
		cmd |= NAMI_PCI_CMD_IO;
	}
	if (need_mem) {
		cmd |= NAMI_PCI_CMD_MEMORY;
	}
	return nami_pcie_cfg_write16(dev, NAMI_PCI_COMMAND, cmd);
}

void
nami_pcie_disable_device(nami_pcie_dev_t *dev)
{
	if (dev == NULL) {
		return;
	}
	uint16_t cmd = 0;
	if (nami_pcie_cfg_read16(dev, NAMI_PCI_COMMAND, &cmd) == 0) {
		cmd &= (uint16_t)~(NAMI_PCI_CMD_IO | NAMI_PCI_CMD_MEMORY | NAMI_PCI_CMD_MASTER);
		(void)nami_pcie_cfg_write16(dev, NAMI_PCI_COMMAND, cmd);
	}
}

int
nami_pcie_set_master(nami_pcie_dev_t *dev, bool enable)
{
	if (dev == NULL) {
		return EINVAL;
	}
	uint16_t cmd = 0;
	int rc = nami_pcie_cfg_read16(dev, NAMI_PCI_COMMAND, &cmd);
	if (rc != 0) {
		return rc;
	}
	if (enable) {
		cmd |= NAMI_PCI_CMD_MASTER;
	} else {
		cmd &= (uint16_t)~NAMI_PCI_CMD_MASTER;
	}
	return nami_pcie_cfg_write16(dev, NAMI_PCI_COMMAND, cmd);
}

int
nami_pcie_set_power_state(nami_pcie_dev_t *dev, uint32_t dstate)
{
	if (dev == NULL || dev->rc == NULL || dstate > NAMI_PCI_D3HOT) {
		return EINVAL;
	}
	if (dev->rc->ops->set_power_state != NULL) {
		return dev->rc->ops->set_power_state(dev->rc->ctx, dev->bus, dev->devfn, dstate);
	}
	uint8_t pm = nami_pcie_find_cap(dev, NAMI_PCI_CAP_ID_PM);
	if (pm == 0u) {
		return ENOTSUP;
	}
	uint16_t pmcsr = 0;
	int rc = nami_pcie_cfg_read16(dev, (uint16_t)(pm + PCI_PM_CTRL), &pmcsr);
	if (rc != 0) {
		return rc;
	}
	pmcsr = (uint16_t)((pmcsr & ~PCI_PM_CTRL_STATE_MASK) | (dstate & PCI_PM_CTRL_STATE_MASK));
	return nami_pcie_cfg_write16(dev, (uint16_t)(pm + PCI_PM_CTRL), pmcsr);
}

int
nami_pcie_reset_device(nami_pcie_dev_t *dev)
{
	if (dev == NULL || dev->rc == NULL) {
		return EINVAL;
	}
	if (dev->rc->ops->reset != NULL) {
		return dev->rc->ops->reset(dev->rc->ctx, dev->bus, dev->devfn);
	}
	uint8_t exp = nami_pcie_find_cap(dev, NAMI_PCI_CAP_ID_EXP);
	if (exp == 0u) {
		return ENOTSUP;
	}
	uint32_t devcap = 0;
	if (nami_pcie_cfg_read32(dev, (uint16_t)(exp + PCI_EXP_DEVCAP), &devcap) != 0 ||
	    (devcap & PCI_EXP_DEVCAP_FLR) == 0u) {
		return ENOTSUP;
	}
	uint16_t devctl = 0;
	int rc = nami_pcie_cfg_read16(dev, (uint16_t)(exp + PCI_EXP_DEVCTL), &devctl);
	if (rc != 0) {
		return rc;
	}
	return nami_pcie_cfg_write16(dev, (uint16_t)(exp + PCI_EXP_DEVCTL),
	    (uint16_t)(devctl | PCI_EXP_DEVCTL_FLR));
}

int
nami_pcie_get_bar(const nami_pcie_dev_t *dev, uint8_t bar_idx, struct nami_pcie_bar *out)
{
	if (dev == NULL || out == NULL || bar_idx >= NAMI_PCIE_MAX_BARS) {
		return EINVAL;
	}
	*out = dev->bars[bar_idx];
	return (dev->bars[bar_idx].size > 0u) ? 0 : ENOENT;
}

uintptr_t
nami_pcie_map_bar(nami_pcie_dev_t *dev, uint8_t bar_idx, uint32_t map_flags, uint64_t *size_out)
{
	if (dev == NULL || bar_idx >= NAMI_PCIE_MAX_BARS) {
		return 0u;
	}
	const struct nami_pcie_bar *b = &dev->bars[bar_idx];
	if (b->size == 0u || b->cpu_pa == 0u) {
		return 0u;
	}
	if (size_out != NULL) {
		*size_out = b->size;
	}
#ifdef KERNEL
	return (uintptr_t)nami_kpi_io_map(b->cpu_pa, (vm_size_t)b->size, map_flags);
#else
	(void)map_flags;
	return (uintptr_t)b->cpu_pa;
#endif
}

void
nami_pcie_unmap_bar(uintptr_t va, uint64_t size)
{
	if (va == 0u || size == 0u) {
		return;
	}
#ifdef KERNEL
	nami_kpi_io_unmap((vm_offset_t)va, (vm_size_t)size);
#endif
}

/* ==========================================================================
 * INTx and MSI / MSI-X interrupts
 * ========================================================================== */

int
nami_pcie_intx_irq(nami_pcie_dev_t *dev, uint32_t *intid_out)
{
	if (dev == NULL || dev->rc == NULL || intid_out == NULL) {
		return EINVAL;
	}
	if (dev->irq_pin == 0u || dev->irq_pin > 4u) {
		return ENOENT;
	}
	if (dev->rc->ops->map_irq == NULL) {
		return ENOTSUP;
	}
	return dev->rc->ops->map_irq(dev->rc->ctx, dev->bus, dev->devfn, dev->irq_pin, intid_out);
}

int
nami_pcie_intx_attach(nami_pcie_dev_t *dev, nami_pcie_irq_fn_t fn, void *arg)
{
	if (dev == NULL || fn == NULL) {
		return EINVAL;
	}
	uint32_t intid = 0;
	int rc = nami_pcie_intx_irq(dev, &intid);
	if (rc != 0) {
		return rc;
	}
#ifdef KERNEL
	rc = nami_kpi_irq_attach(intid, NAMI_IRQ_LEVEL_HIGH, fn, arg);
	if (rc != 0) {
		return rc < 0 ? -rc : rc;
	}
#else
	(void)arg;
#endif
	dev->intx_intid = intid;
	dev->intx_attached = true;
	return 0;
}

int
nami_pcie_intx_detach(nami_pcie_dev_t *dev)
{
	if (dev == NULL || !dev->intx_attached) {
		return EINVAL;
	}
#ifdef KERNEL
	int rc = nami_kpi_irq_detach(dev->intx_intid);
	if (rc != 0) {
		return rc < 0 ? -rc : rc;
	}
#endif
	dev->intx_attached = false;
	dev->intx_intid = 0u;
	return 0;
}

#ifdef KERNEL
static uint32_t
pcie_resolve_its_dev_id(const struct nami_pcie_dev *dev, uint32_t *its_phandle_out)
{
	uint32_t rid = NAMI_PCI_RID(dev->bus, dev->devfn);
	const struct nami_pcie_rc_config *c = &dev->rc->cfg;
	uint32_t mask = c->msi_rid_mask ? c->msi_rid_mask : 0xFFFFu;
	uint32_t mrid = rid & mask;
	if (its_phandle_out != NULL) {
		*its_phandle_out = c->its_phandle;
	}
	if (c->msi_id_len > 0u && mrid >= c->msi_rid_base &&
	    (mrid - c->msi_rid_base) < c->msi_id_len) {
		return c->msi_id_base + (mrid - c->msi_rid_base);
	}
	return mrid;
}
#endif

static int
pcie_alloc_msi_vectors_backend(struct nami_pcie_dev *dev, uint32_t count,
    struct nami_pcie_msi_vector *vecs, bool *from_rc_out)
{
	if (dev->rc->ops->alloc_msi != NULL) {
		int rc = dev->rc->ops->alloc_msi(dev->rc->ctx, dev->bus, dev->devfn, count, vecs);
		if (rc == 0) {
			*from_rc_out = true;
		}
		return rc;
	}
#ifdef KERNEL
	if (!nami_kpi_its_available()) {
		return ENODEV;
	}
	uint32_t its_phandle = 0;
	uint32_t dev_id = pcie_resolve_its_dev_id(dev, &its_phandle);
	struct nami_msi_msg msgs[NAMI_PCIE_MAX_DEV_MSIS];
	int rc = nami_kpi_its_alloc_msi(its_phandle, dev_id, count, msgs);
	if (rc != 0) {
		return rc < 0 ? -rc : rc;
	}
	for (uint32_t i = 0; i < count; i++) {
		vecs[i].doorbell_pa = msgs[i].doorbell_pa;
		vecs[i].data = msgs[i].data;
		vecs[i].intid = msgs[i].intid;
		vecs[i].index = (uint16_t)i;
		vecs[i].flags = 0u;
	}
	dev->msi_its_dev_id = dev_id;
	*from_rc_out = false;
	return 0;
#else
	(void)count;
	(void)vecs;
	(void)from_rc_out;
	return ENODEV;
#endif
}

static void
pcie_free_msi_vectors_backend(struct nami_pcie_dev *dev)
{
	if (dev->msi_count == 0u) {
		return;
	}
	if (dev->msi_from_rc_ops) {
		if (dev->rc->ops->free_msi != NULL) {
			dev->rc->ops->free_msi(dev->rc->ctx, dev->bus, dev->devfn,
			    dev->msi_count, dev->msi_vecs);
		}
		return;
	}
#ifdef KERNEL
	struct nami_msi_msg msgs[NAMI_PCIE_MAX_DEV_MSIS];
	for (uint32_t i = 0; i < dev->msi_count; i++) {
		msgs[i].doorbell_pa = dev->msi_vecs[i].doorbell_pa;
		msgs[i].data = dev->msi_vecs[i].data;
		msgs[i].intid = dev->msi_vecs[i].intid;
	}
	nami_kpi_its_free_msi(dev->rc->cfg.its_phandle, dev->msi_its_dev_id, dev->msi_count, msgs);
#endif
}

int
nami_pcie_alloc_msi(nami_pcie_dev_t *dev, uint32_t min_vecs, uint32_t max_vecs, uint32_t *count_out)
{
	if (dev == NULL || dev->rc == NULL || min_vecs == 0u || max_vecs < min_vecs) {
		return EINVAL;
	}
	if (dev->msi_count > 0u) {
		return EBUSY;
	}
	if (max_vecs > NAMI_PCIE_MAX_DEV_MSIS) {
		max_vecs = NAMI_PCIE_MAX_DEV_MSIS;
	}

	/* Try MSI-X first if present and table BAR is mapped/mappable */
	uint8_t msix_cap = nami_pcie_find_cap(dev, NAMI_PCI_CAP_ID_MSIX);
	if (msix_cap != 0u) {
		uint16_t ctl = 0;
		uint32_t tbl_reg = 0;
		if (nami_pcie_cfg_read16(dev, (uint16_t)(msix_cap + PCI_MSIX_FLAGS), &ctl) == 0 &&
		    nami_pcie_cfg_read32(dev, (uint16_t)(msix_cap + PCI_MSIX_TABLE), &tbl_reg) == 0) {
			uint32_t tbl_entries = (uint32_t)(ctl & PCI_MSIX_FLAGS_QSIZE) + 1u;
			uint8_t bir = (uint8_t)(tbl_reg & PCI_MSIX_TABLE_BIR);
			uint32_t tbl_off = tbl_reg & PCI_MSIX_TABLE_OFFSET;
			uint32_t want = max_vecs < tbl_entries ? max_vecs : tbl_entries;

			if (want >= min_vecs && bir < NAMI_PCIE_MAX_BARS &&
			    dev->bars[bir].size >= (uint64_t)tbl_off + (uint64_t)tbl_entries * 16ULL &&
			    dev->bars[bir].cpu_pa != 0ULL) {
				uint64_t map_sz = (uint64_t)tbl_entries * 16ULL;
				uintptr_t tbl_va = 0;
#ifdef KERNEL
				tbl_va = (uintptr_t)nami_kpi_io_map(dev->bars[bir].cpu_pa + tbl_off,
				    (vm_size_t)map_sz, NAMI_IO_MAP_DEVICE);
#else
				tbl_va = 0u; /* In host unit tests without real MMIO, fall through to MSI if present */
#endif
				if (tbl_va != 0u) {
					bool from_rc = false;
					int rc = pcie_alloc_msi_vectors_backend(dev, want, dev->msi_vecs, &from_rc);
					if (rc != 0) {
						nami_pcie_unmap_bar(tbl_va, map_sz);
						return rc;
					}
					/* Enable MSI-X masked while programming table */
					(void)nami_pcie_cfg_write16(dev, (uint16_t)(msix_cap + PCI_MSIX_FLAGS),
					    (uint16_t)(ctl | PCI_MSIX_FLAGS_ENABLE | PCI_MSIX_FLAGS_MASKALL));
					for (uint32_t i = 0; i < want; i++) {
						dev->msi_vecs[i].flags |= NAMI_PCIE_MSI_FLAG_MSIX;
						volatile uint32_t *ent = (volatile uint32_t *)(tbl_va + (uintptr_t)i * 16u);
						ent[0] = (uint32_t)(dev->msi_vecs[i].doorbell_pa & 0xFFFFFFFFULL);
						ent[1] = (uint32_t)(dev->msi_vecs[i].doorbell_pa >> 32);
						ent[2] = dev->msi_vecs[i].data;
						ent[3] = 0u; /* unmasked */
					}
					/* Unmask MSI-X function mask and disable legacy INTx */
					(void)nami_pcie_cfg_write16(dev, (uint16_t)(msix_cap + PCI_MSIX_FLAGS),
					    (uint16_t)((ctl | PCI_MSIX_FLAGS_ENABLE) & ~PCI_MSIX_FLAGS_MASKALL));
					uint16_t cmd = 0;
					if (nami_pcie_cfg_read16(dev, NAMI_PCI_COMMAND, &cmd) == 0) {
						(void)nami_pcie_cfg_write16(dev, NAMI_PCI_COMMAND,
						    (uint16_t)(cmd | NAMI_PCI_CMD_INTX_DISABLE));
					}
					dev->msi_count = want;
					dev->msi_is_msix = true;
					dev->msi_from_rc_ops = from_rc;
					dev->msi_cap_off = msix_cap;
					dev->msix_tbl_va = tbl_va;
					dev->msix_tbl_size = map_sz;
					if (count_out != NULL) {
						*count_out = want;
					}
					return 0;
				}
			}
		}
	}

	/* Standard MSI capability (0x05) */
	uint8_t msi_cap = nami_pcie_find_cap(dev, NAMI_PCI_CAP_ID_MSI);
	if (msi_cap == 0u) {
		return ENOTSUP;
	}
	uint16_t mctl = 0;
	int rc = nami_pcie_cfg_read16(dev, (uint16_t)(msi_cap + PCI_MSI_FLAGS), &mctl);
	if (rc != 0) {
		return rc;
	}
	uint32_t mmc = (mctl & PCI_MSI_FLAGS_QMASK) >> 1;
	if (mmc > 5u) {
		mmc = 5u;
	}
	uint32_t hw_max = 1u << mmc;
	uint32_t cap_max = max_vecs < hw_max ? max_vecs : hw_max;
	/* PCI MSI requires power-of-2 vector count */
	uint32_t want = 1u;
	uint32_t mme = 0u;
	while ((want << 1) <= cap_max) {
		want <<= 1;
		mme++;
	}
	if (want < min_vecs) {
		return ENOSPC;
	}
	bool is_64 = (mctl & PCI_MSI_FLAGS_64BIT) != 0u;

	bool from_rc = false;
	rc = pcie_alloc_msi_vectors_backend(dev, want, dev->msi_vecs, &from_rc);
	if (rc != 0) {
		return rc;
	}
	uint64_t db_pa = dev->msi_vecs[0].doorbell_pa;
	if (!is_64 && (db_pa >> 32) != 0ULL) {
		dev->msi_count = want;
		dev->msi_from_rc_ops = from_rc;
		pcie_free_msi_vectors_backend(dev);
		dev->msi_count = 0u;
		return EOVERFLOW;
	}

	(void)nami_pcie_cfg_write32(dev, (uint16_t)(msi_cap + PCI_MSI_ADDR_LO),
	    (uint32_t)(db_pa & 0xFFFFFFFFULL));
	if (is_64) {
		(void)nami_pcie_cfg_write32(dev, (uint16_t)(msi_cap + PCI_MSI_ADDR_HI),
		    (uint32_t)(db_pa >> 32));
		(void)nami_pcie_cfg_write16(dev, (uint16_t)(msi_cap + PCI_MSI_DATA_64),
		    (uint16_t)(dev->msi_vecs[0].data & 0xFFFFu));
	} else {
		(void)nami_pcie_cfg_write16(dev, (uint16_t)(msi_cap + PCI_MSI_DATA_32),
		    (uint16_t)(dev->msi_vecs[0].data & 0xFFFFu));
	}
	mctl = (uint16_t)((mctl & ~PCI_MSI_FLAGS_QSIZE) | ((mme & 7u) << 4) | PCI_MSI_FLAGS_ENABLE);
	(void)nami_pcie_cfg_write16(dev, (uint16_t)(msi_cap + PCI_MSI_FLAGS), mctl);

	uint16_t cmd = 0;
	if (nami_pcie_cfg_read16(dev, NAMI_PCI_COMMAND, &cmd) == 0) {
		(void)nami_pcie_cfg_write16(dev, NAMI_PCI_COMMAND,
		    (uint16_t)(cmd | NAMI_PCI_CMD_INTX_DISABLE));
	}

	dev->msi_count = want;
	dev->msi_is_msix = false;
	dev->msi_from_rc_ops = from_rc;
	dev->msi_cap_off = msi_cap;
	if (count_out != NULL) {
		*count_out = want;
	}
	return 0;
}

void
nami_pcie_free_msi(nami_pcie_dev_t *dev)
{
	if (dev == NULL || dev->msi_count == 0u) {
		return;
	}
	for (uint32_t i = 0; i < dev->msi_count; i++) {
		if (dev->msi_attached[i]) {
			(void)nami_pcie_msi_detach(dev, i);
		}
	}
	if (dev->msi_cap_off != 0u) {
		uint16_t ctl = 0;
		if (dev->msi_is_msix) {
			if (nami_pcie_cfg_read16(dev, (uint16_t)(dev->msi_cap_off + PCI_MSIX_FLAGS), &ctl) == 0) {
				(void)nami_pcie_cfg_write16(dev, (uint16_t)(dev->msi_cap_off + PCI_MSIX_FLAGS),
				    (uint16_t)(ctl & ~PCI_MSIX_FLAGS_ENABLE));
			}
		} else {
			if (nami_pcie_cfg_read16(dev, (uint16_t)(dev->msi_cap_off + PCI_MSI_FLAGS), &ctl) == 0) {
				(void)nami_pcie_cfg_write16(dev, (uint16_t)(dev->msi_cap_off + PCI_MSI_FLAGS),
				    (uint16_t)(ctl & ~PCI_MSI_FLAGS_ENABLE));
			}
		}
	}
	if (dev->msix_tbl_va != 0u) {
		nami_pcie_unmap_bar(dev->msix_tbl_va, dev->msix_tbl_size);
		dev->msix_tbl_va = 0u;
		dev->msix_tbl_size = 0u;
	}
	uint16_t cmd = 0;
	if (nami_pcie_cfg_read16(dev, NAMI_PCI_COMMAND, &cmd) == 0) {
		(void)nami_pcie_cfg_write16(dev, NAMI_PCI_COMMAND,
		    (uint16_t)(cmd & ~NAMI_PCI_CMD_INTX_DISABLE));
	}
	pcie_free_msi_vectors_backend(dev);
	dev->msi_count = 0u;
	dev->msi_is_msix = false;
	dev->msi_from_rc_ops = false;
	dev->msi_cap_off = 0u;
}

uint32_t
nami_pcie_msi_count(const nami_pcie_dev_t *dev)
{
	return dev ? dev->msi_count : 0u;
}

int
nami_pcie_msi_get_vector(const nami_pcie_dev_t *dev, uint32_t vec_idx,
    struct nami_pcie_msi_vector *out)
{
	if (dev == NULL || out == NULL || vec_idx >= dev->msi_count) {
		return EINVAL;
	}
	*out = dev->msi_vecs[vec_idx];
	return 0;
}

int
nami_pcie_msi_attach(nami_pcie_dev_t *dev, uint32_t vec_idx, nami_pcie_irq_fn_t fn, void *arg)
{
	if (dev == NULL || fn == NULL || vec_idx >= dev->msi_count) {
		return EINVAL;
	}
#ifdef KERNEL
	uint32_t intid = dev->msi_vecs[vec_idx].intid;
	int rc;
	if (intid >= 8192u) {
		rc = nami_kpi_its_msi_attach(intid, fn, arg);
	} else {
		rc = nami_kpi_irq_attach(intid, NAMI_IRQ_EDGE_RISING, fn, arg);
	}
	if (rc != 0) {
		return rc < 0 ? -rc : rc;
	}
#else
	(void)arg;
#endif
	dev->msi_attached[vec_idx] = true;
	return 0;
}

int
nami_pcie_msi_detach(nami_pcie_dev_t *dev, uint32_t vec_idx)
{
	if (dev == NULL || vec_idx >= dev->msi_count || !dev->msi_attached[vec_idx]) {
		return EINVAL;
	}
#ifdef KERNEL
	uint32_t intid = dev->msi_vecs[vec_idx].intid;
	int rc;
	if (intid >= 8192u) {
		rc = nami_kpi_its_msi_detach(intid);
	} else {
		rc = nami_kpi_irq_detach(intid);
	}
	if (rc != 0) {
		return rc < 0 ? -rc : rc;
	}
#endif
	dev->msi_attached[vec_idx] = false;
	return 0;
}

void
nami_pcie_msi_set_mask(nami_pcie_dev_t *dev, uint32_t vec_idx, bool masked)
{
	if (dev == NULL || vec_idx >= dev->msi_count) {
		return;
	}
#ifdef KERNEL
	uint32_t intid = dev->msi_vecs[vec_idx].intid;
	if (intid >= 8192u) {
		nami_kpi_its_msi_set_mask(intid, masked);
	} else {
		nami_kpi_irq_set_mask(intid, masked);
	}
#else
	(void)masked;
#endif
}

/* ==========================================================================
 * DMA mapping hook (IOMMU or identity)
 * ========================================================================== */

int
nami_pcie_dma_map(nami_pcie_dev_t *dev, uint64_t phys_addr, size_t size,
    uint32_t flags, uint64_t *iova_out)
{
	if (dev == NULL || dev->rc == NULL || iova_out == NULL || size == 0u) {
		return EINVAL;
	}
	if (dev->rc->ops->dma_map != NULL) {
		return dev->rc->ops->dma_map(dev->rc->ctx, dev->bus, dev->devfn,
		    phys_addr, size, flags, iova_out);
	}
	*iova_out = phys_addr;
	return 0;
}

void
nami_pcie_dma_unmap(nami_pcie_dev_t *dev, uint64_t iova, size_t size)
{
	if (dev == NULL || dev->rc == NULL || size == 0u) {
		return;
	}
	if (dev->rc->ops->dma_unmap != NULL) {
		dev->rc->ops->dma_unmap(dev->rc->ctx, dev->bus, dev->devfn, iova, size);
	}
}

#ifndef KERNEL
void
nami_pcie_reset_for_test(void)
{
	memset(g_rcs, 0, sizeof(g_rcs));
	g_rc_count = 0u;
	memset(g_devs, 0, sizeof(g_devs));
	g_dev_count = 0u;
	memset(g_drvs, 0, sizeof(g_drvs));
	g_drv_count = 0u;
}
#endif

/* ==========================================================================
 * Built-in generic `pci-host-ecam-generic` controller backend (KERNEL)
 * ========================================================================== */
#ifdef KERNEL

#define NAMI_ECAM_MAX_CTRLS  4u
#define NAMI_ECAM_BUS_CACHE  8u
#define NAMI_ECAM_BUS_SIZE   (1ULL << 20) /* 1 MiB per PCIe bus */

struct nami_ecam_ctrl {
	bool            used;
	nami_fdt_node_t fdt_node;
	uint64_t        ecam_pa;
	uint64_t        ecam_size;
	uint8_t         bus_start;
	uint8_t         bus_end;
	vm_offset_t     bus_va[NAMI_ECAM_BUS_CACHE];
};

static struct nami_ecam_ctrl g_ecam_ctrls[NAMI_ECAM_MAX_CTRLS];
static uint32_t              g_ecam_count;

static uint32_t
ecam_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static vm_offset_t
ecam_map_bus(struct nami_ecam_ctrl *ec, uint8_t bus)
{
	if (ec == NULL || bus < ec->bus_start || bus > ec->bus_end) {
		return 0;
	}
	uint32_t rel = (uint32_t)(bus - ec->bus_start);
	if (rel >= NAMI_ECAM_BUS_CACHE) {
		return 0;
	}
	if (ec->bus_va[rel] != 0) {
		return ec->bus_va[rel];
	}
	uint64_t off = (uint64_t)rel * NAMI_ECAM_BUS_SIZE;
	if (off + NAMI_ECAM_BUS_SIZE > ec->ecam_size) {
		return 0;
	}
	vm_offset_t va = nami_kpi_io_map(ec->ecam_pa + off, (vm_size_t)NAMI_ECAM_BUS_SIZE,
	    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	ec->bus_va[rel] = va;
	return va;
}

static int
ecam_cfg_read(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg, uint8_t width, uint32_t *val_out)
{
	struct nami_ecam_ctrl *ec = (struct nami_ecam_ctrl *)ctx;
	vm_offset_t bva = ecam_map_bus(ec, bus);
	if (bva == 0 || reg >= 4096u || val_out == NULL) {
		return EINVAL;
	}
	vm_offset_t addr = bva + ((vm_offset_t)devfn << 12) + (vm_offset_t)reg;
	switch (width) {
	case 1u:
		*val_out = *(volatile uint8_t *)addr;
		return 0;
	case 2u:
		if ((reg & 1u) != 0u) return EINVAL;
		*val_out = *(volatile uint16_t *)addr;
		return 0;
	case 4u:
		if ((reg & 3u) != 0u) return EINVAL;
		*val_out = *(volatile uint32_t *)addr;
		return 0;
	default:
		return EINVAL;
	}
}

static int
ecam_cfg_write(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg, uint8_t width, uint32_t val)
{
	struct nami_ecam_ctrl *ec = (struct nami_ecam_ctrl *)ctx;
	vm_offset_t bva = ecam_map_bus(ec, bus);
	if (bva == 0 || reg >= 4096u) {
		return EINVAL;
	}
	vm_offset_t addr = bva + ((vm_offset_t)devfn << 12) + (vm_offset_t)reg;
	switch (width) {
	case 1u:
		*(volatile uint8_t *)addr = (uint8_t)val;
		return 0;
	case 2u:
		if ((reg & 1u) != 0u) return EINVAL;
		*(volatile uint16_t *)addr = (uint16_t)val;
		return 0;
	case 4u:
		if ((reg & 3u) != 0u) return EINVAL;
		*(volatile uint32_t *)addr = val;
		return 0;
	default:
		return EINVAL;
	}
}

/* Parse standard DT PCI interrupt-map + interrupt-map-mask -> GIC SPI INTID */
static int
ecam_map_irq(void *ctx, uint8_t bus, uint8_t devfn, uint8_t pin, uint32_t *intid_out)
{
	struct nami_ecam_ctrl *ec = (struct nami_ecam_ctrl *)ctx;
	if (ec == NULL || intid_out == NULL || pin == 0u || pin > 4u) {
		return EINVAL;
	}
	uint32_t imap_len = 0, mask_len = 0;
	const uint8_t *imap = (const uint8_t *)nami_fdt_get_prop(ec->fdt_node, "interrupt-map", &imap_len);
	const uint8_t *imask = (const uint8_t *)nami_fdt_get_prop(ec->fdt_node, "interrupt-map-mask", &mask_len);
	if (imap == NULL || imask == NULL || mask_len < 16u || imap_len < 32u) {
		return ENOENT;
	}

	uint32_t key[4];
	key[0] = (((uint32_t)bus << 16) | ((uint32_t)devfn << 8)) & ecam_be32(imask + 0u);
	key[1] = 0u & ecam_be32(imask + 4u);
	key[2] = 0u & ecam_be32(imask + 8u);
	key[3] = (uint32_t)pin & ecam_be32(imask + 12u);

	uint32_t off = 0u;
	while (off + 20u <= imap_len) {
		uint32_t c0 = ecam_be32(imap + off + 0u);
		uint32_t c1 = ecam_be32(imap + off + 4u);
		uint32_t c2 = ecam_be32(imap + off + 8u);
		uint32_t c3 = ecam_be32(imap + off + 12u);
		uint32_t ic_ph = ecam_be32(imap + off + 16u);
		off += 20u;

		nami_fdt_node_t ic = nami_fdt_find_phandle(ic_ph);
		uint32_t p_acells = 0u, p_icells = 3u;
		if (ic != NAMI_FDT_NODE_INVALID) {
			(void)nami_fdt_get_u32(ic, "#address-cells", &p_acells);
			(void)nami_fdt_get_u32(ic, "#interrupt-cells", &p_icells);
		}
		uint32_t skip_bytes = (p_acells + p_icells) * 4u;
		if (off + skip_bytes > imap_len) {
			break;
		}

		if (c0 == key[0] && c1 == key[1] && c2 == key[2] && c3 == key[3]) {
			if (p_icells >= 2u) {
				uint32_t irq_base_off = off + p_acells * 4u;
				uint32_t irq_type = ecam_be32(imap + irq_base_off + 0u);
				uint32_t irq_num  = ecam_be32(imap + irq_base_off + 4u);
				if (irq_type == 0u) {
					*intid_out = 32u + irq_num;
					return 0;
				}
				if (irq_type == 1u) {
					*intid_out = 16u + irq_num;
					return 0;
				}
			}
		}
		off += skip_bytes;
	}
	return ENOENT;
}

static const struct nami_pcie_rc_ops g_ecam_rc_ops = {
	NAMI_OPS_INIT(NAMI_PCIE_RC_OPS_ABI_VERSION, struct nami_pcie_rc_ops),
	.name = "pci-host-ecam-generic",
	.cfg_read = ecam_cfg_read,
	.cfg_write = ecam_cfg_write,
	.link_up = NULL,
	.set_power_state = NULL,
	.reset = NULL,
	.map_irq = ecam_map_irq,
	.alloc_msi = NULL,
	.free_msi = NULL,
	.dma_map = NULL,
	.dma_unmap = NULL,
};

static void
ecam_parse_ranges(nami_fdt_node_t node, struct nami_pcie_rc_config *cfg)
{
	uint32_t rlen = 0;
	const uint8_t *rprop = (const uint8_t *)nami_fdt_get_prop(node, "ranges", &rlen);
	if (rprop == NULL || rlen < 28u) {
		return;
	}
	uint32_t p_acells = 2u;
	nami_fdt_node_t parent = nami_fdt_parent(node);
	if (parent != NAMI_FDT_NODE_INVALID) {
		(void)nami_fdt_get_u32(parent, "#address-cells", &p_acells);
	}
	uint32_t c_acells = 3u, c_scells = 2u;
	(void)nami_fdt_get_u32(node, "#address-cells", &c_acells);
	(void)nami_fdt_get_u32(node, "#size-cells", &c_scells);
	if (c_acells != 3u || (p_acells != 1u && p_acells != 2u) || (c_scells != 1u && c_scells != 2u)) {
		return;
	}
	uint32_t stride = (c_acells + p_acells + c_scells) * 4u;
	for (uint32_t off = 0u; off + stride <= rlen; off += stride) {
		uint32_t child_hi = ecam_be32(rprop + off + 0u);
		uint64_t bus_addr = ((uint64_t)ecam_be32(rprop + off + 4u) << 32) |
		                    (uint64_t)ecam_be32(rprop + off + 8u);
		uint32_t p_off = off + 12u;
		uint64_t cpu_addr = (p_acells == 2u)
		    ? (((uint64_t)ecam_be32(rprop + p_off) << 32) | (uint64_t)ecam_be32(rprop + p_off + 4u))
		    : (uint64_t)ecam_be32(rprop + p_off);
		uint32_t s_off = p_off + p_acells * 4u;
		uint64_t size = (c_scells == 2u)
		    ? (((uint64_t)ecam_be32(rprop + s_off) << 32) | (uint64_t)ecam_be32(rprop + s_off + 4u))
		    : (uint64_t)ecam_be32(rprop + s_off);

		uint32_t ss = (child_hi >> 24) & 3u;
		if (ss == 1u && cfg->io_size == 0u) {
			cfg->io_bus_base = bus_addr;
			cfg->io_cpu_base = cpu_addr;
			cfg->io_size = size;
		} else if (ss == 2u && cfg->mmio32_size == 0u) {
			cfg->mmio32_bus_base = bus_addr;
			cfg->mmio32_cpu_base = cpu_addr;
			cfg->mmio32_size = size;
		} else if (ss == 3u && cfg->mmio64_size == 0u) {
			cfg->mmio64_bus_base = bus_addr;
			cfg->mmio64_cpu_base = cpu_addr;
			cfg->mmio64_size = size;
		}
	}
}

static void
nami_pcie_ecam_startup(void)
{
	if (!nami_fdt_available()) {
		NAMI_PCIE_LOG("NAMI PCIE: no FDT available\n");
		return;
	}

	uint32_t found = 0u;
	for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "pci-host-ecam-generic");
	    n != NAMI_FDT_NODE_INVALID && g_ecam_count < NAMI_ECAM_MAX_CTRLS;
	    n = nami_fdt_find_compatible(n, "pci-host-ecam-generic")) {
		if (!nami_fdt_node_enabled(n)) {
			continue;
		}
		uint64_t pa = 0, sz = 0;
		if (!nami_fdt_get_reg(n, 0, &pa, &sz) || pa == 0 || sz < NAMI_ECAM_BUS_SIZE) {
			continue;
		}

		struct nami_ecam_ctrl *ec = &g_ecam_ctrls[g_ecam_count];
		memset(ec, 0, sizeof(*ec));
		ec->used = true;
		ec->fdt_node = n;
		ec->ecam_pa = pa;
		ec->ecam_size = sz;

		uint32_t b0 = 0u, b1 = 0u;
		if (nami_fdt_get_u32_index(n, "bus-range", 0u, &b0) &&
		    nami_fdt_get_u32_index(n, "bus-range", 1u, &b1) &&
		    b0 <= b1 && b1 <= 255u) {
			ec->bus_start = (uint8_t)b0;
			ec->bus_end = (uint8_t)b1;
		} else {
			ec->bus_start = 0u;
			ec->bus_end = 0u;
		}

		struct nami_pcie_rc_config cfg;
		memset(&cfg, 0, sizeof(cfg));
		uint32_t dom = g_ecam_count;
		(void)nami_fdt_get_u32(n, "linux,pci-domain", &dom);
		cfg.domain = (uint16_t)dom;
		cfg.bus_start = ec->bus_start;
		cfg.bus_end = ec->bus_end;
		cfg.dma_coherent = (nami_fdt_get_prop(n, "dma-coherent", NULL) != NULL);
		if (!nami_fdt_get_u32(n, "phandle", &cfg.fdt_phandle)) {
			(void)nami_fdt_get_u32(n, "linux,phandle", &cfg.fdt_phandle);
		}

		/* Parse msi-map = <rid-base its-phandle msi-base length> */
		uint32_t mlen = 0;
		const uint8_t *mprop = (const uint8_t *)nami_fdt_get_prop(n, "msi-map", &mlen);
		if (mprop != NULL && mlen >= 16u) {
			cfg.msi_rid_base = ecam_be32(mprop + 0u);
			cfg.its_phandle  = ecam_be32(mprop + 4u);
			cfg.msi_id_base  = ecam_be32(mprop + 8u);
			cfg.msi_id_len   = ecam_be32(mprop + 12u);
		}
		(void)nami_fdt_get_u32(n, "msi-map-mask", &cfg.msi_rid_mask);

		ecam_parse_ranges(n, &cfg);

		g_ecam_count++;
		found++;
		(void)nami_pcie_register_controller(&g_ecam_rc_ops, ec, &cfg, NULL);
	}

	if (found == 0u) {
		NAMI_PCIE_LOG("NAMI PCIE: no pci-host-ecam-generic node in FDT\n");
	}
}
NAMI_STARTUP_ENTRY(7, "pcie-ecam", nami_pcie_ecam_startup);

#endif /* KERNEL */
#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
