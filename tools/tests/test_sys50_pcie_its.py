#!/usr/bin/env python3
"""
tools/tests/test_sys50_pcie_its.py — Host unit & SDK smoke tests for SYS-50:
Vendor-neutral PCIe root-complex broker (core/nami_pcie.{h,c}) and GICv3 ITS/LPI
subsystem (osfmk/platform/nami/nami_gic_its.{h,c}).

Covers:
  1. Pure C11 execution of core/nami_pcie.{h,c}:
       - absent-controller / invalid-handle fail-closed behavior
       - NAMI_ABI_CHECK rejection on bad abi_version / struct_size for both
         struct nami_pcie_rc_ops and struct nami_pcie_driver
       - Multi-controller routing (Domain 0 & Domain 1)
       - Config-space 8/16/32 read & write + alignment validation
       - BAR sizing, firmware-less MMIO32/MMIO64 BAR assignment, and pre-assigned IO BAR translation
       - Capability and Extended Capability linked-list walking
       - Driver matching (vendor/device, wildcard/class-mask, pre-RC and post-RC registration, remove)
       - Enable/disable, bus-master, PM D0/D3hot, PCIe FLR, INTx, 64-bit MSI programming, DMA hooks
  2. Pure C11 execution of osfmk/platform/nami/nami_gic_its.{h,c}:
       - Bit-exact ITS command encoding (MAPC, MAPD, MAPTI, DISCARD, INV, INVALL, SYNC)
       - Command queue ring wrap-around and ring-full backpressure
       - LPI ID bitmap allocator (contiguous + power-of-2 alignment + gap reuse + free)
       - FDT big-endian msi-map / msi-map-mask translation
  3. C++20 (-std=gnu++20) compilation of core/nami_pcie.h with NAMI_OPS_INIT().
  4. Standalone `!in_tree` PCIe endpoint smoke kext (QEMU `edu` 1234:11e8 client):
       - Compiles against an exported `nami-kext-sdk` with ZERO SoC kext dependencies
       - Verifies `-DNAMI_KPI_ABI_V1_COMPAT=0` also compiles cleanly
       - Prelinks onto `NAMI_NO_DRIVERS=1` with zero SoC kext loaded
"""
from __future__ import annotations

import importlib.util
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
PLAT_DIR = REPO_ROOT / "xnu" / "src" / "osfmk" / "platform" / "nami"
NAMI_PCIE_C = CORE_DIR / "nami_pcie.c"
NAMI_ITS_C = PLAT_DIR / "nami_gic_its.c"
DEFAULT_NODRIVERS_KERNEL = (
    Path.home()
    / "redfin27-build"
    / "work"
    / "xnu-nodrivers"
    / "build"
    / "xnu.obj"
    / "DEVELOPMENT_ARM64_NAMI"
    / "kernel.development.nami"
)


def _load_tool(mod_name: str, path: Path):
    spec = importlib.util.spec_from_file_location(mod_name, str(path))
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[mod_name] = mod
    spec.loader.exec_module(mod)
    return mod


mk_kext = _load_tool("mk_nami_kext_sys50", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_tool("nami_kext_link_sys50", TOOLS_DIR / "nami-kext-link.py")
mkpayload = _load_tool("mkpayload_sys50", TOOLS_DIR / "mkpayload.py")

PCIE_C11_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_pcie.h"

_Static_assert(offsetof(struct nami_pcie_rc_ops, abi_version) == 0, "rc_ops abi_version off");
_Static_assert(offsetof(struct nami_pcie_rc_ops, struct_size) == 4, "rc_ops struct_size off");
_Static_assert(offsetof(struct nami_pcie_driver, abi_version) == 0, "driver abi_version off");
_Static_assert(offsetof(struct nami_pcie_driver, struct_size) == 4, "driver struct_size off");

struct mock_dev_cfg {
	bool     present;
	uint8_t  bus;
	uint8_t  devfn;
	uint8_t  cfg[4096];
	uint32_t bar_mask[6];
	uint32_t bar_flags[6];
};

struct mock_rc {
	uint16_t            domain;
	bool                link_up;
	struct mock_dev_cfg devs[4];
	uint32_t            ndevs;
	uint32_t            msi_alloc_calls;
	uint32_t            msi_free_calls;
	uint32_t            dma_map_calls;
	uint32_t            dma_unmap_calls;
	uint32_t            power_calls;
	uint32_t            reset_calls;
	uint32_t            last_dstate;
};

static void
wr16_le(uint8_t *buf, uint16_t off, uint16_t v)
{
	buf[off] = (uint8_t)(v & 0xFFu);
	buf[off + 1] = (uint8_t)(v >> 8);
}

static void
wr32_le(uint8_t *buf, uint16_t off, uint32_t v)
{
	buf[off] = (uint8_t)(v & 0xFFu);
	buf[off + 1] = (uint8_t)((v >> 8) & 0xFFu);
	buf[off + 2] = (uint8_t)((v >> 16) & 0xFFu);
	buf[off + 3] = (uint8_t)(v >> 24);
}

static uint32_t
rd32_le(const uint8_t *buf, uint16_t off)
{
	return (uint32_t)buf[off] | ((uint32_t)buf[off + 1] << 8) |
	       ((uint32_t)buf[off + 2] << 16) | ((uint32_t)buf[off + 3] << 24);
}

static struct mock_dev_cfg *
find_mock_dev(struct mock_rc *rc, uint8_t bus, uint8_t devfn)
{
	for (uint32_t i = 0; i < rc->ndevs; i++) {
		if (rc->devs[i].present && rc->devs[i].bus == bus && rc->devs[i].devfn == devfn) {
			return &rc->devs[i];
		}
	}
	return NULL;
}

static int
mock_cfg_read(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg, uint8_t width, uint32_t *val_out)
{
	struct mock_rc *rc = (struct mock_rc *)ctx;
	struct mock_dev_cfg *d = find_mock_dev(rc, bus, devfn);
	if (d == NULL) {
		*val_out = (width == 1u) ? 0xFFu : (width == 2u ? 0xFFFFu : 0xFFFFFFFFu);
		return 0;
	}
	if (width == 1u) {
		*val_out = d->cfg[reg];
	} else if (width == 2u) {
		*val_out = (uint32_t)d->cfg[reg] | ((uint32_t)d->cfg[reg + 1] << 8);
	} else if (width == 4u) {
		*val_out = rd32_le(d->cfg, reg);
	} else {
		return EINVAL;
	}
	return 0;
}

static int
mock_cfg_write(void *ctx, uint8_t bus, uint8_t devfn, uint16_t reg, uint8_t width, uint32_t val)
{
	struct mock_rc *rc = (struct mock_rc *)ctx;
	struct mock_dev_cfg *d = find_mock_dev(rc, bus, devfn);
	if (d == NULL) {
		return 0;
	}
	/* Emulate PCI BAR sizing mask on 32-bit BAR writes */
	if (width == 4u && reg >= NAMI_PCI_BAR0 && reg <= NAMI_PCI_BAR5) {
		uint32_t idx = (reg - NAMI_PCI_BAR0) / 4u;
		if (d->bar_mask[idx] == 0u) {
			wr32_le(d->cfg, reg, 0u);
			return 0;
		}
		wr32_le(d->cfg, reg, (val & d->bar_mask[idx]) | d->bar_flags[idx]);
		return 0;
	}
	if (width == 1u) {
		d->cfg[reg] = (uint8_t)val;
	} else if (width == 2u) {
		wr16_le(d->cfg, reg, (uint16_t)val);
	} else if (width == 4u) {
		wr32_le(d->cfg, reg, val);
	} else {
		return EINVAL;
	}
	return 0;
}

static bool mock_link_up(void *ctx) { return ((struct mock_rc *)ctx)->link_up; }

static int
mock_map_irq(void *ctx, uint8_t bus, uint8_t devfn, uint8_t pin, uint32_t *intid_out)
{
	struct mock_rc *rc = (struct mock_rc *)ctx;
	(void)bus;
	*intid_out = 35u + ((uint32_t)rc->domain * 16u) + ((NAMI_PCI_SLOT(devfn) + pin - 1u) & 3u);
	return 0;
}

static int
mock_alloc_msi(void *ctx, uint8_t bus, uint8_t devfn, uint32_t count, struct nami_pcie_msi_vector *out)
{
	struct mock_rc *rc = (struct mock_rc *)ctx;
	(void)bus;
	(void)devfn;
	rc->msi_alloc_calls++;
	for (uint32_t i = 0; i < count; i++) {
		out[i].doorbell_pa = 0x08090040ULL;
		out[i].data = 0x10u + i;
		out[i].intid = 8192u + i;
		out[i].index = (uint16_t)i;
		out[i].flags = 0u;
	}
	return 0;
}

static void
mock_free_msi(void *ctx, uint8_t bus, uint8_t devfn, uint32_t count, const struct nami_pcie_msi_vector *vecs)
{
	(void)bus; (void)devfn; (void)count; (void)vecs;
	((struct mock_rc *)ctx)->msi_free_calls++;
}

static int
mock_dma_map(void *ctx, uint8_t bus, uint8_t devfn, uint64_t pa, size_t sz, uint32_t flags, uint64_t *iova)
{
	(void)bus; (void)devfn; (void)sz; (void)flags;
	((struct mock_rc *)ctx)->dma_map_calls++;
	*iova = pa + 0x100000000ULL; /* simulated SMMU offset */
	return 0;
}

static void
mock_dma_unmap(void *ctx, uint8_t bus, uint8_t devfn, uint64_t iova, size_t sz)
{
	(void)bus; (void)devfn; (void)iova; (void)sz;
	((struct mock_rc *)ctx)->dma_unmap_calls++;
}

static int
mock_set_power(void *ctx, uint8_t bus, uint8_t devfn, uint32_t dstate)
{
	(void)bus; (void)devfn;
	struct mock_rc *rc = (struct mock_rc *)ctx;
	rc->power_calls++;
	rc->last_dstate = dstate;
	return 0;
}

static int
mock_reset(void *ctx, uint8_t bus, uint8_t devfn)
{
	(void)bus; (void)devfn;
	((struct mock_rc *)ctx)->reset_calls++;
	return 0;
}

/* Mock drivers */
static uint32_t g_edu_probes;
static uint32_t g_edu_removes;
static nami_pcie_dev_t *g_edu_dev;
static uintptr_t g_edu_data;

static int
edu_probe(nami_pcie_dev_t *dev, const struct nami_pcie_id *id)
{
	g_edu_probes++;
	g_edu_dev = dev;
	g_edu_data = id->driver_data;
	nami_pcie_dev_set_drvdata(dev, (void *)0xCAFEULL);
	return 0;
}
static void edu_remove(nami_pcie_dev_t *dev) { (void)dev; g_edu_removes++; }

static uint32_t g_net_probes;
static nami_pcie_dev_t *g_net_dev;
static int
net_probe(nami_pcie_dev_t *dev, const struct nami_pcie_id *id)
{
	(void)id;
	g_net_probes++;
	g_net_dev = dev;
	return 0;
}

static void
setup_edu_mock(struct mock_dev_cfg *d, uint8_t bus, uint8_t slot)
{
	memset(d, 0, sizeof(*d));
	d->present = true;
	d->bus = bus;
	d->devfn = NAMI_PCI_DEVFN(slot, 0);
	wr16_le(d->cfg, NAMI_PCI_VENDOR_ID, 0x1234u);
	wr16_le(d->cfg, NAMI_PCI_DEVICE_ID, 0x11e8u);
	wr16_le(d->cfg, NAMI_PCI_STATUS, NAMI_PCI_STATUS_CAP_LIST);
	wr32_le(d->cfg, NAMI_PCI_REVISION_ID, (0x00FF00u << 8) | 0x10u);
	d->cfg[NAMI_PCI_HEADER_TYPE] = 0x00u;
	wr16_le(d->cfg, NAMI_PCI_SUBSYS_VENDOR_ID, 0x1AF4u);
	wr16_le(d->cfg, NAMI_PCI_SUBSYS_DEVICE_ID, 0x1100u);
	d->cfg[NAMI_PCI_CAP_PTR] = 0x40u;
	d->cfg[NAMI_PCI_IRQ_PIN] = 1u; /* INTA */

	/* BAR0: 1 MiB MMIO32 unassigned */
	d->bar_mask[0] = 0xFFF00000u;
	d->bar_flags[0] = 0x0u;
	/* BAR2+BAR3: 64 KiB MMIO64 prefetchable unassigned */
	d->bar_mask[2] = 0xFFFF0000u;
	d->bar_flags[2] = 0xCu; /* 64-bit + prefetch */
	d->bar_mask[3] = 0xFFFFFFFFu;
	d->bar_flags[3] = 0x0u;
	wr32_le(d->cfg, NAMI_PCI_BAR2, 0xCu);
	/* BAR4: 256 B I/O pre-assigned at 0x2000 */
	d->bar_mask[4] = 0xFFFFFF00u;
	d->bar_flags[4] = 0x1u;
	wr32_le(d->cfg, NAMI_PCI_BAR4, 0x2001u);

	/* Cap @0x40: PM (0x01) -> next 0x50 */
	d->cfg[0x40] = NAMI_PCI_CAP_ID_PM;
	d->cfg[0x41] = 0x50u;
	/* Cap @0x50: MSI 64-bit, 4 vectors (MMC=2 -> 1<<2=4) -> next 0x70 */
	d->cfg[0x50] = NAMI_PCI_CAP_ID_MSI;
	d->cfg[0x51] = 0x70u;
	wr16_le(d->cfg, 0x52u, (2u << 1) | (1u << 7));
	/* Cap @0x70: PCIe Exp (0x10) with FLR bit -> next 0x00 */
	d->cfg[0x70] = NAMI_PCI_CAP_ID_EXP;
	d->cfg[0x71] = 0x00u;
	wr32_le(d->cfg, 0x74u, (1u << 28)); /* FLR */
	/* Ext cap @0x100: AER (0x0001) -> next 0x200: L1PM (0x001E) */
	wr32_le(d->cfg, 0x100u, 0x0001u | (1u << 16) | (0x200u << 20));
	wr32_le(d->cfg, 0x200u, 0x001Eu | (1u << 16));
}

int
main(void)
{
	nami_pcie_reset_for_test();

	/* 1. Absent controller fail-closed checks */
	assert(nami_pcie_rc_count() == 0u);
	assert(nami_pcie_device_count() == 0u);
	assert(nami_pcie_find_device(0x1234u, 0x11e8u, NULL) == NULL);
	assert(nami_pcie_enable_device(NULL) == EINVAL);

	/* 2. ABI mismatch rejections */
	struct nami_pcie_rc_ops good_rc_ops = {
		NAMI_OPS_INIT(NAMI_PCIE_RC_OPS_ABI_VERSION, struct nami_pcie_rc_ops),
		.name = "mock-rc0",
		.cfg_read = mock_cfg_read,
		.cfg_write = mock_cfg_write,
		.link_up = mock_link_up,
		.map_irq = mock_map_irq,
		.alloc_msi = mock_alloc_msi,
		.free_msi = mock_free_msi,
	};
	struct nami_pcie_rc_config cfg0 = {
		.domain = 0u,
		.bus_start = 0u,
		.bus_end = 0u,
		.dma_coherent = true,
		.mmio32_bus_base = 0x10000000ULL,
		.mmio32_cpu_base = 0x10000000ULL,
		.mmio32_size = 0x10000000ULL,
		.mmio64_bus_base = 0x8000000000ULL,
		.mmio64_cpu_base = 0x8000000000ULL,
		.mmio64_size = 0x10000000ULL,
		.io_bus_base = 0x0ULL,
		.io_cpu_base = 0x3eff0000ULL,
		.io_size = 0x10000ULL,
	};
	struct mock_rc rc0;
	memset(&rc0, 0, sizeof(rc0));
	rc0.domain = 0u;
	rc0.link_up = true;
	rc0.ndevs = 1u;
	setup_edu_mock(&rc0.devs[0], 0u, 1u);

	struct nami_pcie_rc_ops bad_rc = good_rc_ops;
	bad_rc.abi_version = 42u;
	assert(nami_pcie_register_controller(&bad_rc, &rc0, &cfg0, NULL) == EINVAL);
	bad_rc = good_rc_ops;
	bad_rc.struct_size -= 8u;
	assert(nami_pcie_register_controller(&bad_rc, &rc0, &cfg0, NULL) == EINVAL);

	static const struct nami_pcie_id edu_ids[] = {
		{ .vendor_id = 0x1234u, .device_id = 0x11e8u, .driver_data = 0xBEEFULL },
		{ 0 },
	};
	struct nami_pcie_driver edu_drv = {
		NAMI_OPS_INIT(NAMI_PCIE_DRIVER_ABI_VERSION, struct nami_pcie_driver),
		.name = "mock-edu",
		.id_table = edu_ids,
		.probe = edu_probe,
		.remove = edu_remove,
	};
	struct nami_pcie_driver bad_drv = edu_drv;
	bad_drv.abi_version = 0u;
	assert(nami_pcie_register_driver(&bad_drv) == EINVAL);

	/* Register driver BEFORE controller -> must bind when RC registers! */
	assert(nami_pcie_register_driver(&edu_drv) == 0);
	assert(g_edu_probes == 0u);

	nami_pcie_rc_t *h_rc0 = NULL;
	assert(nami_pcie_register_controller(&good_rc_ops, &rc0, &cfg0, &h_rc0) == 0);
	assert(h_rc0 != NULL && nami_pcie_rc_count() == 1u);
	assert(nami_pcie_device_count() == 1u);
	assert(g_edu_probes == 1u && g_edu_dev != NULL && g_edu_data == 0xBEEFULL);
	assert(nami_pcie_dev_get_drvdata(g_edu_dev) == (void *)0xCAFEULL);
	assert(nami_pcie_dev_domain(g_edu_dev) == 0u);
	assert(nami_pcie_dev_slot(g_edu_dev) == 1u);
	assert(nami_pcie_dev_is_dma_coherent(g_edu_dev));

	/* Verify BAR0 (MMIO32 assigned), BAR2 (MMIO64 assigned), BAR4 (pre-assigned IO translated) */
	struct nami_pcie_bar b;
	assert(nami_pcie_get_bar(g_edu_dev, 0u, &b) == 0);
	assert(b.size == 0x100000ULL && b.bus_addr == 0x10000000ULL && b.cpu_pa == 0x10000000ULL);
	assert(nami_pcie_get_bar(g_edu_dev, 2u, &b) == 0);
	assert((b.flags & (NAMI_PCIE_BAR_MEM64 | NAMI_PCIE_BAR_PREFETCH)) ==
	       (NAMI_PCIE_BAR_MEM64 | NAMI_PCIE_BAR_PREFETCH));
	assert(b.size == 0x10000ULL && b.cpu_pa == 0x8000000000ULL);
	assert(nami_pcie_get_bar(g_edu_dev, 4u, &b) == 0);
	assert((b.flags & NAMI_PCIE_BAR_IO) != 0u && b.size == 0x100ULL && b.cpu_pa == 0x3eff2000ULL);

	/* Capabilities & Extended capabilities */
	assert(nami_pcie_find_cap(g_edu_dev, NAMI_PCI_CAP_ID_PM) == 0x40u);
	assert(nami_pcie_find_cap(g_edu_dev, NAMI_PCI_CAP_ID_MSI) == 0x50u);
	assert(nami_pcie_find_cap(g_edu_dev, NAMI_PCI_CAP_ID_EXP) == 0x70u);
	assert(nami_pcie_find_ext_cap(g_edu_dev, 0x001Eu) == 0x200u);

	/* Enable, master, PM D3hot/D0, FLR */
	assert(nami_pcie_enable_device(g_edu_dev) == 0);
	assert(nami_pcie_set_master(g_edu_dev, true) == 0);
	uint16_t cmd = 0;
	assert(nami_pcie_cfg_read16(g_edu_dev, NAMI_PCI_COMMAND, &cmd) == 0);
	assert((cmd & (NAMI_PCI_CMD_IO | NAMI_PCI_CMD_MEMORY | NAMI_PCI_CMD_MASTER)) ==
	       (NAMI_PCI_CMD_IO | NAMI_PCI_CMD_MEMORY | NAMI_PCI_CMD_MASTER));
	assert(nami_pcie_set_power_state(g_edu_dev, NAMI_PCI_D3HOT) == 0);
	uint16_t pmcsr = 0;
	assert(nami_pcie_cfg_read16(g_edu_dev, 0x44u, &pmcsr) == 0 && (pmcsr & 3u) == 3u);
	assert(nami_pcie_reset_device(g_edu_dev) == 0);
	uint16_t devctl = 0;
	assert(nami_pcie_cfg_read16(g_edu_dev, 0x78u, &devctl) == 0 && (devctl & (1u << 15)) != 0u);

	/* INTx & 64-bit MSI (alloc 2 vectors from 4-vector cap) */
	uint32_t intx = 0;
	assert(nami_pcie_intx_irq(g_edu_dev, &intx) == 0 && intx == 36u);
	uint32_t nmsi = 0;
	assert(nami_pcie_alloc_msi(g_edu_dev, 1u, 2u, &nmsi) == 0 && nmsi == 2u);
	assert(rc0.msi_alloc_calls == 1u && nami_pcie_msi_count(g_edu_dev) == 2u);
	uint32_t maddr_lo = 0, maddr_hi = 0;
	uint16_t mdata = 0, mctl = 0;
	assert(nami_pcie_cfg_read32(g_edu_dev, 0x54u, &maddr_lo) == 0 && maddr_lo == 0x08090040u);
	assert(nami_pcie_cfg_read32(g_edu_dev, 0x58u, &maddr_hi) == 0 && maddr_hi == 0u);
	assert(nami_pcie_cfg_read16(g_edu_dev, 0x5Cu, &mdata) == 0 && mdata == 0x10u);
	assert(nami_pcie_cfg_read16(g_edu_dev, 0x52u, &mctl) == 0);
	assert((mctl & 1u) == 1u && (((mctl >> 4) & 7u) == 1u)); /* MSI enabled, MME=1 (2 vecs) */
	assert(nami_pcie_cfg_read16(g_edu_dev, NAMI_PCI_COMMAND, &cmd) == 0 && (cmd & NAMI_PCI_CMD_INTX_DISABLE) != 0u);
	nami_pcie_free_msi(g_edu_dev);
	assert(rc0.msi_free_calls == 1u && nami_pcie_msi_count(g_edu_dev) == 0u);

	/* Identity DMA on Domain 0 (no IOMMU hook) */
	uint64_t iova0 = 0;
	assert(nami_pcie_dma_map(g_edu_dev, 0x80000000ULL, 4096u, NAMI_PCIE_DMA_BIDIR, &iova0) == 0);
	assert(iova0 == 0x80000000ULL);

	/* 3. Second controller (Domain 1) with custom DMA/power/reset + class-matched driver AFTER RC */
	struct nami_pcie_rc_ops rc1_ops = good_rc_ops;
	rc1_ops.name = "mock-rc1-smmu";
	rc1_ops.set_power_state = mock_set_power;
	rc1_ops.reset = mock_reset;
	rc1_ops.dma_map = mock_dma_map;
	rc1_ops.dma_unmap = mock_dma_unmap;

	struct nami_pcie_rc_config cfg1 = cfg0;
	cfg1.domain = 1u;
	cfg1.dma_coherent = false;
	struct mock_rc rc1;
	memset(&rc1, 0, sizeof(rc1));
	rc1.domain = 1u;
	rc1.link_up = true;
	rc1.ndevs = 1u;
	rc1.devs[0].present = true;
	rc1.devs[0].bus = 0u;
	rc1.devs[0].devfn = NAMI_PCI_DEVFN(2u, 0u);
	wr16_le(rc1.devs[0].cfg, NAMI_PCI_VENDOR_ID, 0x17CBu); /* QCA Wi-Fi */
	wr16_le(rc1.devs[0].cfg, NAMI_PCI_DEVICE_ID, 0x1103u);
	wr32_le(rc1.devs[0].cfg, NAMI_PCI_REVISION_ID, (0x028000u << 8) | 0x01u); /* Network/Wi-Fi class */

	assert(nami_pcie_register_controller(&rc1_ops, &rc1, &cfg1, NULL) == 0);
	assert(nami_pcie_rc_count() == 2u && nami_pcie_device_count() == 2u);

	static const struct nami_pcie_id net_ids[] = {
		{ .vendor_id = NAMI_PCIE_ANY_ID, .device_id = NAMI_PCIE_ANY_ID,
		  .class_code = 0x028000u, .class_mask = 0xFFFF00u },
		{ 0 },
	};
	struct nami_pcie_driver net_drv = {
		NAMI_OPS_INIT(NAMI_PCIE_DRIVER_ABI_VERSION, struct nami_pcie_driver),
		.name = "mock-wifi",
		.id_table = net_ids,
		.probe = net_probe,
	};
	assert(nami_pcie_register_driver(&net_drv) == 0);
	assert(g_net_probes == 1u && g_net_dev != NULL && nami_pcie_dev_domain(g_net_dev) == 1u);

	uint64_t iova1 = 0;
	assert(nami_pcie_dma_map(g_net_dev, 0x90000000ULL, 8192u, NAMI_PCIE_DMA_TO_DEVICE, &iova1) == 0);
	assert(iova1 == 0x190000000ULL && rc1.dma_map_calls == 1u);
	nami_pcie_dma_unmap(g_net_dev, iova1, 8192u);
	assert(rc1.dma_unmap_calls == 1u);
	assert(nami_pcie_set_power_state(g_net_dev, NAMI_PCI_D3HOT) == 0 && rc1.power_calls == 1u);
	assert(nami_pcie_reset_device(g_net_dev) == 0 && rc1.reset_calls == 1u);

	nami_pcie_unregister_driver(&edu_drv);
	assert(g_edu_removes == 1u);

	printf("SYS-50 PCIE BROKER C11 TESTS PASS\n");
	return 0;
}
"""

ITS_C11_HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_gic_its.h"

static uint32_t
to_be32(uint32_t v)
{
	return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
	       ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
}

int
main(void)
{
	/* 1. ITS command encoding bit-level verification (Arm IHI 0069 §12.20) */
	struct nami_its_cmd cmd;

	/* MAPC: icid=3, rd_target=0x00080a0000 (PTA=1) or proc_num=2<<16 (PTA=0), valid=1 */
	nami_its_cmd_mapc(&cmd, 3u, 0x080A0000ULL, true);
	assert(cmd.dw[0] == 0x09ULL);
	assert(cmd.dw[1] == 0ULL);
	assert(cmd.dw[2] == ((1ULL << 63) | 0x080A0000ULL | 3ULL));
	assert(cmd.dw[3] == 0ULL);

	/* MAPD: dev_id=0x0008, itt_pa=0x44001000, size_bits=5 (64 events), valid=1 */
	nami_its_cmd_mapd(&cmd, 0x0008u, 0x44001000ULL, 5u, true);
	assert(cmd.dw[0] == (0x08ULL | (0x0008ULL << 32)));
	assert(cmd.dw[1] == 5ULL);
	assert(cmd.dw[2] == ((1ULL << 63) | 0x44001000ULL));
	assert(cmd.dw[3] == 0ULL);

	/* MAPTI: dev_id=0x0008, event_id=2, lpi=8194, icid=0 */
	nami_its_cmd_mapti(&cmd, 0x0008u, 2u, 8194u, 0u);
	assert(cmd.dw[0] == (0x0AULL | (0x0008ULL << 32)));
	assert(cmd.dw[1] == (2ULL | (8194ULL << 32)));
	assert(cmd.dw[2] == 0ULL);

	/* INV, INVALL, DISCARD, SYNC */
	nami_its_cmd_inv(&cmd, 0x0008u, 2u);
	assert(cmd.dw[0] == (0x0CULL | (0x0008ULL << 32)) && cmd.dw[1] == 2ULL);
	nami_its_cmd_invall(&cmd, 1u);
	assert(cmd.dw[0] == 0x0DULL && cmd.dw[2] == 1ULL);
	nami_its_cmd_discard(&cmd, 0x0008u, 2u);
	assert(cmd.dw[0] == (0x0FULL | (0x0008ULL << 32)) && cmd.dw[1] == 2ULL);
	nami_its_cmd_sync(&cmd, 0x00020000ULL);
	assert(cmd.dw[0] == 0x05ULL && cmd.dw[2] == 0x00020000ULL);

	/* 2. Command queue ring wrap-around and ring-full backpressure */
	struct nami_its_cmd ring_buf[4]; /* 128 bytes = 4 slots -> max 3 in-flight */
	struct nami_its_cmdq_ring q;
	nami_its_cmdq_init(&q, ring_buf, sizeof(ring_buf));
	uint32_t wr = 0u;
	assert(nami_its_cmdq_push(&q, &cmd, 0u, &wr) && wr == 32u);
	assert(nami_its_cmdq_push(&q, &cmd, 0u, &wr) && wr == 64u);
	assert(nami_its_cmdq_push(&q, &cmd, 0u, &wr) && wr == 96u);
	/* Next push would hit read_off=0 -> ring full! */
	assert(!nami_its_cmdq_push(&q, &cmd, 0u, &wr));
	/* Advance consumer read_off to 64 -> two more pushes succeed and wrap to 32! */
	assert(nami_its_cmdq_push(&q, &cmd, 64u, &wr) && wr == 0u);
	assert(nami_its_cmdq_push(&q, &cmd, 64u, &wr) && wr == 32u);
	assert(!nami_its_cmdq_push(&q, &cmd, 64u, &wr));

	/* 3. LPI ID bitmap allocator (alignment + gap reuse + exhaustion + free) */
	uint64_t bmp[2] = { 0, 0 }; /* 128 LPIs: 8192..8319 */
	uint32_t a1 = nami_its_lpi_alloc(bmp, 128u, 1u, 1u);
	assert(a1 == 8192u);
	/* Request 4 LPIs aligned to 4 -> must skip 8193..8195 and land at 8196 */
	uint32_t a4 = nami_its_lpi_alloc(bmp, 128u, 4u, 4u);
	assert(a4 == 8196u);
	/* Request 2 LPIs aligned to 2 -> fills gap at 8194..8195 */
	uint32_t a2 = nami_its_lpi_alloc(bmp, 128u, 2u, 2u);
	assert(a2 == 8194u);
	/* Free 8196..8199 and reallocate 4 */
	nami_its_lpi_free(bmp, 128u, a4, 4u);
	assert(nami_its_lpi_alloc(bmp, 128u, 4u, 4u) == 8196u);
	/* Oversized request fails cleanly */
	assert(nami_its_lpi_alloc(bmp, 128u, 200u, 1u) == 0u);

	/* 4. FDT msi-map translation (multi-entry + msi-map-mask) */
	uint32_t msi_map[8] = {
		to_be32(0x0000u), to_be32(0x8006u), to_be32(0x1000u), to_be32(0x0100u),
		to_be32(0x0200u), to_be32(0x8007u), to_be32(0x2000u), to_be32(0x0100u),
	};
	uint32_t ph = 0u, did = 0u;
	assert(nami_its_translate_msi_map(msi_map, 8u, 0xFFFFu, 0x0008u, &ph, &did));
	assert(ph == 0x8006u && did == 0x1008u);
	assert(nami_its_translate_msi_map(msi_map, 8u, 0xFFFFu, 0x0210u, &ph, &did));
	assert(ph == 0x8007u && did == 0x2010u);
	/* Mask out upper bus bits */
	assert(nami_its_translate_msi_map(msi_map, 8u, 0x00FFu, 0x0508u, &ph, &did));
	assert(ph == 0x8006u && did == 0x1008u);
	/* Unmapped RID rejected */
	assert(!nami_its_translate_msi_map(msi_map, 8u, 0xFFFFu, 0x0150u, &ph, &did));

	printf("SYS-50 GICV3 ITS C11 TESTS PASS\n");
	return 0;
}
"""

CPP_COMPILE_CHECK = r"""
#include "nami_abi.h"
#include "nami_pcie.h"

static int cpp_cfg_rd(void *, uint8_t, uint8_t, uint16_t, uint8_t, uint32_t *) { return 0; }
static int cpp_cfg_wr(void *, uint8_t, uint8_t, uint16_t, uint8_t, uint32_t) { return 0; }
static int cpp_probe(nami_pcie_dev_t *, const struct nami_pcie_id *) { return 0; }

static const struct nami_pcie_rc_ops g_cpp_rc = {
	NAMI_OPS_INIT(NAMI_PCIE_RC_OPS_ABI_VERSION, struct nami_pcie_rc_ops),
	.name = "cpp-rc",
	.cfg_read = cpp_cfg_rd,
	.cfg_write = cpp_cfg_wr,
	.link_up = nullptr,
	.set_power_state = nullptr,
	.reset = nullptr,
	.map_irq = nullptr,
	.alloc_msi = nullptr,
	.free_msi = nullptr,
	.dma_map = nullptr,
	.dma_unmap = nullptr,
};

static const struct nami_pcie_id g_cpp_ids[] = {
	{ 0x1234u, 0x11e8u, 0u, 0u, 0u, 0u, 0u },
	{ 0u, 0u, 0u, 0u, 0u, 0u, 0u },
};

static const struct nami_pcie_driver g_cpp_drv = {
	NAMI_OPS_INIT(NAMI_PCIE_DRIVER_ABI_VERSION, struct nami_pcie_driver),
	.name = "cpp-drv",
	.id_table = g_cpp_ids,
	.probe = cpp_probe,
	.remove = nullptr,
	.suspend = nullptr,
	.resume = nullptr,
};

int main() {
	(void)g_cpp_rc;
	(void)g_cpp_drv;
	return 0;
}
"""

# Standalone !in_tree PCIe endpoint client kext targeting QEMU's virtual `edu`
# device (1234:11e8). Used BOTH for the exported-SDK compile/prelink test AND
# for live QEMU virt (`-M virt,gic-version=3,its=on -device edu`) MSI verification!
OUT_OF_TREE_PCIE_EDU_KEXT_C = r"""
/*
 * Out-of-tree (!in_tree) standalone PCIe endpoint smoke kext (SYS-50).
 * Binds to QEMU's virtual `edu` PCIe device (1234:11e8) via core/nami_pcie.h
 * with ZERO SoC kext dependencies: reads config space, maps BAR0, checks edu
 * ID & liveness inversion register, allocates a GICv3 ITS MSI vector, raises a
 * live hardware MSI, verifies ISR delivery, and cleanly cleans up.
 */
#include <stdbool.h>
#include <stdint.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_kext.h"
#include "nami_kpi.h"
#include "nami_pcie.h"
#include "nami_startup.h"

NAMI_KEXT_META("nami_ext_pcie_edu", "1.0.0");

#define EDU_REG_ID          0x00u
#define EDU_REG_LIVENESS    0x04u
#define EDU_REG_IRQ_STATUS  0x24u
#define EDU_REG_IRQ_RAISE   0x60u
#define EDU_REG_IRQ_ACK     0x64u

struct edu_state {
	uintptr_t         bar0_va;
	uint64_t          bar0_size;
	volatile uint32_t msi_hits;
	volatile uint32_t last_irq_status;
};

static struct edu_state g_edu;

static inline uint32_t
edu_rd32(uintptr_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
edu_wr32(uintptr_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
}

static void
edu_msi_isr(void *arg)
{
	struct edu_state *st = (struct edu_state *)arg;
	uint32_t status = edu_rd32(st->bar0_va, EDU_REG_IRQ_STATUS);
	st->last_irq_status = status;
	if (status != 0u) {
		edu_wr32(st->bar0_va, EDU_REG_IRQ_ACK, status);
	}
	__atomic_fetch_add(&st->msi_hits, 1u, __ATOMIC_ACQ_REL);
}

static int
edu_probe(nami_pcie_dev_t *dev, const struct nami_pcie_id *id)
{
	(void)id;
	if (nami_pcie_enable_device(dev) != 0) {
		printf("NAMI PCIE EDU: enable_device failed\n");
		return -1;
	}
	(void)nami_pcie_set_master(dev, true);

	uint64_t bar0_sz = 0;
	uintptr_t bar0_va = nami_pcie_map_bar(dev, 0u, NAMI_IO_MAP_DEVICE, &bar0_sz);
	if (bar0_va == 0u || bar0_sz < 0x100u) {
		printf("NAMI PCIE EDU: BAR0 map failed\n");
		return -1;
	}
	g_edu.bar0_va = bar0_va;
	g_edu.bar0_size = bar0_sz;
	g_edu.msi_hits = 0u;
	g_edu.last_irq_status = 0u;
	nami_pcie_dev_set_drvdata(dev, &g_edu);

	uint32_t edu_id = edu_rd32(bar0_va, EDU_REG_ID);
	edu_wr32(bar0_va, EDU_REG_LIVENESS, 0x12345678u);
	uint32_t live = edu_rd32(bar0_va, EDU_REG_LIVENESS);

	uint32_t nvec = 0;
	struct nami_pcie_msi_vector vec;
	int msi_rc = nami_pcie_alloc_msi(dev, 1u, 1u, &nvec);
	if (msi_rc == 0 && nvec >= 1u && nami_pcie_msi_get_vector(dev, 0u, &vec) == 0) {
		if (nami_pcie_msi_attach(dev, 0u, edu_msi_isr, &g_edu) == 0) {
			/* Trigger a live hardware MSI through GICv3 ITS! */
			edu_wr32(bar0_va, EDU_REG_IRQ_RAISE, 0x5Au);
			for (uint32_t spin = 0; spin < 5000000u; spin++) {
				if (__atomic_load_n(&g_edu.msi_hits, __ATOMIC_ACQUIRE) != 0u) {
					break;
				}
			}
			printf("NAMI PCIE EDU: probe OK id=0x%08x live=0x%08x bar0_sz=0x%llx "
			       "msi_lpi=%u msi_db=0x%llx msi_hits=%u irq_status=0x%x\n",
			    edu_id, live, (unsigned long long)bar0_sz,
			    vec.intid, (unsigned long long)vec.doorbell_pa,
			    g_edu.msi_hits, g_edu.last_irq_status);
			(void)nami_pcie_msi_detach(dev, 0u);
		}
		nami_pcie_free_msi(dev);
	} else {
		printf("NAMI PCIE EDU: probe BAR-only id=0x%08x live=0x%08x msi_rc=%d\n",
		    edu_id, live, msi_rc);
	}
	return 0;
}

static const struct nami_pcie_id g_edu_ids[] = {
	{ .vendor_id = 0x1234u, .device_id = 0x11e8u, .driver_data = 0u },
	{ 0 },
};

static const struct nami_pcie_driver g_edu_driver = {
	NAMI_OPS_INIT(NAMI_PCIE_DRIVER_ABI_VERSION, struct nami_pcie_driver),
	.name = "nami-ext-pcie-edu",
	.id_table = g_edu_ids,
	.probe = edu_probe,
	.remove = NULL,
	.suspend = NULL,
	.resume = NULL,
};

static void
ext_pcie_edu_startup(void)
{
	if (nami_kpi_abi_version() != NAMI_KPI_ABI_VERSION) {
		return;
	}
	(void)nami_kpi_its_available();
	(void)nami_pcie_register_driver(&g_edu_driver);
}
NAMI_STARTUP_ENTRY(95, "ext-pcie-edu", ext_pcie_edu_startup);
"""


class TestSys50PcieIts(unittest.TestCase):
    def test_c11_pcie_broker_logic_and_abi(self):
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="sys50-pcie-c11-") as td:
            src = Path(td) / "test_pcie.c"
            exe = Path(td) / "test_pcie"
            src.write_text(PCIE_C11_HARNESS, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}",
                str(NAMI_PCIE_C), str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, f"compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, f"test failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS-50 PCIE BROKER C11 TESTS PASS", run.stdout)

    def test_c11_gic_its_ring_and_lpi_allocator(self):
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="sys50-its-c11-") as td:
            src = Path(td) / "test_its.c"
            exe = Path(td) / "test_its"
            src.write_text(ITS_C11_HARNESS, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-I{PLAT_DIR}",
                str(NAMI_ITS_C), str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, f"compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, f"test failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS-50 GICV3 ITS C11 TESTS PASS", run.stdout)

    def test_cpp20_pcie_header_compiles(self):
        cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory(prefix="sys50-cpp20-") as td:
            src = Path(td) / "test_pcie_cpp.cpp"
            exe = Path(td) / "test_pcie_cpp"
            src.write_text(CPP_COMPILE_CHECK, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}",
                str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, f"C++20 compile failed:\n{res.stderr}")

    def test_out_of_tree_pcie_kext_exported_sdk_smoke(self):
        """Export nami-kext-sdk, compile !in_tree PCIe client kext (also with V1_COMPAT=0), prelink."""
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="sys50-sdk-smoke-") as td:
            tmp = Path(td)
            sdk_dir = tmp / "nami-kext-sdk"
            sdk_manifest = mk_kext.export_nami_kext_sdk(sdk_dir, repo_root=REPO_ROOT)
            self.assertEqual(sdk_manifest["kpi_abi_version"], 1)
            self.assertTrue((sdk_dir / "include" / "nami" / "core" / "nami_pcie.h").is_file())

            src = tmp / "nami_ext_pcie_edu.c"
            out_kext = tmp / "NamiExtPcieEdu.kext"
            src.write_text(OUT_OF_TREE_PCIE_EDU_KEXT_C, encoding="utf-8")

            # Compile strictly against the exported standalone SDK (!in_tree)
            info = mk_kext.compile_kext([src], out_kext, sdk_dir=sdk_dir, in_tree=False)
            meta = info["meta"]
            self.assertEqual(meta["name"], "nami_ext_pcie_edu")
            self.assertEqual(meta["kpi_abi_version"], 1)

            undefs = set(meta["undef_symbols"])
            for expected in (
                "_nami_kpi_abi_version",
                "_nami_kpi_its_available",
                "_nami_pcie_register_driver",
                "_nami_pcie_enable_device",
                "_nami_pcie_set_master",
                "_nami_pcie_map_bar",
                "_nami_pcie_alloc_msi",
                "_nami_pcie_msi_get_vector",
                "_nami_pcie_msi_attach",
                "_nami_pcie_msi_detach",
                "_nami_pcie_free_msi",
            ):
                self.assertIn(expected, undefs, f"missing expected PCIe/ITS import {expected}")

            # Zero SoC kext imports
            forbidden_prefixes = (
                "_nami_geni_", "_nami_tlmm_", "_nami_spmi_", "_sweet_spmi_", "_sweet_rpmh_", "_qcom_"
            )
            bad = sorted(s for s in undefs if s.startswith(forbidden_prefixes))
            self.assertEqual(bad, [], f"unexpected vendor/SoC imports: {bad}")

            # Verify -DNAMI_KPI_ABI_V1_COMPAT=0 also compiles cleanly
            out_kext_v2 = tmp / "NamiExtPcieEduNoV1.kext"
            info_v2 = mk_kext.compile_kext(
                [src], out_kext_v2, sdk_dir=sdk_dir, in_tree=False,
                extra_cflags=["-DNAMI_KPI_ABI_V1_COMPAT=0"],
            )
            self.assertEqual(info_v2["meta"]["name"], "nami_ext_pcie_edu")

            # If NAMI_NO_DRIVERS=1 kernel already includes SYS-50 symbols, verify prelink
            if DEFAULT_NODRIVERS_KERNEL.is_file():
                base_syms, _ = nkl.extract_kernel_symbols(DEFAULT_NODRIVERS_KERNEL)
                if "_nami_pcie_register_driver" in base_syms:
                    self.assertIn("_nami_kpi_its_alloc_msi", base_syms)
                    adt_path = tmp / "qemu.adt"
                    r_adt = subprocess.run(
                        [sys.executable, str(TOOLS_DIR / "mkadt.py"), str(adt_path), "--qemu", "--cpus", "2"],
                        capture_output=True, text=True, check=False,
                    )
                    self.assertEqual(r_adt.returncode, 0, r_adt.stderr)
                    _, pinfo = mkpayload.build(
                        str(DEFAULT_NODRIVERS_KERNEL),
                        str(adt_path),
                        "debug=0x8 serial=3 -v cpus=2",
                        kext_paths=[str(out_kext)],
                    )
                    self.assertIsNotNone(pinfo["kexts"])
                    self.assertEqual(pinfo["kexts"]["count"], 1)
                    self.assertEqual(pinfo["kexts"]["kexts"][0]["name"], "nami_ext_pcie_edu")


if __name__ == "__main__":
    unittest.main()
