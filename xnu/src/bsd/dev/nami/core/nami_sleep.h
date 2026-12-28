/*
 * NamiOS power supply, wake keys, and system-sleep driver interfaces
 * (SYS-12 step 5).
 *
 * All sleep/idle helpers are lock-free and allocation-free, reading pointers
 * published once during boot with acquire semantics, and returning safe
 * defaults when no driver is registered.
 */
#ifndef _NAMI_SLEEP_H_
#define _NAMI_SLEEP_H_

#include <stdbool.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Return codes for nami_sleep_check_modem_wake() */
#define NAMI_MODEM_WAKE_NONE 0
#define NAMI_MODEM_WAKE_IPC  1
#define NAMI_MODEM_WAKE_IPCC NAMI_MODEM_WAKE_IPC /* legacy alias */
#define NAMI_MODEM_WAKE_DATA 2

#define NAMI_POWER_SUPPLY_OPS_ABI_VERSION    1u
#define NAMI_WAKE_KEYS_OPS_ABI_VERSION       1u
#define NAMI_SYSSLEEP_OPS_ABI_VERSION        1u
#define NAMI_BROADCAST_TIMER_OPS_ABI_VERSION 1u

struct nami_power_supply_ops {
	NAMI_ABI_HEADER;
	int (*external)(void);                  /* 1 AC/USB, 0 battery, -1 unknown */
	int (*external_refresh)(void);
};

struct nami_wake_keys_ops {
	NAMI_ABI_HEADER;
	bool     (*consume_rd_wake)(void);
	bool     (*power_pressed_nosleep)(void);
	void     (*mark_wake_pending)(bool tap);
	bool     (*syssleep_arm)(void);
	unsigned (*syssleep_check)(void);
	bool     (*syssleep_late_press)(void);
	uint64_t (*test_due)(void);
};

struct nami_syssleep_ops {
	NAMI_ABI_HEADER;
	void (*before_sleep)(void);             /* IOPMrootDomain before sleepKernel() */
	void (*after_wake)(void);               /* IOPMrootDomain after sleepKernel() */
	void (*enter_locked)(void);             /* boot CPU sleep entry (DAIF masked) */
	void (*exit_locked)(void);              /* boot CPU wake exit (before arm_init_cpu()) */
	int  (*check_modem_wake)(void);         /* NAMI_MODEM_WAKE_* if pending before sleep */
	void (*pre_collapse)(void);             /* deep idle collapse pre-hook (e.g. SoC sleep-set) */
	int  (*syssleep_flush)(void);           /* flush SoC sleep/wake power state; 0 if flushed */
};

/*
 * Pluggable always-on broadcast wake timer backend for PSCI CPU idle & system
 * sleep (SYS-44). Built-in default is ARM memory-mapped architected timer
 * (arm,armv7-timer-mem); Exynos/Tensor MCT and MediaTek systimer kexts
 * register here to supply PSCI idle wakeups.
 */
struct nami_broadcast_timer_ops {
	NAMI_ABI_HEADER;
	const char *name;
	uint32_t    irq_intid;                             /* wake SPI/ESPI INTID (0 if self-managed) */
	int      (*init)(void (*fire_cb)(void *arg), void *arg); /* optional hw init + IRQ attach */
	uint64_t (*read_counter)(void);                    /* current raw counter ticks */
	void     (*program_delta)(uint64_t hw_ticks);      /* arm comparator for now + hw_ticks */
	void     (*disable)(void);                         /* disarm & clear level IRQ */
	uint64_t (*freq_hz)(void);                         /* counter frequency in Hz (0 = CNTFRQ_EL0) */
};

/* Registration (called once per driver during startup) */
int  nami_power_supply_register(const struct nami_power_supply_ops *ops);
int  nami_wake_keys_register(const struct nami_wake_keys_ops *ops);
int  nami_sleep_register_driver(const struct nami_syssleep_ops *ops);
int  nami_broadcast_timer_register(const struct nami_broadcast_timer_ops *ops);
const struct nami_broadcast_timer_ops *nami_broadcast_timer_get(void);

/* Power supply helpers (default -1 = unknown when unregistered) */
int  nami_power_external(void);
int  nami_power_external_refresh(void);

/* Wake keys helpers (safe defaults when unregistered) */
bool     nami_wake_keys_consume_rd_wake(void);
bool     nami_wake_keys_power_pressed_nosleep(void);
void     nami_wake_keys_mark_wake_pending(bool tap);
bool     nami_wake_keys_syssleep_arm(void);
unsigned nami_wake_keys_syssleep_check(void);
bool     nami_wake_keys_syssleep_late_press(void);
uint64_t nami_wake_keys_test_due(void);

/* System sleep fan-out helpers */
void nami_sleep_before_sleep(void);
void nami_sleep_after_wake(void);
void nami_sleep_enter_locked(void);
void nami_sleep_exit_locked(void);
int  nami_sleep_check_modem_wake(void);
void nami_sleep_pre_collapse(void);
int  nami_sleep_syssleep_flush(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_SLEEP_H_ */
