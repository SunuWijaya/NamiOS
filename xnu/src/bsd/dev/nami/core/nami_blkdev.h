/*
 * nami_blkdev.h — Generic NamiOS block-storage registration, GPT discovery,
 * 512 B logical framing, BSD root-disk plumbing, and partition write-guard (SYS-20).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Lives in bsd/dev/nami/core/ and never names any hardware driver in qcom/ or periph/.
 */
#ifndef _NAMI_BLKDEV_H_
#define _NAMI_BLKDEV_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Reserved tail of the root partition in bytes:
 *   shim rescue (256 KiB) + scratch (256 KiB) + SWEETLOG ring (4 KiB hdr + 4 MiB ring).
 * Crash record ("SWEETCR1") sits in the last 68 KiB (4 KiB hdr + 64 KiB text) of the
 * scratch region immediately below SWEETLOG.
 * At 4 KiB native blocks this equals 1153 / 1025 / 17 blocks (exact legacy layout).
 */
#define NAMI_BLKDEV_LOG_HDR_BYTES    4096u
#define NAMI_BLKDEV_LOG_RING_BYTES   (4u << 20)
#define NAMI_BLKDEV_LOG_TAIL_BYTES   (NAMI_BLKDEV_LOG_HDR_BYTES + NAMI_BLKDEV_LOG_RING_BYTES)
#define NAMI_BLKDEV_CRASH_HDR_BYTES  4096u
#define NAMI_BLKDEV_CRASH_DATA_BYTES (64u << 10)
#define NAMI_BLKDEV_CRASH_BYTES      (NAMI_BLKDEV_CRASH_HDR_BYTES + NAMI_BLKDEV_CRASH_DATA_BYTES)
#define NAMI_BLKDEV_TAIL_BYTES       ((64u + 64u) * 4096u + NAMI_BLKDEV_LOG_TAIL_BYTES)

#define NAMI_BLKDEV_MIN_BLOCK_SIZE   512u
#define NAMI_BLKDEV_MAX_BLOCK_SIZE   65536u
#define NAMI_BLKDEV_MAX_BACKENDS     8u

/* Write caller class for partition write-guard checks. */
enum nami_blkdev_writer {
	NAMI_BLKDEV_W_FS  = 0,  /* Filesystem / BSD block & char device writes */
	NAMI_BLKDEV_W_LOG = 1,  /* Kernel persistent console log & crash flusher */
};

/* Write-guard modes (nami.storage.guard / nami.ufs.guard). */
enum nami_blkdev_guard_mode {
	NAMI_BLKDEV_GUARD_OFF     = 0,
	NAMI_BLKDEV_GUARD_LOG     = 1,
	NAMI_BLKDEV_GUARD_ENFORCE = 2,
};

/* Backend capability flags. */
#define NAMI_BLKDEV_F_READONLY   (1u << 0)  /* Media/driver is read-only */
#define NAMI_BLKDEV_F_NO_GPT     (1u << 1)  /* Whole device is the root volume (no GPT) */
#define NAMI_BLKDEV_F_POLL_CRASH (1u << 2)  /* Backend provides write_blocks_polled / flush_polled */

struct nami_blkdev_info {
	uint32_t block_size;       /* Native block size in bytes (power of 2, 512..65536) */
	uint32_t max_xfer_bytes;   /* Max byte count per read_blocks / write_blocks call */
	uint64_t total_blocks;     /* Optional total device blocks (0 = unknown) */
	uint32_t flags;            /* NAMI_BLKDEV_F_* */
	uint32_t lun;              /* Informational LUN / unit index for log messages */
};

#define NAMI_BLKDEV_OPS_ABI_VERSION 2u

struct nami_blkdev_ops {
	NAMI_ABI_HEADER;
	const char *name;          /* Short driver name, e.g. "ufs", "nvme", "virtio-blk" */

	/*
	 * Optional lazy hardware probe invoked on root-device open.
	 * Fills *info_out and returns 0 on success, ENODEV/ENXIO if hardware is absent,
	 * or another errno on error. If NULL, initial_info from registration is used.
	 */
	int (*probe)(void *ctx, struct nami_blkdev_info *info_out);

	/*
	 * Read `count` native blocks starting at device-absolute `lba` into `buf`.
	 * Caller guarantees count > 0 and (uint64_t)count * block_size <= max_xfer_bytes.
	 */
	int (*read_blocks)(void *ctx, uint64_t lba, uint32_t count, void *buf);

	/*
	 * Write `count` native blocks from `buf` starting at device-absolute `lba`.
	 * Caller guarantees partition bounds and write-guard have already been checked,
	 * count > 0, and (uint64_t)count * block_size <= max_xfer_bytes.
	 */
	int (*write_blocks)(void *ctx, uint64_t lba, uint32_t count, const void *buf);

	/* Optional: flush volatile device write cache. */
	int (*flush)(void *ctx);

	/*
	 * Optional: synchronous polled write/flush for panic / WDT crash flush.
	 * Must not sleep or allocate.
	 */
	int (*write_blocks_polled)(void *ctx, uint64_t lba, uint32_t count, const void *buf);
	int (*flush_polled)(void *ctx);

	/*
	 * Optional: invoked once partition discovery and BSD registration succeed,
	 * so the backend can latch hardware-level write bounds, enable IRQs, etc.
	 */
	void (*on_ready)(void *ctx, uint64_t first_block, uint64_t nblocks, bool writable);

	/*
	 * Optional (KRN-22): narrow single-block write strictly for GPT header or
	 * GPT entry-array blocks, used ONLY by nami_blkdev_mark_boot_slot_successful()
	 * when explicitly enabled. Must never loosen write_blocks root-partition guards
	 * and must independently refuse LBA 0 (MBR) and all usable partition blocks.
	 */
	int (*write_gpt_block)(void *ctx, uint64_t lba, const void *buf, uint32_t len);
};

/* Active root partition geometry and write-guard state. */
struct nami_blkdev_part {
	uint64_t first_block;      /* Device-absolute first native block of partition */
	uint64_t nblocks;          /* Partition length in native blocks */
	uint64_t vol_blocks;       /* Detected HFS+/APFS volume length in native blocks (0 = unknown) */
	uint32_t block_size;       /* Native block size in bytes */
	uint32_t max_xfer_bytes;   /* Backend max transfer in bytes */
	uint32_t secsize;          /* Logical sector size exposed to BSD (default 512) */
	bool     writable;         /* Writes enabled (boot-arg + backend writable) */
};

/* Parsed UEFI GPT header metadata. */
struct nami_gpt_header_info {
	uint64_t entry_lba;
	uint64_t first_usable_lba;
	uint64_t last_usable_lba;
	uint32_t nent;
	uint32_t esz;
};

/*
 * Qualcomm / AOSP GPT A/B boot-slot attribute bits (bits 48..63 of 64-bit
 * GPT partition entry attributes; verified on Pixel 5 / SM7250 LUN 0 GPT).
 */
#define NAMI_GPT_ATTR_PRIO_SHIFT      48u
#define NAMI_GPT_ATTR_PRIO_MASK       (0x3ULL << NAMI_GPT_ATTR_PRIO_SHIFT)
#define NAMI_GPT_ATTR_ACTIVE          (1ULL << 50)
#define NAMI_GPT_ATTR_TRIES_SHIFT     51u
#define NAMI_GPT_ATTR_TRIES_MASK      (0x7ULL << NAMI_GPT_ATTR_TRIES_SHIFT)
#define NAMI_GPT_ATTR_SUCCESSFUL      (1ULL << 54)
#define NAMI_GPT_ATTR_UNBOOTABLE      (1ULL << 55)
#define NAMI_GPT_SLOT_MARK_MIN_TRIES  3u

/* Read-only inspection and mark result for GPT A/B boot slots (KRN-22). */
struct nami_gpt_slot_status {
	uint32_t block_size;
	uint32_t nent;
	uint32_t esz;
	uint32_t ent_blocks;
	uint64_t pri_hdr_lba;
	uint64_t pri_ent_lba;
	uint64_t bak_hdr_lba;
	uint64_t bak_ent_lba;          /* Physical backup entry array LBA (bak_hdr_lba - ent_blocks) */
	uint64_t bak_hdr_ent_lba_raw;  /* Raw PartitionEntryLBA field stored in backup header */
	uint32_t pri_hdr_crc;
	uint32_t bak_hdr_crc;
	uint32_t ent_crc;
	bool     pri_valid;
	bool     bak_valid;
	bool     tables_match;
	bool     has_boot_a;
	bool     has_boot_b;
	uint32_t boot_a_idx;
	uint32_t boot_b_idx;
	uint64_t boot_a_attrs;
	uint64_t boot_b_attrs;
	char     active_slot;          /* 'a', 'b', or '\0' if 0 or 2 active */
	uint32_t active_count;
	bool     already_marked;
	bool     dry_run;
	bool     wrote_backup;
	bool     wrote_primary;
	uint64_t old_attrs;
	uint64_t new_attrs;
	uint32_t new_ent_crc;
	uint32_t new_pri_hdr_crc;
	uint32_t new_bak_hdr_crc;
	char     err_reason[96];
};

/* --- Registration --- */
int      nami_blkdev_register(const struct nami_blkdev_ops *ops, void *ctx,
             const struct nami_blkdev_info *initial_info);
uint32_t nami_blkdev_registered_count(void);

/* --- Pure helpers (compiled in both KERNEL and host unit tests) --- */
bool     nami_blkdev_valid_block_size(uint32_t block_size);
uint32_t nami_blkdev_crc32(uint32_t seed, const void *buf, size_t len);
uint64_t nami_blkdev_tail_blocks(uint32_t block_size);
uint64_t nami_blkdev_log_tail_blocks(uint32_t block_size);
uint64_t nami_blkdev_crash_blocks(uint32_t block_size);

uint64_t nami_blkdev_probe_volume_blocks(const uint8_t *blk0, size_t len, uint32_t block_size);

int      nami_blkdev_parse_gpt_header(const uint8_t *hdr, uint32_t block_size,
             struct nami_gpt_header_info *out);
int      nami_blkdev_find_gpt_entry(const uint8_t *entries, uint32_t nent, uint32_t esz,
             const char *want, uint64_t *first_out, uint64_t *nblocks_out);
int      nami_blkdev_discover_partition(const struct nami_blkdev_ops *ops, void *ctx,
             const struct nami_blkdev_info *info, const char *want,
             struct nami_blkdev_part *part_out, void *scratch, size_t scratch_len);

/*
 * KRN-22: Strictly read-only inspection of primary + backup GPT headers, CRCs,
 * entry-array equality, and boot_a/boot_b attribute bits.
 * `scratch` must be at least 4 * info->block_size bytes.
 */
int      nami_blkdev_inspect_boot_slots(const struct nami_blkdev_ops *ops, void *ctx,
             const struct nami_blkdev_info *info, struct nami_gpt_slot_status *out,
             void *scratch, size_t scratch_len);

/*
 * KRN-22: Narrow single-purpose GPT slot-mark path.
 * Validates both GPT copies completely, requires a unique active boot_a/boot_b
 * entry (not unbootable), updates ONLY that entry's attribute bits + CRCs,
 * writes Backup GPT first (flush + full read-back + verify), and touches
 * Primary GPT ONLY after Backup GPT verified cleanly.
 * When `dry_run` is true, performs zero writes and populates planned values in *out.
 * `scratch` must be at least 4 * info->block_size bytes.
 */
int      nami_blkdev_mark_boot_slot_successful(const struct nami_blkdev_ops *ops, void *ctx,
             const struct nami_blkdev_info *info, bool dry_run,
             struct nami_gpt_slot_status *out, void *scratch, size_t scratch_len);

/*
 * KRN-22 (Step 5): Parse androidboot.bootreason=... from ABL's FDT /chosen/bootargs
 * and return true if the boot came through the bootloader/fastboot interactive path
 * (e.g. "reboot,bootloader", "bootloader", "fastboot") rather than a normal slot boot.
 */
bool     nami_blkdev_bootreason_is_bootloader(const char *fdt_bootargs,
             char *reason_out, size_t reason_cap);

/*
 * KRN-22 (Step 5): Parse androidboot.slot_successful=yes|no|1|0 from ABL's FDT
 * /chosen/bootargs. Sets *known_out = true when present; returns true iff yes/1.
 */
bool     nami_blkdev_bootargs_slot_successful(const char *fdt_bootargs, bool *known_out);

/* Board-configured A/B boot-slot metadata backend (/chosen/nami-board/ab-backend, SYS-52). */
enum nami_ab_backend {
	NAMI_AB_BACKEND_NONE        = 0, /* Disabled / absent (safe default for unknown boards) */
	NAMI_AB_BACKEND_QCOM_GPT    = 1, /* Qualcomm ABL GPT partition attribute bits (boot_a/boot_b) */
	NAMI_AB_BACKEND_UNSUPPORTED = 2, /* Declared backend not implemented yet (e.g. aosp_misc) */
};

enum nami_ab_backend nami_blkdev_parse_ab_backend(const char *name);
const char          *nami_blkdev_ab_backend_name(enum nami_ab_backend backend);

/* KRN-22 (Step 5): Fail-closed auto-mark eligibility decision. */
enum nami_slot_auto_decision {
	NAMI_SLOT_AUTO_ARM                 = 0, /* Real flashed slot boot, unmarked: wait for frame + delay */
	NAMI_SLOT_AUTO_DISABLED            = 1, /* nami.storage.slot_mark == 0 */
	NAMI_SLOT_AUTO_READONLY            = 2, /* Root read-only or backend has no write_gpt_block */
	NAMI_SLOT_AUTO_NO_BOOTREASON       = 3, /* Missing FDT /chosen/bootargs or androidboot.bootreason */
	NAMI_SLOT_AUTO_RAM_BOOT            = 4, /* Bootloader/fastboot RAM boot (bootreason has bootloader/fastboot) */
	NAMI_SLOT_AUTO_ALREADY_SUCCESSFUL  = 5, /* ABL already reported androidboot.slot_successful=yes */
	NAMI_SLOT_AUTO_UNSUPPORTED_BACKEND = 6, /* Board ab_backend != qcom_gpt (none or unsupported) */
};

enum nami_slot_auto_decision
         nami_blkdev_eval_auto_mark(int slot_mark_enabled, bool writable, bool has_write_gpt,
             const char *fdt_bootargs, char *reason_out, size_t reason_cap);
enum nami_slot_auto_decision
         nami_blkdev_eval_auto_mark_for_backend(enum nami_ab_backend ab_backend,
             int slot_mark_enabled, bool writable, bool has_write_gpt,
             const char *fdt_bootargs, char *reason_out, size_t reason_cap);

/*
 * Check a device-absolute native-block write against:
 *   1. Hard partition bounds (ALWAYS enforced, regardless of guard_mode).
 *   2. Inner volume + reserved-tail guard (controlled by guard_mode: 0 off, 1 log, 2 enforce).
 * Returns 0 if allowed, EPERM/EINVAL if refused. Sets *violation_out = true when an inner
 * write-guard violation occurred (even in mode 1 log-only) and increments *hits_inout.
 */
int      nami_blkdev_check_write(const struct nami_blkdev_part *part, uint64_t lba, uint32_t count,
             enum nami_blkdev_writer who, int guard_mode, uint32_t *hits_inout,
             bool *violation_out, uint64_t *allowed_lo_out, uint64_t *allowed_hi_out);

/* Optional diagnostic callback invoked on inner write-guard violations. */
typedef void (*nami_blkdev_guard_log_fn)(uint64_t lba, uint32_t count,
    enum nami_blkdev_writer who, int guard_mode, uint64_t lo, uint64_t hi, uint32_t hits);

/*
 * Partition-relative byte transfer with logical <-> native block framing, read-modify-write
 * for partial native blocks, write-guard checks, and block-0 volume-resize tracking.
 * `scratch` must be at least `part->block_size` bytes.
 */
int      nami_blkdev_xfer_core(const struct nami_blkdev_ops *ops, void *ctx,
             struct nami_blkdev_part *part, int guard_mode, uint32_t *hits_inout,
             nami_blkdev_guard_log_fn log_fn, uint64_t off, uint32_t count, void *buf,
             bool is_read, uint8_t *scratch, uint32_t *done_out);

#ifndef KERNEL
/* Host unit-test helper: reset registered backend table. */
void nami_blkdev_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_BLKDEV_H_ */
