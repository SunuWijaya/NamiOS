/*
 * nami_tlmm.h — Shared Qualcomm TLMM v2 GPIO & summary-IRQ driver (SYS-14).
 *
 * Abstracts single-tile (SM8350+) and multi-tile (SM7250/SM8150/SM8250) TLMM
 * layouts so peripheral and bus drivers address pins solely by GPIO number.
 */
#ifndef _NAMI_TLMM_H_
#define _NAMI_TLMM_H_

#include <stdbool.h>
#include <stdint.h>
#include "nami_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Pull (NAMI_GPIO_PULL_*) and IRQ trigger (NAMI_GPIO_IRQ_*) constants and the
 * vendor-neutral nami_gpio_read()/nami_gpio_write() broker live in core/nami_bus.h.
 */

/* TLMM CFG drive strength bits [8:6] (mA / 2 - 1) */
#define NAMI_GPIO_DRV_2MA      0u
#define NAMI_GPIO_DRV_4MA      1u
#define NAMI_GPIO_DRV_6MA      2u
#define NAMI_GPIO_DRV_8MA      3u
#define NAMI_GPIO_DRV_10MA     4u
#define NAMI_GPIO_DRV_12MA     5u
#define NAMI_GPIO_DRV_14MA     6u
#define NAMI_GPIO_DRV_16MA     7u

/* Initialize TLMM controller discovery (idempotent, thread context). */
bool     nami_tlmm_init(void);

/* Ensure a GPIO pin's MMIO page is mapped (thread context; must precede IRQ-context use). */
bool     nami_tlmm_pin_ready(unsigned pin);

/* Physical MMIO address of `pin`'s 4 KiB register page (0 if unavailable). */
uint64_t nami_tlmm_pin_pa(unsigned pin);

/* Resolve a Qualcomm DT pinmux function string (e.g. "qup00", "gpio", "func2") for `pin`. */
bool     nami_tlmm_resolve_func(unsigned pin, const char *func_name, unsigned *out_func);

/* Raw CFG (+0x0), IO (+0x4), and INTR_CFG (+0x8) accessors. */
uint32_t nami_gpio_cfg_raw_read(unsigned pin);
void     nami_gpio_cfg_raw_write(unsigned pin, uint32_t cfg);
uint32_t nami_gpio_io_raw_read(unsigned pin);
uint32_t nami_gpio_irq_cfg_raw_read(unsigned pin);
void     nami_gpio_irq_cfg_raw_write(unsigned pin, uint32_t intr_cfg);

/* Standard TLMM pin configuration & direct data access (QcomSoC-internal). */
bool     nami_gpio_cfg(unsigned pin, unsigned func, unsigned pull, unsigned drive,
    bool out, bool high);
unsigned nami_tlmm_gpio_read(unsigned pin);
void     nami_tlmm_gpio_write(unsigned pin, bool high);

/* Per-pin interrupt control (status/clear/enable are lock-free & IRQ-safe once pin is mapped). */
bool     nami_gpio_irq_cfg(unsigned pin, unsigned trigger, bool enable);
void     nami_gpio_irq_enable(unsigned pin, bool enable);
bool     nami_gpio_irq_status(unsigned pin);
void     nami_gpio_irq_clear(unsigned pin);

/*
 * Shared TLMM summary GIC interrupt dispatcher.
 * Handlers run in interrupt context and return true if they handled/cleared their pin.
 */
typedef bool (*nami_tlmm_irq_fn_t)(void *arg);
bool     nami_tlmm_irq_register(unsigned pin, nami_tlmm_irq_fn_t fn, void *arg);
bool     nami_tlmm_summary_attach(void);

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_TLMM_H_ */
