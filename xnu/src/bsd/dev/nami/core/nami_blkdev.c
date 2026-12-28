/*
 * nami_blkdev.c — Generic NamiOS block-storage registration, GPT partition discovery,
 * 512 B <-> native-block framing, BSD block/char root-disk plumbing, write-guard,
 * async I/O worker, and persistent console/crash log flusher (SYS-20).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/sysctl.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/nami_board.h>
#include <libkern/libkern.h>
#include <libkern/crc.h>
#include <os/atomic_private.h>
#include "nami_sysctl.h"
#include "nami_startup.h"
#include "nami_log.h"
#include "nami_kpi.h"
#include "nami_fdt.h"
#include "nami_display.h"

extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern void thread_deallocate(thread_t);
extern void thread_set_thread_name(thread_t, const char *);
extern int hz;
#else
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#endif

#include "nami_blkdev.h"

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

/* --------------------------------------------------------------------------
 * Backend registry (shared between KERNEL and host unit tests)
 * -------------------------------------------------------------------------- */

struct nami_blkdev_slot {
	const struct nami_blkdev_ops *ops;
	void                         *ctx;
	struct nami_blkdev_info       initial_info;
	bool                          has_initial_info;
};

static struct nami_blkdev_slot g_blkdev_slots[NAMI_BLKDEV_MAX_BACKENDS];
static uint32_t g_blkdev_slot_count;

bool
nami_blkdev_valid_block_size(uint32_t block_size)
{
	return block_size >= NAMI_BLKDEV_MIN_BLOCK_SIZE &&
	       block_size <= NAMI_BLKDEV_MAX_BLOCK_SIZE &&
	       (block_size & (block_size - 1u)) == 0;
}

int
nami_blkdev_register(const struct nami_blkdev_ops *ops, void *ctx,
    const struct nami_blkdev_info *initial_info)
{
	if (!NAMI_ABI_CHECK("nami_blkdev_ops", ops, NAMI_BLKDEV_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->name == NULL || ops->read_blocks == NULL || ops->write_blocks == NULL) {
		return EINVAL;
	}
	if (ops->probe == NULL) {
		if (initial_info == NULL || !nami_blkdev_valid_block_size(initial_info->block_size) ||
		    initial_info->max_xfer_bytes < initial_info->block_size) {
			return EINVAL;
		}
	}
	if (g_blkdev_slot_count >= NAMI_BLKDEV_MAX_BACKENDS) {
		return ENOSPC;
	}
	struct nami_blkdev_slot *s = &g_blkdev_slots[g_blkdev_slot_count++];
	s->ops = ops;
	s->ctx = ctx;
	if (initial_info != NULL) {
		s->initial_info = *initial_info;
		s->has_initial_info = true;
	} else {
		memset(&s->initial_info, 0, sizeof(s->initial_info));
		s->has_initial_info = false;
	}
	return 0;
}

uint32_t
nami_blkdev_registered_count(void)
{
	return g_blkdev_slot_count;
}

#ifndef KERNEL
void
nami_blkdev_reset_for_test(void)
{
	memset(g_blkdev_slots, 0, sizeof(g_blkdev_slots));
	g_blkdev_slot_count = 0;
}
#endif

/* --------------------------------------------------------------------------
 * Pure geometry, GPT, volume header, write-guard & framing helpers
 * -------------------------------------------------------------------------- */

static inline uint32_t
blk_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t
blk_le64(const uint8_t *p)
{
	return (uint64_t)blk_le32(p) | ((uint64_t)blk_le32(p + 4) << 32);
}

static inline uint32_t
blk_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void
blk_put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static inline void
blk_put_le64(uint8_t *p, uint64_t v)
{
	blk_put_le32(p, (uint32_t)v);
	blk_put_le32(p + 4, (uint32_t)(v >> 32));
}

/*
 * Pure IEEE 802.3 CRC32 (reflected poly 0xEDB88320), matching UEFI GPT and zlib.crc32.
 * Incremental: pass seed=0 for the first chunk, or the previous return value for subsequent chunks.
 */
uint32_t
nami_blkdev_crc32(uint32_t seed, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	uint32_t crc = ~seed;
	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)p[i];
		for (unsigned bit = 0; bit < 8u; bit++) {
			uint32_t mask = -(crc & 1u);
			crc = (crc >> 1) ^ (0xEDB88320u & mask);
		}
	}
	return ~crc;
}

static void
gpt_set_reason(struct nami_gpt_slot_status *st, const char *reason)
{
	if (st == NULL || reason == NULL) {
		return;
	}
	size_t n = strlen(reason);
	if (n >= sizeof(st->err_reason)) {
		n = sizeof(st->err_reason) - 1u;
	}
	memcpy(st->err_reason, reason, n);
	st->err_reason[n] = '\0';
}

static uint32_t
gpt_header_crc32(const uint8_t *hdr, uint32_t hdr_size)
{
	/* Compute CRC32 over hdr[0..hdr_size-1] with the 4-byte HeaderCRC32 field at +16 zeroed. */
	static const uint8_t zeros[4] = { 0, 0, 0, 0 };
	uint32_t crc = nami_blkdev_crc32(0u, hdr, 16u);
	crc = nami_blkdev_crc32(crc, zeros, 4u);
	if (hdr_size > 20u) {
		crc = nami_blkdev_crc32(crc, hdr + 20u, hdr_size - 20u);
	}
	return crc;
}

static bool
gpt_entry_name_equals(const uint8_t *e, const char *want)
{
	uint8_t type_or = 0;
	for (unsigned b = 0; b < 16u; b++) {
		type_or |= e[b];
	}
	if (type_or == 0) {
		return false;
	}
	char name[37];
	unsigned c;
	for (c = 0; c < 36u; c++) {
		uint16_t ch = (uint16_t)(e[56u + 2u * c] | ((uint16_t)e[57u + 2u * c] << 8));
		if (ch == 0) {
			break;
		}
		if (ch > 0x7fu) {
			return false;
		}
		name[c] = (char)ch;
	}
	name[c] = '\0';
	return strcmp(name, want) == 0;
}

bool
nami_blkdev_bootreason_is_bootloader(const char *fdt_bootargs,
    char *reason_out, size_t reason_cap)
{
	if (reason_out != NULL && reason_cap > 0) {
		reason_out[0] = '\0';
	}
	if (fdt_bootargs == NULL) {
		return false;
	}
	const char *key = "androidboot.bootreason=";
	size_t key_len = strlen(key);
	const char *p = fdt_bootargs;
	const char *found = NULL;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && *p != ' ' && *p != '\t') {
			p++;
		}
		size_t tok_len = (size_t)(p - tok);
		if (tok_len > key_len && memcmp(tok, key, key_len) == 0) {
			found = tok + key_len;
			size_t vlen = tok_len - key_len;
			if (reason_out != NULL && reason_cap > 0) {
				size_t copy = vlen >= reason_cap ? reason_cap - 1u : vlen;
				memcpy(reason_out, found, copy);
				reason_out[copy] = '\0';
			}
			/* Check comma-separated tokens for "bootloader" or "fastboot". */
			const char *s = found;
			const char *end = found + vlen;
			while (s < end) {
				const char *c = s;
				while (c < end && *c != ',') {
					c++;
				}
				size_t slen = (size_t)(c - s);
				if ((slen == 10u && memcmp(s, "bootloader", 10u) == 0) ||
				    (slen == 8u && memcmp(s, "fastboot", 8u) == 0)) {
					return true;
				}
				s = (c < end) ? (c + 1) : end;
			}
		}
	}
	return false;
}

bool
nami_blkdev_bootargs_slot_successful(const char *fdt_bootargs, bool *known_out)
{
	if (known_out != NULL) {
		*known_out = false;
	}
	if (fdt_bootargs == NULL) {
		return false;
	}
	const char *key = "androidboot.slot_successful=";
	size_t key_len = strlen(key);
	const char *p = fdt_bootargs;
	bool result = false;
	while (*p != '\0') {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		const char *tok = p;
		while (*p != '\0' && *p != ' ' && *p != '\t') {
			p++;
		}
		size_t tok_len = (size_t)(p - tok);
		if (tok_len > key_len && memcmp(tok, key, key_len) == 0) {
			const char *val = tok + key_len;
			size_t vlen = tok_len - key_len;
			if ((vlen == 3u && memcmp(val, "yes", 3u) == 0) ||
			    (vlen == 1u && val[0] == '1')) {
				if (known_out != NULL) {
					*known_out = true;
				}
				result = true;
			} else if ((vlen == 2u && memcmp(val, "no", 2u) == 0) ||
			    (vlen == 1u && val[0] == '0')) {
				if (known_out != NULL) {
					*known_out = true;
				}
				result = false;
			}
		}
	}
	return result;
}

enum nami_ab_backend
nami_blkdev_parse_ab_backend(const char *name)
{
	if (name == NULL || name[0] == '\0' || strcmp(name, "none") == 0) {
		return NAMI_AB_BACKEND_NONE;
	}
	if (strcmp(name, "qcom_gpt") == 0) {
		return NAMI_AB_BACKEND_QCOM_GPT;
	}
	return NAMI_AB_BACKEND_UNSUPPORTED;
}

const char *
nami_blkdev_ab_backend_name(enum nami_ab_backend backend)
{
	switch (backend) {
	case NAMI_AB_BACKEND_QCOM_GPT:
		return "qcom_gpt";
	case NAMI_AB_BACKEND_NONE:
		return "none";
	default:
		return "unsupported";
	}
}

enum nami_slot_auto_decision
nami_blkdev_eval_auto_mark_for_backend(enum nami_ab_backend ab_backend,
    int slot_mark_enabled, bool writable, bool has_write_gpt,
    const char *fdt_bootargs, char *reason_out, size_t reason_cap)
{
	char br[64];
	bool is_ram = nami_blkdev_bootreason_is_bootloader(fdt_bootargs, br, sizeof(br));
	if (reason_out != NULL && reason_cap > 0) {
		size_t n = strlen(br);
		if (n >= reason_cap) {
			n = reason_cap - 1u;
		}
		memcpy(reason_out, br, n);
		reason_out[n] = '\0';
	}
	if (ab_backend != NAMI_AB_BACKEND_QCOM_GPT) {
		return NAMI_SLOT_AUTO_UNSUPPORTED_BACKEND;
	}
	if (slot_mark_enabled == 0) {
		return NAMI_SLOT_AUTO_DISABLED;
	}
	if (!writable || !has_write_gpt) {
		return NAMI_SLOT_AUTO_READONLY;
	}
	if (fdt_bootargs == NULL || br[0] == '\0') {
		return NAMI_SLOT_AUTO_NO_BOOTREASON;
	}
	if (is_ram) {
		return NAMI_SLOT_AUTO_RAM_BOOT;
	}
	bool succ_known = false;
	if (nami_blkdev_bootargs_slot_successful(fdt_bootargs, &succ_known) && succ_known) {
		return NAMI_SLOT_AUTO_ALREADY_SUCCESSFUL;
	}
	return NAMI_SLOT_AUTO_ARM;
}

enum nami_slot_auto_decision
nami_blkdev_eval_auto_mark(int slot_mark_enabled, bool writable, bool has_write_gpt,
    const char *fdt_bootargs, char *reason_out, size_t reason_cap)
{
	return nami_blkdev_eval_auto_mark_for_backend(NAMI_AB_BACKEND_QCOM_GPT,
	    slot_mark_enabled, writable, has_write_gpt, fdt_bootargs, reason_out, reason_cap);
}

int
nami_blkdev_inspect_boot_slots(const struct nami_blkdev_ops *ops, void *ctx,
    const struct nami_blkdev_info *info, struct nami_gpt_slot_status *out,
    void *scratch, size_t scratch_len)
{
	if (out != NULL) {
		memset(out, 0, sizeof(*out));
	}
	if (ops == NULL || ops->read_blocks == NULL || info == NULL || out == NULL || scratch == NULL) {
		gpt_set_reason(out, "invalid arguments");
		return EINVAL;
	}
	uint32_t bs = info->block_size;
	if (!nami_blkdev_valid_block_size(bs) || info->max_xfer_bytes < bs ||
	    scratch_len < (size_t)bs * 4u) {
		gpt_set_reason(out, "invalid block geometry or scratch too small");
		return EINVAL;
	}
	out->block_size = bs;

	uint8_t *pri_hdr = (uint8_t *)scratch;
	uint8_t *bak_hdr = pri_hdr + bs;
	uint8_t *blk_a   = bak_hdr + bs;
	uint8_t *blk_b   = blk_a + bs;

	/* 1. Read and validate Primary GPT Header (LBA 1). */
	int err = ops->read_blocks(ctx, 1u, 1u, pri_hdr);
	if (err != 0) {
		gpt_set_reason(out, "failed reading primary GPT header");
		return err;
	}
	struct nami_gpt_header_info ph;
	err = nami_blkdev_parse_gpt_header(pri_hdr, bs, &ph);
	if (err != 0) {
		gpt_set_reason(out, "invalid primary GPT header");
		return err;
	}
	uint32_t pri_hsz     = blk_le32(pri_hdr + 12);
	uint32_t pri_hcrc    = blk_le32(pri_hdr + 16);
	uint64_t pri_my_lba  = blk_le64(pri_hdr + 24);
	uint64_t pri_alt_lba = blk_le64(pri_hdr + 32);
	uint32_t pri_ecrc    = blk_le32(pri_hdr + 88);

	out->pri_hdr_lba = pri_my_lba;
	out->pri_ent_lba = ph.entry_lba;
	out->bak_hdr_lba = pri_alt_lba;
	out->nent = ph.nent;
	out->esz = ph.esz;
	out->pri_hdr_crc = pri_hcrc;
	out->ent_crc = pri_ecrc;

	if (pri_my_lba != 1u) {
		gpt_set_reason(out, "primary header my_lba != 1");
		return ENXIO;
	}
	uint64_t ent_bytes64 = (uint64_t)ph.nent * (uint64_t)ph.esz;
	uint64_t ent_blocks64 = (ent_bytes64 + bs - 1u) / bs;
	if (ent_blocks64 == 0 || ent_blocks64 > UINT32_MAX ||
	    ph.entry_lba + ent_blocks64 > ph.first_usable_lba ||
	    ph.last_usable_lba < ph.first_usable_lba ||
	    pri_alt_lba <= ph.last_usable_lba ||
	    pri_alt_lba <= ent_blocks64 ||
	    (info->total_blocks != 0 && pri_alt_lba >= info->total_blocks)) {
		gpt_set_reason(out, "invalid primary GPT LBA layout");
		return ENXIO;
	}
	out->ent_blocks = (uint32_t)ent_blocks64;

	if (gpt_header_crc32(pri_hdr, pri_hsz) != pri_hcrc) {
		gpt_set_reason(out, "primary GPT header CRC mismatch");
		return ENXIO;
	}
	out->pri_valid = true;

	/* 2. Read and validate Backup GPT Header (LBA pri_alt_lba). */
	err = ops->read_blocks(ctx, pri_alt_lba, 1u, bak_hdr);
	if (err != 0) {
		gpt_set_reason(out, "failed reading backup GPT header");
		return err;
	}
	struct nami_gpt_header_info bh;
	err = nami_blkdev_parse_gpt_header(bak_hdr, bs, &bh);
	if (err != 0) {
		gpt_set_reason(out, "invalid backup GPT header");
		return err;
	}
	uint32_t bak_hsz     = blk_le32(bak_hdr + 12);
	uint32_t bak_hcrc    = blk_le32(bak_hdr + 16);
	uint64_t bak_my_lba  = blk_le64(bak_hdr + 24);
	uint64_t bak_alt_lba = blk_le64(bak_hdr + 32);
	uint32_t bak_ecrc    = blk_le32(bak_hdr + 88);

	out->bak_hdr_crc = bak_hcrc;
	out->bak_hdr_ent_lba_raw = bh.entry_lba;

	if (gpt_header_crc32(bak_hdr, bak_hsz) != bak_hcrc) {
		gpt_set_reason(out, "backup GPT header CRC mismatch");
		return ENXIO;
	}
	if (bak_hsz != pri_hsz || bak_my_lba != pri_alt_lba || bak_alt_lba != 1u ||
	    bh.first_usable_lba != ph.first_usable_lba ||
	    bh.last_usable_lba != ph.last_usable_lba ||
	    bh.nent != ph.nent || bh.esz != ph.esz || bak_ecrc != pri_ecrc ||
	    memcmp(pri_hdr + 56u, bak_hdr + 56u, 16u) != 0) {
		gpt_set_reason(out, "primary and backup GPT headers disagree");
		return ENXIO;
	}

	/*
	 * Locate physical backup entry array at (bak_my_lba - ent_blocks).
	 * Standard UEFI sets bak_hdr.entry_lba == bak_my_lba - ent_blocks.
	 * Qualcomm ABL (verified on Pixel 5 / SM7250) leaves bak_hdr.entry_lba == 2
	 * (pri_hdr.entry_lba) while still keeping the backup entry array at
	 * (bak_my_lba - ent_blocks). Accept only those two exact layouts.
	 */
	uint64_t bak_ent_lba = bak_my_lba - ent_blocks64;
	if (bak_ent_lba <= bh.last_usable_lba || bak_ent_lba >= bak_my_lba) {
		gpt_set_reason(out, "backup entry array overlaps usable area");
		return ENXIO;
	}
	if (bh.entry_lba != bak_ent_lba && bh.entry_lba != ph.entry_lba) {
		gpt_set_reason(out, "unexpected backup GPT entry_lba");
		return ENXIO;
	}
	out->bak_ent_lba = bak_ent_lba;
	out->bak_valid = true;

	/* 3. Stream-compare Primary and Backup entry arrays, verify CRC32, scan boot_a/boot_b. */
	uint32_t ents_per_blk = bs / ph.esz; /* bs >= 512 pow2, esz == 128 => exact */
	uint32_t crc = 0u;
	size_t rem_bytes = (size_t)ent_bytes64;
	uint32_t ent_idx = 0;

	for (uint32_t b = 0; b < out->ent_blocks; b++) {
		err = ops->read_blocks(ctx, ph.entry_lba + b, 1u, blk_a);
		if (err != 0) {
			gpt_set_reason(out, "failed reading primary GPT entry block");
			return err;
		}
		err = ops->read_blocks(ctx, bak_ent_lba + b, 1u, blk_b);
		if (err != 0) {
			gpt_set_reason(out, "failed reading backup GPT entry block");
			return err;
		}
		if (memcmp(blk_a, blk_b, bs) != 0) {
			gpt_set_reason(out, "primary and backup GPT entry arrays disagree");
			return ENXIO;
		}
		size_t chunk_bytes = MIN(rem_bytes, (size_t)bs);
		crc = nami_blkdev_crc32(crc, blk_a, chunk_bytes);
		rem_bytes -= chunk_bytes;

		for (uint32_t j = 0; j < ents_per_blk && ent_idx < ph.nent; j++, ent_idx++) {
			const uint8_t *e = blk_a + (size_t)j * ph.esz;
			if (gpt_entry_name_equals(e, "boot_a")) {
				if (out->has_boot_a) {
					gpt_set_reason(out, "duplicate boot_a GPT entry");
					return ENXIO;
				}
				out->has_boot_a = true;
				out->boot_a_idx = ent_idx;
				out->boot_a_attrs = blk_le64(e + 48u);
			} else if (gpt_entry_name_equals(e, "boot_b")) {
				if (out->has_boot_b) {
					gpt_set_reason(out, "duplicate boot_b GPT entry");
					return ENXIO;
				}
				out->has_boot_b = true;
				out->boot_b_idx = ent_idx;
				out->boot_b_attrs = blk_le64(e + 48u);
			}
		}
	}

	if (crc != pri_ecrc) {
		gpt_set_reason(out, "GPT entry-array CRC mismatch");
		return ENXIO;
	}
	out->tables_match = true;

	bool a_act = out->has_boot_a && ((out->boot_a_attrs & NAMI_GPT_ATTR_ACTIVE) != 0);
	bool b_act = out->has_boot_b && ((out->boot_b_attrs & NAMI_GPT_ATTR_ACTIVE) != 0);
	out->active_count = (a_act ? 1u : 0u) + (b_act ? 1u : 0u);
	if (out->active_count == 1u) {
		out->active_slot = a_act ? 'a' : 'b';
	} else {
		out->active_slot = '\0';
	}
	return 0;
}

static int
gpt_verify_copy_on_disk(const struct nami_blkdev_ops *ops, void *ctx, uint32_t bs,
    uint64_t hdr_lba, uint64_t ent_lba, uint32_t nent, uint32_t esz, uint32_t ent_blocks,
    const uint8_t *want_hdr, uint32_t want_ent_crc, uint8_t *tmp_blk)
{
	int err = ops->read_blocks(ctx, hdr_lba, 1u, tmp_blk);
	if (err != 0) {
		return err;
	}
	if (memcmp(tmp_blk, want_hdr, bs) != 0) {
		return EIO;
	}
	uint32_t hsz = blk_le32(tmp_blk + 12u);
	if (gpt_header_crc32(tmp_blk, hsz) != blk_le32(tmp_blk + 16u)) {
		return EIO;
	}
	uint32_t crc = 0u;
	size_t rem_bytes = (size_t)nent * esz;
	for (uint32_t b = 0; b < ent_blocks; b++) {
		err = ops->read_blocks(ctx, ent_lba + b, 1u, tmp_blk);
		if (err != 0) {
			return err;
		}
		size_t chunk = MIN(rem_bytes, (size_t)bs);
		crc = nami_blkdev_crc32(crc, tmp_blk, chunk);
		rem_bytes -= chunk;
	}
	return (crc == want_ent_crc) ? 0 : EIO;
}

int
nami_blkdev_mark_boot_slot_successful(const struct nami_blkdev_ops *ops, void *ctx,
    const struct nami_blkdev_info *info, bool dry_run,
    struct nami_gpt_slot_status *out, void *scratch, size_t scratch_len)
{
	int err = nami_blkdev_inspect_boot_slots(ops, ctx, info, out, scratch, scratch_len);
	if (err != 0) {
		return err;
	}
	out->dry_run = dry_run;

	if (!out->has_boot_a && !out->has_boot_b) {
		gpt_set_reason(out, "neither boot_a nor boot_b found in GPT");
		return ENOENT;
	}
	if (out->active_count == 0) {
		gpt_set_reason(out, "no active boot slot (bit 50 clear on both)");
		return ENOENT;
	}
	if (out->active_count != 1u) {
		gpt_set_reason(out, "multiple active boot slots (dual-active refused)");
		return EINVAL;
	}

	uint32_t active_idx = (out->active_slot == 'a') ? out->boot_a_idx : out->boot_b_idx;
	uint64_t old_attrs  = (out->active_slot == 'a') ? out->boot_a_attrs : out->boot_b_attrs;
	out->old_attrs = old_attrs;

	if ((old_attrs & NAMI_GPT_ATTR_UNBOOTABLE) != 0) {
		gpt_set_reason(out, "active boot slot has unbootable bit set (refused)");
		return EPERM;
	}
	if ((old_attrs & NAMI_GPT_ATTR_SUCCESSFUL) != 0) {
		out->already_marked = true;
		out->new_attrs = old_attrs;
		out->new_ent_crc = out->ent_crc;
		out->new_pri_hdr_crc = out->pri_hdr_crc;
		out->new_bak_hdr_crc = out->bak_hdr_crc;
		return 0;
	}

	uint64_t new_attrs = (old_attrs | NAMI_GPT_ATTR_SUCCESSFUL) & ~NAMI_GPT_ATTR_UNBOOTABLE;
	uint64_t old_tries = (old_attrs & NAMI_GPT_ATTR_TRIES_MASK) >> NAMI_GPT_ATTR_TRIES_SHIFT;
	if (old_tries < NAMI_GPT_SLOT_MARK_MIN_TRIES) {
		new_attrs = (new_attrs & ~NAMI_GPT_ATTR_TRIES_MASK) |
		    ((uint64_t)NAMI_GPT_SLOT_MARK_MIN_TRIES << NAMI_GPT_ATTR_TRIES_SHIFT);
	}
	out->new_attrs = new_attrs;

	uint32_t bs = info->block_size;
	uint8_t *pri_hdr = (uint8_t *)scratch;
	uint8_t *bak_hdr = pri_hdr + bs;
	uint8_t *blk_a   = bak_hdr + bs;
	uint8_t *mod_blk = blk_a + bs;

	uint32_t ents_per_blk = bs / out->esz;
	uint32_t mod_blk_idx  = active_idx / ents_per_blk;
	uint32_t mod_ent_off  = (active_idx % ents_per_blk) * out->esz;

	/* Recompute entry-array CRC with ONLY the 8 attribute bytes of active boot_X changed. */
	uint32_t new_ent_crc = 0u;
	size_t rem_bytes = (size_t)out->nent * out->esz;
	for (uint32_t b = 0; b < out->ent_blocks; b++) {
		err = ops->read_blocks(ctx, out->pri_ent_lba + b, 1u, blk_a);
		if (err != 0) {
			gpt_set_reason(out, "failed re-reading entry block for CRC");
			return err;
		}
		if (b == mod_blk_idx) {
			/* Re-verify the exact old_attrs before patching. */
			if (blk_le64(blk_a + mod_ent_off + 48u) != old_attrs) {
				gpt_set_reason(out, "entry attributes changed concurrently");
				return EIO;
			}
			blk_put_le64(blk_a + mod_ent_off + 48u, new_attrs);
			memcpy(mod_blk, blk_a, bs);
		}
		size_t chunk = MIN(rem_bytes, (size_t)bs);
		new_ent_crc = nami_blkdev_crc32(new_ent_crc, blk_a, chunk);
		rem_bytes -= chunk;
	}

	uint32_t hsz = blk_le32(pri_hdr + 12u);
	blk_put_le32(pri_hdr + 88u, new_ent_crc);
	uint32_t new_pri_hcrc = gpt_header_crc32(pri_hdr, hsz);
	blk_put_le32(pri_hdr + 16u, new_pri_hcrc);

	/* Backup header: update ONLY ent_crc and hdr_crc (preserving bak_hdr.ent_lba intact). */
	blk_put_le32(bak_hdr + 88u, new_ent_crc);
	uint32_t new_bak_hcrc = gpt_header_crc32(bak_hdr, hsz);
	blk_put_le32(bak_hdr + 16u, new_bak_hcrc);

	out->new_ent_crc = new_ent_crc;
	out->new_pri_hdr_crc = new_pri_hcrc;
	out->new_bak_hdr_crc = new_bak_hcrc;

	if (dry_run) {
		return 0;
	}
	if (ops->write_gpt_block == NULL) {
		gpt_set_reason(out, "backend does not support narrow GPT block writes");
		return ENOTSUP;
	}

	/*
	 * Copy 1: Update Backup GPT first (entry block -> flush -> read-back verify ->
	 * backup header -> flush -> read-back & full backup CRC verify).
	 * Primary GPT remains 100% untouched if anything fails or power is lost here.
	 */
	err = ops->write_gpt_block(ctx, out->bak_ent_lba + mod_blk_idx, mod_blk, bs);
	if (err != 0) {
		gpt_set_reason(out, "failed writing backup GPT entry block");
		return err;
	}
	if (ops->flush != NULL) {
		err = ops->flush(ctx);
		if (err != 0) {
			gpt_set_reason(out, "failed flushing backup GPT entry block");
			return err;
		}
	}
	err = ops->read_blocks(ctx, out->bak_ent_lba + mod_blk_idx, 1u, blk_a);
	if (err != 0 || memcmp(blk_a, mod_blk, bs) != 0) {
		gpt_set_reason(out, "backup GPT entry block read-back mismatch");
		return err != 0 ? err : EIO;
	}

	err = ops->write_gpt_block(ctx, out->bak_hdr_lba, bak_hdr, bs);
	if (err != 0) {
		gpt_set_reason(out, "failed writing backup GPT header");
		return err;
	}
	if (ops->flush != NULL) {
		err = ops->flush(ctx);
		if (err != 0) {
			gpt_set_reason(out, "failed flushing backup GPT header");
			return err;
		}
	}
	err = gpt_verify_copy_on_disk(ops, ctx, bs, out->bak_hdr_lba, out->bak_ent_lba,
	    out->nent, out->esz, out->ent_blocks, bak_hdr, new_ent_crc, blk_a);
	if (err != 0) {
		gpt_set_reason(out, "backup GPT verification failed; primary GPT untouched");
		return err;
	}
	out->wrote_backup = true;

	/*
	 * Copy 2: Update Primary GPT ONLY after Backup GPT verified cleanly.
	 * If power is lost during Primary update, Backup GPT is already valid on disk.
	 */
	err = ops->write_gpt_block(ctx, out->pri_ent_lba + mod_blk_idx, mod_blk, bs);
	if (err != 0) {
		gpt_set_reason(out, "failed writing primary GPT entry block");
		return err;
	}
	if (ops->flush != NULL) {
		err = ops->flush(ctx);
		if (err != 0) {
			gpt_set_reason(out, "failed flushing primary GPT entry block");
			return err;
		}
	}
	err = ops->read_blocks(ctx, out->pri_ent_lba + mod_blk_idx, 1u, blk_a);
	if (err != 0 || memcmp(blk_a, mod_blk, bs) != 0) {
		gpt_set_reason(out, "primary GPT entry block read-back mismatch");
		return err != 0 ? err : EIO;
	}

	err = ops->write_gpt_block(ctx, out->pri_hdr_lba, pri_hdr, bs);
	if (err != 0) {
		gpt_set_reason(out, "failed writing primary GPT header");
		return err;
	}
	if (ops->flush != NULL) {
		err = ops->flush(ctx);
		if (err != 0) {
			gpt_set_reason(out, "failed flushing primary GPT header");
			return err;
		}
	}
	err = gpt_verify_copy_on_disk(ops, ctx, bs, out->pri_hdr_lba, out->pri_ent_lba,
	    out->nent, out->esz, out->ent_blocks, pri_hdr, new_ent_crc, blk_a);
	if (err != 0) {
		gpt_set_reason(out, "primary GPT verification failed after write");
		return err;
	}
	out->wrote_primary = true;
	return 0;
}

uint64_t
nami_blkdev_tail_blocks(uint32_t block_size)
{
	if (!nami_blkdev_valid_block_size(block_size)) {
		return 0;
	}
	return ((uint64_t)NAMI_BLKDEV_TAIL_BYTES + block_size - 1u) / block_size;
}

uint64_t
nami_blkdev_log_tail_blocks(uint32_t block_size)
{
	if (!nami_blkdev_valid_block_size(block_size)) {
		return 0;
	}
	return ((uint64_t)NAMI_BLKDEV_LOG_TAIL_BYTES + block_size - 1u) / block_size;
}

uint64_t
nami_blkdev_crash_blocks(uint32_t block_size)
{
	if (!nami_blkdev_valid_block_size(block_size)) {
		return 0;
	}
	return ((uint64_t)NAMI_BLKDEV_CRASH_BYTES + block_size - 1u) / block_size;
}

/*
 * Parse HFS+/HFSX volume header (byte +1024, BE) or APFS NXSB container superblock
 * (byte +32, LE) and return volume size in native `block_size` blocks (rounded up),
 * or 0 if unrecognized/invalid.
 */
uint64_t
nami_blkdev_probe_volume_blocks(const uint8_t *blk0, size_t len, uint32_t block_size)
{
	if (blk0 == NULL || !nami_blkdev_valid_block_size(block_size)) {
		return 0;
	}
	if (len >= 1024u + 48u) {
		const uint8_t *h = blk0 + 1024u;
		if ((h[0] == 'H' && h[1] == '+') || (h[0] == 'H' && h[1] == 'X')) {
			uint32_t bsz = blk_be32(h + 40);
			uint32_t tot = blk_be32(h + 44);
			if (bsz < 512u || (bsz & (bsz - 1u)) != 0 || tot == 0) {
				return 0;
			}
			uint64_t bytes = (uint64_t)bsz * (uint64_t)tot;
			if (bytes > UINT64_MAX - (block_size - 1u)) {
				return 0;
			}
			return (bytes + block_size - 1u) / block_size;
		}
	}
	if (len >= 48u && blk0[32] == 'N' && blk0[33] == 'X' && blk0[34] == 'S' && blk0[35] == 'B') {
		uint32_t bsz = blk_le32(blk0 + 36);
		uint64_t tot = blk_le64(blk0 + 40);
		if (bsz < 4096u || bsz > 65536u || (bsz & (bsz - 1u)) != 0 || tot == 0 ||
		    tot > (UINT64_MAX - block_size) / bsz) {
			return 0;
		}
		return (tot * (uint64_t)bsz + block_size - 1u) / block_size;
	}
	return 0;
}

#define NAMI_GPT_MAX_TABLE_BYTES (1u << 20)

int
nami_blkdev_parse_gpt_header(const uint8_t *hdr, uint32_t block_size,
    struct nami_gpt_header_info *out)
{
	if (hdr == NULL || out == NULL || !nami_blkdev_valid_block_size(block_size)) {
		return EINVAL;
	}
	if (memcmp(hdr, "EFI PART", 8) != 0) {
		return ENXIO;
	}
	uint32_t hdr_size = blk_le32(hdr + 12);
	if (hdr_size < 92u || hdr_size > block_size) {
		return ENXIO;
	}
	uint64_t first_usable = blk_le64(hdr + 40);
	uint64_t last_usable  = blk_le64(hdr + 48);
	uint64_t entry_lba    = blk_le64(hdr + 72);
	uint32_t nent         = blk_le32(hdr + 80);
	uint32_t esz          = blk_le32(hdr + 84);
	if (entry_lba < 2u || esz != 128u || nent == 0) {
		return ENXIO;
	}
	if ((uint64_t)nent * (uint64_t)esz > NAMI_GPT_MAX_TABLE_BYTES) {
		return ENXIO;
	}
	if (last_usable != 0 && last_usable < first_usable) {
		return ENXIO;
	}
	out->entry_lba = entry_lba;
	out->first_usable_lba = first_usable;
	out->last_usable_lba = last_usable;
	out->nent = nent;
	out->esz = esz;
	return 0;
}

int
nami_blkdev_find_gpt_entry(const uint8_t *entries, uint32_t nent, uint32_t esz,
    const char *want, uint64_t *first_out, uint64_t *nblocks_out)
{
	if (entries == NULL || want == NULL || want[0] == '\0' ||
	    first_out == NULL || nblocks_out == NULL || esz != 128u) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = entries + (size_t)i * esz;
		/* Skip unused entries (all-zero 16-byte Type GUID). */
		uint8_t type_or = 0;
		for (unsigned b = 0; b < 16u; b++) {
			type_or |= e[b];
		}
		if (type_or == 0) {
			continue;
		}
		char name[37];
		unsigned c;
		bool bad_char = false;
		for (c = 0; c < 36u; c++) {
			uint16_t ch = (uint16_t)(e[56u + 2u * c] | ((uint16_t)e[57u + 2u * c] << 8));
			if (ch == 0) {
				break;
			}
			if (ch > 0x7fu) {
				bad_char = true;
				break;
			}
			name[c] = (char)ch;
		}
		if (bad_char) {
			continue;
		}
		name[c] = '\0';
		if (strcmp(name, want) != 0) {
			continue;
		}
		uint64_t first = blk_le64(e + 32);
		uint64_t last  = blk_le64(e + 40);
		if (first < 2u || last < first || (last - first) == UINT64_MAX) {
			return ENXIO;
		}
		*first_out = first;
		*nblocks_out = (last - first) + 1u;
		return 0;
	}
	return ENOENT;
}

int
nami_blkdev_discover_partition(const struct nami_blkdev_ops *ops, void *ctx,
    const struct nami_blkdev_info *info, const char *want,
    struct nami_blkdev_part *part_out, void *scratch, size_t scratch_len)
{
	if (ops == NULL || ops->read_blocks == NULL || info == NULL ||
	    want == NULL || part_out == NULL || scratch == NULL) {
		return EINVAL;
	}
	uint32_t bs = info->block_size;
	if (!nami_blkdev_valid_block_size(bs) || info->max_xfer_bytes < bs) {
		return EINVAL;
	}
	size_t min_scratch = MAX((size_t)bs, (size_t)4096u);
	if (scratch_len < min_scratch) {
		return EINVAL;
	}

	uint8_t *buf = (uint8_t *)scratch;
	uint64_t first = 0, nblocks = 0;

	if ((info->flags & NAMI_BLKDEV_F_NO_GPT) != 0 || strcmp(want, "raw") == 0) {
		if (info->total_blocks == 0) {
			return ENXIO;
		}
		first = 0;
		nblocks = info->total_blocks;
	} else {
		int err = ops->read_blocks(ctx, 1u, 1u, buf);
		if (err != 0) {
			return err;
		}
		struct nami_gpt_header_info gpt;
		err = nami_blkdev_parse_gpt_header(buf, bs, &gpt);
		if (err != 0) {
			return err;
		}
		/* Read GPT entry array in chunks that fit both scratch and max_xfer_bytes. */
		uint32_t cap_bytes = (uint32_t)MIN((uint64_t)scratch_len, (uint64_t)info->max_xfer_bytes);
		uint32_t chunk_blks = cap_bytes / bs;
		if (chunk_blks == 0) {
			return EINVAL;
		}
		uint32_t ents_per_blk = bs / gpt.esz; /* bs >= 512 (pow2), esz == 128 => exact */
		uint32_t remaining = gpt.nent;
		uint64_t cur_lba = gpt.entry_lba;
		bool found = false;
		while (remaining > 0) {
			uint32_t need_blks = (remaining + ents_per_blk - 1u) / ents_per_blk;
			uint32_t take_blks = MIN(need_blks, chunk_blks);
			uint32_t take_ents = MIN(remaining, take_blks * ents_per_blk);
			err = ops->read_blocks(ctx, cur_lba, take_blks, buf);
			if (err != 0) {
				return err;
			}
			err = nami_blkdev_find_gpt_entry(buf, take_ents, gpt.esz, want, &first, &nblocks);
			if (err == 0) {
				found = true;
				break;
			}
			if (err != ENOENT) {
				return err;
			}
			cur_lba += take_blks;
			remaining -= take_ents;
		}
		if (!found) {
			return ENOENT;
		}
		if (first > UINT64_MAX - nblocks) {
			return ENXIO;
		}
		if (info->total_blocks != 0 &&
		    (first >= info->total_blocks || nblocks > info->total_blocks - first)) {
			return ENXIO;
		}
	}

	memset(part_out, 0, sizeof(*part_out));
	part_out->first_block = first;
	part_out->nblocks = nblocks;
	part_out->block_size = bs;
	part_out->max_xfer_bytes = info->max_xfer_bytes;
	part_out->secsize = 512u;
	part_out->writable = false;

	/* Probe volume header (HFS+ at +1024 or APFS NXSB at +32) in first 4 KiB. */
	uint32_t probe_bytes = MAX(bs, 4096u);
	uint32_t probe_blks = probe_bytes / bs;
	if (nblocks >= probe_blks && (uint64_t)probe_blks * bs <= info->max_xfer_bytes) {
		if (ops->read_blocks(ctx, first, probe_blks, buf) == 0) {
			part_out->vol_blocks = nami_blkdev_probe_volume_blocks(buf, probe_bytes, bs);
		}
	}
	return 0;
}

int
nami_blkdev_check_write(const struct nami_blkdev_part *part, uint64_t lba, uint32_t count,
    enum nami_blkdev_writer who, int guard_mode, uint32_t *hits_inout,
    bool *violation_out, uint64_t *allowed_lo_out, uint64_t *allowed_hi_out)
{
	if (violation_out != NULL) {
		*violation_out = false;
	}
	if (allowed_lo_out != NULL) {
		*allowed_lo_out = 0;
	}
	if (allowed_hi_out != NULL) {
		*allowed_hi_out = 0;
	}
	if (part == NULL || !part->writable || part->nblocks == 0 ||
	    !nami_blkdev_valid_block_size(part->block_size) || count == 0 ||
	    part->first_block > UINT64_MAX - part->nblocks) {
		return EPERM;
	}
	if (part->max_xfer_bytes != 0 &&
	    (uint64_t)count > (uint64_t)part->max_xfer_bytes / part->block_size) {
		return EINVAL;
	}
	/*
	 * Hard partition-bounds interlock (ALWAYS enforced, even when guard_mode == 0):
	 * prevents any write to MBR, GPT, or any Android partition outside the root partition.
	 */
	if (lba < part->first_block) {
		return EPERM;
	}
	uint64_t rel = lba - part->first_block;
	if (rel >= part->nblocks || count > part->nblocks - rel) {
		return EPERM;
	}

	uint64_t tail_blocks = nami_blkdev_tail_blocks(part->block_size);
	if (guard_mode == NAMI_BLKDEV_GUARD_OFF || part->nblocks <= tail_blocks) {
		return 0;
	}

	uint64_t end = rel + count; /* overflow-free: count <= nblocks - rel */
	uint64_t lo, hi;
	if (who == NAMI_BLKDEV_W_LOG) {
		uint64_t log_blocks = nami_blkdev_log_tail_blocks(part->block_size);
		uint64_t crash_blocks = nami_blkdev_crash_blocks(part->block_size);
		lo = part->nblocks - log_blocks - crash_blocks;
		hi = part->nblocks;
	} else {
		lo = 0;
		hi = part->nblocks - tail_blocks;
		if (part->vol_blocks != 0 && part->vol_blocks < hi) {
			hi = part->vol_blocks;
		}
	}
	if (allowed_lo_out != NULL) {
		*allowed_lo_out = lo;
	}
	if (allowed_hi_out != NULL) {
		*allowed_hi_out = hi;
	}
	if (rel >= lo && end <= hi) {
		return 0;
	}

	if (violation_out != NULL) {
		*violation_out = true;
	}
	if (hits_inout != NULL) {
		(*hits_inout)++;
	}
	return guard_mode == NAMI_BLKDEV_GUARD_ENFORCE ? EPERM : 0;
}

int
nami_blkdev_xfer_core(const struct nami_blkdev_ops *ops, void *ctx,
    struct nami_blkdev_part *part, int guard_mode, uint32_t *hits_inout,
    nami_blkdev_guard_log_fn log_fn, uint64_t off, uint32_t count, void *buf,
    bool is_read, uint8_t *scratch, uint32_t *done_out)
{
	if (done_out != NULL) {
		*done_out = 0;
	}
	if (ops == NULL || part == NULL || !nami_blkdev_valid_block_size(part->block_size) ||
	    part->nblocks == 0 || scratch == NULL || (count > 0 && buf == NULL)) {
		return EINVAL;
	}
	if (!is_read && !part->writable) {
		return EROFS;
	}
	uint32_t bs = part->block_size;
	if (part->nblocks > UINT64_MAX / bs) {
		return EINVAL;
	}
	uint64_t part_bytes = part->nblocks * bs;
	if (off > part_bytes || count > part_bytes - off) {
		return EINVAL;
	}
	if (count == 0) {
		return 0;
	}
	uint32_t max_blks = part->max_xfer_bytes / bs;
	if (max_blks == 0) {
		return EINVAL;
	}

	uint8_t *io_buf = (uint8_t *)buf;
	uint32_t done = 0;
	int err = 0;

	while (done < count) {
		uint64_t pos = off + done;
		uint64_t rel_blk = pos / bs;
		uint32_t skip = (uint32_t)(pos % bs);
		uint32_t rem = count - done;

		if (skip != 0 || rem < bs) {
			uint32_t chunk = MIN(rem, bs - skip);
			uint64_t abs_lba = part->first_block + rel_blk;
			if (is_read) {
				err = ops->read_blocks(ctx, abs_lba, 1u, scratch);
				if (err == 0) {
					memcpy(io_buf + done, scratch + skip, chunk);
				}
			} else {
				bool viol = false;
				uint64_t lo = 0, hi = 0;
				err = nami_blkdev_check_write(part, abs_lba, 1u, NAMI_BLKDEV_W_FS,
				    guard_mode, hits_inout, &viol, &lo, &hi);
				if (viol && log_fn != NULL) {
					log_fn(abs_lba, 1u, NAMI_BLKDEV_W_FS, guard_mode, lo, hi,
					    hits_inout ? *hits_inout : 0);
				}
				if (err == 0) {
					err = ops->read_blocks(ctx, abs_lba, 1u, scratch);
				}
				if (err == 0) {
					memcpy(scratch + skip, io_buf + done, chunk);
					if (rel_blk == 0 && bs >= 4096u) {
						uint64_t vb = nami_blkdev_probe_volume_blocks(scratch, bs, bs);
						if (vb != 0 && vb != part->vol_blocks) {
							part->vol_blocks = vb;
						}
					}
					err = ops->write_blocks(ctx, abs_lba, 1u, scratch);
				}
			}
			if (err != 0) {
				break;
			}
			done += chunk;
		} else {
			uint32_t blks = MIN(rem / bs, max_blks);
			uint32_t bytes = blks * bs;
			uint64_t abs_lba = part->first_block + rel_blk;
			if (is_read) {
				err = ops->read_blocks(ctx, abs_lba, blks, io_buf + done);
			} else {
				bool viol = false;
				uint64_t lo = 0, hi = 0;
				err = nami_blkdev_check_write(part, abs_lba, blks, NAMI_BLKDEV_W_FS,
				    guard_mode, hits_inout, &viol, &lo, &hi);
				if (viol && log_fn != NULL) {
					log_fn(abs_lba, blks, NAMI_BLKDEV_W_FS, guard_mode, lo, hi,
					    hits_inout ? *hits_inout : 0);
				}
				if (err == 0) {
					if (rel_blk == 0 && bytes >= 4096u) {
						uint64_t vb = nami_blkdev_probe_volume_blocks(io_buf + done, 4096u, bs);
						if (vb != 0 && vb != part->vol_blocks) {
							part->vol_blocks = vb;
						}
					}
					err = ops->write_blocks(ctx, abs_lba, blks, io_buf + done);
				}
			}
			if (err != 0) {
				break;
			}
			done += bytes;
		}
	}

	if (done_out != NULL) {
		*done_out = done;
	}
	return err;
}

/* --------------------------------------------------------------------------
 * XNU kernel BSD root-disk, sysctl, async worker, and persistent log layer
 * -------------------------------------------------------------------------- */
#ifdef KERNEL

static struct {
	const struct nami_blkdev_ops *ops;
	void                         *ctx;
	struct nami_blkdev_info       info;
	struct nami_blkdev_part       part;
	uint8_t                      *rmw_buf;
	int                           bmajor;
	int                           cmajor;
	dev_t                         bdev;
	bool                          ready;
	char                          part_name[64];
} nb;

static LCK_GRP_DECLARE(nami_blkdev_grp, "nami_blkdev");
static LCK_MTX_DECLARE(nami_blkdev_lock, &nami_blkdev_grp);

static int nami_blkdev_guard = NAMI_BLKDEV_GUARD_LOG; /* 0 off, 1 log, 2 enforce */
static uint32_t nami_blkdev_guard_hits;

SYSCTL_NODE(_nami, OID_AUTO, storage, CTLFLAG_RW | CTLFLAG_LOCKED, 0,
    "Generic block-storage and root-disk controls");

static int
sysctl_nami_blkdev_guard SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, nami_blkdev_guard, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (value < 0 || value > 2) {
		return EINVAL;
	}
	nami_blkdev_guard = value;
	printf("SWEET UFS GUARD: mode %d (%s)\n", value,
	    value == 2 ? "enforce" : value == 1 ? "log" : "off");
	return 0;
}

SYSCTL_PROC(_nami_storage, OID_AUTO, guard, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_blkdev_guard, "I", "NamiOS storage write guard: 0 off, 1 log, 2 enforce");
SYSCTL_UINT(_nami_storage, OID_AUTO, guard_hits, CTLFLAG_RD | CTLFLAG_LOCKED,
    &nami_blkdev_guard_hits, 0, "NamiOS storage write guard violations since boot");

/* Backwards-compatible aliases under nami.ufs.* (used by Knobs.json / scripts). */
SYSCTL_PROC(_nami_ufs, OID_AUTO, guard, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_blkdev_guard, "I", "SWEET UFS write guard: 0 off, 1 log, 2 enforce");
SYSCTL_UINT(_nami_ufs, OID_AUTO, guard_hits, CTLFLAG_RD | CTLFLAG_LOCKED,
    &nami_blkdev_guard_hits, 0, "SWEET UFS write guard violations since boot");

static int
sysctl_nami_storage_info SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[256];
	int n = snprintf(s, sizeof(s),
	    "ready=%d backend=%s part=%s bs=%u sec=%u first=0x%llx nblocks=%llu vol=%llu rw=%d guard=%d hits=%u",
	    nb.ready ? 1 : 0,
	    (nb.ops != NULL && nb.ops->name != NULL) ? nb.ops->name : "none",
	    nb.part_name[0] ? nb.part_name : "-",
	    nb.part.block_size, nb.part.secsize,
	    (unsigned long long)nb.part.first_block,
	    (unsigned long long)nb.part.nblocks,
	    (unsigned long long)nb.part.vol_blocks,
	    nb.part.writable ? 1 : 0,
	    nami_blkdev_guard, nami_blkdev_guard_hits);
	return SYSCTL_OUT(req, s, (size_t)MIN(n, (int)sizeof(s) - 1) + 1);
}
SYSCTL_PROC(_nami_storage, OID_AUTO, info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_storage_info, "A", "Active NamiOS root block device geometry and status");

/*
 * KRN-22: Narrow GPT boot-slot inspection & post-boot auto-marking (Step 5).
 *   nami.storage.slot_mark         (RW int, root-only, default 1; boot-arg nami_slot_mark=0|1):
 *       0 = OFF (refuse all GPT writes & auto-mark), 1 = enabled (default; auto-marks ONLY
 *       non-RAM flashed slot boots with androidboot.slot_successful=no, after first frame + delay)
 *   nami.storage.slot_mark_delay_s (RW int, root-only, default 60; boot-arg nami_slot_mark_delay):
 *       seconds of stable uptime required after the first presented display frame (5..600)
 *   nami.storage.slot_info         (RD str): read-only live GPT + FDT bootreason + auto-mark status
 *   nami.storage.slot_mark_now     (RW int, root-only): 2 = read-only dry-run; 1 = write (requires slot_mark==1)
 */
static int nami_storage_slot_mark = 1; /* 1 = enabled (fail-closed on RAM boots); nami_slot_mark=0 disables */
static uint32_t nami_storage_slot_mark_delay_s = 60u;
static int nami_slot_auto_chan;
static char nami_slot_auto_state[96] = "init";
static enum nami_ab_backend nb_ab_backend = NAMI_AB_BACKEND_NONE;
static char nb_ab_backend_raw[32] = "none";

static void
nami_blkdev_format_slot_info(char *buf, size_t cap, const struct nami_gpt_slot_status *st,
    int inspect_err, const char *bootreason, bool is_ram_boot)
{
	uint64_t a = st->boot_a_attrs, b = st->boot_b_attrs;
	snprintf(buf, cap,
	    "ab_backend=%s mark=%d delay=%us auto=%s err=%d(%s) lun=%u bs=%u nent=%u pri_ok=%d bak_ok=%d match=%d "
	    "pri_crc=0x%08x bak_crc=0x%08x ent_crc=0x%08x bak_ent=%llu(raw=%llu) "
	    "active=%c(n=%u) "
	    "boot_a=%s(0x%04llx:p%llu,a%llu,t%llu,s%llu,u%llu) "
	    "boot_b=%s(0x%04llx:p%llu,a%llu,t%llu,s%llu,u%llu) "
	    "bootreason=%s ram_boot=%d frames=%llu",
	    nb_ab_backend_raw[0] ? nb_ab_backend_raw : "none",
	    nami_storage_slot_mark, nami_storage_slot_mark_delay_s, nami_slot_auto_state,
	    inspect_err,
	    st->err_reason[0] ? st->err_reason : "ok",
	    nb.info.lun, st->block_size, st->nent,
	    st->pri_valid ? 1 : 0, st->bak_valid ? 1 : 0, st->tables_match ? 1 : 0,
	    st->pri_hdr_crc, st->bak_hdr_crc, st->ent_crc,
	    (unsigned long long)st->bak_ent_lba, (unsigned long long)st->bak_hdr_ent_lba_raw,
	    st->active_slot ? st->active_slot : '?', st->active_count,
	    st->has_boot_a ? "yes" : "no", (unsigned long long)(a >> 48),
	    (unsigned long long)((a & NAMI_GPT_ATTR_PRIO_MASK) >> NAMI_GPT_ATTR_PRIO_SHIFT),
	    (unsigned long long)((a & NAMI_GPT_ATTR_ACTIVE) ? 1u : 0u),
	    (unsigned long long)((a & NAMI_GPT_ATTR_TRIES_MASK) >> NAMI_GPT_ATTR_TRIES_SHIFT),
	    (unsigned long long)((a & NAMI_GPT_ATTR_SUCCESSFUL) ? 1u : 0u),
	    (unsigned long long)((a & NAMI_GPT_ATTR_UNBOOTABLE) ? 1u : 0u),
	    st->has_boot_b ? "yes" : "no", (unsigned long long)(b >> 48),
	    (unsigned long long)((b & NAMI_GPT_ATTR_PRIO_MASK) >> NAMI_GPT_ATTR_PRIO_SHIFT),
	    (unsigned long long)((b & NAMI_GPT_ATTR_ACTIVE) ? 1u : 0u),
	    (unsigned long long)((b & NAMI_GPT_ATTR_TRIES_MASK) >> NAMI_GPT_ATTR_TRIES_SHIFT),
	    (unsigned long long)((b & NAMI_GPT_ATTR_SUCCESSFUL) ? 1u : 0u),
	    (unsigned long long)((b & NAMI_GPT_ATTR_UNBOOTABLE) ? 1u : 0u),
	    (bootreason != NULL && bootreason[0] != '\0') ? bootreason : "unknown",
	    is_ram_boot ? 1 : 0,
	    (unsigned long long)nami_display_frame_count());
}

static const char *
nami_blkdev_fdt_bootargs(void)
{
	if (!nami_fdt_available()) {
		return NULL;
	}
	nami_fdt_node_t chosen = nami_fdt_find_path("/chosen");
	if (chosen < 0) {
		return NULL;
	}
	return nami_fdt_get_string(chosen, "bootargs");
}

static bool
nami_blkdev_query_fdt_bootreason(char *reason_out, size_t reason_cap)
{
	return nami_blkdev_bootreason_is_bootloader(nami_blkdev_fdt_bootargs(),
	    reason_out, reason_cap);
}

static int
nami_blkdev_run_slot_op(bool do_mark, bool dry_run, struct nami_gpt_slot_status *st_out)
{
	if (nb_ab_backend != NAMI_AB_BACKEND_QCOM_GPT) {
		memset(st_out, 0, sizeof(*st_out));
		gpt_set_reason(st_out, "ab_backend unsupported/disabled");
		return ENOTSUP;
	}
	if (!nb.ready || nb.ops == NULL) {
		memset(st_out, 0, sizeof(*st_out));
		gpt_set_reason(st_out, "block device not ready");
		return ENXIO;
	}
	size_t scratch_sz = (size_t)nb.info.block_size * 4u;
	uint8_t *scratch = kalloc_data(scratch_sz, Z_WAITOK);
	if (scratch == NULL) {
		memset(st_out, 0, sizeof(*st_out));
		gpt_set_reason(st_out, "out of memory");
		return ENOMEM;
	}
	lck_mtx_lock(&nami_blkdev_lock);
	int err;
	if (do_mark) {
		err = nami_blkdev_mark_boot_slot_successful(nb.ops, nb.ctx, &nb.info, dry_run,
		    st_out, scratch, scratch_sz);
	} else {
		err = nami_blkdev_inspect_boot_slots(nb.ops, nb.ctx, &nb.info,
		    st_out, scratch, scratch_sz);
	}
	lck_mtx_unlock(&nami_blkdev_lock);
	kfree_data(scratch, scratch_sz);
	return err;
}

static int
sysctl_nami_storage_slot_mark SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, nami_storage_slot_mark, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	nami_storage_slot_mark = value;
	printf("NAMI GPT: nami.storage.slot_mark=%d (%s)\n", value,
	    value ? "enabled" : "off");
	return 0;
}
SYSCTL_PROC(_nami_storage, OID_AUTO, slot_mark, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_storage_slot_mark, "I",
    "KRN-22: GPT boot-slot mark enable: 0 off, 1 enabled (default; auto-marks slot boots only)");

static int
sysctl_nami_storage_slot_mark_delay SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)nami_storage_slot_mark_delay_s,
	    sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	if (value < 5 || value > 600) {
		return EINVAL;
	}
	nami_storage_slot_mark_delay_s = (uint32_t)value;
	return 0;
}
SYSCTL_PROC(_nami_storage, OID_AUTO, slot_mark_delay_s, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_storage_slot_mark_delay, "I",
    "KRN-22: seconds after first presented display frame before auto-marking boot slot successful");

static int
sysctl_nami_storage_slot_info SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct nami_gpt_slot_status st;
	int err = nami_blkdev_run_slot_op(false, true, &st);
	char reason[48];
	bool is_ram = nami_blkdev_query_fdt_bootreason(reason, sizeof(reason));
	char s[512];
	nami_blkdev_format_slot_info(s, sizeof(s), &st, err, reason, is_ram);
	return SYSCTL_OUT(req, s, strlen(s) + 1u);
}
SYSCTL_PROC(_nami_storage, OID_AUTO, slot_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_storage_slot_info, "A",
    "KRN-22: Read-only GPT boot_a/boot_b inspection, CRCs, and FDT bootreason");

static int
sysctl_nami_storage_slot_mark_now SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, 0, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	if (proc_suser(req->p) != 0) {
		return EPERM;
	}
	if (value != 1 && value != 2) {
		return EINVAL;
	}
	bool dry_run = (value == 2);
	if (nb_ab_backend != NAMI_AB_BACKEND_QCOM_GPT) {
		printf("NAMI GPT: refusing slot_mark_now=%d: board ab_backend=\"%s\" unsupported/disabled\n",
		    value, nb_ab_backend_raw[0] ? nb_ab_backend_raw : "none");
		return ENOTSUP;
	}
	if (!dry_run && nami_storage_slot_mark == 0) {
		printf("NAMI GPT: refusing slot_mark_now=1 while nami.storage.slot_mark=0\n");
		return EPERM;
	}
	struct nami_gpt_slot_status st;
	int err = nami_blkdev_run_slot_op(true, dry_run, &st);
	if (err == 0) {
		printf("NAMI GPT: %s slot boot_%c: attrs 0x%016llx -> 0x%016llx "
		    "(already=%d bak=%d pri=%d ent_crc=0x%08x pri_crc=0x%08x bak_crc=0x%08x)\n",
		    dry_run ? "dry-run" : "marked",
		    st.active_slot ? st.active_slot : '?',
		    (unsigned long long)st.old_attrs, (unsigned long long)st.new_attrs,
		    st.already_marked ? 1 : 0, st.wrote_backup ? 1 : 0, st.wrote_primary ? 1 : 0,
		    st.new_ent_crc, st.new_pri_hdr_crc, st.new_bak_hdr_crc);
	} else {
		printf("NAMI GPT: %s FAILED (err=%d: %s)\n",
		    dry_run ? "dry-run" : "mark", err,
		    st.err_reason[0] ? st.err_reason : "unknown");
	}
	return err;
}
SYSCTL_PROC(_nami_storage, OID_AUTO, slot_mark_now, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_storage_slot_mark_now, "I",
    "KRN-22: write 2 = read-only dry-run; write 1 = mark active boot slot successful (requires slot_mark=1)");

/*
 * KRN-22 Step 5: One-shot post-boot stability worker.
 * Marks the active boot slot successful ONLY on real flashed slot boots (never on
 * fastboot RAM boots or missing FDT bootreason), and ONLY after iOS has presented
 * at least one display frame and stayed up cleanly for `nami_storage_slot_mark_delay_s`
 * seconds (default 60 s).
 */
static void
nami_blk_slot_auto_thread(__unused void *arg, __unused wait_result_t wr)
{
	thread_set_thread_name(current_thread(), "nami_slot_mark");
	const char *fdt_ba = nami_blkdev_fdt_bootargs();
	char reason[64];
	enum nami_slot_auto_decision dec = nami_blkdev_eval_auto_mark_for_backend(
	    nb_ab_backend, nami_storage_slot_mark, nb.part.writable,
	    nb.ops != NULL && nb.ops->write_gpt_block != NULL,
	    fdt_ba, reason, sizeof(reason));

	switch (dec) {
	case NAMI_SLOT_AUTO_UNSUPPORTED_BACKEND:
		snprintf(nami_slot_auto_state, sizeof(nami_slot_auto_state),
		    "skipped:ab-backend(%s)", nb_ab_backend_raw[0] ? nb_ab_backend_raw : "none");
		printf("NAMI GPT: auto-mark skipped (board ab_backend=\"%s\" unsupported/disabled)\n",
		    nb_ab_backend_raw[0] ? nb_ab_backend_raw : "none");
		return;
	case NAMI_SLOT_AUTO_DISABLED:
		strlcpy(nami_slot_auto_state, "skipped:disabled", sizeof(nami_slot_auto_state));
		printf("NAMI GPT: auto-mark skipped (nami.storage.slot_mark=0)\n");
		return;
	case NAMI_SLOT_AUTO_READONLY:
		strlcpy(nami_slot_auto_state, "skipped:readonly", sizeof(nami_slot_auto_state));
		printf("NAMI GPT: auto-mark skipped (storage read-only or no GPT writer)\n");
		return;
	case NAMI_SLOT_AUTO_NO_BOOTREASON:
		strlcpy(nami_slot_auto_state, "skipped:no-bootreason", sizeof(nami_slot_auto_state));
		printf("NAMI GPT: auto-mark skipped (no FDT androidboot.bootreason; fail-closed)\n");
		return;
	case NAMI_SLOT_AUTO_RAM_BOOT:
		snprintf(nami_slot_auto_state, sizeof(nami_slot_auto_state),
		    "skipped:ram-boot(%s)", reason);
		printf("NAMI GPT: auto-mark skipped (RAM/bootloader boot: androidboot.bootreason=%s)\n",
		    reason);
		return;
	case NAMI_SLOT_AUTO_ALREADY_SUCCESSFUL:
		strlcpy(nami_slot_auto_state, "skipped:already-successful", sizeof(nami_slot_auto_state));
		printf("NAMI GPT: auto-mark skipped (ABL already reported androidboot.slot_successful=yes)\n");
		return;
	case NAMI_SLOT_AUTO_ARM:
		break;
	}

	snprintf(nami_slot_auto_state, sizeof(nami_slot_auto_state),
	    "waiting-frame(br=%s)", reason);
	printf("NAMI GPT: auto-mark armed (bootreason=%s; waiting for first frame + %u s)\n",
	    reason, nami_storage_slot_mark_delay_s);

	/* Phase 1: wait for first presented iOS display frame. */
	while (nami_display_frame_count() == 0) {
		if (nami_storage_slot_mark == 0) {
			strlcpy(nami_slot_auto_state, "cancelled:disabled", sizeof(nami_slot_auto_state));
			printf("NAMI GPT: auto-mark cancelled while waiting for first frame (slot_mark=0)\n");
			return;
		}
		(void)tsleep(&nami_slot_auto_chan, PZERO, "namislotf", hz);
	}

	uint64_t t_frame_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &t_frame_ns);
	uint32_t delay_s = nami_storage_slot_mark_delay_s;
	snprintf(nami_slot_auto_state, sizeof(nami_slot_auto_state),
	    "waiting-stable(%us)", delay_s);
	printf("NAMI GPT: first frame seen at %llu.%03llu s (frames=%llu); waiting %u s before marking\n",
	    (unsigned long long)(t_frame_ns / NSEC_PER_SEC),
	    (unsigned long long)((t_frame_ns % NSEC_PER_SEC) / NSEC_PER_MSEC),
	    (unsigned long long)nami_display_frame_count(), delay_s);

	/* Phase 2: wait for stable post-first-frame uptime. */
	for (;;) {
		if (nami_storage_slot_mark == 0) {
			strlcpy(nami_slot_auto_state, "cancelled:disabled", sizeof(nami_slot_auto_state));
			printf("NAMI GPT: auto-mark cancelled during stability window (slot_mark=0)\n");
			return;
		}
		uint64_t now_ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
		uint64_t need_ns = (uint64_t)nami_storage_slot_mark_delay_s * NSEC_PER_SEC;
		if (now_ns >= t_frame_ns && (now_ns - t_frame_ns) >= need_ns) {
			break;
		}
		(void)tsleep(&nami_slot_auto_chan, PZERO, "namislots", hz);
	}

	/* Phase 3: one-shot mark active boot slot successful. */
	struct nami_gpt_slot_status st;
	int err = nami_blkdev_run_slot_op(true, false, &st);
	if (err == 0) {
		snprintf(nami_slot_auto_state, sizeof(nami_slot_auto_state),
		    st.already_marked ? "done:already-marked(boot_%c)" : "done:marked(boot_%c)",
		    st.active_slot ? st.active_slot : '?');
		printf("NAMI GPT: auto-marked slot boot_%c: attrs 0x%016llx -> 0x%016llx "
		    "(already=%d bak=%d pri=%d ent_crc=0x%08x pri_crc=0x%08x bak_crc=0x%08x)\n",
		    st.active_slot ? st.active_slot : '?',
		    (unsigned long long)st.old_attrs, (unsigned long long)st.new_attrs,
		    st.already_marked ? 1 : 0, st.wrote_backup ? 1 : 0, st.wrote_primary ? 1 : 0,
		    st.new_ent_crc, st.new_pri_hdr_crc, st.new_bak_hdr_crc);
	} else {
		snprintf(nami_slot_auto_state, sizeof(nami_slot_auto_state),
		    "failed:err=%d", err);
		printf("NAMI GPT: auto-mark FAILED (err=%d: %s)\n",
		    err, st.err_reason[0] ? st.err_reason : "unknown");
	}
}

static void
nami_blkdev_log_guard_violation(uint64_t lba, uint32_t count, enum nami_blkdev_writer who,
    int guard_mode, uint64_t lo, uint64_t hi, uint32_t hits)
{
	if (hits <= 50u || (hits % 1000u) == 0) {
		char name[32] = "?";
		proc_selfname(name, sizeof(name));
		printf("SWEET UFS GUARD: %s write lun %u lba 0x%llx n %u from %s%s "
		    "(allowed rel 0x%llx-0x%llx, hit %u)\n",
		    guard_mode == NAMI_BLKDEV_GUARD_ENFORCE ? "refused" : "would refuse",
		    nb.info.lun, (unsigned long long)lba, count, name,
		    who == NAMI_BLKDEV_W_LOG ? " [sweetlog]" : "",
		    (unsigned long long)lo, (unsigned long long)hi, hits);
	}
}

static int
nami_blkdev_write_guarded(uint64_t lba, uint32_t count, const void *buf,
    enum nami_blkdev_writer who, bool polled)
{
	bool viol = false;
	uint64_t lo = 0, hi = 0;
	int err = nami_blkdev_check_write(&nb.part, lba, count, who, nami_blkdev_guard,
	    &nami_blkdev_guard_hits, &viol, &lo, &hi);
	if (viol) {
		nami_blkdev_log_guard_violation(lba, count, who, nami_blkdev_guard, lo, hi,
		    nami_blkdev_guard_hits);
	}
	if (err != 0) {
		if (!viol) {
			printf("NAMI BLKDEV: refusing write of %u blocks at 0x%llx (out of partition)\n",
			    count, (unsigned long long)lba);
		}
		return err;
	}
	if (polled) {
		if (nb.ops->write_blocks_polled == NULL) {
			return ENOTSUP;
		}
		return nb.ops->write_blocks_polled(nb.ctx, lba, count, buf);
	}
	return nb.ops->write_blocks(nb.ctx, lba, count, buf);
}

static int
nami_blkdev_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	if (!nb.ready) {
		return ENXIO;
	}
	return ((flags & FWRITE) && !nb.part.writable) ? EROFS : 0;
}

static int
nami_blkdev_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
nami_blkdev_xfer(uint64_t off, uint32_t count, caddr_t kaddr, bool rd, uint32_t *donep)
{
	uint64_t prev_vol = nb.part.vol_blocks;
	lck_mtx_lock(&nami_blkdev_lock);
	int error = nami_blkdev_xfer_core(nb.ops, nb.ctx, &nb.part, nami_blkdev_guard,
	    &nami_blkdev_guard_hits, nami_blkdev_log_guard_violation,
	    off, count, kaddr, rd, nb.rmw_buf, donep);
	uint64_t new_vol = nb.part.vol_blocks;
	lck_mtx_unlock(&nami_blkdev_lock);
	if (new_vol != prev_vol && new_vol != 0) {
		printf("SWEET UFS GUARD: volume now %llu blocks\n", (unsigned long long)new_vol);
	}
	return error;
}

static void
nami_blkdev_serve(buf_t bp)
{
	int error = 0;
	caddr_t vaddr = NULL;
	uint64_t off = (uint64_t)buf_blkno(bp) * nb.part.secsize;
	uint32_t count = buf_count(bp), done = 0;
	uint64_t part_bytes = nb.part.nblocks * nb.part.block_size;
	bool rd = (buf_flags(bp) & B_READ) != 0;

	buf_setresid(bp, count);
	if (!rd && !nb.part.writable) {
		error = EROFS;
		goto done;
	}
	if (off > part_bytes || count > part_bytes - off) {
		error = EINVAL;
		goto done;
	}
	if (count == 0) {
		goto done;
	}
	if ((buf_flags(bp) & (B_PHYS | B_CLUSTER)) == B_PHYS) {
		printf("NAMI BLKDEV: B_PHYS buffer refused\n");
		error = ENOTSUP;
		goto done;
	}
	/*
	 * DSP-05 + FS-03: map only this request's range, and map writes READ-only so
	 * pmap_construct_pte does not re-dirty page-out UPL pages in kernel_pmap.
	 */
	if (buf_map_range_with_prot(bp, &vaddr, rd ? VM_PROT_DEFAULT : VM_PROT_READ)) {
		error = EIO;
		goto done;
	}
	error = nami_blkdev_xfer(off, count, vaddr, rd, &done);
	buf_setresid(bp, count - done);
	buf_unmap_range(bp);

done:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

/*
 * FS-04: generic B_ASYNC I/O worker queue (cluster read-ahead & async write-behind).
 */
#define NAMI_BLK_QUEUE  128u
static buf_t blk_q[NAMI_BLK_QUEUE];
static uint64_t blk_q_t0[NAMI_BLK_QUEUE];
static uint64_t blk_ms10, blk_ms100;
static uint32_t blk_q_head, blk_q_tail;
static LCK_MTX_DECLARE(blk_q_lock, &nami_blkdev_grp);
static int nami_blk_async = 3;
static bool blk_q_running;
static struct {
	uint64_t queued_rd, queued_wr, inline_full, served;
	uint32_t deepest;
	uint64_t wait_max_abs[2], wait_sum_abs[2], served_rw[2];
	uint64_t over10ms[2], over100ms[2];
} blk_qs;

static void
nami_blk_async_worker(__unused void *arg, __unused wait_result_t wr)
{
	thread_set_thread_name(current_thread(), "nami_blkdev_async");
	for (;;) {
		lck_mtx_lock(&blk_q_lock);
		while (blk_q_head == blk_q_tail) {
			msleep(&blk_q_head, &blk_q_lock, PRIBIO, "blkq", NULL);
		}
		uint32_t i = blk_q_head++ % NAMI_BLK_QUEUE;
		buf_t bp = blk_q[i];
		uint64_t waited = mach_absolute_time() - blk_q_t0[i];
		int w = (buf_flags(bp) & B_READ) ? 0 : 1;
		blk_qs.served++;
		blk_qs.served_rw[w]++;
		blk_qs.wait_sum_abs[w] += waited;
		if (waited > blk_qs.wait_max_abs[w]) {
			blk_qs.wait_max_abs[w] = waited;
		}
		blk_qs.over10ms[w] += (waited > blk_ms10);
		blk_qs.over100ms[w] += (waited > blk_ms100);
		lck_mtx_unlock(&blk_q_lock);
		nami_blkdev_serve(bp);
	}
}

static void
nami_blkdev_strategy(buf_t bp)
{
	int flags = buf_flags(bp);
	int want = (flags & B_READ) ? 1 : 2;

	if ((flags & B_ASYNC) && (os_atomic_load(&nami_blk_async, relaxed) & want) && blk_q_running) {
		bool queued = false;
		lck_mtx_lock(&blk_q_lock);
		uint32_t depth = blk_q_tail - blk_q_head;
		if (depth < NAMI_BLK_QUEUE) {
			uint32_t i = blk_q_tail++ % NAMI_BLK_QUEUE;
			blk_q[i] = bp;
			blk_q_t0[i] = mach_absolute_time();
			if (want == 1) {
				blk_qs.queued_rd++;
			} else {
				blk_qs.queued_wr++;
			}
			if (depth + 1u > blk_qs.deepest) {
				blk_qs.deepest = depth + 1u;
			}
			queued = true;
			wakeup_one((caddr_t)&blk_q_head);
		} else {
			blk_qs.inline_full++;
		}
		lck_mtx_unlock(&blk_q_lock);
		if (queued) {
			return;
		}
	}
	nami_blkdev_serve(bp);
}

static void
nami_blk_async_start(void)
{
	uint32_t on = 3, pri = 47;
	thread_t thread;

	if (PE_parse_boot_argn("blkasync", &on, sizeof(on)) ||
	    PE_parse_boot_argn("ufsasync", &on, sizeof(on))) {
		os_atomic_store(&nami_blk_async, (int)(on & 3u), relaxed);
	}
	nanoseconds_to_absolutetime(10 * NSEC_PER_MSEC, &blk_ms10);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &blk_ms100);
	if (!PE_parse_boot_argn("blkasyncpri", &pri, sizeof(pri))) {
		PE_parse_boot_argn("ufsasyncpri", &pri, sizeof(pri));
	}
	if (pri < 4 || pri > 81) {
		pri = 47;
	}
	if (nami_kpi_kernel_thread_start_priority(nami_blk_async_worker, NULL, (integer_t)pri,
	    &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		blk_q_running = true;
	} else {
		printf("NAMI BLKDEV: no async worker thread: every request served inline\n");
	}
	printf("NAMI BLKDEV: async worker %s, mode=%d, priority %u\n",
	    blk_q_running ? "on" : "off", os_atomic_load(&nami_blk_async, relaxed), pri);
}

static int
sysctl_nami_blk_async SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = os_atomic_load(&nami_blk_async, relaxed);
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		if (val < 0 || val > 3) {
			return EINVAL;
		}
		os_atomic_store(&nami_blk_async, val, relaxed);
	}
	return err;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, async, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0,
    sysctl_nami_blk_async, "I",
    "FS-04: B_ASYNC requests served by the driver worker: 1 reads, 2 writes, 0 none");

static int
sysctl_nami_blk_async_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char s[384];
	uint64_t mx[2], sm[2];

	lck_mtx_lock(&blk_q_lock);
	uint32_t depth = blk_q_tail - blk_q_head;
	for (int w = 0; w < 2; w++) {
		absolutetime_to_nanoseconds(blk_qs.wait_max_abs[w], &mx[w]);
		absolutetime_to_nanoseconds(blk_qs.wait_sum_abs[w], &sm[w]);
	}
	int n = snprintf(s, sizeof(s),
	    "mode %d worker %d queued_rd %llu queued_wr %llu served %llu inline_full %llu depth %u deepest %u | "
	    "rd wait avg_us %llu max_us %llu >10ms %llu >100ms %llu | "
	    "wr wait avg_us %llu max_us %llu >10ms %llu >100ms %llu",
	    os_atomic_load(&nami_blk_async, relaxed), blk_q_running ? 1 : 0,
	    blk_qs.queued_rd, blk_qs.queued_wr, blk_qs.served,
	    blk_qs.inline_full, depth, blk_qs.deepest,
	    blk_qs.served_rw[0] ? sm[0] / blk_qs.served_rw[0] / 1000 : 0, mx[0] / 1000,
	    blk_qs.over10ms[0], blk_qs.over100ms[0],
	    blk_qs.served_rw[1] ? sm[1] / blk_qs.served_rw[1] / 1000 : 0, mx[1] / 1000,
	    blk_qs.over10ms[1], blk_qs.over100ms[1]);
	lck_mtx_unlock(&blk_q_lock);
	return SYSCTL_OUT(req, s, (size_t)MIN(n, (int)sizeof(s) - 1) + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, async_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, 0, 0,
    sysctl_nami_blk_async_stats, "A", "FS-04: async worker counters");

static int
nami_blkdev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag,
    __unused struct proc *p, int is_char)
{
	uint32_t *f = (uint32_t *)data;
	uint64_t *o = (uint64_t *)data;

	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*f = nb.part.secsize;
		return 0;
	case DKIOCSETBLOCKSIZE:
		if (is_char) {
			return ENODEV;
		}
		if (*f < DEV_BSIZE || *f > nb.part.block_size || (*f & (*f - 1u)) != 0) {
			return EINVAL;
		}
		nb.part.secsize = *f;
		return 0;
	case DKIOCGETPHYSICALBLOCKSIZE:
		*f = nb.part.block_size;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*o = (nb.part.nblocks * nb.part.block_size) / nb.part.secsize;
		return 0;
	case DKIOCISWRITABLE:
		*f = nb.part.writable ? 1u : 0u;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE: {
		if (!nb.part.writable || nb.ops->flush == NULL) {
			return 0;
		}
		return nb.ops->flush(nb.ctx);
	}
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*o = nb.part.max_xfer_bytes / nb.part.secsize;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*o = nb.part.writable ? (nb.part.max_xfer_bytes / nb.part.secsize) : 0;
		return 0;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*o = 1;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
nami_blkdev_bioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return nami_blkdev_ioctl(dev, cmd, data, flag, p, 0);
}

static int
nami_blkdev_cioctl(dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	return nami_blkdev_ioctl(dev, cmd, data, flag, p, 1);
}

static int
nami_blkdev_psize(__unused dev_t dev)
{
	if (!nb.ready) {
		return -1;
	}
	uint64_t secs = (nb.part.nblocks * nb.part.block_size) / nb.part.secsize;
	return (int)MIN(secs, (uint64_t)INT_MAX);
}

/*
 * Raw (character device) I/O through a kernel buffer with uiomove (no physio).
 */
#define NAMI_BLK_RAW_CHUNK (128u << 10)

static int
nami_blkdev_rw(struct uio *uio, bool rd)
{
	uint64_t part_bytes = nb.part.nblocks * nb.part.block_size;
	int error = 0;

	if (!nb.ready) {
		return ENXIO;
	}
	if (!rd && !nb.part.writable) {
		return EROFS;
	}
	if (uio_offset(uio) < 0 || (uio_offset(uio) % nb.part.secsize) != 0 ||
	    (uio_resid(uio) % nb.part.secsize) != 0) {
		return EINVAL;
	}
	char *kbuf = kalloc_data(NAMI_BLK_RAW_CHUNK, Z_WAITOK);
	if (kbuf == NULL) {
		return ENOMEM;
	}
	while (uio_resid(uio) > 0) {
		uint64_t off = (uint64_t)uio_offset(uio);
		if (off >= part_bytes) {
			error = rd ? 0 : ENOSPC;
			break;
		}
		uint32_t n = (uint32_t)MIN(MIN((uint64_t)uio_resid(uio), (uint64_t)NAMI_BLK_RAW_CHUNK),
		    part_bytes - off);
		uint32_t done = 0;
		if (rd) {
			error = nami_blkdev_xfer(off, n, kbuf, true, &done);
			if (done) {
				int e2 = uiomove(kbuf, (int)done, uio);
				error = error ? error : e2;
			}
		} else {
			error = uiomove(kbuf, (int)n, uio);
			if (error) {
				break;
			}
			error = nami_blkdev_xfer(off, n, kbuf, false, &done);
			if (done < n) {
				uio_setresid(uio, uio_resid(uio) + (n - done));
				uio_setoffset(uio, (off_t)(off + done));
			}
		}
		if (error) {
			break;
		}
	}
	kfree_data(kbuf, NAMI_BLK_RAW_CHUNK);
	return error;
}

static int
nami_blkdev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	return nami_blkdev_rw(uio, true);
}

static int
nami_blkdev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	return nami_blkdev_rw(uio, false);
}

static const struct bdevsw nami_blkdev_bdevsw = {
	.d_open     = nami_blkdev_open,
	.d_close    = nami_blkdev_close,
	.d_strategy = nami_blkdev_strategy,
	.d_ioctl    = nami_blkdev_bioctl,
	.d_dump     = eno_dump,
	.d_psize    = nami_blkdev_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw nami_blkdev_cdevsw = {
	.d_open       = nami_blkdev_open,
	.d_close      = nami_blkdev_close,
	.d_read       = nami_blkdev_read,
	.d_write      = nami_blkdev_write,
	.d_ioctl      = nami_blkdev_cioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

/* --------------------------------------------------------------------------
 * Persistent console log flusher ("SWEETLOG") & crash slot ("SWEETCR1")
 * -------------------------------------------------------------------------- */

#define SWEET_LOG_SECS    10u
#define SWEET_LOG_EARLY_S 120u
#define SWEET_PREVLOG_MAX (64u << 10)

static int sweet_log_chan;
static uint32_t sweet_log_secs = SWEET_LOG_SECS;

struct sweet_log_header {
	char     magic[8];
	uint32_t version, size;
	uint64_t total, seq;
	char     uuid[40];
};

static char sweet_prevlog_text[SWEET_PREVLOG_MAX + 1];
static uint32_t sweet_prevlog_len;
static char sweet_prevlog[160] = "no log of the previous boot";
SYSCTL_STRING(_nami_ufs, OID_AUTO, prevlog, CTLFLAG_RD | CTLFLAG_LOCKED,
    sweet_prevlog, sizeof(sweet_prevlog),
    "KRN-15: the previous boot's console log on storage, as last flushed (text: nami.ufs.prevlog_text)");

static int
sysctl_sweet_prevlog_text SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return SYSCTL_OUT(req, sweet_prevlog_text, sweet_prevlog_len + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, prevlog_text, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_prevlog_text, "A",
    "KRN-15: the last 64 KiB of the previous boot's console log");

static void
nami_blk_log_kick(void)
{
	wakeup(&sweet_log_chan);
}

static void
nami_blk_prevlog_read(void)
{
	uint32_t bs = nb.part.block_size;
	uint64_t log_blks = nami_blkdev_log_tail_blocks(bs);
	uint32_t hdr_blks = NAMI_BLKDEV_LOG_HDR_BYTES / bs;
	if (hdr_blks == 0) {
		hdr_blks = 1u;
	}
	if (nb.part.nblocks < log_blks) {
		return;
	}
	uint64_t base = nb.part.first_block + nb.part.nblocks - log_blks;
	uint32_t buf_sz = MAX(bs, NAMI_BLKDEV_LOG_HDR_BYTES);
	uint8_t *buf = kalloc_data(buf_sz, Z_WAITOK);
	if (buf == NULL) {
		return;
	}
	struct sweet_log_header h;
	int error = nb.ops->read_blocks(nb.ctx, base, hdr_blks, buf);
	if (error == 0) {
		memcpy(&h, buf, sizeof(h));
		if ((memcmp(h.magic, "SWEETLOG", 8) != 0 && memcmp(h.magic, "NAMILOG\0", 8) != 0) ||
		    h.version != 1 || h.size != SWEET_LOG_SIZE || h.total == 0) {
			kfree_data(buf, buf_sz);
			return;
		}
		uint64_t pos = h.total > SWEET_PREVLOG_MAX ? h.total - SWEET_PREVLOG_MAX : 0;
		while (pos < h.total && error == 0) {
			uint32_t off = (uint32_t)(pos % SWEET_LOG_SIZE);
			uint32_t in = off % bs;
			uint32_t n = (uint32_t)MIN((uint64_t)(bs - in), h.total - pos);
			error = nb.ops->read_blocks(nb.ctx, base + hdr_blks + off / bs, 1u, buf);
			if (error == 0) {
				memcpy(sweet_prevlog_text + sweet_prevlog_len, buf + in, n);
				sweet_prevlog_len += n;
				pos += n;
			}
		}
	}
	kfree_data(buf, buf_sz);
	if (error != 0) {
		printf("SWEET LOG: reading the previous boot's log failed (%d)\n", error);
		return;
	}
	for (uint32_t i = 0; i < sweet_prevlog_len; i++) {
		if (sweet_prevlog_text[i] == 0) {
			sweet_prevlog_text[i] = ' ';
		}
	}
	h.uuid[sizeof(h.uuid) - 1] = 0;
	snprintf(sweet_prevlog, sizeof(sweet_prevlog), "%llu bytes, %llu flushes, uuid %s",
	    (unsigned long long)h.total, (unsigned long long)h.seq,
	    h.uuid[0] ? h.uuid : "?");
	printf("SWEET LOG: previous boot's log: %s\n", sweet_prevlog);
}

static void
nami_blk_log_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t bs = nb.part.block_size;
	uint64_t log_blks = nami_blkdev_log_tail_blocks(bs);
	uint32_t hdr_blks = MAX(NAMI_BLKDEV_LOG_HDR_BYTES / bs, 1u);
	uint64_t base = nb.part.first_block + nb.part.nblocks - log_blks;
	uint32_t io_bytes = MIN(nb.part.max_xfer_bytes, 256u << 10);
	io_bytes = MAX(io_bytes, MAX(bs, NAMI_BLKDEV_LOG_HDR_BYTES));
	uint32_t io_blks = io_bytes / bs;
	uint8_t *io_buf = kalloc_data((size_t)io_blks * bs, Z_WAITOK);
	if (io_buf == NULL) {
		printf("SWEET LOG: out of memory for log flusher buffer\n");
		return;
	}
	uint64_t flushed = 0, seq = 0;

	thread_set_thread_name(current_thread(), "nami_blkdev_log");
	printf("SWEET LOG: console log to the last %llu KiB of the partition (block 0x%llx)\n",
	    (unsigned long long)((log_blks * bs) >> 10), (unsigned long long)base);
	for (;;) {
		bool early = nami_log_abs_to_ms(mach_absolute_time()) < SWEET_LOG_EARLY_S * 1000ull;
		(void)tsleep(&sweet_log_chan, PZERO, "sweetlog", hz * (early ? 1 : (int)sweet_log_secs));
		uint64_t total = sweet_log_position();
		if (total == flushed) {
			continue;
		}
		uint64_t pos = total - flushed >= SWEET_LOG_SIZE ? total - SWEET_LOG_SIZE : flushed;
		int error = 0;

		while (pos < total && error == 0) {
			uint32_t off = (uint32_t)(pos % SWEET_LOG_SIZE);
			uint32_t blk = off / bs;
			uint64_t need = ((uint64_t)(off % bs) + (total - pos) + bs - 1u) / bs;
			uint32_t n = (uint32_t)MIN(MIN(need, (uint64_t)(SWEET_LOG_SIZE / bs - blk)),
			    (uint64_t)io_blks);
			nami_log_read_ring((uint64_t)blk * bs, io_buf, n * bs);
			error = nami_blkdev_write_guarded(base + hdr_blks + blk, n, io_buf,
			    NAMI_BLKDEV_W_LOG, false);
			pos += (uint64_t)(blk + n) * bs - off;
		}
		if (error == 0) {
			struct sweet_log_header h = {
				.magic = { 'S', 'W', 'E', 'E', 'T', 'L', 'O', 'G' },
				.version = 1, .size = SWEET_LOG_SIZE, .total = total, .seq = ++seq,
			};
			{
				extern char kernel_uuid_string[];
				strlcpy(h.uuid, kernel_uuid_string, sizeof(h.uuid));
			}
			bzero(io_buf, hdr_blks * bs);
			memcpy(io_buf, &h, sizeof(h));
			error = nami_blkdev_write_guarded(base, hdr_blks, io_buf,
			    NAMI_BLKDEV_W_LOG, false);
		}
		if (error == 0 && nb.ops->flush != NULL) {
			error = nb.ops->flush(nb.ctx);
		}
		if (error != 0) {
			printf("SWEET LOG: write failed (%d), stopping\n", error);
			kfree_data(io_buf, (size_t)io_blks * bs);
			return;
		}
		flushed = total;
	}
}

struct sweet_crash_header {
	char     magic[8];      /* "SWEETCR1" */
	uint32_t version;       /* 1 */
	uint32_t len;           /* bytes of text (<= 65536) */
	uint32_t crc32;         /* CRC32 over text[0..len-1] */
	uint32_t seq;           /* monotonic crash sequence */
	uint64_t uptime_ns;     /* mach_absolute_time() in ns */
	char     reason[32];    /* "panic", "wdt-bark", "manual" */
	char     uuid[40];      /* kern.uuid */
};

static char sweet_crash_prev_text[NAMI_BLKDEV_CRASH_DATA_BYTES + 1];
static uint32_t sweet_crash_prev_len;
static uint32_t sweet_crash_seq;
static uint32_t _Atomic sweet_crash_busy;
/* Static BSS crash staging buffer so panic/WDT crash flush never allocates. */
static uint8_t sweet_crash_stage[NAMI_BLKDEV_CRASH_BYTES];

static uint64_t
nami_blk_crash_lba(void)
{
	uint32_t bs = nb.part.block_size;
	return nb.part.first_block + nb.part.nblocks -
	       nami_blkdev_log_tail_blocks(bs) - nami_blkdev_crash_blocks(bs);
}

static void
nami_blk_crash_flush(const char *reason)
{
	uint32_t bs = nb.part.block_size;
	if (!nb.ready || !nb.part.writable || bs == 0 ||
	    nb.part.nblocks < nami_blkdev_tail_blocks(bs) ||
	    nb.ops->write_blocks_polled == NULL) {
		return;
	}
	uint32_t crash_blks = (uint32_t)nami_blkdev_crash_blocks(bs);
	if ((uint64_t)crash_blks * bs > sizeof(sweet_crash_stage) ||
	    (uint64_t)crash_blks * bs > nb.part.max_xfer_bytes) {
		return;
	}
	if (!os_atomic_cmpxchg(&sweet_crash_busy, 0u, 1u, acquire)) {
		return;
	}
	uint8_t *dst = sweet_crash_stage + NAMI_BLKDEV_CRASH_HDR_BYTES;
	uint64_t total = sweet_log_position();
	uint32_t len = total > NAMI_BLKDEV_CRASH_DATA_BYTES ?
	    NAMI_BLKDEV_CRASH_DATA_BYTES : (uint32_t)total;
	uint64_t from = total - len;
	bzero(sweet_crash_stage, crash_blks * bs);
	nami_log_read_ring(from, dst, len);

	struct sweet_crash_header h;
	bzero(&h, sizeof(h));
	memcpy(h.magic, "SWEETCR1", 8);
	h.version = 1;
	h.len = len;
	h.crc32 = crc32(0, dst, len);
	h.seq = ++sweet_crash_seq;
	absolutetime_to_nanoseconds(mach_absolute_time(), &h.uptime_ns);
	strlcpy(h.reason, reason ? reason : "unknown", sizeof(h.reason));
	{
		extern char kernel_uuid_string[];
		strlcpy(h.uuid, kernel_uuid_string, sizeof(h.uuid));
	}
	memcpy(sweet_crash_stage, &h, sizeof(h));

	uint64_t lba = nami_blk_crash_lba();
	if (nami_blkdev_write_guarded(lba, crash_blks, sweet_crash_stage,
	    NAMI_BLKDEV_W_LOG, true) == 0) {
		if (nb.ops->flush_polled != NULL) {
			(void)nb.ops->flush_polled(nb.ctx);
		}
	}
	os_atomic_store(&sweet_crash_busy, 0u, release);
}

static void
nami_blk_crash_read_boot(void)
{
	uint32_t bs = nb.part.block_size;
	if (!nb.ready || nb.part.nblocks < nami_blkdev_tail_blocks(bs)) {
		return;
	}
	uint32_t crash_blks = (uint32_t)nami_blkdev_crash_blocks(bs);
	if ((uint64_t)crash_blks * bs > sizeof(sweet_crash_stage) ||
	    (uint64_t)crash_blks * bs > nb.part.max_xfer_bytes) {
		return;
	}
	uint64_t lba = nami_blk_crash_lba();
	int err = nb.ops->read_blocks(nb.ctx, lba, crash_blks, sweet_crash_stage);
	if (err == 0) {
		struct sweet_crash_header h;
		memcpy(&h, sweet_crash_stage, sizeof(h));
		if (memcmp(h.magic, "SWEETCR1", 8) == 0 && h.version == 1 &&
		    h.len <= NAMI_BLKDEV_CRASH_DATA_BYTES) {
			const uint8_t *txt = sweet_crash_stage + NAMI_BLKDEV_CRASH_HDR_BYTES;
			uint32_t calc = crc32(0, txt, h.len);
			if (calc == h.crc32) {
				sweet_crash_seq = h.seq;
				sweet_crash_prev_len = h.len;
				memcpy(sweet_crash_prev_text, txt, h.len);
				sweet_crash_prev_text[h.len] = '\0';
				h.reason[sizeof(h.reason) - 1] = '\0';
				h.uuid[sizeof(h.uuid) - 1] = '\0';
				char summary[256];
				snprintf(summary, sizeof(summary),
				    "ufs crash #%u (%s), %u bytes, uptime %llu.%03llu s, uuid %s",
				    h.seq, h.reason, h.len,
				    h.uptime_ns / NSEC_PER_SEC, (h.uptime_ns % NSEC_PER_SEC) / NSEC_PER_MSEC,
				    h.uuid);
				nami_log_set_lastlog(summary);
				printf("SWEET LASTLOG: %s\n", summary);
			} else {
				printf("SWEET LASTLOG: crash CRC mismatch (got 0x%x want 0x%x)\n",
				    calc, h.crc32);
			}
		}
	}
}

static int
sysctl_sweet_lastlog_text SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	if (sweet_crash_prev_len == 0) {
		return SYSCTL_OUT(req, "", 1);
	}
	return SYSCTL_OUT(req, sweet_crash_prev_text, sweet_crash_prev_len + 1);
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, lastlog_text, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_lastlog_text, "A",
    "1400 (SYS-01): previous boot's crash record text (up to 64 KiB)");

static int
sysctl_sweet_crash_flush SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = 0, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err == 0 && changed && val == 1) {
		nami_blk_crash_flush("manual");
	}
	return err;
}
SYSCTL_PROC(_nami_ufs, OID_AUTO, crash_flush, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_crash_flush, "I",
    "1400 (SYS-01): write 1 to flush last 64 KiB of klog to crash slot now");

static const struct nami_log_sink_ops blkdev_log_sink = {
	NAMI_OPS_INIT(NAMI_LOG_SINK_OPS_ABI_VERSION, struct nami_log_sink_ops),
	.kick        = nami_blk_log_kick,
	.crash_flush = nami_blk_crash_flush,
};

static void
nami_blk_log_start(void)
{
	uint32_t on = 1;
	thread_t thread;

	nami_log_register_sink(&blkdev_log_sink);
	PE_parse_boot_argn("sweetlog", &on, sizeof(on));
	uint64_t log_blks = nami_blkdev_log_tail_blocks(nb.part.block_size);
	if (!on || !nb.part.writable || nb.part.nblocks < 2u * log_blks) {
		return;
	}
	PE_parse_boot_argn("ufslogsecs", &sweet_log_secs, sizeof(sweet_log_secs));
	if (sweet_log_secs == 0 || sweet_log_secs > 60) {
		sweet_log_secs = SWEET_LOG_SECS;
	}
	nami_blk_crash_read_boot();
	nami_blk_prevlog_read();
	if (kernel_thread_start(nami_blk_log_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* --------------------------------------------------------------------------
 * Root device attachment (rd=namiroot0 and backwards-compatible rd=ufsroot0)
 * -------------------------------------------------------------------------- */

static int
nami_blkdev_attach_root(const char *rd_name)
{
	if (g_blkdev_slot_count == 0) {
		printf("NAMI BLKDEV: no block-storage backend registered for %s\n", rd_name);
		return ENOENT;
	}

	char want[64] = "userdata";
	if (!PE_parse_boot_argn("root_part", want, sizeof(want))) {
		PE_parse_boot_argn("ufsroot", want, sizeof(want));
	}
	uint32_t rw = 0;
	if (!PE_parse_boot_argn("blkdev_rw", &rw, sizeof(rw))) {
		PE_parse_boot_argn("ufsrw", &rw, sizeof(rw));
	}

	int last_err = ENOENT;
	bool any_probed = false;

	for (uint32_t i = 0; i < g_blkdev_slot_count; i++) {
		struct nami_blkdev_slot *s = &g_blkdev_slots[i];
		struct nami_blkdev_info info;
		memset(&info, 0, sizeof(info));

		int err = 0;
		if (s->ops->probe != NULL) {
			err = s->ops->probe(s->ctx, &info);
			if (err != 0) {
				if (err == ENODEV || err == ENXIO) {
					printf("NAMI BLKDEV: backend \"%s\" absent/not ready (%d), skipping\n",
					    s->ops->name, err);
				} else {
					printf("NAMI BLKDEV: backend \"%s\" probe failed (%d)\n",
					    s->ops->name, err);
					last_err = err;
				}
				continue;
			}
		} else if (s->has_initial_info) {
			info = s->initial_info;
		} else {
			continue;
		}

		if (!nami_blkdev_valid_block_size(info.block_size) ||
		    info.max_xfer_bytes < info.block_size) {
			printf("NAMI BLKDEV: backend \"%s\" reported invalid geometry (bs=%u max_xfer=%u)\n",
			    s->ops->name, info.block_size, info.max_xfer_bytes);
			last_err = EINVAL;
			continue;
		}
		any_probed = true;

		size_t scratch_sz = MAX((size_t)info.block_size, (size_t)16384u);
		scratch_sz = MIN(scratch_sz, (size_t)MAX(info.max_xfer_bytes, info.block_size));
		if (scratch_sz < MAX((size_t)info.block_size, (size_t)4096u)) {
			scratch_sz = MAX((size_t)info.block_size, (size_t)4096u);
		}
		uint8_t *scratch = kalloc_data(scratch_sz, Z_WAITOK);
		if (scratch == NULL) {
			return ENOMEM;
		}

		struct nami_blkdev_part part;
		err = nami_blkdev_discover_partition(s->ops, s->ctx, &info, want,
		    &part, scratch, scratch_sz);
		kfree_data(scratch, scratch_sz);
		if (err != 0) {
			printf("NAMI BLKDEV: backend \"%s\" partition \"%s\" lookup failed (%d)\n",
			    s->ops->name, want, err);
			last_err = err;
			continue;
		}

		uint8_t *rmw = kalloc_data(info.block_size, Z_WAITOK);
		if (rmw == NULL) {
			return ENOMEM;
		}

		int bmajor = bdevsw_add(-1, &nami_blkdev_bdevsw);
		if (bmajor < 0) {
			kfree_data(rmw, info.block_size);
			return ENXIO;
		}
		int cmajor = cdevsw_add_with_bdev(-1, &nami_blkdev_cdevsw, bmajor);
		if (cmajor < 0) {
			kfree_data(rmw, info.block_size);
			return ENXIO;
		}

		nb.ops = s->ops;
		nb.ctx = s->ctx;
		nb.info = info;
		nb.part = part;
		nb.part.secsize = DEV_BSIZE;
		nb.part.writable = (rw != 0) && ((info.flags & NAMI_BLKDEV_F_READONLY) == 0);
		nb.rmw_buf = rmw;
		nb.bmajor = bmajor;
		nb.cmajor = cmajor;
		nb.bdev = makedev(bmajor, 0);
		strlcpy(nb.part_name, want, sizeof(nb.part_name));

		devfs_make_node(nb.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "namiroot0");
		devfs_make_node(makedev(cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rnamiroot0");
		devfs_make_node(nb.bdev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "ufsroot0");
		devfs_make_node(makedev(cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rufsroot0");

		nb.ready = true;

		if (nb.ops->on_ready != NULL) {
			nb.ops->on_ready(nb.ctx, nb.part.first_block, nb.part.nblocks, nb.part.writable);
		}
		nami_blk_async_start();

		printf("NAMI BLKDEV: backend \"%s\" part \"%s\" (LUN %u): first block 0x%llx, "
		    "%llu MiB (%u B native, %u B logical), %s\n",
		    nb.ops->name, want, nb.info.lun,
		    (unsigned long long)nb.part.first_block,
		    (unsigned long long)((nb.part.nblocks * nb.part.block_size) >> 20),
		    nb.part.block_size, nb.part.secsize,
		    nb.part.writable ? "read-write" : "read-only");
		printf("SWEET UFS GUARD: mode %d, volume %llu of %llu blocks, tail %llu blocks\n",
		    nami_blkdev_guard, (unsigned long long)nb.part.vol_blocks,
		    (unsigned long long)nb.part.nblocks,
		    (unsigned long long)nami_blkdev_tail_blocks(nb.part.block_size));

		{
			if (!nami_board_prop_str("ab-backend", nb_ab_backend_raw, sizeof(nb_ab_backend_raw)) ||
			    nb_ab_backend_raw[0] == '\0') {
				strlcpy(nb_ab_backend_raw, "none", sizeof(nb_ab_backend_raw));
			}
			nb_ab_backend = nami_blkdev_parse_ab_backend(nb_ab_backend_raw);

			uint32_t sm = 1u;
			if (PE_parse_boot_argn("nami_slot_mark", &sm, sizeof(sm))) {
				nami_storage_slot_mark = (sm != 0) ? 1 : 0;
			}
			uint32_t delay_arg = 0;
			if (PE_parse_boot_argn("nami_slot_mark_delay", &delay_arg, sizeof(delay_arg)) &&
			    delay_arg >= 5u && delay_arg <= 600u) {
				nami_storage_slot_mark_delay_s = delay_arg;
			}
			if (nb_ab_backend != NAMI_AB_BACKEND_QCOM_GPT) {
				snprintf(nami_slot_auto_state, sizeof(nami_slot_auto_state),
				    "skipped:ab-backend(%s)", nb_ab_backend_raw);
				printf("NAMI GPT: A/B slot backend \"%s\" unsupported/disabled on this board; "
				    "slot inspection and marking disabled\n", nb_ab_backend_raw);
			} else {
				struct nami_gpt_slot_status st;
				int serr = nami_blkdev_run_slot_op(false, true, &st);
				char reason[48];
				bool is_ram = nami_blkdev_query_fdt_bootreason(reason, sizeof(reason));
				char info_line[512];
				nami_blkdev_format_slot_info(info_line, sizeof(info_line), &st, serr, reason, is_ram);
				printf("NAMI GPT: %s\n", info_line);

				thread_t slot_th;
				if (kernel_thread_start(nami_blk_slot_auto_thread, NULL, &slot_th) == KERN_SUCCESS) {
					thread_deallocate(slot_th);
				}
			}
		}

		nami_blk_log_start();
		nami_startup_run();
		return 0;
	}

	if (!any_probed) {
		printf("NAMI BLKDEV: no block-storage hardware probed for %s\n", rd_name);
		return ENOENT;
	}
	return last_err;
}

static int
nami_blkdev_open_root(const char *rd_name, dev_t *dev)
{
	if (!nb.ready) {
		int err = nami_blkdev_attach_root(rd_name);
		if (err != 0) {
			return err;
		}
	}
	*dev = nb.bdev;
	return 0;
}

static int
nami_blkdev_rootdev_nami(dev_t *dev)
{
	return nami_blkdev_open_root("namiroot0", dev);
}
NAMI_ROOTDEV_ENTRY("namiroot0", nami_blkdev_rootdev_nami);

static int
nami_blkdev_rootdev_ufs(dev_t *dev)
{
	return nami_blkdev_open_root("ufsroot0", dev);
}
NAMI_ROOTDEV_ENTRY("ufsroot0", nami_blkdev_rootdev_ufs);

#endif /* KERNEL */
#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
