/*
 * NamiOS platform RTC driver interface & time-of-day core (SYS-44, KRN-21).
 *
 * Drivers register a versioned `struct nami_rtc_ops` with `read_seconds`,
 * optional `write_seconds` (for writable Exynos/Tensor/MediaTek RTCs), and
 * `flags` (including `NAMI_RTC_FLAG_READONLY` for read-only PMIC counters
 * such as Qualcomm PM8150).
 *
 * NamiPlatformExpert::{get,set}GMTTimeOfDay() and sweet_rtc_seconds() route
 * here; KRN-21 persists the RTC offset for read-only (or write-failing) RTCs
 * purely in core/nami_rtc.c with zero NamiPlatformExpert.cpp or driver changes.
 */
#ifndef _NAMI_RTC_H_
#define _NAMI_RTC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_RTC_OPS_ABI_VERSION 1u

#define NAMI_RTC_FLAG_READONLY   (1u << 0) /* hardware counter cannot be written; kernel keeps offset */

/* Persistent offset storage path (real path: sweet_vfs_rename refuses /var symlink). */
#define NAMI_RTC_OFFSET_DIR      "/private/var/local"
#define NAMI_RTC_OFFSET_FILE     "/private/var/local/nami-rtc-offset.v1"
#define NAMI_RTC_OFFSET_TMP      "/private/var/local/nami-rtc-offset.v1.tmp"
#define NAMI_RTC_OFFSET_MAGIC    "NAMIRTC1"

/* Valid wall-clock epoch bounds: [2026-01-01T00:00:00Z, 2100-01-01T00:00:00Z). */
#define NAMI_RTC_MIN_VALID_EPOCH 1767225600LL
#define NAMI_RTC_MAX_VALID_EPOCH 4102444800LL

/* Refuse saved offsets older than 5 years of RTC elapsed time (stale file / counter glitch). */
#define NAMI_RTC_MAX_STALE_SECS  (5ULL * 365ULL * 86400ULL)

/* Only rewrite the offset file when the offset moves by more than 2 seconds. */
#define NAMI_RTC_SAVE_DEADBAND_S 2LL

struct nami_rtc_ops {
	NAMI_ABI_HEADER;
	const char *name;
	uint32_t    flags; /* NAMI_RTC_FLAG_* */
	int (*read_seconds)(uint64_t *secs_out);
	int (*write_seconds)(uint64_t secs); /* optional; NULL when NAMI_RTC_FLAG_READONLY */
};

struct nami_rtc_offset_record {
	int64_t  offset;     /* saved_utc - saved_rtc */
	uint64_t saved_rtc;  /* hardware RTC counter seconds when saved */
	uint64_t saved_utc;  /* UTC epoch seconds when saved */
};

enum nami_rtc_validate_status {
	NAMI_RTC_VAL_OK = 0,
	NAMI_RTC_VAL_MISSING,        /* file absent / unreadable */
	NAMI_RTC_VAL_DAMAGED,        /* bad magic, truncated, syntax error, overflow, inconsistent sum */
	NAMI_RTC_VAL_CHIP_RESET,     /* current rtc < saved_rtc */
	NAMI_RTC_VAL_STALE,          /* current rtc - saved_rtc > NAMI_RTC_MAX_STALE_SECS */
	NAMI_RTC_VAL_EPOCH_EARLY,    /* saved_utc or computed utc < NAMI_RTC_MIN_VALID_EPOCH */
	NAMI_RTC_VAL_EPOCH_LATE,     /* saved_utc or computed utc >= NAMI_RTC_MAX_VALID_EPOCH */
};

enum nami_rtc_restore_source {
	NAMI_RTC_SRC_NONE = 0,
	NAMI_RTC_SRC_WRITABLE_HW,    /* writable RTC already reports a valid epoch >= 2026 */
	NAMI_RTC_SRC_SAVED_FILE,     /* valid saved offset file won (takes precedence over sweetrtcoff) */
	NAMI_RTC_SRC_BOOT_ARG,       /* fallback to namirtcoff / sweetrtcoff boot-arg */
};

struct nami_rtc_restore_plan {
	enum nami_rtc_restore_source  source;
	enum nami_rtc_validate_status file_status;
	bool                          apply_calendar; /* true if caller should update calendar to target_utc */
	int64_t                       offset;         /* active offset to keep (0 for writable HW) */
	uint64_t                      saved_rtc;      /* saved_rtc from file when source == SAVED_FILE */
	uint64_t                      target_utc;     /* resolved UTC epoch seconds */
};

/* Pure host-testable offset formatting, parsing, validation, and policy helpers. */
bool nami_rtc_epoch_valid(int64_t utc);
const char *nami_rtc_validate_status_str(enum nami_rtc_validate_status st);
int nami_rtc_format_offset_record(char *buf, size_t cap,
    const struct nami_rtc_offset_record *rec);
enum nami_rtc_validate_status nami_rtc_parse_offset_record(const char *buf, size_t len,
    struct nami_rtc_offset_record *out);
enum nami_rtc_validate_status nami_rtc_validate_offset_record(
    const struct nami_rtc_offset_record *rec, uint64_t rtc_now, uint64_t *utc_out);
void nami_rtc_plan_restore(bool readonly, uint64_t rtc_now,
    bool have_file, const char *file_buf, size_t file_len,
    bool have_boot_arg, int64_t boot_arg_offset,
    struct nami_rtc_restore_plan *plan);
bool nami_rtc_should_save_offset(bool have_persisted, int64_t persisted_offset,
    int64_t new_offset, int64_t new_utc);

#ifdef KERNEL
int         nami_rtc_register(const struct nami_rtc_ops *ops);
bool        nami_rtc_available(void);
bool        nami_rtc_is_readonly(void);
const char *nami_rtc_driver_name(void);

int         nami_rtc_read_seconds(uint64_t *secs_out);
int         nami_rtc_write_seconds(uint64_t secs);

/* Called from bsd_init() after root mount and before kernproc->p_start / launchd. */
void        nami_rtc_restore_offset(void);

/* Used by NamiPlatformExpert::{get,set}GMTTimeOfDay() and legacy callers. */
long        nami_rtc_get_gmt_time(void);
void        nami_rtc_set_gmt_time(long secs);
int         sweet_rtc_seconds(uint32_t *secs);
#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_RTC_H_ */
