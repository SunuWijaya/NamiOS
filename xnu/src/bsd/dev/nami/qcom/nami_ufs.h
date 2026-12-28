/*
 * nami_ufs.h — raw UFS block access for in-kernel DSU backends (MUNCH-15).
 *
 * These helpers take the same UFS host lock as the regular "ufs" block
 * backend but bypass its root-partition write guard; callers must only read
 * or write blocks inside storage extents they have validated themselves
 * (the DSU backend maps userdata_gsi extents allocated by Android gsid).
 */
#ifndef _NAMI_UFS_H_
#define _NAMI_UFS_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Ensure the UFS host handoff has run; 0 if reads/writes are possible. */
int nami_ufs_raw_ensure(void);
/* Transfer whole 4 KiB UFS blocks (count <= 256 / 1 MiB). */
int nami_ufs_raw_read(uint64_t lba, uint32_t count, void *buf);
int nami_ufs_raw_write(uint64_t lba, uint32_t count, const void *buf);
int nami_ufs_raw_flush(void);
uint32_t nami_ufs_raw_max_xfer(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_UFS_H_ */
