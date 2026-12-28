/*
 * nami_sample_profile_kext.c — Standalone !in_tree pure-data profile kext (SYS-53).
 *
 * Proves third-party porters can ship pure-data chip/sensor/panel profile kexts
 * built against the exported `nami-kext-sdk` with:
 *   - zero QcomSoC / vendor kext dependencies
 *   - -DNAMI_KPI_ABI_V1_COMPAT=0 cleanliness
 *   - NAMI_PROFILE_INIT_ENTRY early registration (before logic drivers probe)
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nami_abi.h"
#include "nami_kext.h"
#include "nami_kpi.h"
#include "nami_profile.h"

NAMI_KEXT_META("NamiSampleProfile", "1.0.0");

#define SAMPLE_SENSOR_PROFILE_DOMAIN       "cam.sensor"
#define SAMPLE_SENSOR_PROFILE_ABI_VERSION  1u

struct sample_sensor_profile {
	const char *model;
	uint16_t    i2c_addr;
	uint16_t    chip_id_reg;
	uint16_t    chip_id_val;
	uint16_t    lanes;
	uint32_t    mclk_hz;
	uint32_t    link_freq_mhz;
};

static const struct sample_sensor_profile g_synth_sensor = {
	.model         = "synth,cam-sensor-v1",
	.i2c_addr      = 0x10u,
	.chip_id_reg   = 0x0016u,
	.chip_id_val   = 0x0363u,
	.lanes         = 4u,
	.mclk_hz       = 24000000u,
	.link_freq_mhz = 1200u,
};

static const struct nami_profile_desc g_synth_sensor_desc = {
	NAMI_OPS_INIT(NAMI_PROFILE_DESC_ABI_VERSION, struct nami_profile_desc),
	.domain           = SAMPLE_SENSOR_PROFILE_DOMAIN,
	.key              = "synth,cam-sensor-v1",
	.owner            = "NamiSampleProfile",
	.priority         = NAMI_PROFILE_PRIO_BOARD,
	.flags            = NAMI_PROFILE_FLAG_NONE,
	.data_abi_version = SAMPLE_SENSOR_PROFILE_ABI_VERSION,
	.reserved         = 0u,
	.data             = &g_synth_sensor,
	.data_size        = sizeof(g_synth_sensor),
};

static void
sample_profile_init(void)
{
	(void)nami_profile_register(&g_synth_sensor_desc);
}
NAMI_PROFILE_INIT_ENTRY("sample-profile", sample_profile_init);
