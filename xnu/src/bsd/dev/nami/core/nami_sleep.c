/*
 * NamiOS power supply, wake keys, and system-sleep driver registries
 * (SYS-12 step 5).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_sleep.h"

#define NAMI_SLEEP_MAX_DRIVERS 8

static const struct nami_power_supply_ops *_Atomic nami_ps_ops;
static const struct nami_wake_keys_ops *_Atomic nami_wk_ops;
static const struct nami_broadcast_timer_ops *_Atomic nami_bc_tmr_ops;
static const struct nami_syssleep_ops *nami_slp_drivers[NAMI_SLEEP_MAX_DRIVERS];
static unsigned _Atomic nami_slp_count;

int
nami_power_supply_register(const struct nami_power_supply_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_power_supply_ops", ops, NAMI_POWER_SUPPLY_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_ps_ops, ops, release);
	return 0;
}

int
nami_wake_keys_register(const struct nami_wake_keys_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_wake_keys_ops", ops, NAMI_WAKE_KEYS_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_wk_ops, ops, release);
	return 0;
}

int
nami_sleep_register_driver(const struct nami_syssleep_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_syssleep_ops", ops, NAMI_SYSSLEEP_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	unsigned n = os_atomic_load(&nami_slp_count, relaxed);
	if (n >= NAMI_SLEEP_MAX_DRIVERS) {
		return ENOSPC;
	}
	nami_slp_drivers[n] = ops;
	os_atomic_store(&nami_slp_count, n + 1, release);
	return 0;
}

int
nami_broadcast_timer_register(const struct nami_broadcast_timer_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_broadcast_timer_ops", ops, NAMI_BROADCAST_TIMER_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_bc_tmr_ops, ops, release);
	return 0;
}

const struct nami_broadcast_timer_ops *
nami_broadcast_timer_get(void)
{
	return os_atomic_load(&nami_bc_tmr_ops, acquire);
}

int
nami_power_external(void)
{
	const struct nami_power_supply_ops *ops = os_atomic_load(&nami_ps_ops, acquire);
	if (ops == NULL || ops->external == NULL) {
		return -1;
	}
	return ops->external();
}

int
nami_power_external_refresh(void)
{
	const struct nami_power_supply_ops *ops = os_atomic_load(&nami_ps_ops, acquire);
	if (ops == NULL || ops->external_refresh == NULL) {
		return -1;
	}
	return ops->external_refresh();
}

bool
nami_wake_keys_consume_rd_wake(void)
{
	const struct nami_wake_keys_ops *ops = os_atomic_load(&nami_wk_ops, acquire);
	return (ops != NULL && ops->consume_rd_wake != NULL) ? ops->consume_rd_wake() : false;
}

bool
nami_wake_keys_power_pressed_nosleep(void)
{
	const struct nami_wake_keys_ops *ops = os_atomic_load(&nami_wk_ops, acquire);
	return (ops != NULL && ops->power_pressed_nosleep != NULL) ? ops->power_pressed_nosleep() : false;
}

void
nami_wake_keys_mark_wake_pending(bool tap)
{
	const struct nami_wake_keys_ops *ops = os_atomic_load(&nami_wk_ops, acquire);
	if (ops != NULL && ops->mark_wake_pending != NULL) {
		ops->mark_wake_pending(tap);
	}
}

bool
nami_wake_keys_syssleep_arm(void)
{
	const struct nami_wake_keys_ops *ops = os_atomic_load(&nami_wk_ops, acquire);
	return (ops != NULL && ops->syssleep_arm != NULL) ? ops->syssleep_arm() : false;
}

unsigned
nami_wake_keys_syssleep_check(void)
{
	const struct nami_wake_keys_ops *ops = os_atomic_load(&nami_wk_ops, acquire);
	return (ops != NULL && ops->syssleep_check != NULL) ? ops->syssleep_check() : 0;
}

bool
nami_wake_keys_syssleep_late_press(void)
{
	const struct nami_wake_keys_ops *ops = os_atomic_load(&nami_wk_ops, acquire);
	return (ops != NULL && ops->syssleep_late_press != NULL) ? ops->syssleep_late_press() : false;
}

uint64_t
nami_wake_keys_test_due(void)
{
	const struct nami_wake_keys_ops *ops = os_atomic_load(&nami_wk_ops, acquire);
	return (ops != NULL && ops->test_due != NULL) ? ops->test_due() : 0;
}

void
nami_sleep_before_sleep(void)
{
	unsigned n = os_atomic_load(&nami_slp_count, acquire);
	for (unsigned i = 0; i < n; i++) {
		if (nami_slp_drivers[i]->before_sleep != NULL) {
			nami_slp_drivers[i]->before_sleep();
		}
	}
}

void
nami_sleep_after_wake(void)
{
	unsigned n = os_atomic_load(&nami_slp_count, acquire);
	for (unsigned i = 0; i < n; i++) {
		if (nami_slp_drivers[i]->after_wake != NULL) {
			nami_slp_drivers[i]->after_wake();
		}
	}
}

void
nami_sleep_enter_locked(void)
{
	unsigned n = os_atomic_load(&nami_slp_count, acquire);
	for (unsigned i = 0; i < n; i++) {
		if (nami_slp_drivers[i]->enter_locked != NULL) {
			nami_slp_drivers[i]->enter_locked();
		}
	}
}

void
nami_sleep_exit_locked(void)
{
	unsigned n = os_atomic_load(&nami_slp_count, acquire);
	for (unsigned i = 0; i < n; i++) {
		if (nami_slp_drivers[i]->exit_locked != NULL) {
			nami_slp_drivers[i]->exit_locked();
		}
	}
}

int
nami_sleep_check_modem_wake(void)
{
	unsigned n = os_atomic_load(&nami_slp_count, acquire);
	for (unsigned i = 0; i < n; i++) {
		if (nami_slp_drivers[i]->check_modem_wake != NULL) {
			int r = nami_slp_drivers[i]->check_modem_wake();
			if (r != NAMI_MODEM_WAKE_NONE) {
				return r;
			}
		}
	}
	return NAMI_MODEM_WAKE_NONE;
}

void
nami_sleep_pre_collapse(void)
{
	unsigned n = os_atomic_load(&nami_slp_count, acquire);
	for (unsigned i = 0; i < n; i++) {
		if (nami_slp_drivers[i]->pre_collapse != NULL) {
			nami_slp_drivers[i]->pre_collapse();
		}
	}
}

int
nami_sleep_syssleep_flush(void)
{
	unsigned n = os_atomic_load(&nami_slp_count, acquire);
	int flushed = -1;
	for (unsigned i = 0; i < n; i++) {
		if (nami_slp_drivers[i]->syssleep_flush != NULL) {
			if (nami_slp_drivers[i]->syssleep_flush() == 0) {
				flushed = 0;
			}
		}
	}
	return flushed;
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
