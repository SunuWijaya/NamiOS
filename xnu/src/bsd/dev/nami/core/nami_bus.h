/*
 * nami_bus.h — Vendor-neutral southbound bus brokers in core/ (SYS-45).
 *
 * Decouples peripheral IC drivers (touch, haptics, speaker amps, mic DSP,
 * NFC, fingerprint GPIO) from vendor SoC drivers (QcomSoC / ExynosSoC /
 * TensorSoC / MtkSoC). SoC kexts register versioned NAMI_ABI_HEADER ops tables
 * for I2C, SPI (including full-duplex TX+RX), GPIO (single- and multi-controller),
 * and named voltage regulators; peripheral kexts call only this header and
 * carry zero SoC kext dependencies.
 *
 * Pure C99/C11/C++20 header with zero XNU-private dependencies.
 */
#ifndef _NAMI_BUS_H_
#define _NAMI_BUS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Generic I2C bus broker (nami_i2c_ops)
 * ========================================================================== */

#define NAMI_I2C_OPS_ABI_VERSION 1u

/* Open flags for nami_i2c_open_by_fdt_pa() */
#define NAMI_I2C_OPEN_LATCH_FAIL (1u << 0) /* Transient probe failure latches bus dead */

/* Message flags for struct nami_i2c_msg */
#define NAMI_I2C_M_RD            (1u << 0) /* Read from target address (default: write) */
#define NAMI_I2C_M_NOSTOP        (1u << 1) /* Optional repeated-START hint */

struct nami_i2c_msg {
	uint16_t flags;
	uint16_t len;
	uint8_t *buf;
};

typedef bool (*nami_i2c_tx_filter_t)(const uint8_t *tx, unsigned len);
typedef struct nami_i2c_bus nami_i2c_bus_t;

struct nami_i2c_ops {
	NAMI_ABI_HEADER;
	const char *name;
	void     *(*open_by_fdt_pa)(uint64_t ctrl_pa, uint32_t khz, uint32_t flags);
	void      (*close)(void *bus); /* optional */
	int       (*xfer)(void *bus, uint16_t addr, const struct nami_i2c_msg *msgs, unsigned nmsgs);
	bool      (*ready)(void *bus); /* optional; default true while open */
	int       (*set_khz)(void *bus, uint32_t khz); /* optional */
	uint32_t  (*get_khz)(void *bus); /* optional */
	uint32_t  (*last_status)(void *bus); /* optional diagnostic IRQ/status */
	int       (*require_tx_filter)(uint64_t ctrl_pa, uint16_t addr, nami_i2c_tx_filter_t fn); /* optional */
};

int             nami_i2c_register(const struct nami_i2c_ops *ops);
nami_i2c_bus_t *nami_i2c_open_by_fdt_pa(uint64_t ctrl_pa, uint32_t khz, uint32_t flags);
void            nami_i2c_close(nami_i2c_bus_t *bus);
int             nami_i2c_xfer(nami_i2c_bus_t *bus, uint16_t addr,
                    const struct nami_i2c_msg *msgs, unsigned nmsgs);
int             nami_i2c_write_read(nami_i2c_bus_t *bus, uint16_t addr,
                    const uint8_t *tx, unsigned tx_len, uint8_t *rx, unsigned rx_len);
bool            nami_i2c_ready(nami_i2c_bus_t *bus);
int             nami_i2c_set_khz(nami_i2c_bus_t *bus, uint32_t khz);
uint32_t        nami_i2c_get_khz(nami_i2c_bus_t *bus);
uint32_t        nami_i2c_last_status(nami_i2c_bus_t *bus);
int             nami_i2c_set_tx_filter(nami_i2c_bus_t *bus, uint16_t addr, nami_i2c_tx_filter_t fn);
int             nami_i2c_require_tx_filter(uint64_t ctrl_pa, uint16_t addr, nami_i2c_tx_filter_t fn);

/* ==========================================================================
 * Generic SPI bus broker (nami_spi_ops) — half-duplex & full-duplex TX+RX
 * ========================================================================== */

#define NAMI_SPI_OPS_ABI_VERSION 1u

/* Mode flags for nami_spi_open_by_fdt_pa() */
#define NAMI_SPI_CPHA            (1u << 0)
#define NAMI_SPI_CPOL            (1u << 1)
#define NAMI_SPI_CS_HIGH         (1u << 2)
#define NAMI_SPI_LSB_FIRST       (1u << 3)
#define NAMI_SPI_BITS_SHIFT      8u
#define NAMI_SPI_BITS_MASK       (0xffu << NAMI_SPI_BITS_SHIFT)
#define NAMI_SPI_BITS(n)         (((uint32_t)(n) & 0xffu) << NAMI_SPI_BITS_SHIFT)
#define NAMI_SPI_GET_BITS(flags) \
	(((flags) & NAMI_SPI_BITS_MASK) ? (((flags) & NAMI_SPI_BITS_MASK) >> NAMI_SPI_BITS_SHIFT) : 8u)

/* Transfer flags for nami_spi_xfer() */
#define NAMI_SPI_XFER_KEEP_CS    (1u << 0) /* Hint to keep CS asserted across chained transfers */

typedef struct nami_spi_bus nami_spi_bus_t;

struct nami_spi_ops {
	NAMI_ABI_HEADER;
	const char *name;
	void   *(*open_by_fdt_pa)(uint64_t ctrl_pa, uint32_t cs, uint32_t hz, uint32_t mode_flags);
	void    (*close)(void *bus); /* optional */
	int     (*xfer)(void *bus, const void *tx, void *rx, size_t len, uint32_t flags);
	bool    (*ready)(void *bus); /* optional */
	size_t  (*max_xfer_bytes)(void *bus); /* optional; 0 = unbounded/unknown */
};

int             nami_spi_register(const struct nami_spi_ops *ops);
nami_spi_bus_t *nami_spi_open_by_fdt_pa(uint64_t ctrl_pa, uint32_t cs, uint32_t hz, uint32_t mode_flags);
void            nami_spi_close(nami_spi_bus_t *bus);
int             nami_spi_xfer(nami_spi_bus_t *bus, const void *tx, void *rx, size_t len, uint32_t flags);
bool            nami_spi_ready(nami_spi_bus_t *bus);
size_t          nami_spi_max_xfer_bytes(nami_spi_bus_t *bus);

/* ==========================================================================
 * Generic GPIO broker (nami_gpio_ops) — single- and multi-controller aware
 * ========================================================================== */

#define NAMI_GPIO_OPS_ABI_VERSION 1u

/* Direction & initial output flags for nami_gpio_config() */
#define NAMI_GPIO_DIR_IN          0u
#define NAMI_GPIO_DIR_OUT         (1u << 0)
#define NAMI_GPIO_OUT_LOW         0u
#define NAMI_GPIO_OUT_HIGH        (1u << 1)

/* Pull configuration */
#define NAMI_GPIO_PULL_NONE       0u
#define NAMI_GPIO_PULL_DOWN       1u
#define NAMI_GPIO_PULL_KEEPER     2u
#define NAMI_GPIO_PULL_UP         3u

/* IRQ trigger modes & flags for nami_gpio_irq_attach() */
#define NAMI_GPIO_IRQ_LEVEL_LOW    0u
#define NAMI_GPIO_IRQ_LEVEL_HIGH   1u
#define NAMI_GPIO_IRQ_EDGE_RISING  2u
#define NAMI_GPIO_IRQ_EDGE_FALLING 3u
#define NAMI_GPIO_IRQ_EDGE_BOTH    4u
#define NAMI_GPIO_IRQ_TRIGGER_MASK 0xffu
#define NAMI_GPIO_IRQ_START_MASKED (1u << 8) /* Attach handler with pin IRQ initially masked */

typedef void (*nami_gpio_irq_fn_t)(void *arg);
typedef struct nami_gpio_ctrl nami_gpio_ctrl_t;

/* Optional diagnostic snapshot for sysctls & bring-up logging */
struct nami_gpio_info {
	uint64_t reg_pa;       /* Optional MMIO PA (0 if N/A) */
	uint32_t raw_cfg;      /* Controller-specific raw config word (0 if N/A) */
	uint32_t raw_io;       /* Controller-specific raw IO word (0 if N/A) */
	uint32_t raw_irq;      /* Controller-specific raw IRQ config word (0 if N/A) */
	uint8_t  in_val;       /* Current input level (0/1) */
	uint8_t  out_val;      /* Current output level (0/1) */
	uint8_t  is_output;    /* 1 if configured as output */
	uint8_t  irq_enabled;  /* 1 if pin IRQ is enabled */
};

struct nami_gpio_ops {
	NAMI_ABI_HEADER;
	const char *name;
	bool (*ready)(void *ctx);
	bool (*pin_ready)(void *ctx, uint32_t pin); /* optional; defaults to ready(ctx) */
	int  (*config)(void *ctx, uint32_t pin, uint32_t dir_flags, uint32_t pull,
	         uint32_t drive_ma, uint32_t func);
	int  (*read)(void *ctx, uint32_t pin);
	int  (*write)(void *ctx, uint32_t pin, int val);
	int  (*irq_attach)(void *ctx, uint32_t pin, uint32_t trigger_flags,
	         nami_gpio_irq_fn_t fn, void *arg); /* optional */
	int  (*irq_detach)(void *ctx, uint32_t pin); /* optional */
	int  (*irq_set_mask)(void *ctx, uint32_t pin, bool masked); /* optional, IRQ-safe */
	int  (*get_info)(void *ctx, uint32_t pin, struct nami_gpio_info *out); /* optional */
};

int               nami_gpio_register(const struct nami_gpio_ops *ops);
int               nami_gpio_register_controller(const struct nami_gpio_ops *ops, void *ctx,
                      uint64_t ctrl_pa, uint32_t fdt_phandle);
nami_gpio_ctrl_t *nami_gpio_default(void);
nami_gpio_ctrl_t *nami_gpio_find_by_pa(uint64_t ctrl_pa);
nami_gpio_ctrl_t *nami_gpio_find_by_phandle(uint32_t fdt_phandle);

/* Default-controller GPIO API (single-controller SoCs such as Qualcomm TLMM) */
bool nami_gpio_ready(void);
bool nami_gpio_pin_ready(uint32_t pin);
int  nami_gpio_config(uint32_t pin, uint32_t dir_flags, uint32_t pull,
         uint32_t drive_ma, uint32_t func);
int  nami_gpio_read(uint32_t pin);
int  nami_gpio_write(uint32_t pin, int val);
int  nami_gpio_irq_attach(uint32_t pin, uint32_t trigger_flags, nami_gpio_irq_fn_t fn, void *arg);
int  nami_gpio_irq_detach(uint32_t pin);
int  nami_gpio_irq_set_mask(uint32_t pin, bool masked);
int  nami_gpio_get_info(uint32_t pin, struct nami_gpio_info *out);

/* Controller-scoped GPIO API (multi-bank SoCs such as Samsung Exynos, Google Tensor, MediaTek) */
bool nami_gpio_ctrl_ready(nami_gpio_ctrl_t *ctrl);
bool nami_gpio_ctrl_pin_ready(nami_gpio_ctrl_t *ctrl, uint32_t pin);
int  nami_gpio_ctrl_config(nami_gpio_ctrl_t *ctrl, uint32_t pin, uint32_t dir_flags,
         uint32_t pull, uint32_t drive_ma, uint32_t func);
int  nami_gpio_ctrl_read(nami_gpio_ctrl_t *ctrl, uint32_t pin);
int  nami_gpio_ctrl_write(nami_gpio_ctrl_t *ctrl, uint32_t pin, int val);
int  nami_gpio_ctrl_irq_attach(nami_gpio_ctrl_t *ctrl, uint32_t pin, uint32_t trigger_flags,
         nami_gpio_irq_fn_t fn, void *arg);
int  nami_gpio_ctrl_irq_detach(nami_gpio_ctrl_t *ctrl, uint32_t pin);
int  nami_gpio_ctrl_irq_set_mask(nami_gpio_ctrl_t *ctrl, uint32_t pin, bool masked);
int  nami_gpio_ctrl_get_info(nami_gpio_ctrl_t *ctrl, uint32_t pin, struct nami_gpio_info *out);

/* ==========================================================================
 * Generic named voltage-regulator broker (nami_vreg_ops)
 * ========================================================================== */

#define NAMI_VREG_OPS_ABI_VERSION 1u

struct nami_vreg_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int (*enable)(const char *resource_name, uint32_t mv);
	int (*disable)(const char *resource_name); /* optional */
};

int nami_vreg_register(const struct nami_vreg_ops *ops);
int nami_vreg_enable(const char *resource_name, uint32_t mv);
int nami_vreg_disable(const char *resource_name);

#ifndef KERNEL
void nami_bus_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_BUS_H_ */
