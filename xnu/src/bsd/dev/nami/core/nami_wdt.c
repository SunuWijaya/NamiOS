/*
 * NamiOS platform watchdog registry (SYS-44).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_wdt.h"

static const struct nami_wdt_ops *_Atomic nami_wdt_cur;

int
nami_wdt_register(const struct nami_wdt_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_wdt_ops", ops, NAMI_WDT_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_wdt_cur, ops, release);
	return 0;
}

bool
nami_wdt_start(void)
{
	const struct nami_wdt_ops *ops = os_atomic_load(&nami_wdt_cur, acquire);
	if (ops == NULL || ops->start == NULL) {
		return false;
	}
	return ops->start();
}

bool
sweet_wdt_pet_nosleep(void)
{
	const struct nami_wdt_ops *ops = os_atomic_load(&nami_wdt_cur, acquire);
	if (ops == NULL || ops->pet_nosleep == NULL) {
		return false;
	}
	return ops->pet_nosleep();
}

const char *
nami_wdt_driver_name(void)
{
	const struct nami_wdt_ops *ops = os_atomic_load(&nami_wdt_cur, acquire);
	return (ops != NULL && ops->name != NULL) ? ops->name : "none";
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
