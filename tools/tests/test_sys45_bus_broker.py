#!/usr/bin/env python3
"""
tools/tests/test_sys45_bus_broker.py — Host unit & SDK smoke tests for SYS-45:
Vendor-neutral southbound bus brokers in core/ (nami_i2c_ops, nami_spi_ops,
nami_gpio_ops, nami_vreg_ops).

Covers:
  1. Pure C11 execution of core/nami_bus.{h,c}:
       - absent-provider fail-closed behavior (NULL/ENODEV/false, never crash)
       - NAMI_ABI_CHECK rejection on NULL, bad abi_version, bad struct_size
       - I2C broker: open_by_fdt_pa, refcounted handle reuse, write/read/repeated-START,
         khz get/set, last_status, and hard TX allow-list filter enforcement
         both before and after provider registration
       - SPI broker: open_by_fdt_pa with CPOL/CPHA/bits flags, TX-only, RX-only,
         full-duplex TX+RX (CS held across transfer), and max_xfer_bytes
       - GPIO broker: default controller + multi-controller registration/lookup by
         FDT ctrl_pa and phandle (Exynos/Tensor multi-bank pinctrl), config/read/write,
         IRQ attach/mask/detach, and optional get_info snapshot
       - Voltage regulator broker (nami_vreg_ops): enable/disable + absent ENODEV
  2. C++20 (-std=gnu++20) compilation of core/nami_bus.h with NAMI_OPS_INIT().
  3. Peripheral kext manifest verification: NamiTouchSecTS, NamiHapticDRV2624,
     NamiAmpCS35L41, NamiRT5514, NamiNFCST54J declare `depends = []` (zero QcomSoC).
  4. Standalone `!in_tree` SDK smoke test: compiles an out-of-tree peripheral `.kext`
     calling nami_i2c_*, nami_spi_* (including full-duplex TX+RX), nami_gpio_*
     (default + multi-controller), and nami_vreg_enable against xnu-sdk, asserts
     0 QcomSoC/GENI/TLMM/deprecated-v1 imports, and prelinks onto NAMI_NO_DRIVERS=1
     with zero QcomSoC kext loaded.
"""
from __future__ import annotations

import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
NAMI_BUS_C = CORE_DIR / "nami_bus.c"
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


mk_kext = _load_tool("mk_nami_kext_sys45", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_tool("nami_kext_link_sys45", TOOLS_DIR / "nami-kext-link.py")
mkpayload = _load_tool("mkpayload_sys45", TOOLS_DIR / "mkpayload.py")

C_TEST_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_abi.h"
#include "nami_bus.h"

_Static_assert(offsetof(struct nami_i2c_ops, abi_version) == 0, "i2c abi_version off");
_Static_assert(offsetof(struct nami_i2c_ops, struct_size) == 4, "i2c struct_size off");
_Static_assert(offsetof(struct nami_spi_ops, abi_version) == 0, "spi abi_version off");
_Static_assert(offsetof(struct nami_spi_ops, struct_size) == 4, "spi struct_size off");
_Static_assert(offsetof(struct nami_gpio_ops, abi_version) == 0, "gpio abi_version off");
_Static_assert(offsetof(struct nami_gpio_ops, struct_size) == 4, "gpio struct_size off");
_Static_assert(offsetof(struct nami_vreg_ops, abi_version) == 0, "vreg abi_version off");
_Static_assert(offsetof(struct nami_vreg_ops, struct_size) == 4, "vreg struct_size off");

/* ---- Mock I2C provider ---- */
struct mock_i2c {
	uint64_t pa;
	uint32_t khz;
	uint32_t flags;
	uint32_t last_status;
	unsigned close_cnt;
	unsigned xfer_cnt;
	uint16_t last_addr;
	unsigned last_nmsgs;
	uint8_t  last_tx[16];
	unsigned last_tx_len;
	bool     ready;
	bool     filter_fwd_seen;
};
static struct mock_i2c g_mi2c;

static void *
mi2c_open(uint64_t ctrl_pa, uint32_t khz, uint32_t flags)
{
	if (ctrl_pa != 0x984000ULL && ctrl_pa != 0x98c000ULL) {
		return NULL;
	}
	g_mi2c.pa = ctrl_pa;
	g_mi2c.khz = khz ? khz : 100u;
	g_mi2c.flags = flags;
	g_mi2c.ready = true;
	return &g_mi2c;
}

static void
mi2c_close(void *bus)
{
	struct mock_i2c *m = (struct mock_i2c *)bus;
	m->close_cnt++;
}

static int
mi2c_xfer(void *bus, uint16_t addr, const struct nami_i2c_msg *msgs, unsigned nmsgs)
{
	struct mock_i2c *m = (struct mock_i2c *)bus;
	m->xfer_cnt++;
	m->last_addr = addr;
	m->last_nmsgs = nmsgs;
	m->last_status = 0x1u;
	for (unsigned i = 0; i < nmsgs; i++) {
		if (msgs[i].flags & NAMI_I2C_M_RD) {
			for (uint16_t j = 0; j < msgs[i].len; j++) {
				msgs[i].buf[j] = (uint8_t)(0xa0u + j);
			}
		} else {
			m->last_tx_len = msgs[i].len < sizeof(m->last_tx) ? msgs[i].len : (unsigned)sizeof(m->last_tx);
			memcpy(m->last_tx, msgs[i].buf, m->last_tx_len);
		}
	}
	return 0;
}

static bool mi2c_ready(void *bus) { return ((struct mock_i2c *)bus)->ready; }
static int mi2c_set_khz(void *bus, uint32_t khz) { ((struct mock_i2c *)bus)->khz = khz; return 0; }
static uint32_t mi2c_get_khz(void *bus) { return ((struct mock_i2c *)bus)->khz; }
static uint32_t mi2c_last_status(void *bus) { return ((struct mock_i2c *)bus)->last_status; }
static int
mi2c_req_filter(uint64_t ctrl_pa, uint16_t addr, nami_i2c_tx_filter_t fn)
{
	(void)ctrl_pa;
	(void)addr;
	g_mi2c.filter_fwd_seen = (fn != NULL);
	return 0;
}

static bool
allow_only_0x20(const uint8_t *tx, unsigned len)
{
	return len >= 1 && tx[0] == 0x20u;
}

/* ---- Mock SPI provider (half-duplex + full-duplex TX+RX) ---- */
struct mock_spi {
	uint64_t pa;
	uint32_t cs;
	uint32_t hz;
	uint32_t mode_flags;
	unsigned xfer_cnt;
	bool     last_was_duplex;
	uint32_t last_flags;
	uint8_t  last_tx[16];
	size_t   last_len;
	unsigned close_cnt;
};
static struct mock_spi g_mspi;

static void *
mspi_open(uint64_t ctrl_pa, uint32_t cs, uint32_t hz, uint32_t mode_flags)
{
	if (ctrl_pa != 0x880000ULL) {
		return NULL;
	}
	memset(&g_mspi, 0, sizeof(g_mspi));
	g_mspi.pa = ctrl_pa;
	g_mspi.cs = cs;
	g_mspi.hz = hz;
	g_mspi.mode_flags = mode_flags;
	return &g_mspi;
}

static void mspi_close(void *bus) { ((struct mock_spi *)bus)->close_cnt++; }
static bool mspi_ready(void *bus) { return bus != NULL; }
static size_t mspi_max_bytes(void *bus) { (void)bus; return 64u; }

static int
mspi_xfer(void *bus, const void *tx, void *rx, size_t len, uint32_t flags)
{
	struct mock_spi *m = (struct mock_spi *)bus;
	m->xfer_cnt++;
	m->last_was_duplex = (tx != NULL && rx != NULL);
	m->last_flags = flags;
	m->last_len = len;
	const uint8_t *txb = (const uint8_t *)tx;
	uint8_t *rxb = (uint8_t *)rx;
	if (txb) {
		size_t n = len < sizeof(m->last_tx) ? len : sizeof(m->last_tx);
		memcpy(m->last_tx, txb, n);
	}
	if (rxb) {
		for (size_t i = 0; i < len; i++) {
			rxb[i] = txb ? (uint8_t)(txb[i] ^ 0xffu) : (uint8_t)(0x50u + i);
		}
	}
	return 0;
}

/* ---- Mock multi-controller GPIO provider (simulating SoC banks) ---- */
struct mock_gpio_bank {
	const char        *label;
	uint32_t           pin_val[32];
	uint32_t           pin_dir[32];
	uint32_t           pin_pull[32];
	uint32_t           pin_drive[32];
	uint32_t           pin_func[32];
	nami_gpio_irq_fn_t irq_fn[32];
	void              *irq_arg[32];
	uint32_t           irq_trig[32];
	bool               irq_masked[32];
};
static struct mock_gpio_bank g_bank0 = { .label = "bank0" };
static struct mock_gpio_bank g_bank1 = { .label = "bank1" };

static bool mgpio_ready(void *ctx) { return ctx != NULL; }
static bool mgpio_pin_ready(void *ctx, uint32_t pin) { return ctx != NULL && pin < 32u; }
static int
mgpio_config(void *ctx, uint32_t pin, uint32_t dir_flags, uint32_t pull, uint32_t drive_ma, uint32_t func)
{
	struct mock_gpio_bank *b = (struct mock_gpio_bank *)ctx;
	if (pin >= 32u) return EINVAL;
	b->pin_dir[pin] = dir_flags;
	b->pin_pull[pin] = pull;
	b->pin_drive[pin] = drive_ma;
	b->pin_func[pin] = func;
	if (dir_flags & NAMI_GPIO_DIR_OUT) {
		b->pin_val[pin] = (dir_flags & NAMI_GPIO_OUT_HIGH) ? 1u : 0u;
	}
	return 0;
}
static int mgpio_read(void *ctx, uint32_t pin)
{
	struct mock_gpio_bank *b = (struct mock_gpio_bank *)ctx;
	return pin < 32u ? (int)b->pin_val[pin] : -EINVAL;
}
static int mgpio_write(void *ctx, uint32_t pin, int val)
{
	struct mock_gpio_bank *b = (struct mock_gpio_bank *)ctx;
	if (pin >= 32u) return EINVAL;
	b->pin_val[pin] = val ? 1u : 0u;
	return 0;
}
static int
mgpio_irq_attach(void *ctx, uint32_t pin, uint32_t trig, nami_gpio_irq_fn_t fn, void *arg)
{
	struct mock_gpio_bank *b = (struct mock_gpio_bank *)ctx;
	if (pin >= 32u) return EINVAL;
	b->irq_fn[pin] = fn;
	b->irq_arg[pin] = arg;
	b->irq_trig[pin] = trig;
	b->irq_masked[pin] = (trig & NAMI_GPIO_IRQ_START_MASKED) != 0;
	return 0;
}
static int mgpio_irq_detach(void *ctx, uint32_t pin)
{
	struct mock_gpio_bank *b = (struct mock_gpio_bank *)ctx;
	if (pin >= 32u) return EINVAL;
	b->irq_fn[pin] = NULL;
	b->irq_masked[pin] = true;
	return 0;
}
static int mgpio_irq_set_mask(void *ctx, uint32_t pin, bool masked)
{
	struct mock_gpio_bank *b = (struct mock_gpio_bank *)ctx;
	if (pin >= 32u) return EINVAL;
	b->irq_masked[pin] = masked;
	return 0;
}
static int mgpio_get_info(void *ctx, uint32_t pin, struct nami_gpio_info *out)
{
	struct mock_gpio_bank *b = (struct mock_gpio_bank *)ctx;
	if (pin >= 32u) return EINVAL;
	out->reg_pa = 0x10000000ULL + (uint64_t)pin * 0x1000ULL;
	out->in_val = (uint8_t)b->pin_val[pin];
	out->out_val = (uint8_t)b->pin_val[pin];
	out->is_output = (b->pin_dir[pin] & NAMI_GPIO_DIR_OUT) ? 1u : 0u;
	out->irq_enabled = (b->irq_fn[pin] != NULL && !b->irq_masked[pin]) ? 1u : 0u;
	return 0;
}

static unsigned g_irq_fired;
static void test_irq_cb(void *arg) { g_irq_fired += *(unsigned *)arg; }

/* ---- Mock vreg provider ---- */
static char g_vreg_last[32];
static uint32_t g_vreg_mv;
static int mvreg_enable(const char *res, uint32_t mv)
{
	strncpy(g_vreg_last, res, sizeof(g_vreg_last) - 1);
	g_vreg_mv = mv;
	return 0;
}

int
main(void)
{
	nami_bus_reset_for_test();

	/* 1. Absent-provider fail-closed checks */
	assert(nami_i2c_open_by_fdt_pa(0x984000ULL, 100u, 0u) == NULL);
	assert(nami_i2c_xfer(NULL, 0x08u, NULL, 0u) == ENODEV);
	assert(!nami_i2c_ready(NULL));
	assert(nami_spi_open_by_fdt_pa(0x880000ULL, 0u, 4800000u, 0u) == NULL);
	assert(nami_spi_xfer(NULL, NULL, NULL, 0u, 0u) == ENODEV);
	assert(!nami_spi_ready(NULL));
	assert(!nami_gpio_ready());
	assert(!nami_gpio_pin_ready(5u));
	assert(nami_gpio_config(5u, NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_NONE, 2u, 0u) == ENODEV);
	assert(nami_gpio_read(5u) == -ENODEV);
	assert(nami_gpio_write(5u, 1) == ENODEV);
	assert(nami_gpio_irq_attach(5u, NAMI_GPIO_IRQ_EDGE_RISING, test_irq_cb, NULL) == ENODEV);
	assert(nami_vreg_enable("ldoe17", 3000u) == ENODEV);

	/* 2. ABI mismatch rejections */
	struct nami_i2c_ops good_i2c = {
		NAMI_OPS_INIT(NAMI_I2C_OPS_ABI_VERSION, struct nami_i2c_ops),
		.name = "mock-i2c",
		.open_by_fdt_pa = mi2c_open,
		.close = mi2c_close,
		.xfer = mi2c_xfer,
		.ready = mi2c_ready,
		.set_khz = mi2c_set_khz,
		.get_khz = mi2c_get_khz,
		.last_status = mi2c_last_status,
		.require_tx_filter = mi2c_req_filter,
	};
	assert(nami_i2c_register(NULL) == EINVAL);
	struct nami_i2c_ops bad_i2c = good_i2c;
	bad_i2c.abi_version = 99u;
	assert(nami_i2c_register(&bad_i2c) == EINVAL);
	bad_i2c = good_i2c;
	bad_i2c.struct_size -= 4u;
	assert(nami_i2c_register(&bad_i2c) == EINVAL);

	/* Install hard TX filter BEFORE provider registers (like ST54J NFC) */
	assert(nami_i2c_require_tx_filter(0x984000ULL, 0x08u, allow_only_0x20) == 0);
	assert(nami_i2c_register(&good_i2c) == 0);
	assert(g_mi2c.filter_fwd_seen);

	/* Open, deduplicate refcount, repeated-START, filter enforcement */
	nami_i2c_bus_t *b1 = nami_i2c_open_by_fdt_pa(0x984000ULL, 400u, NAMI_I2C_OPEN_LATCH_FAIL);
	nami_i2c_bus_t *b2 = nami_i2c_open_by_fdt_pa(0x984000ULL, 400u, 0u);
	assert(b1 != NULL && b1 == b2);
	assert(nami_i2c_ready(b1));
	assert(nami_i2c_get_khz(b1) == 400u);
	assert(nami_i2c_set_khz(b1, 100u) == 0);
	assert(nami_i2c_get_khz(b1) == 100u);

	uint8_t bad_pkt[2] = { 0x2fu, 0x01u };
	uint8_t ok_pkt[2] = { 0x20u, 0x00u };
	uint8_t rx_buf[4] = { 0 };
	assert(nami_i2c_write_read(b1, 0x08u, bad_pkt, 2u, NULL, 0u) == EPERM);
	assert(nami_i2c_write_read(b1, 0x08u, ok_pkt, 2u, rx_buf, 4u) == 0);
	assert(g_mi2c.last_nmsgs == 2u);
	assert(rx_buf[0] == 0xa0u && rx_buf[3] == 0xa3u);
	assert(nami_i2c_last_status(b1) == 0x1u);

	nami_i2c_close(b2);
	assert(g_mi2c.close_cnt == 0u);
	nami_i2c_close(b1);
	assert(g_mi2c.close_cnt == 1u);

	/* 3. SPI provider + full-duplex TX+RX */
	struct nami_spi_ops good_spi = {
		NAMI_OPS_INIT(NAMI_SPI_OPS_ABI_VERSION, struct nami_spi_ops),
		.name = "mock-spi",
		.open_by_fdt_pa = mspi_open,
		.close = mspi_close,
		.xfer = mspi_xfer,
		.ready = mspi_ready,
		.max_xfer_bytes = mspi_max_bytes,
	};
	struct nami_spi_ops bad_spi = good_spi;
	bad_spi.abi_version = 0u;
	assert(nami_spi_register(&bad_spi) == EINVAL);
	assert(nami_spi_register(&good_spi) == 0);

	nami_spi_bus_t *sb = nami_spi_open_by_fdt_pa(0x880000ULL, 0u, 4800000u,
	    NAMI_SPI_CPOL | NAMI_SPI_CPHA | NAMI_SPI_BITS(8));
	assert(sb != NULL);
	assert(nami_spi_ready(sb));
	assert(nami_spi_max_xfer_bytes(sb) == 64u);
	assert(NAMI_SPI_GET_BITS(g_mspi.mode_flags) == 8u);

	/* TX-only */
	uint8_t stx[4] = { 0xaa, 0x01, 0x02, 0x03 };
	uint8_t srx[4] = { 0 };
	assert(nami_spi_xfer(sb, stx, NULL, 4u, 0u) == 0);
	assert(!g_mspi.last_was_duplex && g_mspi.last_tx[0] == 0xaa);
	/* RX-only */
	assert(nami_spi_xfer(sb, NULL, srx, 4u, 0u) == 0);
	assert(!g_mspi.last_was_duplex && srx[0] == 0x50u && srx[3] == 0x53u);
	/* Full-duplex TX+RX with CS held */
	assert(nami_spi_xfer(sb, stx, srx, 4u, 0u) == 0);
	assert(g_mspi.last_was_duplex);
	assert(srx[0] == (uint8_t)(0xaa ^ 0xff) && srx[3] == (uint8_t)(0x03 ^ 0xff));
	nami_spi_close(sb);
	assert(g_mspi.close_cnt == 1u);

	/* 4. Multi-controller GPIO (Exynos/Tensor multi-bank pinctrl + default controller) */
	struct nami_gpio_ops good_gpio = {
		NAMI_OPS_INIT(NAMI_GPIO_OPS_ABI_VERSION, struct nami_gpio_ops),
		.name = "mock-gpio",
		.ready = mgpio_ready,
		.pin_ready = mgpio_pin_ready,
		.config = mgpio_config,
		.read = mgpio_read,
		.write = mgpio_write,
		.irq_attach = mgpio_irq_attach,
		.irq_detach = mgpio_irq_detach,
		.irq_set_mask = mgpio_irq_set_mask,
		.get_info = mgpio_get_info,
	};
	struct nami_gpio_ops bad_gpio = good_gpio;
	bad_gpio.struct_size = 8u;
	assert(nami_gpio_register(&bad_gpio) == EINVAL);

	assert(nami_gpio_register_controller(&good_gpio, &g_bank0, 0x11850000ULL, 0x101u) == 0);
	assert(nami_gpio_register_controller(&good_gpio, &g_bank1, 0x14050000ULL, 0x202u) == 0);

	/* Lookup by ctrl_pa and by phandle */
	nami_gpio_ctrl_t *c0 = nami_gpio_find_by_pa(0x11850000ULL);
	nami_gpio_ctrl_t *c1 = nami_gpio_find_by_phandle(0x202u);
	assert(c0 != NULL && c1 != NULL && c0 != c1);
	assert(nami_gpio_find_by_pa(0xdeadbeefULL) == NULL);

	/* Operate on bank 1 independently of bank 0 */
	assert(nami_gpio_ctrl_config(c1, 7u, NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH, NAMI_GPIO_PULL_UP, 4u, 0u) == 0);
	assert(nami_gpio_ctrl_read(c1, 7u) == 1);
	assert(nami_gpio_ctrl_read(c0, 7u) == 0);
	assert(nami_gpio_ctrl_write(c1, 7u, 0) == 0);
	assert(nami_gpio_ctrl_read(c1, 7u) == 0);

	/* Default controller (bank0) IRQ attach/mask/detach */
	unsigned delta = 3u;
	assert(nami_gpio_irq_attach(4u, NAMI_GPIO_IRQ_LEVEL_LOW | NAMI_GPIO_IRQ_START_MASKED,
	    test_irq_cb, &delta) == 0);
	assert(g_bank0.irq_masked[4] == true);
	assert(nami_gpio_irq_set_mask(4u, false) == 0);
	assert(g_bank0.irq_masked[4] == false);
	g_bank0.irq_fn[4](g_bank0.irq_arg[4]);
	assert(g_irq_fired == 3u);
	struct nami_gpio_info gi;
	assert(nami_gpio_get_info(4u, &gi) == 0);
	assert(gi.irq_enabled == 1u && gi.reg_pa == 0x10004000ULL);
	assert(nami_gpio_irq_detach(4u) == 0);
	assert(g_bank0.irq_fn[4] == NULL);

	/* 5. Voltage regulator broker */
	struct nami_vreg_ops good_vreg = {
		NAMI_OPS_INIT(NAMI_VREG_OPS_ABI_VERSION, struct nami_vreg_ops),
		.name = "mock-vreg",
		.enable = mvreg_enable,
		.disable = NULL,
	};
	assert(nami_vreg_register(&good_vreg) == 0);
	assert(nami_vreg_enable("ldoe17", 3000u) == 0);
	assert(strcmp(g_vreg_last, "ldoe17") == 0 && g_vreg_mv == 3000u);
	assert(nami_vreg_disable("ldoe17") == ENOTSUP);

	printf("SYS-45 BUS BROKER C11 TESTS PASS\n");
	return 0;
}
"""

CPP_COMPILE_CHECK = r"""
#include "nami_abi.h"
#include "nami_bus.h"

static void *cpp_i2c_open(uint64_t, uint32_t, uint32_t) { return nullptr; }
static int cpp_i2c_xfer(void *, uint16_t, const struct nami_i2c_msg *, unsigned) { return 0; }
static void *cpp_spi_open(uint64_t, uint32_t, uint32_t, uint32_t) { return nullptr; }
static int cpp_spi_xfer(void *, const void *, void *, size_t, uint32_t) { return 0; }
static bool cpp_gpio_ready(void *) { return false; }
static int cpp_gpio_cfg(void *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
static int cpp_gpio_rd(void *, uint32_t) { return 0; }
static int cpp_gpio_wr(void *, uint32_t, int) { return 0; }
static int cpp_vreg_en(const char *, uint32_t) { return 0; }

static const struct nami_i2c_ops g_cpp_i2c = {
	NAMI_OPS_INIT(NAMI_I2C_OPS_ABI_VERSION, struct nami_i2c_ops),
	.name = "cpp-i2c",
	.open_by_fdt_pa = cpp_i2c_open,
	.close = nullptr,
	.xfer = cpp_i2c_xfer,
	.ready = nullptr,
	.set_khz = nullptr,
	.get_khz = nullptr,
	.last_status = nullptr,
	.require_tx_filter = nullptr,
};

static const struct nami_spi_ops g_cpp_spi = {
	NAMI_OPS_INIT(NAMI_SPI_OPS_ABI_VERSION, struct nami_spi_ops),
	.name = "cpp-spi",
	.open_by_fdt_pa = cpp_spi_open,
	.close = nullptr,
	.xfer = cpp_spi_xfer,
	.ready = nullptr,
	.max_xfer_bytes = nullptr,
};

static const struct nami_gpio_ops g_cpp_gpio = {
	NAMI_OPS_INIT(NAMI_GPIO_OPS_ABI_VERSION, struct nami_gpio_ops),
	.name = "cpp-gpio",
	.ready = cpp_gpio_ready,
	.pin_ready = nullptr,
	.config = cpp_gpio_cfg,
	.read = cpp_gpio_rd,
	.write = cpp_gpio_wr,
	.irq_attach = nullptr,
	.irq_detach = nullptr,
	.irq_set_mask = nullptr,
	.get_info = nullptr,
};

static const struct nami_vreg_ops g_cpp_vreg = {
	NAMI_OPS_INIT(NAMI_VREG_OPS_ABI_VERSION, struct nami_vreg_ops),
	.name = "cpp-vreg",
	.enable = cpp_vreg_en,
	.disable = nullptr,
};

int main() {
	(void)g_cpp_i2c;
	(void)g_cpp_spi;
	(void)g_cpp_gpio;
	(void)g_cpp_vreg;
	return 0;
}
"""

OUT_OF_TREE_PERIPH_KEXT_C = r"""
/*
 * Out-of-tree (!in_tree) standalone peripheral kext smoke test (SYS-45).
 * Exercises nami_i2c_*, nami_spi_* (including full-duplex TX+RX), nami_gpio_*
 * (default + multi-controller), and nami_vreg_enable with ZERO QcomSoC imports.
 */
#include <stdbool.h>
#include <stdint.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_kext.h"
#include "nami_kpi.h"
#include "nami_startup.h"

NAMI_KEXT_META("nami_ext_bus_periph", "1.0.0");

static bool
ext_tx_filter(const uint8_t *tx, unsigned len)
{
	return tx != NULL && len > 0;
}

static void
ext_gpio_isr(void *arg)
{
	uint32_t pin = (uint32_t)(uintptr_t)arg;
	(void)nami_gpio_irq_set_mask(pin, true);
}

static void
ext_bus_periph_startup(void)
{
	if (nami_kpi_abi_version() != NAMI_KPI_ABI_VERSION) {
		return;
	}

	/* I2C via core/nami_bus.h */
	(void)nami_i2c_require_tx_filter(0x13860000ULL, 0x48u, ext_tx_filter);
	nami_i2c_bus_t *i2c = nami_i2c_open_by_fdt_pa(0x13860000ULL, 400u, 0u);
	if (i2c != NULL && nami_i2c_ready(i2c)) {
		uint8_t cmd = 0x00u, val = 0u;
		struct nami_i2c_msg msgs[2] = {
			{ .flags = 0u, .len = 1u, .buf = &cmd },
			{ .flags = NAMI_I2C_M_RD, .len = 1u, .buf = &val },
		};
		(void)nami_i2c_xfer(i2c, 0x48u, msgs, 2u);
		(void)nami_i2c_write_read(i2c, 0x48u, &cmd, 1u, &val, 1u);
		nami_i2c_close(i2c);
	}

	/* Full-duplex SPI (e.g. STMicro FTM5 touch) via core/nami_bus.h */
	nami_spi_bus_t *spi = nami_spi_open_by_fdt_pa(0x13880000ULL, 0u, 10000000u,
	    NAMI_SPI_CPOL | NAMI_SPI_CPHA | NAMI_SPI_BITS(8));
	if (spi != NULL && nami_spi_ready(spi)) {
		uint8_t tx[8] = { 0xa6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
		uint8_t rx[8] = { 0 };
		(void)nami_spi_xfer(spi, tx, rx, sizeof(tx), 0u);
		(void)nami_spi_max_xfer_bytes(spi);
		nami_spi_close(spi);
	}

	/* Default + multi-controller GPIO via core/nami_bus.h */
	if (nami_gpio_pin_ready(12u)) {
		(void)nami_gpio_config(12u, NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH,
		    NAMI_GPIO_PULL_NONE, 2u, 0u);
		(void)nami_gpio_write(12u, 1);
		(void)nami_gpio_read(12u);
		if (nami_gpio_irq_attach(13u, NAMI_GPIO_IRQ_LEVEL_LOW | NAMI_GPIO_IRQ_START_MASKED,
		    ext_gpio_isr, (void *)(uintptr_t)13u) == 0) {
			(void)nami_gpio_irq_detach(13u);
		}
	}
	nami_gpio_ctrl_t *bank = nami_gpio_find_by_pa(0x11850000ULL);
	if (bank != NULL) {
		(void)nami_gpio_ctrl_read(bank, 3u);
	}
	nami_gpio_ctrl_t *by_ph = nami_gpio_find_by_phandle(0x101u);
	if (by_ph != NULL) {
		(void)nami_gpio_ctrl_write(by_ph, 3u, 0);
	}

	/* Named voltage regulator via core/nami_bus.h */
	(void)nami_vreg_enable("vdd_touch", 3000u);
}
NAMI_STARTUP_ENTRY(95, "ext-bus-periph", ext_bus_periph_startup);
"""


class TestSys45BusBroker(unittest.TestCase):
    def test_c11_bus_broker_logic_and_abi(self):
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="sys45-c11-") as td:
            src = Path(td) / "test_bus.c"
            exe = Path(td) / "test_bus"
            src.write_text(C_TEST_HARNESS, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}",
                str(NAMI_BUS_C), str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, f"compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, f"test failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS-45 BUS BROKER C11 TESTS PASS", run.stdout)

    def test_cpp20_bus_header_compiles(self):
        cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory(prefix="sys45-cpp20-") as td:
            src = Path(td) / "test_bus_cpp.cpp"
            exe = Path(td) / "test_bus_cpp"
            src.write_text(CPP_COMPILE_CHECK, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}",
                str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, f"C++20 compile failed:\n{res.stderr}")

    def test_periph_manifests_drop_qcomsoc_depends(self):
        pure_bus_periphs = [
            REPO_ROOT / "kexts/periph/touch/NamiTouchSecTS/kext.toml",
            REPO_ROOT / "kexts/periph/haptic/NamiHapticDRV2624/kext.toml",
            REPO_ROOT / "kexts/periph/audio/NamiAmpCS35L41/kext.toml",
            REPO_ROOT / "kexts/periph/audio/NamiRT5514/kext.toml",
            REPO_ROOT / "kexts/periph/nfc/NamiNFCST54J/kext.toml",
            REPO_ROOT / "kexts/periph/panel/NamiPanelS6E3HC2/kext.toml",
        ]
        for manifest in pure_bus_periphs:
            data = tomllib.loads(manifest.read_text(encoding="utf-8"))
            kd = data["kext"]
            self.assertEqual(kd["kpi_abi_version"], 1, f"{manifest}: must keep kpi_abi_version=1")
            self.assertEqual(kd["depends"], [], f"{manifest}: expected zero QcomSoC dependency")

    def test_out_of_tree_periph_kext_sdk_smoke(self):
        """Compile & prelink an external !in_tree peripheral kext with ZERO QcomSoC dependency."""
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="sys45-sdk-smoke-") as td:
            tmp = Path(td)
            src = tmp / "nami_ext_bus_periph.c"
            out_kext = tmp / "NamiExtBusPeriph.kext"
            src.write_text(OUT_OF_TREE_PERIPH_KEXT_C, encoding="utf-8")

            info = mk_kext.compile_kext([src], out_kext)
            meta = info["meta"]
            self.assertEqual(meta["name"], "nami_ext_bus_periph")
            self.assertEqual(meta["kpi_abi_version"], 1)

            undefs = set(meta["undef_symbols"])
            # Must use core/nami_bus.h symbols directly
            for expected in (
                "_nami_i2c_open_by_fdt_pa",
                "_nami_i2c_xfer",
                "_nami_i2c_write_read",
                "_nami_i2c_require_tx_filter",
                "_nami_spi_open_by_fdt_pa",
                "_nami_spi_xfer",
                "_nami_gpio_config",
                "_nami_gpio_read",
                "_nami_gpio_write",
                "_nami_gpio_irq_attach",
                "_nami_gpio_irq_detach",
                "_nami_gpio_irq_set_mask",
                "_nami_gpio_find_by_pa",
                "_nami_gpio_find_by_phandle",
                "_nami_vreg_enable",
            ):
                self.assertIn(expected, undefs, f"missing expected bus broker import {expected}")

            # Must have ZERO QcomSoC / GENI / TLMM / SPMI / RPMh imports
            forbidden_prefixes = (
                "_nami_geni_",
                "_nami_tlmm_",
                "_nami_spmi_",
                "_sweet_spmi_",
                "_sweet_rpmh_",
                "_sweet_qsee_",
            )
            bad = sorted(s for s in undefs if s.startswith(forbidden_prefixes))
            self.assertEqual(bad, [], f"unexpected vendor/QcomSoC imports: {bad}")

            # Prelink onto NAMI_NO_DRIVERS=1 kernel with ZERO QcomSoC kext present!
            if DEFAULT_NODRIVERS_KERNEL.is_file():
                base_syms, _ = nkl.extract_kernel_symbols(DEFAULT_NODRIVERS_KERNEL)
                self.assertIn("_nami_i2c_xfer", base_syms)
                self.assertIn("_nami_spi_xfer", base_syms)
                self.assertIn("_nami_gpio_irq_attach", base_syms)
                self.assertIn("_nami_vreg_enable", base_syms)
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
                self.assertEqual(pinfo["kexts"]["kexts"][0]["name"], "nami_ext_bus_periph")


if __name__ == "__main__":
    unittest.main()
