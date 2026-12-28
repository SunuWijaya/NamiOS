/*
 * nami_gic_its.h — NamiOS GICv3 ITS (Interrupt Translation Service) and LPI
 * management in osfmk/platform/nami/ (SYS-50).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Cleanly no-ops (single log line, zero allocation, zero panic) when no
 * `arm,gic-v3-its` node exists in FDT (e.g., Pixel 5 / SM7250).
 */
#ifndef _OSFMK_PLATFORM_NAMI_GIC_ITS_H_
#define _OSFMK_PLATFORM_NAMI_GIC_ITS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_ITS_LPI_BASE        8192u
#define NAMI_ITS_MAX_LPIS        1024u
#define NAMI_ITS_LPI_WORDS       (NAMI_ITS_MAX_LPIS / 64u)
#define NAMI_ITS_CMD_SIZE        32u
#define NAMI_ITS_CMDQ_SIZE       65536u /* 64 KiB = 2048 commands */
#define NAMI_ITS_CMDQ_ENTRIES    (NAMI_ITS_CMDQ_SIZE / NAMI_ITS_CMD_SIZE)
#define NAMI_ITS_TRANSLATER_OFF  0x10040ULL

/* ITS command opcodes (Arm IHI 0069 §12.20) */
#define NAMI_ITS_CMD_SYNC        0x05u
#define NAMI_ITS_CMD_MAPD        0x08u
#define NAMI_ITS_CMD_MAPC        0x09u
#define NAMI_ITS_CMD_MAPTI       0x0Au
#define NAMI_ITS_CMD_INV         0x0Cu
#define NAMI_ITS_CMD_INVALL      0x0Du
#define NAMI_ITS_CMD_DISCARD     0x0Fu

struct nami_its_cmd {
	uint64_t dw[4];
};

struct nami_its_cmdq_ring {
	struct nami_its_cmd *base;
	uint32_t             size_bytes; /* Power of 2, multiple of 32 */
	uint32_t             write_off;  /* Next byte offset to write (GITS_CWRITER) */
};

struct nami_its_msi_msg {
	uint64_t doorbell_pa;
	uint32_t data;
	uint32_t intid;
};

/* Pure helpers (shared between KERNEL and !KERNEL host unit tests) */
void     nami_its_cmd_mapc(struct nami_its_cmd *cmd, uint16_t icid, uint64_t rd_target, bool valid);
void     nami_its_cmd_mapd(struct nami_its_cmd *cmd, uint32_t dev_id, uint64_t itt_pa,
             uint8_t size_bits, bool valid);
void     nami_its_cmd_mapti(struct nami_its_cmd *cmd, uint32_t dev_id, uint32_t event_id,
             uint32_t lpi_intid, uint16_t icid);
void     nami_its_cmd_discard(struct nami_its_cmd *cmd, uint32_t dev_id, uint32_t event_id);
void     nami_its_cmd_inv(struct nami_its_cmd *cmd, uint32_t dev_id, uint32_t event_id);
void     nami_its_cmd_invall(struct nami_its_cmd *cmd, uint16_t icid);
void     nami_its_cmd_sync(struct nami_its_cmd *cmd, uint64_t rd_target);

void     nami_its_cmdq_init(struct nami_its_cmdq_ring *q, struct nami_its_cmd *buf, uint32_t size_bytes);
bool     nami_its_cmdq_push(struct nami_its_cmdq_ring *q, const struct nami_its_cmd *cmd,
             uint32_t read_off, uint32_t *new_write_off);

uint32_t nami_its_lpi_alloc(uint64_t *bitmap, uint32_t max_lpis, uint32_t count, uint32_t align_pow2);
void     nami_its_lpi_free(uint64_t *bitmap, uint32_t max_lpis, uint32_t base_lpi, uint32_t count);

bool     nami_its_translate_msi_map(const uint32_t *be_cells, uint32_t cell_count,
             uint32_t rid_mask, uint32_t rid, uint32_t *its_phandle_out, uint32_t *dev_id_out);

#ifdef KERNEL
/* Kernel ITS lifecycle & KPI backend */
void nami_gic_its_init(void);
bool nami_gic_its_available(void);
int  nami_gic_its_alloc_msi(uint32_t its_phandle, uint32_t device_id,
         uint32_t count, struct nami_its_msi_msg *out_msgs);
void nami_gic_its_free_msi(uint32_t its_phandle, uint32_t device_id,
         uint32_t count, const struct nami_its_msi_msg *msgs);
int  nami_gic_its_msi_attach(uint32_t intid, void (*handler)(void *arg), void *arg);
int  nami_gic_its_msi_detach(uint32_t intid);
void nami_gic_its_msi_set_mask(uint32_t intid, bool masked);
#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* _OSFMK_PLATFORM_NAMI_GIC_ITS_H_ */
