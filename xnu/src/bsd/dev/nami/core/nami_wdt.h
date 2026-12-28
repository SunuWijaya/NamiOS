/*
 * NamiOS platform watchdog driver interface (SYS-44).
 *
 * General platform code (NamiPlatformExpert.cpp, osfmk/platform/nami/nami_power.c)
 * starts and pets the hardware watchdog through this versioned ops table so
 * SoC-specific watchdog drivers (e.g. Qualcomm APSS WDT in QcomSoC.kext,
 * Exynos/Tensor S3C WDT, MediaTek RGU WDT) stay completely out of shared core.
 */
#ifndef _NAMI_WDT_H_
#define _NAMI_WDT_H_

#include <stdbool.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_WDT_OPS_ABI_VERSION 1u

struct nami_wdt_ops {
	NAMI_ABI_HEADER;
	const char *name;
	bool (*start)(void);       /* probe/map WDT, start pet thread if armed; true if active */
	bool (*pet_nosleep)(void); /* lockless pet from syssleep loop; true if still armed */
};

int         nami_wdt_register(const struct nami_wdt_ops *ops);
bool        nami_wdt_start(void);
bool        sweet_wdt_pet_nosleep(void);
const char *nami_wdt_driver_name(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_WDT_H_ */
