/*
 * NamiOS Touch ID / TEE secure-storage / RPMB / fingerprint sensor driver interfaces
 * (SYS-12 step 6, generalized in SYS-44).
 *
 * Used by general iokit/NamiMesa.cpp; registered by fingerprint daemon bridges
 * (periph/nami_fpcd.c), TEE secure-storage backends (e.g. qcom/nami_qsee.c,
 * Trusty/TEEGRIS/Kinibi), and storage/sensor drivers.
 */
#ifndef _NAMI_TOUCHID_H_
#define _NAMI_TOUCHID_H_

#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_FPCD_OPS_ABI_VERSION    1u
#define NAMI_QSEE_FS_OPS_ABI_VERSION 1u
#define NAMI_TEE_FS_OPS_ABI_VERSION  NAMI_QSEE_FS_OPS_ABI_VERSION /* vendor-neutral alias */
#define NAMI_FPC_IRQ_OPS_ABI_VERSION 1u

struct nami_fpcd_ops {
	NAMI_ABI_HEADER;
	void (*boot_start)(void);
	int  (*is_active)(void);
};

struct nami_qsee_fs_ops {
	NAMI_ABI_HEADER;
	int (*read_file)(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len);
	int (*write_file)(const char *dir, const char *tmp, const char *path, const uint8_t *data, size_t len);
};

/* Fingerprint sensor GPIO/IRQ ops (periph/nami_fpc.c -> qcom/nami_qsee.c via core; SYS-34). */
struct nami_fpc_irq_ops {
	NAMI_ABI_HEADER;
	uint32_t (*irq_count)(void);
	int      (*level)(void);
	int      (*wait)(int ms);
	int      (*wait_edge)(int ms);
};

int      nami_fpcd_register(const struct nami_fpcd_ops *ops);
int      nami_qsee_fs_register(const struct nami_qsee_fs_ops *ops);
int      nami_fpc_irq_register(const struct nami_fpc_irq_ops *ops);
void     nami_touchid_register_rpmb_kset(int (*fn)(int value));
void     nami_touchid_register_fpc_kset(int (*fn)(int value));

void     nami_fpcd_boot_start(void);
int      nami_fpcd_is_active(void);
int      nami_qsee_read_file(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len);
int      nami_qsee_write_file(const char *dir, const char *tmp, const char *path, const uint8_t *data, size_t len);
int      nami_touchid_rpmb_kset(int value);
int      nami_touchid_fpc_kset(int value);

uint32_t nami_fpc_irq_count(void);
int      nami_fpc_level(void);
int      nami_fpc_wait(int ms);
int      nami_fpc_wait_edge(int ms);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_TOUCHID_H_ */
