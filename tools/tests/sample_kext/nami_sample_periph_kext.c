/*
 * nami_sample_periph_kext.c — Minimal standalone !in_tree peripheral kext (SYS-52).
 *
 * Proves external peripheral drivers compile cleanly against the exported
 * `nami-kext-sdk` with:
 *   - -DNAMI_KPI_ABI_V1_COMPAT=0 (zero deprecated v1 KPI shims)
 *   - zero QcomSoC / vendor kext dependencies (uses nami_bus.h + nami_kpi.h + nami_profile.h)
 *   - graceful no-op when hardware is absent (never panics)
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_kext.h"
#include "nami_kpi.h"
#include "nami_profile.h"
#include "nami_startup.h"

NAMI_KEXT_META("NamiSamplePeriph", "1.0.0");

struct sample_periph_cfg {
	uint64_t bus_pa;
	uint16_t i2c_addr;
	uint16_t reset_gpio;
};

static uint8_t g_sample_rx_buf[4];

static void
sample_periph_startup(void)
{
	uint32_t abi = nami_kpi_abi_version();
	const struct sample_periph_cfg *cfg = (const struct sample_periph_cfg *)nami_profile_find(
	    "periph.sample", "vendor,sample-ic", 1u, sizeof(*cfg));
	if (cfg == NULL || cfg->bus_pa == 0) {
		printf("NAMI SAMPLE PERIPH: no profile (kpi_abi=%u); skipping\n", (unsigned)abi);
		return;
	}
	if (nami_gpio_pin_ready(cfg->reset_gpio)) {
		(void)nami_gpio_write(cfg->reset_gpio, true);
	}
	nami_i2c_bus_t *bus = nami_i2c_open_by_fdt_pa(cfg->bus_pa, 400u, 0u);
	if (bus == NULL || !nami_i2c_ready(bus)) {
		printf("NAMI SAMPLE PERIPH: I2C bus unavailable; skipping\n");
		return;
	}
	uint8_t reg = 0x00u;
	nami_kpi_dcache_op((uint64_t)(uintptr_t)g_sample_rx_buf, sizeof(g_sample_rx_buf),
	    NAMI_DCACHE_CLEAN | NAMI_DCACHE_DMA_COHERENT);
	(void)nami_i2c_write_read(bus, cfg->i2c_addr, &reg, 1u, g_sample_rx_buf, sizeof(g_sample_rx_buf));
	nami_i2c_close(bus);
}
NAMI_STARTUP_ENTRY(96, "nami-sample-periph", sample_periph_startup);
