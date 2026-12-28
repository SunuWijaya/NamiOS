/*
 * nami_geni.h — Shared Qualcomm QUPv3 GENI bus driver (I2C, SPI, UART) (SYS-14).
 *
 * Provides one mutex-protected bus object per Serial Engine (keyed by SE PA) so
 * peripheral drivers sharing an I2C bus (e.g. SE9: DRV2624 + CS35L41 + SLG51000;
 * SE7: RT5514 + ST54J) share one lock and one transfer engine without cross-calling
 * each other's files.
 *
 * For high-throughput interrupt-driven UARTs (e.g. Bluetooth HCI SE5), exposes
 * lightweight SE probe/clock/FIFO helpers and inline MMIO accessors so the UART
 * driver keeps its spinlock-protected IRQ/FIFO fast path with zero added latency.
 */
#ifndef _NAMI_GENI_H_
#define _NAMI_GENI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <mach/vm_types.h>
#include <pexpert/arm64/nami_board.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Common QUPv3 GENI Serial Engine register offsets ---- */
#define NAMI_GENI_FORCE_DEFAULT   0x020u
#define NAMI_GENI_OUTPUT_CTRL     0x024u
#define NAMI_GENI_CGC_CTRL        0x028u
#define NAMI_GENI_STATUS          0x040u
#define NAMI_GENI_M_CLK_CFG       0x048u
#define NAMI_GENI_S_CLK_CFG       0x04cu
#define NAMI_GENI_IF_DISABLE_RO   0x064u
#define NAMI_GENI_FW_REVISION     0x068u
#define NAMI_GENI_CLK_SEL         0x07cu
#define NAMI_GENI_SPI_CPHA        0x224u
#define NAMI_GENI_LOOPBACK        0x22cu
#define NAMI_GENI_SPI_CPOL        0x230u
#define NAMI_GENI_SPI_INV         0x24cu
#define NAMI_GENI_SPI_DEMUX       0x250u
#define NAMI_GENI_BYTE_GRAN       0x254u
#define NAMI_GENI_DMA_MODE_EN     0x258u
#define NAMI_GENI_TX_TRANS_CFG    0x25cu
#define NAMI_GENI_TX_PACK0        0x260u
#define NAMI_GENI_TX_PACK1        0x264u
#define NAMI_GENI_TX_WORD_LEN     0x268u
#define NAMI_GENI_TX_LEN          0x26cu
#define NAMI_GENI_RX_LEN          0x270u
#define NAMI_GENI_I2C_SCL         0x278u
#define NAMI_GENI_SPI_DELAY       0x278u
#define NAMI_GENI_RX_TRANS_CFG    0x280u
#define NAMI_GENI_RX_PACK0        0x284u
#define NAMI_GENI_RX_PACK1        0x288u
#define NAMI_GENI_RX_WORD_LEN     0x28cu
#define NAMI_GENI_M_CMD0          0x600u
#define NAMI_GENI_M_CMD_CTRL      0x604u
#define NAMI_GENI_M_IRQ_STATUS    0x610u
#define NAMI_GENI_M_IRQ_EN        0x614u
#define NAMI_GENI_M_IRQ_CLEAR     0x618u
#define NAMI_GENI_S_CMD0          0x630u
#define NAMI_GENI_S_CMD_CTRL      0x634u
#define NAMI_GENI_S_IRQ_STATUS    0x640u
#define NAMI_GENI_S_IRQ_EN        0x644u
#define NAMI_GENI_S_IRQ_CLEAR     0x648u
#define NAMI_GENI_TX_FIFO         0x700u
#define NAMI_GENI_RX_FIFO         0x780u
#define NAMI_GENI_TX_FIFO_STATUS  0x800u
#define NAMI_GENI_RX_FIFO_STATUS  0x804u
#define NAMI_GENI_TX_WM           0x80cu
#define NAMI_GENI_RX_WM           0x810u
#define NAMI_GENI_RX_RFR_WM       0x814u
#define NAMI_GENI_IOS             0x908u
#define NAMI_GENI_DMA_TX_IRQ_STAT 0xc40u
#define NAMI_GENI_DMA_TX_IRQ_CLR  0xc44u
#define NAMI_GENI_DMA_RX_IRQ_STAT 0xd40u
#define NAMI_GENI_DMA_RX_IRQ_CLR  0xd44u
#define NAMI_GENI_GSI_EVENT_EN    0xe18u
#define NAMI_GENI_SE_IRQ_EN       0xe1cu
#define NAMI_GENI_HW_PARAM_0      0xe24u
#define NAMI_GENI_HW_PARAM_1      0xe28u
#define NAMI_GENI_DMA_GEN_CFG     0xe30u

/* GENI firmware protocol IDs in FW_REVISION[15:8] */
#define NAMI_GENI_PROTO_SPI       1u
#define NAMI_GENI_PROTO_UART      2u
#define NAMI_GENI_PROTO_I2C       3u

/* Status & IRQ bits */
#define NAMI_GENI_M_ACTIVE        (1u << 0)
#define NAMI_GENI_S_ACTIVE        (1u << 12)
#define NAMI_GENI_CMD_DONE        (1u << 0)
#define NAMI_GENI_CMD_CANCEL      (1u << 4)
#define NAMI_GENI_CMD_ABORT       (1u << 5)
#define NAMI_GENI_RX_WM_IRQ       (1u << 26)
#define NAMI_GENI_RX_LAST_IRQ     (1u << 27)
#define NAMI_GENI_TX_WM_IRQ       (1u << 30)

/* Tiny per-SE GCC clock descriptor (skips RCG/vote writes when clocks are already active). */
#define NAMI_GENI_MAX_BRANCHES 6u
struct nami_geni_clk_desc {
	uint32_t vote_off;
	uint32_t vote_bits;
	uint32_t rcg_off;
	uint32_t branches[NAMI_GENI_MAX_BRANCHES];
	unsigned nbranches;
};

struct nami_geni_bus;

/* ---- I2C bus API ---- */
struct nami_geni_i2c_cfg {
	uint64_t se_pa;
	const char *name;
	struct nami_geni_clk_desc clk;
	unsigned pin_sda, pin_scl, pin_func;
	unsigned pin_sda_func, pin_scl_func; /* optional per-pin overrides (0 => use pin_func) */
	unsigned pin_drive;
	uint32_t khz;           /* 100 or 400 */
	bool     latch_fail;    /* false = transient bring-up failure does not permanently kill bus */
};

typedef bool (*nami_geni_i2c_tx_filter_t)(const uint8_t *tx, unsigned nt);

#ifdef KERNEL
struct nami_geni_bus *nami_geni_i2c_open(const struct nami_geni_i2c_cfg *cfg);
/* Open an I2C GENI SE by physical address (e.g. parent node reg from FDT). */
struct nami_geni_bus *nami_geni_i2c_open_pa(uint64_t se_pa, uint32_t khz, bool latch_fail);
/* Convenience lookup/open for board-defined I2C SEs (e.g. NAMI_PA_HAPTICS_SE, NAMI_PA_MIC_SE). */
struct nami_geni_bus *nami_geni_i2c_open_se(nami_pa_id_t se_id, uint32_t khz, bool latch_fail);
/* Optional per-slave-address TX filter (e.g. NFC hard allow-list on 0x08). */
int      nami_geni_i2c_set_filter(struct nami_geni_bus *bus, uint8_t addr, nami_geni_i2c_tx_filter_t fn);
/* Refuse TX to `addr` unless an explicit filter is installed and approves it. */
int      nami_geni_i2c_require_filter_pa(uint64_t se_pa, uint8_t addr, nami_geni_i2c_tx_filter_t fn);
int      nami_geni_i2c_require_filter(nami_pa_id_t se_id, uint8_t addr, nami_geni_i2c_tx_filter_t fn);
int      nami_geni_i2c_set_khz(struct nami_geni_bus *bus, uint32_t khz);
uint32_t nami_geni_i2c_get_khz(struct nami_geni_bus *bus);
uint32_t nami_geni_bus_last_irq(struct nami_geni_bus *bus);
bool     nami_geni_bus_ready(struct nami_geni_bus *bus);
/* Write nt bytes, then (with repeated start if nr > 0) read nr bytes; or only one. Mutex-protected. */
int      nami_geni_i2c_xfer(struct nami_geni_bus *bus, uint8_t addr,
    const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr);
#endif

/* ---- SPI bus API ---- */
struct nami_geni_spi_cfg {
	uint64_t se_pa;
	const char *name;
	struct nami_geni_clk_desc clk;
	unsigned pins[4];
	unsigned pin_funcs[4];  /* optional per-pin overrides (0 => use pin_func) */
	unsigned npins;
	unsigned pin_func;
	unsigned pin_drive;
	uint32_t mclk_div;      /* e.g. 4 for 19.2 MHz / 4 = 4.8 MHz */
	bool     cpol, cpha;
	unsigned cs;
	unsigned word_bits;
};

#ifdef KERNEL
struct nami_geni_bus *nami_geni_spi_open(const struct nami_geni_spi_cfg *cfg);
struct nami_geni_bus *nami_geni_spi_open_pa(uint64_t se_pa, unsigned cs, bool cpol, bool cpha);
struct nami_geni_bus *nami_geni_spi_open_se(nami_pa_id_t se_id);
unsigned nami_geni_spi_fifo_words(struct nami_geni_bus *bus);
/* Half-duplex TX_ONLY or RX_ONLY transfer bounded by one FIFO fill. Mutex-protected. */
int      nami_geni_spi_xfer(struct nami_geni_bus *bus, bool is_tx, uint8_t *buf, unsigned len);
/* Half-duplex or full-duplex (TX+RX with CS held) SPI transfer. Mutex-protected (SYS-45). */
int      nami_geni_spi_xfer_duplex(struct nami_geni_bus *bus, const uint8_t *tx, uint8_t *rx,
             size_t len, uint32_t flags);

/* ---- Lightweight SE helpers for interrupt-driven UART drivers ---- */
struct nami_geni_se_info {
	vm_offset_t se_va;
	vm_offset_t wrap_va;
	uint32_t    fw_rev;
	uint32_t    qup_ver;
	uint32_t    tx_depth, tx_width;
	uint32_t    rx_depth, rx_width;
};

static inline uint32_t
nami_geni_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static inline void
nami_geni_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile ("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile ("dsb osh" ::: "memory");
}

bool nami_geni_clocks_enable(const struct nami_geni_clk_desc *clk, const char *tag);
bool nami_geni_se_probe(uint64_t se_pa, uint64_t wrap_pa, unsigned want_proto,
    const char *tag, struct nami_geni_se_info *out);
void nami_geni_se_fifo_common_init(vm_offset_t se_va);
bool nami_geni_se_wait(vm_offset_t se_va, uint32_t off, uint32_t mask, bool set, unsigned us);
void nami_geni_se_cancel_abort_m(vm_offset_t se_va);
void nami_geni_se_cancel_abort_s(vm_offset_t se_va);

/* ---- Interrupt-driven UART binding (SYS-15) ---- */
struct nami_geni_uart_ops {
	int      (*open)(void);
	void     (*close)(void);
	int      (*set_baud)(uint32_t baud);
	int      (*set_os)(uint32_t os);
	void     (*set_flow)(bool on);
	int      (*drain)(uint32_t ms);
	void     (*flush)(void);
	int      (*read)(uint8_t *buf, unsigned cap, unsigned *n, unsigned ms, bool nonblock);
	int      (*write)(const uint8_t *buf, unsigned n);
	uint32_t (*get_os)(void);
	uint32_t (*get_baud)(void);
	int      (*read_sw_ctrl)(void);
};

int nami_geni_uart_register(nami_pa_id_t se_id, const struct nami_geni_uart_ops *ops);
const struct nami_geni_uart_ops *nami_geni_uart_get(nami_pa_id_t se_id);
#endif /* KERNEL */

/* ---- Data-driven FDT/table/board-override SE configuration resolver (SYS-46) ---- */
struct nami_geni_resolved_se {
	char                      name[32];
	struct nami_geni_clk_desc clk;
	bool                      clk_found;
	const char               *clk_src;
	unsigned                  pins[4];
	unsigned                  pin_funcs[4];
	unsigned                  npins;
	unsigned                  pin_drive;
	bool                      pins_from_fdt;
};

bool nami_geni_resolve_se_config(uint64_t se_pa, unsigned proto,
    struct nami_geni_resolved_se *out);

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_GENI_H_ */
