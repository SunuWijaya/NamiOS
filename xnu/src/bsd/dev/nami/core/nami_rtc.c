/*
 * NamiOS platform RTC registry & persistent offset policy (SYS-44, KRN-21).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 *
 * Precedence on boot (after root mount, before launchd):
 *   1. Writable RTC reporting a valid epoch in [2026, 2100): hardware holds
 *      the clock directly; the offset file is skipped.
 *   2. Valid saved offset file (/private/var/local/nami-rtc-offset.v1): wins
 *      over boot-arg namirtcoff / sweetrtcoff because the boot-arg can be older
 *      (baked at image build time) while the file tracks the latest synced time.
 *   3. Boot-arg namirtcoff / sweetrtcoff: fallback when the file is missing,
 *      damaged, stale, or invalid due to an RTC chip reset.
 *   4. None: keep the hardware counter / boot calendar as-is until userland
 *      (timed) syncs the clock and triggers an async save.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>

extern int sweet_vfs_mkdir(const char *path, int mode);
extern int sweet_vfs_rename(const char *from, const char *to);
#else
#include <stdio.h>
#include <string.h>
#endif

#include "nami_rtc.h"

/* ==========================================================================
 * Pure host-testable offset record formatting, parsing, and validation
 * ========================================================================== */

bool
nami_rtc_epoch_valid(int64_t utc)
{
	return utc >= NAMI_RTC_MIN_VALID_EPOCH && utc < NAMI_RTC_MAX_VALID_EPOCH;
}

const char *
nami_rtc_validate_status_str(enum nami_rtc_validate_status st)
{
	switch (st) {
	case NAMI_RTC_VAL_OK:
		return "ok";
	case NAMI_RTC_VAL_MISSING:
		return "missing";
	case NAMI_RTC_VAL_DAMAGED:
		return "damaged";
	case NAMI_RTC_VAL_CHIP_RESET:
		return "chip reset";
	case NAMI_RTC_VAL_STALE:
		return "stale";
	case NAMI_RTC_VAL_EPOCH_EARLY:
		return "epoch before 2026";
	case NAMI_RTC_VAL_EPOCH_LATE:
		return "epoch absurdly late";
	default:
		return "invalid";
	}
}

int
nami_rtc_format_offset_record(char *buf, size_t cap,
    const struct nami_rtc_offset_record *rec)
{
	if (buf == NULL || rec == NULL || cap < 32) {
		return -1;
	}
	if (rec->saved_rtc > (uint64_t)INT64_MAX || rec->saved_utc > (uint64_t)INT64_MAX) {
		return -1;
	}
	int64_t sum = 0;
	if (__builtin_add_overflow((int64_t)rec->saved_rtc, rec->offset, &sum) ||
	    sum != (int64_t)rec->saved_utc) {
		return -1;
	}
	if (!nami_rtc_epoch_valid((int64_t)rec->saved_utc)) {
		return -1;
	}
	int n = snprintf(buf, cap, "%s %lld %llu %llu\n",
	    NAMI_RTC_OFFSET_MAGIC,
	    (long long)rec->offset,
	    (unsigned long long)rec->saved_rtc,
	    (unsigned long long)rec->saved_utc);
	if (n <= 0 || (size_t)n >= cap) {
		return -1;
	}
	return n;
}

static bool
parse_u64_field(const char *buf, size_t len, size_t *pos, uint64_t *out)
{
	size_t i = *pos;
	if (i >= len || buf[i] < '0' || buf[i] > '9') {
		return false;
	}
	uint64_t v = 0;
	while (i < len && buf[i] >= '0' && buf[i] <= '9') {
		uint64_t d = (uint64_t)(buf[i] - '0');
		if (v > (UINT64_MAX - d) / 10ULL) {
			return false;
		}
		v = v * 10ULL + d;
		i++;
	}
	*pos = i;
	*out = v;
	return true;
}

static bool
parse_i64_field(const char *buf, size_t len, size_t *pos, int64_t *out)
{
	size_t i = *pos;
	bool neg = false;
	if (i < len && buf[i] == '-') {
		neg = true;
		i++;
	}
	uint64_t mag = 0;
	if (!parse_u64_field(buf, len, &i, &mag)) {
		return false;
	}
	if (neg) {
		if (mag > (uint64_t)INT64_MAX + 1ULL) {
			return false;
		}
		if (mag == (uint64_t)INT64_MAX + 1ULL) {
			*out = INT64_MIN;
		} else {
			*out = -(int64_t)mag;
		}
	} else {
		if (mag > (uint64_t)INT64_MAX) {
			return false;
		}
		*out = (int64_t)mag;
	}
	*pos = i;
	return true;
}

enum nami_rtc_validate_status
nami_rtc_parse_offset_record(const char *buf, size_t len,
    struct nami_rtc_offset_record *out)
{
	static const char prefix[] = NAMI_RTC_OFFSET_MAGIC " ";
	const size_t prefix_len = sizeof(prefix) - 1;

	if (buf == NULL || out == NULL || len < prefix_len + 6) {
		return NAMI_RTC_VAL_DAMAGED;
	}
	for (size_t i = 0; i < len; i++) {
		if (buf[i] == '\0') {
			return NAMI_RTC_VAL_DAMAGED;
		}
	}
	if (memcmp(buf, prefix, prefix_len) != 0) {
		return NAMI_RTC_VAL_DAMAGED;
	}

	size_t pos = prefix_len;
	int64_t off = 0;
	uint64_t saved_rtc = 0;
	uint64_t saved_utc = 0;

	if (!parse_i64_field(buf, len, &pos, &off)) {
		return NAMI_RTC_VAL_DAMAGED;
	}
	if (pos >= len || buf[pos++] != ' ') {
		return NAMI_RTC_VAL_DAMAGED;
	}
	if (!parse_u64_field(buf, len, &pos, &saved_rtc)) {
		return NAMI_RTC_VAL_DAMAGED;
	}
	if (pos >= len || buf[pos++] != ' ') {
		return NAMI_RTC_VAL_DAMAGED;
	}
	if (!parse_u64_field(buf, len, &pos, &saved_utc)) {
		return NAMI_RTC_VAL_DAMAGED;
	}
	if (pos >= len || buf[pos++] != '\n' || pos != len) {
		return NAMI_RTC_VAL_DAMAGED;
	}

	if (saved_rtc > (uint64_t)INT64_MAX || saved_utc > (uint64_t)INT64_MAX) {
		return NAMI_RTC_VAL_DAMAGED;
	}
	int64_t check_utc = 0;
	if (__builtin_add_overflow((int64_t)saved_rtc, off, &check_utc) ||
	    check_utc != (int64_t)saved_utc) {
		return NAMI_RTC_VAL_DAMAGED;
	}

	if ((int64_t)saved_utc < NAMI_RTC_MIN_VALID_EPOCH) {
		return NAMI_RTC_VAL_EPOCH_EARLY;
	}
	if ((int64_t)saved_utc >= NAMI_RTC_MAX_VALID_EPOCH) {
		return NAMI_RTC_VAL_EPOCH_LATE;
	}

	out->offset = off;
	out->saved_rtc = saved_rtc;
	out->saved_utc = saved_utc;
	return NAMI_RTC_VAL_OK;
}

enum nami_rtc_validate_status
nami_rtc_validate_offset_record(const struct nami_rtc_offset_record *rec,
    uint64_t rtc_now, uint64_t *utc_out)
{
	if (rec == NULL) {
		return NAMI_RTC_VAL_DAMAGED;
	}
	if (rec->saved_rtc > (uint64_t)INT64_MAX || rec->saved_utc > (uint64_t)INT64_MAX) {
		return NAMI_RTC_VAL_DAMAGED;
	}
	int64_t check_utc = 0;
	if (__builtin_add_overflow((int64_t)rec->saved_rtc, rec->offset, &check_utc) ||
	    check_utc != (int64_t)rec->saved_utc) {
		return NAMI_RTC_VAL_DAMAGED;
	}
	if ((int64_t)rec->saved_utc < NAMI_RTC_MIN_VALID_EPOCH) {
		return NAMI_RTC_VAL_EPOCH_EARLY;
	}
	if ((int64_t)rec->saved_utc >= NAMI_RTC_MAX_VALID_EPOCH) {
		return NAMI_RTC_VAL_EPOCH_LATE;
	}
	if (rtc_now < rec->saved_rtc) {
		return NAMI_RTC_VAL_CHIP_RESET;
	}
	uint64_t elapsed = rtc_now - rec->saved_rtc;
	if (elapsed > NAMI_RTC_MAX_STALE_SECS) {
		return NAMI_RTC_VAL_STALE;
	}
	uint64_t target_utc = 0;
	if (__builtin_add_overflow(rec->saved_utc, elapsed, &target_utc) ||
	    target_utc > (uint64_t)INT64_MAX) {
		return NAMI_RTC_VAL_EPOCH_LATE;
	}
	if ((int64_t)target_utc < NAMI_RTC_MIN_VALID_EPOCH) {
		return NAMI_RTC_VAL_EPOCH_EARLY;
	}
	if ((int64_t)target_utc >= NAMI_RTC_MAX_VALID_EPOCH) {
		return NAMI_RTC_VAL_EPOCH_LATE;
	}
	if (utc_out != NULL) {
		*utc_out = target_utc;
	}
	return NAMI_RTC_VAL_OK;
}

void
nami_rtc_plan_restore(bool readonly, uint64_t rtc_now,
    bool have_file, const char *file_buf, size_t file_len,
    bool have_boot_arg, int64_t boot_arg_offset,
    struct nami_rtc_restore_plan *plan)
{
	if (plan == NULL) {
		return;
	}
	memset(plan, 0, sizeof(*plan));
	plan->source = NAMI_RTC_SRC_NONE;
	plan->file_status = NAMI_RTC_VAL_MISSING;
	plan->target_utc = rtc_now;

	/* 1. Writable RTC already holding a valid wall-clock epoch >= 2026: skip file. */
	if (!readonly && rtc_now <= (uint64_t)INT64_MAX &&
	    nami_rtc_epoch_valid((int64_t)rtc_now)) {
		plan->source = NAMI_RTC_SRC_WRITABLE_HW;
		plan->file_status = NAMI_RTC_VAL_OK;
		plan->apply_calendar = false;
		plan->offset = 0;
		plan->target_utc = rtc_now;
		return;
	}

	/* 2. Valid saved offset file wins over namirtcoff/sweetrtcoff boot-arg. */
	if (have_file) {
		struct nami_rtc_offset_record rec;
		enum nami_rtc_validate_status st =
		    nami_rtc_parse_offset_record(file_buf, file_len, &rec);
		uint64_t target_utc = 0;
		if (st == NAMI_RTC_VAL_OK) {
			st = nami_rtc_validate_offset_record(&rec, rtc_now, &target_utc);
		}
		plan->file_status = st;
		if (st == NAMI_RTC_VAL_OK) {
			plan->source = NAMI_RTC_SRC_SAVED_FILE;
			plan->apply_calendar = true;
			plan->offset = rec.offset;
			plan->saved_rtc = rec.saved_rtc;
			plan->target_utc = target_utc;
			return;
		}
	}

	/* 3. Fallback to boot-arg namirtcoff / sweetrtcoff when it yields a valid epoch. */
	if (have_boot_arg && rtc_now <= (uint64_t)INT64_MAX) {
		int64_t boot_utc = 0;
		if (!__builtin_add_overflow((int64_t)rtc_now, boot_arg_offset, &boot_utc) &&
		    nami_rtc_epoch_valid(boot_utc)) {
			plan->source = NAMI_RTC_SRC_BOOT_ARG;
			plan->apply_calendar = false;
			plan->offset = boot_arg_offset;
			plan->target_utc = (uint64_t)boot_utc;
			return;
		}
	}
}

bool
nami_rtc_should_save_offset(bool have_persisted, int64_t persisted_offset,
    int64_t new_offset, int64_t new_utc)
{
	if (!nami_rtc_epoch_valid(new_utc)) {
		return false;
	}
	if (!have_persisted) {
		return true;
	}
	int64_t diff = 0;
	if (__builtin_sub_overflow(new_offset, persisted_offset, &diff)) {
		return true;
	}
	return diff > NAMI_RTC_SAVE_DEADBAND_S || diff < -NAMI_RTC_SAVE_DEADBAND_S;
}

/* ==========================================================================
 * Kernel RTC registry, VFS persistence, and boot restore
 * ========================================================================== */
#ifdef KERNEL

static const struct nami_rtc_ops *_Atomic nami_rtc_cur;

/* Lock-free active offset used by nami_rtc_get_gmt_time() (boot & wake). */
static int64_t _Atomic rtc_active_offset;
static int     _Atomic rtc_have_active;

/*
 * Lock order: nami_rtc_io_lck (outer, VFS writes only) -> nami_rtc_lck (inner).
 * nami_rtc_set_gmt_time() runs under clock.c settime_lock and NEVER acquires
 * nami_rtc_io_lck; file writes are deferred to rtc_save_call.
 */
static LCK_GRP_DECLARE(nami_rtc_lck_grp, "nami_rtc");
static LCK_MTX_DECLARE(nami_rtc_io_lck, &nami_rtc_lck_grp);
static LCK_MTX_DECLARE(nami_rtc_lck, &nami_rtc_lck_grp);

static thread_call_t rtc_save_call;
static bool          rtc_root_ready;
static bool          rtc_restoring;
static bool          rtc_have_persisted;
static int64_t       rtc_persisted_offset;
static bool          rtc_pending_save;
static int64_t       rtc_pending_offset;
static uint64_t      rtc_pending_rtc;
static uint64_t      rtc_pending_utc;

int
nami_rtc_register(const struct nami_rtc_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_rtc_ops", ops, NAMI_RTC_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_rtc_cur, ops, release);
	return 0;
}

bool
nami_rtc_available(void)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	return ops != NULL && ops->read_seconds != NULL;
}

bool
nami_rtc_is_readonly(void)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	if (ops == NULL) {
		return true;
	}
	return ((ops->flags & NAMI_RTC_FLAG_READONLY) != 0) || (ops->write_seconds == NULL);
}

const char *
nami_rtc_driver_name(void)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	return (ops != NULL && ops->name != NULL) ? ops->name : "none";
}

int
nami_rtc_read_seconds(uint64_t *secs_out)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	if (ops == NULL || ops->read_seconds == NULL || secs_out == NULL) {
		return -1;
	}
	return ops->read_seconds(secs_out);
}

int
nami_rtc_write_seconds(uint64_t secs)
{
	const struct nami_rtc_ops *ops = os_atomic_load(&nami_rtc_cur, acquire);
	if (ops == NULL || (ops->flags & NAMI_RTC_FLAG_READONLY) != 0 || ops->write_seconds == NULL) {
		return ENOTSUP;
	}
	return ops->write_seconds(secs);
}

int
sweet_rtc_seconds(uint32_t *secs)
{
	uint64_t s64 = 0;
	if (secs == NULL || nami_rtc_read_seconds(&s64) != 0) {
		return -1;
	}
	*secs = (uint32_t)s64;
	return 0;
}

static int
nami_rtc_load_file(char *buf, size_t cap, size_t *len_out, bool *oversized_out)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	*len_out = 0;
	*oversized_out = false;

	int err = vnode_open(NAMI_RTC_OFFSET_FILE, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
	if (err != 0) {
		return err;
	}
	int want = (int)(cap - 1);
	int resid = want;
	bzero(buf, cap);
	err = vn_rdwr(UIO_READ, vp, buf, want, 0, UIO_SYSSPACE, IO_UNIT,
	    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_close(vp, FREAD, ctx);
	if (err != 0) {
		return err;
	}
	if (resid == 0) {
		/* File is >= cap - 1 bytes (valid record is <= 72 B): treat as damaged. */
		*oversized_out = true;
		return 0;
	}
	*len_out = (size_t)(want - resid);
	return 0;
}

/* Called under nami_rtc_io_lck (never nami_rtc_lck). Atomic write to .tmp, fsync, rename. */
static int
nami_rtc_store_file(const struct nami_rtc_offset_record *rec)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	char line[96];

	int len = nami_rtc_format_offset_record(line, sizeof(line), rec);
	if (len <= 0) {
		return EINVAL;
	}

	(void)sweet_vfs_mkdir(NAMI_RTC_OFFSET_DIR, 0755);
	int err = vnode_open(NAMI_RTC_OFFSET_TMP,
	    O_CREAT | O_TRUNC | O_NOFOLLOW | FWRITE, 0644, 0, &vp, ctx);
	if (err == 0) {
		err = vnode_setsize(vp, 0, 0, ctx);
	}
	if (err == 0) {
		int resid = 0;
		err = vn_rdwr(UIO_WRITE, vp, line, len, 0, UIO_SYSSPACE, IO_UNIT | IO_SYNC,
		    vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
		if (err == 0 && resid != 0) {
			err = EIO;
		}
	}
	if (vp != NULLVP) {
		struct vnode_attr va;
		VATTR_INIT(&va);
		VATTR_SET(&va, va_mode, 0644);
		VATTR_SET(&va, va_uid, 0);
		VATTR_SET(&va, va_gid, 0);
		(void)vnode_setattr(vp, &va, ctx);
		(void)VNOP_FSYNC(vp, MNT_WAIT, ctx);
		vnode_close(vp, FWRITE, ctx);
	}
	if (err == 0) {
		err = sweet_vfs_rename(NAMI_RTC_OFFSET_TMP, NAMI_RTC_OFFSET_FILE);
	}
	return err;
}

static void
nami_rtc_save_thread_call(thread_call_param_t p0 __unused, thread_call_param_t p1 __unused)
{
	lck_mtx_lock(&nami_rtc_io_lck);
	for (;;) {
		struct nami_rtc_offset_record rec;
		lck_mtx_lock(&nami_rtc_lck);
		if (!rtc_pending_save) {
			lck_mtx_unlock(&nami_rtc_lck);
			break;
		}
		rec.offset = rtc_pending_offset;
		rec.saved_rtc = rtc_pending_rtc;
		rec.saved_utc = rtc_pending_utc;
		rtc_pending_save = false;
		lck_mtx_unlock(&nami_rtc_lck);

		int err = nami_rtc_store_file(&rec);
		if (err == 0) {
			lck_mtx_lock(&nami_rtc_lck);
			rtc_persisted_offset = rec.offset;
			rtc_have_persisted = true;
			lck_mtx_unlock(&nami_rtc_lck);
			printf("NAMI RTC: saved offset %lld (RTC %llu, UTC %llu) to %s\n",
			    (long long)rec.offset, (unsigned long long)rec.saved_rtc,
			    (unsigned long long)rec.saved_utc, NAMI_RTC_OFFSET_FILE);
		} else {
			printf("NAMI RTC: failed to save offset %lld to %s (err %d)\n",
			    (long long)rec.offset, NAMI_RTC_OFFSET_FILE, err);
		}
	}
	lck_mtx_unlock(&nami_rtc_io_lck);
}

void
nami_rtc_restore_offset(void)
{
	lck_mtx_lock(&nami_rtc_lck);
	if (rtc_save_call == NULL) {
		rtc_save_call = thread_call_allocate(nami_rtc_save_thread_call, NULL);
	}
	rtc_root_ready = true;
	lck_mtx_unlock(&nami_rtc_lck);

	uint64_t rtc_now = 0;
	if (nami_rtc_read_seconds(&rtc_now) != 0) {
		printf("NAMI RTC: no RTC driver readable (%s); skipping offset restore\n",
		    nami_rtc_driver_name());
		return;
	}

	bool readonly = nami_rtc_is_readonly();
	int64_t boot_off = 0;
	bool have_boot = PE_parse_boot_argn("namirtcoff", &boot_off, sizeof(boot_off)) != FALSE;

	char buf[128];
	size_t file_len = 0;
	bool have_file = false;
	bool file_oversized = false;
	if (!(!readonly && rtc_now <= (uint64_t)INT64_MAX &&
	    nami_rtc_epoch_valid((int64_t)rtc_now))) {
		int err = nami_rtc_load_file(buf, sizeof(buf), &file_len, &file_oversized);
		if (err == 0) {
			have_file = true;
		} else if (err != ENOENT) {
			printf("NAMI RTC: error %d reading %s\n", err, NAMI_RTC_OFFSET_FILE);
		}
	}

	struct nami_rtc_restore_plan plan;
	nami_rtc_plan_restore(readonly, rtc_now, have_file,
	    file_oversized ? "" : buf, file_oversized ? 0 : file_len,
	    have_boot, boot_off, &plan);

	switch (plan.source) {
	case NAMI_RTC_SRC_WRITABLE_HW:
		printf("NAMI RTC: writable RTC %s already valid (%llu); skipping offset file\n",
		    nami_rtc_driver_name(), (unsigned long long)rtc_now);
		return;

	case NAMI_RTC_SRC_SAVED_FILE: {
		lck_mtx_lock(&nami_rtc_lck);
		os_atomic_store(&rtc_active_offset, plan.offset, relaxed);
		os_atomic_store(&rtc_have_active, 1, release);
		rtc_persisted_offset = plan.offset;
		rtc_have_persisted = true;
		lck_mtx_unlock(&nami_rtc_lck);

		clock_sec_t cur_s = 0;
		clock_usec_t cur_us = 0;
		clock_get_calendar_microtime(&cur_s, &cur_us);
		int64_t delta = (int64_t)plan.target_utc - (int64_t)cur_s;
		if (plan.apply_calendar && (delta > 1 || delta < -1)) {
			lck_mtx_lock(&nami_rtc_lck);
			rtc_restoring = true;
			lck_mtx_unlock(&nami_rtc_lck);

			uint64_t abs_before = mach_absolute_time();
			clock_set_calendar_microtime((clock_sec_t)plan.target_utc, 0);
			uint64_t abs_after = mach_absolute_time();

			lck_mtx_lock(&nami_rtc_lck);
			rtc_restoring = false;
			lck_mtx_unlock(&nami_rtc_lck);

			printf("NAMI RTC: restored time %llu from %s (RTC %llu, saved_rtc %llu, offset %lld, elapsed %llus, abs_dt %llu)\n",
			    (unsigned long long)plan.target_utc, NAMI_RTC_OFFSET_FILE,
			    (unsigned long long)rtc_now, (unsigned long long)plan.saved_rtc,
			    (long long)plan.offset, (unsigned long long)(rtc_now - plan.saved_rtc),
			    (unsigned long long)(abs_after - abs_before));
		} else {
			printf("NAMI RTC: saved offset from %s agrees with boot time (RTC %llu, offset %lld, UTC %llu)\n",
			    NAMI_RTC_OFFSET_FILE, (unsigned long long)rtc_now,
			    (long long)plan.offset, (unsigned long long)plan.target_utc);
		}
		return;
	}

	case NAMI_RTC_SRC_BOOT_ARG:
		lck_mtx_lock(&nami_rtc_lck);
		os_atomic_store(&rtc_active_offset, plan.offset, relaxed);
		os_atomic_store(&rtc_have_active, 1, release);
		lck_mtx_unlock(&nami_rtc_lck);
		printf("NAMI RTC: %s (%s); using boot-arg offset %lld (RTC %llu, UTC %llu)\n",
		    NAMI_RTC_OFFSET_FILE, nami_rtc_validate_status_str(plan.file_status),
		    (long long)plan.offset, (unsigned long long)rtc_now,
		    (unsigned long long)plan.target_utc);
		return;

	case NAMI_RTC_SRC_NONE:
	default:
		printf("NAMI RTC: %s (%s) and no valid boot-arg; keeping boot time (RTC %llu)\n",
		    NAMI_RTC_OFFSET_FILE, nami_rtc_validate_status_str(plan.file_status),
		    (unsigned long long)rtc_now);
		return;
	}
}

long
nami_rtc_get_gmt_time(void)
{
	uint64_t rtc = 0;
	if (nami_rtc_read_seconds(&rtc) != 0) {
		return 0;
	}
	if (!nami_rtc_is_readonly() && rtc <= (uint64_t)INT64_MAX &&
	    nami_rtc_epoch_valid((int64_t)rtc)) {
		return (long)rtc;
	}
	int64_t off = 0;
	if (os_atomic_load(&rtc_have_active, acquire) != 0) {
		off = os_atomic_load(&rtc_active_offset, relaxed);
	} else if (nami_rtc_is_readonly()) {
		(void)PE_parse_boot_argn("namirtcoff", &off, sizeof(off));
	}
	int64_t sum = 0;
	if (rtc > (uint64_t)INT64_MAX || __builtin_add_overflow((int64_t)rtc, off, &sum) || sum < 0) {
		return (long)rtc;
	}
	return (long)sum;
}

void
nami_rtc_set_gmt_time(long secs)
{
	if (!nami_rtc_is_readonly() && secs >= 0) {
		if (nami_rtc_write_seconds((uint64_t)secs) == 0) {
			os_atomic_store(&rtc_active_offset, 0, relaxed);
			os_atomic_store(&rtc_have_active, 0, release);
			/* Exact log format parsed by tools/agent/mkimage.py (RTC_SET_RX). */
			printf("SWEET RTC: time set to %ld (RTC %ld, offset 0)\n", secs, secs);
			return;
		}
	}

	uint64_t rtc = 0;
	if (nami_rtc_read_seconds(&rtc) != 0 || rtc > (uint64_t)INT64_MAX) {
		return;
	}
	int64_t off = 0;
	if (__builtin_sub_overflow((int64_t)secs, (int64_t)rtc, &off)) {
		return;
	}
	if (secs >= 0) {
		os_atomic_store(&rtc_active_offset, off, relaxed);
		os_atomic_store(&rtc_have_active, 1, release);
	}

	thread_call_t tc = NULL;
	const char *note = NULL;

	lck_mtx_lock(&nami_rtc_lck);
	if (rtc_restoring) {
		note = "restored from saved offset";
	} else if (!nami_rtc_epoch_valid((int64_t)secs)) {
		note = "epoch out of range, not saved";
	} else if (!rtc_root_ready) {
		note = "root not mounted yet, not saved";
	} else {
		bool have_ref = rtc_pending_save || rtc_have_persisted;
		int64_t ref_off = rtc_pending_save ? rtc_pending_offset : rtc_persisted_offset;
		if (nami_rtc_should_save_offset(have_ref, ref_off, off, (int64_t)secs)) {
			rtc_pending_offset = off;
			rtc_pending_rtc = rtc;
			rtc_pending_utc = (uint64_t)secs;
			rtc_pending_save = true;
			tc = rtc_save_call;
			note = "saving offset";
		} else {
			note = "offset delta <= 2s, not rewritten";
		}
	}
	lck_mtx_unlock(&nami_rtc_lck);

	/* Exact log format parsed by tools/agent/mkimage.py (RTC_SET_RX) and KRN-21. */
	printf("SWEET RTC: time set to %ld (RTC %llu, offset %lld); %s\n",
	    secs, (unsigned long long)rtc, (long long)off, note);

	if (tc != NULL) {
		(void)thread_call_enter(tc);
	}
}

#endif /* KERNEL */
#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
