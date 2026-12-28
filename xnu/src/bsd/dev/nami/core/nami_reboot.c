/*
 * NamiOS platform reboot/shutdown driver registry (SYS-44, INS-03).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_reboot.h"

static const struct nami_reboot_ops *_Atomic nami_reboot_cur;

int
nami_reboot_register(const struct nami_reboot_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_reboot_ops", ops, NAMI_REBOOT_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_reboot_cur, ops, release);
	return 0;
}

void
nami_reboot_prepare(uint32_t reason)
{
	const struct nami_reboot_ops *ops = os_atomic_load(&nami_reboot_cur, acquire);
	if (ops != NULL && ops->prepare != NULL) {
		ops->prepare(reason);
	}
}

void
nami_reboot_fallback_hw(bool halt)
{
	const struct nami_reboot_ops *ops = os_atomic_load(&nami_reboot_cur, acquire);
	if (ops != NULL && ops->fallback_hw != NULL) {
		ops->fallback_hw(halt);
	}
}

const char *
nami_reboot_driver_name(void)
{
	const struct nami_reboot_ops *ops = os_atomic_load(&nami_reboot_cur, acquire);
	return (ops != NULL && ops->name != NULL) ? ops->name : "psci";
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
