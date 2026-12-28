/*
 * NamiOS platform reboot/shutdown preparation driver interface (SYS-44, INS-03).
 *
 * Allows SoC platform drivers (e.g. Qualcomm PMIC PON + IMEM restart cookie +
 * PS_HOLD in QcomSoC.kext, Exynos PMU INFORM, Tensor/MediaTek reboot cookies)
 * to program platform reboot reasons and optional hardware-reset fallbacks
 * while NamiPlatformExpert stays vendor-neutral and defaults to PSCI
 * SYSTEM_RESET / SYSTEM_OFF.
 */
#ifndef _NAMI_REBOOT_H_
#define _NAMI_REBOOT_H_

#include <stdbool.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_REBOOT_OPS_ABI_VERSION 1u

#define NAMI_REBOOT_REASON_NORMAL     0u
#define NAMI_REBOOT_REASON_BOOTLOADER 1u
#define NAMI_REBOOT_REASON_SHUTDOWN   2u

struct nami_reboot_ops {
	NAMI_ABI_HEADER;
	const char *name;
	void (*prepare)(uint32_t reason);  /* program PMIC/IMEM/PMU reboot reason or shutdown ctl */
	void (*fallback_hw)(bool halt);    /* optional last-resort hardware pull if PSCI fails */
};

int         nami_reboot_register(const struct nami_reboot_ops *ops);
void        nami_reboot_prepare(uint32_t reason);
void        nami_reboot_fallback_hw(bool halt);
const char *nami_reboot_driver_name(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_REBOOT_H_ */
