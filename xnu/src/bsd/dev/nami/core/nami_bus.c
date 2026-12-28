/*
 * nami_bus.c — Vendor-neutral southbound bus brokers in core/ (SYS-45).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Gracefully handles absent bus controllers (logs once, returns NULL/ENODEV,
 * never panics) and keeps GPIO read/write/irq_set_mask lock-free & IRQ-safe.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#define NAMI_BUS_LOG(...) printf(__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef NAMI_BUS_HOST_LOG
#define NAMI_BUS_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define NAMI_BUS_LOG(...) ((void)0)
#endif
#endif

#include "nami_bus.h"

#define NAMI_BUS_MAX_PROVIDERS  8u
#define NAMI_BUS_MAX_I2C_HANDLES 16u
#define NAMI_BUS_MAX_SPI_HANDLES 16u
#define NAMI_BUS_MAX_I2C_FILTERS 16u
#define NAMI_BUS_MAX_GPIO_CTRLS  16u

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_bus_lck_grp, "nami_bus");
static LCK_MTX_DECLARE(nami_bus_mtx, &nami_bus_lck_grp);
#define BUS_LOCK()   lck_mtx_lock(&nami_bus_mtx)
#define BUS_UNLOCK() lck_mtx_unlock(&nami_bus_mtx)
#else
#define BUS_LOCK()   ((void)0)
#define BUS_UNLOCK() ((void)0)
#endif

/* ==========================================================================
 * I2C broker
 * ========================================================================== */

struct nami_i2c_bus {
	const struct nami_i2c_ops *ops;
	void                      *priv;
	uint64_t                   ctrl_pa;
	uint32_t                   refcnt;
};

struct nami_i2c_filter_slot {
	uint64_t             ctrl_pa;
	uint16_t             addr;
	bool                 used;
	nami_i2c_tx_filter_t fn;
};

static const struct nami_i2c_ops *g_i2c_providers[NAMI_BUS_MAX_PROVIDERS];
static uint32_t                   g_i2c_provider_n;
static struct nami_i2c_bus        g_i2c_handles[NAMI_BUS_MAX_I2C_HANDLES];
static struct nami_i2c_filter_slot g_i2c_filters[NAMI_BUS_MAX_I2C_FILTERS];
static bool                       g_i2c_warned_none;

int
nami_i2c_register(const struct nami_i2c_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_i2c_ops", ops, NAMI_I2C_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->open_by_fdt_pa == NULL || ops->xfer == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	for (uint32_t i = 0; i < g_i2c_provider_n; i++) {
		if (g_i2c_providers[i] == ops) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (g_i2c_provider_n >= NAMI_BUS_MAX_PROVIDERS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	g_i2c_providers[g_i2c_provider_n++] = ops;

	/* Forward any pre-registered hard TX allow-lists to the newly registered provider. */
	if (ops->require_tx_filter != NULL) {
		for (uint32_t i = 0; i < NAMI_BUS_MAX_I2C_FILTERS; i++) {
			if (g_i2c_filters[i].used && g_i2c_filters[i].fn != NULL) {
				(void)ops->require_tx_filter(g_i2c_filters[i].ctrl_pa,
				    g_i2c_filters[i].addr, g_i2c_filters[i].fn);
			}
		}
	}
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered I2C provider '%s'\n", ops->name ? ops->name : "?");
	return 0;
}

static bool
i2c_tx_filter_check(uint64_t ctrl_pa, uint16_t addr, const uint8_t *tx, unsigned len)
{
	nami_i2c_tx_filter_t fn = NULL;
	bool found = false;

	BUS_LOCK();
	for (uint32_t i = 0; i < NAMI_BUS_MAX_I2C_FILTERS; i++) {
		if (g_i2c_filters[i].used &&
		    g_i2c_filters[i].ctrl_pa == ctrl_pa &&
		    g_i2c_filters[i].addr == addr) {
			fn = g_i2c_filters[i].fn;
			found = true;
			break;
		}
	}
	BUS_UNLOCK();

	if (!found) {
		return true;
	}
	if (fn == NULL) {
		return false;
	}
	return fn(tx, len);
}

int
nami_i2c_require_tx_filter(uint64_t ctrl_pa, uint16_t addr, nami_i2c_tx_filter_t fn)
{
	if (ctrl_pa == 0) {
		return EINVAL;
	}

	BUS_LOCK();
	int slot = -1;
	for (uint32_t i = 0; i < NAMI_BUS_MAX_I2C_FILTERS; i++) {
		if (g_i2c_filters[i].used &&
		    g_i2c_filters[i].ctrl_pa == ctrl_pa &&
		    g_i2c_filters[i].addr == addr) {
			slot = (int)i;
			break;
		}
		if (!g_i2c_filters[i].used && slot < 0) {
			slot = (int)i;
		}
	}
	if (slot < 0) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	if (fn == NULL) {
		g_i2c_filters[slot].used = false;
		g_i2c_filters[slot].fn = NULL;
	} else {
		g_i2c_filters[slot].used = true;
		g_i2c_filters[slot].ctrl_pa = ctrl_pa;
		g_i2c_filters[slot].addr = addr;
		g_i2c_filters[slot].fn = fn;
	}
	for (uint32_t i = 0; i < g_i2c_provider_n; i++) {
		if (g_i2c_providers[i]->require_tx_filter != NULL) {
			(void)g_i2c_providers[i]->require_tx_filter(ctrl_pa, addr, fn);
		}
	}
	BUS_UNLOCK();
	return 0;
}

int
nami_i2c_set_tx_filter(nami_i2c_bus_t *bus, uint16_t addr, nami_i2c_tx_filter_t fn)
{
	if (bus == NULL || bus->ctrl_pa == 0) {
		return EINVAL;
	}
	return nami_i2c_require_tx_filter(bus->ctrl_pa, addr, fn);
}

nami_i2c_bus_t *
nami_i2c_open_by_fdt_pa(uint64_t ctrl_pa, uint32_t khz, uint32_t flags)
{
	if (ctrl_pa == 0) {
		return NULL;
	}

	const struct nami_i2c_ops *provs[NAMI_BUS_MAX_PROVIDERS];
	uint32_t nprov = 0;

	BUS_LOCK();
	/* Reuse an existing open handle for the same ctrl_pa if still valid. */
	for (uint32_t i = 0; i < NAMI_BUS_MAX_I2C_HANDLES; i++) {
		if (g_i2c_handles[i].refcnt > 0 && g_i2c_handles[i].ctrl_pa == ctrl_pa) {
			g_i2c_handles[i].refcnt++;
			nami_i2c_bus_t *h = &g_i2c_handles[i];
			BUS_UNLOCK();
			return h;
		}
	}
	nprov = g_i2c_provider_n;
	for (uint32_t i = 0; i < nprov; i++) {
		provs[i] = g_i2c_providers[i];
	}
	if (nprov == 0 && !g_i2c_warned_none) {
		g_i2c_warned_none = true;
		NAMI_BUS_LOG("NAMI BUS: no I2C controller registered (open @%#llx)\n",
		    (unsigned long long)ctrl_pa);
	}
	BUS_UNLOCK();

	for (uint32_t i = 0; i < nprov; i++) {
		void *priv = provs[i]->open_by_fdt_pa(ctrl_pa, khz, flags);
		if (priv == NULL) {
			continue;
		}
		BUS_LOCK();
		/* Check again in case another thread opened the same ctrl_pa concurrently. */
		for (uint32_t j = 0; j < NAMI_BUS_MAX_I2C_HANDLES; j++) {
			if (g_i2c_handles[j].refcnt > 0 &&
			    g_i2c_handles[j].ctrl_pa == ctrl_pa &&
			    g_i2c_handles[j].ops == provs[i]) {
				g_i2c_handles[j].refcnt++;
				nami_i2c_bus_t *h = &g_i2c_handles[j];
				BUS_UNLOCK();
				return h;
			}
		}
		for (uint32_t j = 0; j < NAMI_BUS_MAX_I2C_HANDLES; j++) {
			if (g_i2c_handles[j].refcnt == 0) {
				g_i2c_handles[j].ops = provs[i];
				g_i2c_handles[j].priv = priv;
				g_i2c_handles[j].ctrl_pa = ctrl_pa;
				g_i2c_handles[j].refcnt = 1u;
				nami_i2c_bus_t *h = &g_i2c_handles[j];
				BUS_UNLOCK();
				return h;
			}
		}
		BUS_UNLOCK();
		if (provs[i]->close != NULL) {
			provs[i]->close(priv);
		}
		return NULL;
	}
	return NULL;
}

void
nami_i2c_close(nami_i2c_bus_t *bus)
{
	if (bus == NULL) {
		return;
	}
	const struct nami_i2c_ops *ops = NULL;
	void *priv = NULL;

	BUS_LOCK();
	if (bus->refcnt > 0) {
		bus->refcnt--;
		if (bus->refcnt == 0) {
			ops = bus->ops;
			priv = bus->priv;
			bus->ops = NULL;
			bus->priv = NULL;
			bus->ctrl_pa = 0;
		}
	}
	BUS_UNLOCK();

	if (ops != NULL && ops->close != NULL) {
		ops->close(priv);
	}
}

int
nami_i2c_xfer(nami_i2c_bus_t *bus, uint16_t addr,
    const struct nami_i2c_msg *msgs, unsigned nmsgs)
{
	if (bus == NULL || bus->ops == NULL || bus->ops->xfer == NULL) {
		return ENODEV;
	}
	if (msgs == NULL || nmsgs == 0) {
		return EINVAL;
	}
	for (unsigned i = 0; i < nmsgs; i++) {
		if (msgs[i].len == 0 || msgs[i].buf == NULL) {
			return EINVAL;
		}
		if (!(msgs[i].flags & NAMI_I2C_M_RD)) {
			if (!i2c_tx_filter_check(bus->ctrl_pa, addr, msgs[i].buf, msgs[i].len)) {
				return EPERM;
			}
		}
	}
	return bus->ops->xfer(bus->priv, addr, msgs, nmsgs);
}

int
nami_i2c_write_read(nami_i2c_bus_t *bus, uint16_t addr,
    const uint8_t *tx, unsigned tx_len, uint8_t *rx, unsigned rx_len)
{
	struct nami_i2c_msg msgs[2];
	unsigned nmsgs = 0;

	if ((tx_len == 0 && rx_len == 0) || tx_len > UINT16_MAX || rx_len > UINT16_MAX) {
		return EINVAL;
	}
	if (tx_len > 0) {
		if (tx == NULL) {
			return EINVAL;
		}
		msgs[nmsgs].flags = 0u;
		msgs[nmsgs].len = (uint16_t)tx_len;
		msgs[nmsgs].buf = (uint8_t *)(uintptr_t)tx;
		nmsgs++;
	}
	if (rx_len > 0) {
		if (rx == NULL) {
			return EINVAL;
		}
		msgs[nmsgs].flags = NAMI_I2C_M_RD;
		msgs[nmsgs].len = (uint16_t)rx_len;
		msgs[nmsgs].buf = rx;
		nmsgs++;
	}
	return nami_i2c_xfer(bus, addr, msgs, nmsgs);
}

bool
nami_i2c_ready(nami_i2c_bus_t *bus)
{
	if (bus == NULL || bus->ops == NULL) {
		return false;
	}
	return bus->ops->ready != NULL ? bus->ops->ready(bus->priv) : true;
}

int
nami_i2c_set_khz(nami_i2c_bus_t *bus, uint32_t khz)
{
	if (bus == NULL || bus->ops == NULL) {
		return ENODEV;
	}
	if (bus->ops->set_khz == NULL) {
		return ENOTSUP;
	}
	return bus->ops->set_khz(bus->priv, khz);
}

uint32_t
nami_i2c_get_khz(nami_i2c_bus_t *bus)
{
	if (bus == NULL || bus->ops == NULL || bus->ops->get_khz == NULL) {
		return 0u;
	}
	return bus->ops->get_khz(bus->priv);
}

uint32_t
nami_i2c_last_status(nami_i2c_bus_t *bus)
{
	if (bus == NULL || bus->ops == NULL || bus->ops->last_status == NULL) {
		return 0u;
	}
	return bus->ops->last_status(bus->priv);
}

/* ==========================================================================
 * SPI broker (half-duplex TX/RX + full-duplex TX+RX)
 * ========================================================================== */

struct nami_spi_bus {
	const struct nami_spi_ops *ops;
	void                      *priv;
	uint64_t                   ctrl_pa;
	uint32_t                   cs;
	uint32_t                   refcnt;
};

static const struct nami_spi_ops *g_spi_providers[NAMI_BUS_MAX_PROVIDERS];
static uint32_t                   g_spi_provider_n;
static struct nami_spi_bus        g_spi_handles[NAMI_BUS_MAX_SPI_HANDLES];
static bool                       g_spi_warned_none;

int
nami_spi_register(const struct nami_spi_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_spi_ops", ops, NAMI_SPI_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->open_by_fdt_pa == NULL || ops->xfer == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	for (uint32_t i = 0; i < g_spi_provider_n; i++) {
		if (g_spi_providers[i] == ops) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (g_spi_provider_n >= NAMI_BUS_MAX_PROVIDERS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	g_spi_providers[g_spi_provider_n++] = ops;
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered SPI provider '%s'\n", ops->name ? ops->name : "?");
	return 0;
}

nami_spi_bus_t *
nami_spi_open_by_fdt_pa(uint64_t ctrl_pa, uint32_t cs, uint32_t hz, uint32_t mode_flags)
{
	if (ctrl_pa == 0) {
		return NULL;
	}

	const struct nami_spi_ops *provs[NAMI_BUS_MAX_PROVIDERS];
	uint32_t nprov = 0;

	BUS_LOCK();
	nprov = g_spi_provider_n;
	for (uint32_t i = 0; i < nprov; i++) {
		provs[i] = g_spi_providers[i];
	}
	if (nprov == 0 && !g_spi_warned_none) {
		g_spi_warned_none = true;
		NAMI_BUS_LOG("NAMI BUS: no SPI controller registered (open @%#llx cs=%u)\n",
		    (unsigned long long)ctrl_pa, cs);
	}
	BUS_UNLOCK();

	for (uint32_t i = 0; i < nprov; i++) {
		void *priv = provs[i]->open_by_fdt_pa(ctrl_pa, cs, hz, mode_flags);
		if (priv == NULL) {
			continue;
		}
		BUS_LOCK();
		for (uint32_t j = 0; j < NAMI_BUS_MAX_SPI_HANDLES; j++) {
			if (g_spi_handles[j].refcnt == 0) {
				g_spi_handles[j].ops = provs[i];
				g_spi_handles[j].priv = priv;
				g_spi_handles[j].ctrl_pa = ctrl_pa;
				g_spi_handles[j].cs = cs;
				g_spi_handles[j].refcnt = 1u;
				nami_spi_bus_t *h = &g_spi_handles[j];
				BUS_UNLOCK();
				return h;
			}
		}
		BUS_UNLOCK();
		if (provs[i]->close != NULL) {
			provs[i]->close(priv);
		}
		return NULL;
	}
	return NULL;
}

void
nami_spi_close(nami_spi_bus_t *bus)
{
	if (bus == NULL) {
		return;
	}
	const struct nami_spi_ops *ops = NULL;
	void *priv = NULL;

	BUS_LOCK();
	if (bus->refcnt > 0) {
		bus->refcnt--;
		if (bus->refcnt == 0) {
			ops = bus->ops;
			priv = bus->priv;
			bus->ops = NULL;
			bus->priv = NULL;
			bus->ctrl_pa = 0;
			bus->cs = 0;
		}
	}
	BUS_UNLOCK();

	if (ops != NULL && ops->close != NULL) {
		ops->close(priv);
	}
}

int
nami_spi_xfer(nami_spi_bus_t *bus, const void *tx, void *rx, size_t len, uint32_t flags)
{
	if (bus == NULL || bus->ops == NULL || bus->ops->xfer == NULL) {
		return ENODEV;
	}
	if ((tx == NULL && rx == NULL) || len == 0) {
		return EINVAL;
	}
	return bus->ops->xfer(bus->priv, tx, rx, len, flags);
}

bool
nami_spi_ready(nami_spi_bus_t *bus)
{
	if (bus == NULL || bus->ops == NULL) {
		return false;
	}
	return bus->ops->ready != NULL ? bus->ops->ready(bus->priv) : true;
}

size_t
nami_spi_max_xfer_bytes(nami_spi_bus_t *bus)
{
	if (bus == NULL || bus->ops == NULL || bus->ops->max_xfer_bytes == NULL) {
		return 0u;
	}
	return bus->ops->max_xfer_bytes(bus->priv);
}

/* ==========================================================================
 * GPIO broker (single- and multi-controller aware; lock-free fast paths)
 * ========================================================================== */

struct nami_gpio_ctrl {
	const struct nami_gpio_ops *ops;
	void                       *ctx;
	uint64_t                    ctrl_pa;
	uint32_t                    fdt_phandle;
};

static struct nami_gpio_ctrl g_gpio_ctrls[NAMI_BUS_MAX_GPIO_CTRLS];
static uint32_t              g_gpio_ctrl_n;
static nami_gpio_ctrl_t     *g_gpio_default_ctrl;
static bool                  g_gpio_warned_none;

static void
gpio_warn_none_once(void)
{
	if (!__atomic_exchange_n(&g_gpio_warned_none, true, __ATOMIC_ACQ_REL)) {
		NAMI_BUS_LOG("NAMI BUS: no GPIO controller registered\n");
	}
}

int
nami_gpio_register_controller(const struct nami_gpio_ops *ops, void *ctx,
    uint64_t ctrl_pa, uint32_t fdt_phandle)
{
	if (!NAMI_ABI_CHECK("nami_gpio_ops", ops, NAMI_GPIO_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->ready == NULL || ops->config == NULL || ops->read == NULL || ops->write == NULL) {
		return EINVAL;
	}

	BUS_LOCK();
	uint32_t n = g_gpio_ctrl_n;
	for (uint32_t i = 0; i < n; i++) {
		if (g_gpio_ctrls[i].ops == ops &&
		    g_gpio_ctrls[i].ctx == ctx &&
		    g_gpio_ctrls[i].ctrl_pa == ctrl_pa &&
		    g_gpio_ctrls[i].fdt_phandle == fdt_phandle) {
			BUS_UNLOCK();
			return 0;
		}
	}
	if (n >= NAMI_BUS_MAX_GPIO_CTRLS) {
		BUS_UNLOCK();
		return ENOSPC;
	}
	g_gpio_ctrls[n].ops = ops;
	g_gpio_ctrls[n].ctx = ctx;
	g_gpio_ctrls[n].ctrl_pa = ctrl_pa;
	g_gpio_ctrls[n].fdt_phandle = fdt_phandle;
	__atomic_store_n(&g_gpio_ctrl_n, n + 1u, __ATOMIC_RELEASE);

	if ((ctrl_pa == 0 && fdt_phandle == 0) ||
	    __atomic_load_n(&g_gpio_default_ctrl, __ATOMIC_ACQUIRE) == NULL) {
		__atomic_store_n(&g_gpio_default_ctrl, &g_gpio_ctrls[n], __ATOMIC_RELEASE);
	}
	BUS_UNLOCK();
	NAMI_BUS_LOG("NAMI BUS: registered GPIO controller '%s' (pa=%#llx phandle=%#x)\n",
	    ops->name ? ops->name : "?", (unsigned long long)ctrl_pa, fdt_phandle);
	return 0;
}

int
nami_gpio_register(const struct nami_gpio_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_gpio_ops", ops, NAMI_GPIO_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	return nami_gpio_register_controller(ops, NULL, 0ULL, 0u);
}

nami_gpio_ctrl_t *
nami_gpio_default(void)
{
	return __atomic_load_n(&g_gpio_default_ctrl, __ATOMIC_ACQUIRE);
}

nami_gpio_ctrl_t *
nami_gpio_find_by_pa(uint64_t ctrl_pa)
{
	if (ctrl_pa == 0) {
		return nami_gpio_default();
	}
	uint32_t n = __atomic_load_n(&g_gpio_ctrl_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_gpio_ctrls[i].ctrl_pa == ctrl_pa) {
			return &g_gpio_ctrls[i];
		}
	}
	return NULL;
}

nami_gpio_ctrl_t *
nami_gpio_find_by_phandle(uint32_t fdt_phandle)
{
	if (fdt_phandle == 0) {
		return nami_gpio_default();
	}
	uint32_t n = __atomic_load_n(&g_gpio_ctrl_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_gpio_ctrls[i].fdt_phandle == fdt_phandle) {
			return &g_gpio_ctrls[i];
		}
	}
	return NULL;
}

bool
nami_gpio_ctrl_ready(nami_gpio_ctrl_t *ctrl)
{
	if (ctrl == NULL || ctrl->ops == NULL || ctrl->ops->ready == NULL) {
		return false;
	}
	return ctrl->ops->ready(ctrl->ctx);
}

bool
nami_gpio_ctrl_pin_ready(nami_gpio_ctrl_t *ctrl, uint32_t pin)
{
	if (ctrl == NULL || ctrl->ops == NULL) {
		gpio_warn_none_once();
		return false;
	}
	if (ctrl->ops->pin_ready != NULL) {
		return ctrl->ops->pin_ready(ctrl->ctx, pin);
	}
	return ctrl->ops->ready(ctrl->ctx);
}

int
nami_gpio_ctrl_config(nami_gpio_ctrl_t *ctrl, uint32_t pin, uint32_t dir_flags,
    uint32_t pull, uint32_t drive_ma, uint32_t func)
{
	if (ctrl == NULL || ctrl->ops == NULL || ctrl->ops->config == NULL) {
		gpio_warn_none_once();
		return ENODEV;
	}
	return ctrl->ops->config(ctrl->ctx, pin, dir_flags, pull, drive_ma, func);
}

int
nami_gpio_ctrl_read(nami_gpio_ctrl_t *ctrl, uint32_t pin)
{
	if (ctrl == NULL || ctrl->ops == NULL || ctrl->ops->read == NULL) {
		gpio_warn_none_once();
		return -ENODEV;
	}
	return ctrl->ops->read(ctrl->ctx, pin);
}

int
nami_gpio_ctrl_write(nami_gpio_ctrl_t *ctrl, uint32_t pin, int val)
{
	if (ctrl == NULL || ctrl->ops == NULL || ctrl->ops->write == NULL) {
		gpio_warn_none_once();
		return ENODEV;
	}
	return ctrl->ops->write(ctrl->ctx, pin, val);
}

int
nami_gpio_ctrl_irq_attach(nami_gpio_ctrl_t *ctrl, uint32_t pin, uint32_t trigger_flags,
    nami_gpio_irq_fn_t fn, void *arg)
{
	if (ctrl == NULL || ctrl->ops == NULL) {
		gpio_warn_none_once();
		return ENODEV;
	}
	if (ctrl->ops->irq_attach == NULL) {
		return ENOTSUP;
	}
	if (fn == NULL) {
		return EINVAL;
	}
	return ctrl->ops->irq_attach(ctrl->ctx, pin, trigger_flags, fn, arg);
}

int
nami_gpio_ctrl_irq_detach(nami_gpio_ctrl_t *ctrl, uint32_t pin)
{
	if (ctrl == NULL || ctrl->ops == NULL) {
		return ENODEV;
	}
	if (ctrl->ops->irq_detach == NULL) {
		return ENOTSUP;
	}
	return ctrl->ops->irq_detach(ctrl->ctx, pin);
}

int
nami_gpio_ctrl_irq_set_mask(nami_gpio_ctrl_t *ctrl, uint32_t pin, bool masked)
{
	if (ctrl == NULL || ctrl->ops == NULL) {
		return ENODEV;
	}
	if (ctrl->ops->irq_set_mask == NULL) {
		return ENOTSUP;
	}
	return ctrl->ops->irq_set_mask(ctrl->ctx, pin, masked);
}

int
nami_gpio_ctrl_get_info(nami_gpio_ctrl_t *ctrl, uint32_t pin, struct nami_gpio_info *out)
{
	if (out == NULL) {
		return EINVAL;
	}
	memset(out, 0, sizeof(*out));
	if (ctrl == NULL || ctrl->ops == NULL) {
		return ENODEV;
	}
	if (ctrl->ops->get_info != NULL) {
		return ctrl->ops->get_info(ctrl->ctx, pin, out);
	}
	int v = ctrl->ops->read(ctrl->ctx, pin);
	if (v < 0) {
		return -v;
	}
	out->in_val = (uint8_t)(v != 0);
	return 0;
}

bool
nami_gpio_ready(void)
{
	return nami_gpio_ctrl_ready(nami_gpio_default());
}

bool
nami_gpio_pin_ready(uint32_t pin)
{
	return nami_gpio_ctrl_pin_ready(nami_gpio_default(), pin);
}

int
nami_gpio_config(uint32_t pin, uint32_t dir_flags, uint32_t pull,
    uint32_t drive_ma, uint32_t func)
{
	return nami_gpio_ctrl_config(nami_gpio_default(), pin, dir_flags, pull, drive_ma, func);
}

int
nami_gpio_read(uint32_t pin)
{
	return nami_gpio_ctrl_read(nami_gpio_default(), pin);
}

int
nami_gpio_write(uint32_t pin, int val)
{
	return nami_gpio_ctrl_write(nami_gpio_default(), pin, val);
}

int
nami_gpio_irq_attach(uint32_t pin, uint32_t trigger_flags, nami_gpio_irq_fn_t fn, void *arg)
{
	return nami_gpio_ctrl_irq_attach(nami_gpio_default(), pin, trigger_flags, fn, arg);
}

int
nami_gpio_irq_detach(uint32_t pin)
{
	return nami_gpio_ctrl_irq_detach(nami_gpio_default(), pin);
}

int
nami_gpio_irq_set_mask(uint32_t pin, bool masked)
{
	return nami_gpio_ctrl_irq_set_mask(nami_gpio_default(), pin, masked);
}

int
nami_gpio_get_info(uint32_t pin, struct nami_gpio_info *out)
{
	return nami_gpio_ctrl_get_info(nami_gpio_default(), pin, out);
}

/* ==========================================================================
 * Named voltage-regulator broker (nami_vreg_ops)
 * ========================================================================== */

static const struct nami_vreg_ops *g_vreg_ops;
static bool                        g_vreg_warned_none;

int
nami_vreg_register(const struct nami_vreg_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_vreg_ops", ops, NAMI_VREG_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->enable == NULL) {
		return EINVAL;
	}
	__atomic_store_n(&g_vreg_ops, ops, __ATOMIC_RELEASE);
	NAMI_BUS_LOG("NAMI BUS: registered vreg provider '%s'\n", ops->name ? ops->name : "?");
	return 0;
}

int
nami_vreg_enable(const char *resource_name, uint32_t mv)
{
	if (resource_name == NULL || resource_name[0] == '\0') {
		return EINVAL;
	}
	const struct nami_vreg_ops *ops = __atomic_load_n(&g_vreg_ops, __ATOMIC_ACQUIRE);
	if (ops == NULL || ops->enable == NULL) {
		if (!__atomic_exchange_n(&g_vreg_warned_none, true, __ATOMIC_ACQ_REL)) {
			NAMI_BUS_LOG("NAMI BUS: no vreg provider registered (enable '%s' %umV)\n",
			    resource_name, mv);
		}
		return ENODEV;
	}
	return ops->enable(resource_name, mv);
}

int
nami_vreg_disable(const char *resource_name)
{
	if (resource_name == NULL || resource_name[0] == '\0') {
		return EINVAL;
	}
	const struct nami_vreg_ops *ops = __atomic_load_n(&g_vreg_ops, __ATOMIC_ACQUIRE);
	if (ops == NULL) {
		return ENODEV;
	}
	if (ops->disable == NULL) {
		return ENOTSUP;
	}
	return ops->disable(resource_name);
}

#ifndef KERNEL
void
nami_bus_reset_for_test(void)
{
	memset(g_i2c_providers, 0, sizeof(g_i2c_providers));
	g_i2c_provider_n = 0;
	memset(g_i2c_handles, 0, sizeof(g_i2c_handles));
	memset(g_i2c_filters, 0, sizeof(g_i2c_filters));
	g_i2c_warned_none = false;

	memset(g_spi_providers, 0, sizeof(g_spi_providers));
	g_spi_provider_n = 0;
	memset(g_spi_handles, 0, sizeof(g_spi_handles));
	g_spi_warned_none = false;

	memset(g_gpio_ctrls, 0, sizeof(g_gpio_ctrls));
	g_gpio_ctrl_n = 0;
	g_gpio_default_ctrl = NULL;
	g_gpio_warned_none = false;

	g_vreg_ops = NULL;
	g_vreg_warned_none = false;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
