/*
 * test_nami_blkdev.c — Standalone host unit test suite for core/nami_blkdev.{c,h} (SYS-20).
 *
 * Tests:
 *   1. Backend registration validation and capacity bounds.
 *   2. UEFI GPT discovery (4 KiB UFS-like and 512 B virtio-blk/eMMC-like disks,
 *      chunked GPT table reads, corrupt headers, empty GUIDs, non-ASCII names,
 *      raw/no-GPT mode).
 *   3. HFS+/HFSX and APFS NXSB volume-header size probing and overflow guards.
 *   4. Partition write-guard & hard partition-bounds safety (protected Android
 *      partitions before/after root ALWAYS refused even in guard mode 0; inner
 *      volume + reserved-tail + log/crash-slot boundaries in modes 0/1/2).
 *   5. 512 B <-> 4 KiB logical framing, read-modify-write preservation of
 *      adjacent sectors, aligned fast-path (no spurious reads), multi-chunk
 *      transfers, dynamic volume resize tracking, and zero corruption of
 *      protected Android canary regions.
 */
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_blkdev.h"

/* --------------------------------------------------------------------------
 * Mock block device backing store
 * -------------------------------------------------------------------------- */

struct mock_disk {
	uint8_t *data;
	uint64_t total_blocks;
	uint32_t block_size;
	uint32_t max_xfer_bytes;
	uint32_t read_calls;
	uint32_t write_calls;
	uint32_t gpt_write_calls;
	uint32_t flush_calls;
	uint64_t last_write_lba;
	uint32_t last_write_count;
	bool     fail_next_read;
	bool     fail_next_write;
	bool     power_cut_armed;
	uint32_t power_cut_after_gpt_writes; /* when armed: fail write N+1 */
	uint32_t corrupt_gpt_write_num;      /* 0 = off; N = flip 1 bit in written block N */
};

static struct mock_disk *
mock_disk_create(uint64_t total_blocks, uint32_t block_size, uint32_t max_xfer_bytes, uint8_t fill)
{
	struct mock_disk *d = (struct mock_disk *)calloc(1, sizeof(*d));
	assert(d != NULL);
	d->total_blocks = total_blocks;
	d->block_size = block_size;
	d->max_xfer_bytes = max_xfer_bytes;
	size_t bytes = (size_t)(total_blocks * block_size);
	d->data = (uint8_t *)malloc(bytes);
	assert(d->data != NULL);
	memset(d->data, fill, bytes);
	return d;
}

static void
mock_disk_destroy(struct mock_disk *d)
{
	free(d->data);
	free(d);
}

static int
mock_read_blocks(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
	struct mock_disk *d = (struct mock_disk *)ctx;
	d->read_calls++;
	if (d->fail_next_read) {
		d->fail_next_read = false;
		return EIO;
	}
	if (count == 0 || (uint64_t)count * d->block_size > d->max_xfer_bytes) {
		return EINVAL;
	}
	if (lba >= d->total_blocks || count > d->total_blocks - lba) {
		return EIO;
	}
	memcpy(buf, d->data + lba * d->block_size, (size_t)count * d->block_size);
	return 0;
}

static int
mock_write_blocks(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
	struct mock_disk *d = (struct mock_disk *)ctx;
	d->write_calls++;
	d->last_write_lba = lba;
	d->last_write_count = count;
	if (d->fail_next_write) {
		d->fail_next_write = false;
		return EIO;
	}
	if (count == 0 || (uint64_t)count * d->block_size > d->max_xfer_bytes) {
		return EINVAL;
	}
	if (lba >= d->total_blocks || count > d->total_blocks - lba) {
		return EIO;
	}
	memcpy(d->data + lba * d->block_size, buf, (size_t)count * d->block_size);
	return 0;
}

static int
mock_flush(void *ctx)
{
	struct mock_disk *d = (struct mock_disk *)ctx;
	d->flush_calls++;
	return 0;
}

static int
mock_write_gpt_block(void *ctx, uint64_t lba, const void *buf, uint32_t len)
{
	struct mock_disk *d = (struct mock_disk *)ctx;
	if (len != d->block_size || lba == 0 || lba >= d->total_blocks) {
		return EPERM;
	}
	if (d->power_cut_armed &&
	    d->gpt_write_calls >= d->power_cut_after_gpt_writes) {
		return EIO;
	}
	d->gpt_write_calls++;
	memcpy(d->data + lba * d->block_size, buf, len);
	if (d->corrupt_gpt_write_num != 0 &&
	    d->gpt_write_calls == d->corrupt_gpt_write_num) {
		d->data[lba * d->block_size + 48u] ^= 0x01u;
	}
	return 0;
}

static const struct nami_blkdev_ops mock_ops = {
	NAMI_OPS_INIT(NAMI_BLKDEV_OPS_ABI_VERSION, struct nami_blkdev_ops),
	.name            = "mock",
	.read_blocks     = mock_read_blocks,
	.write_blocks    = mock_write_blocks,
	.flush           = mock_flush,
	.write_gpt_block = mock_write_gpt_block,
};

/* --------------------------------------------------------------------------
 * GPT & volume header builders
 * -------------------------------------------------------------------------- */

static void
put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void
put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)v);
	put_le32(p + 4, (uint32_t)(v >> 32));
}

static void
put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void
write_gpt_header(struct mock_disk *d, uint64_t entry_lba, uint32_t nent, uint32_t esz)
{
	uint8_t *h = d->data + 1u * d->block_size;
	memset(h, 0, d->block_size);
	memcpy(h, "EFI PART", 8);
	put_le32(h + 8, 0x00010000u);        /* revision 1.0 */
	put_le32(h + 12, 92u);               /* header size */
	put_le64(h + 24, 1u);                /* my LBA */
	put_le64(h + 40, entry_lba + ((uint64_t)nent * esz + d->block_size - 1u) / d->block_size);
	put_le64(h + 48, d->total_blocks - 2u);
	put_le64(h + 72, entry_lba);
	put_le32(h + 80, nent);
	put_le32(h + 84, esz);
}

static void
write_gpt_entry(struct mock_disk *d, uint64_t entry_lba, uint32_t idx, uint32_t esz,
    const char *name, uint64_t first, uint64_t last, bool zero_guid)
{
	uint8_t *e = d->data + entry_lba * d->block_size + (size_t)idx * esz;
	memset(e, 0, esz);
	if (!zero_guid) {
		e[0] = 0xAF;
		e[1] = 0x3D;
		e[15] = 0x01;
	}
	e[16] = (uint8_t)(idx + 1u); /* unique GUID */
	put_le64(e + 32, first);
	put_le64(e + 40, last);
	for (size_t i = 0; name[i] != '\0' && i < 36u; i++) {
		e[56u + 2u * i] = (uint8_t)name[i];
		e[57u + 2u * i] = 0;
	}
}

static void
write_apfs_nxsb(uint8_t *blk0, uint32_t block_size, uint64_t total_blocks)
{
	memset(blk0, 0, 4096u);
	blk0[32] = 'N';
	blk0[33] = 'X';
	blk0[34] = 'S';
	blk0[35] = 'B';
	put_le32(blk0 + 36, block_size);
	put_le64(blk0 + 40, total_blocks);
}

static void
write_hfs_header(uint8_t *blk0, uint32_t block_size, uint32_t total_blocks, bool hfsx)
{
	memset(blk0, 0, 4096u);
	uint8_t *h = blk0 + 1024u;
	h[0] = 'H';
	h[1] = hfsx ? 'X' : '+';
	put_be32(h + 40, block_size);
	put_be32(h + 44, total_blocks);
}

/* --------------------------------------------------------------------------
 * Test cases
 * -------------------------------------------------------------------------- */

static void
test_registration(void)
{
	nami_blkdev_reset_for_test();
	assert(nami_blkdev_registered_count() == 0);

	/* Invalid inputs rejected */
	assert(nami_blkdev_register(NULL, NULL, NULL) == EINVAL);
	struct nami_blkdev_ops bad_ops = mock_ops;
	bad_ops.name = NULL;
	assert(nami_blkdev_register(&bad_ops, NULL, NULL) == EINVAL);

	/* probe == NULL requires valid initial_info */
	assert(nami_blkdev_register(&mock_ops, NULL, NULL) == EINVAL);
	struct nami_blkdev_info bad_info = { .block_size = 3000, .max_xfer_bytes = 4096 };
	assert(nami_blkdev_register(&mock_ops, NULL, &bad_info) == EINVAL);
	struct nami_blkdev_info good_info = { .block_size = 4096, .max_xfer_bytes = 65536 };

	for (uint32_t i = 0; i < NAMI_BLKDEV_MAX_BACKENDS; i++) {
		assert(nami_blkdev_register(&mock_ops, NULL, &good_info) == 0);
		assert(nami_blkdev_registered_count() == i + 1u);
	}
	assert(nami_blkdev_register(&mock_ops, NULL, &good_info) == ENOSPC);
	nami_blkdev_reset_for_test();
	printf("  [PASS] registration validation & capacity\n");
}

static void
test_volume_probe(void)
{
	uint8_t blk[4096];

	/* APFS 4 KiB blocks on 4 KiB device */
	write_apfs_nxsb(blk, 4096u, 500000u);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 500000u);
	/* Same APFS container on 512 B native device => 8x native blocks */
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 512u) == 500000u * 8u);

	/* HFS+ and HFSX */
	write_hfs_header(blk, 4096u, 123456u, false);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 123456u);
	write_hfs_header(blk, 8192u, 1000u, true);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 2000u);

	/* Invalid / overflow rejected */
	write_apfs_nxsb(blk, 3000u, 100u);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 0);
	write_apfs_nxsb(blk, 4096u, 0u);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 0);
	write_apfs_nxsb(blk, 4096u, UINT64_MAX);
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 0);
	memset(blk, 0, sizeof(blk));
	assert(nami_blkdev_probe_volume_blocks(blk, sizeof(blk), 4096u) == 0);
	printf("  [PASS] APFS & HFS+/HFSX volume header probing\n");
}

static void
test_gpt_discovery_4k_and_512(void)
{
	/* 4 KiB native block disk (UFS-like), small 4 KiB scratch to force chunked GPT reading */
	struct mock_disk *d = mock_disk_create(4096u, 4096u, 16u * 4096u, 0xA5);
	write_gpt_header(d, 2u, 128u, 128u);
	write_gpt_entry(d, 2u, 0u, 128u, "boot_a", 16u, 99u, false);
	/* Stale deleted entry with matching name "ios27" but all-zero Type GUID: MUST be skipped */
	write_gpt_entry(d, 2u, 1u, 128u, "ios27", 100u, 150u, true);
	/* Non-ASCII name entry in block 2 (index 33, second 4 KiB GPT block!) */
	write_gpt_entry(d, 2u, 33u, 128u, "ios27", 200u, 250u, false);
	/* Corrupt char 5 to non-ASCII 0x0100: must not match "ios27" */
	d->data[2u * 4096u + 33u * 128u + 56u + 2u * 5u] = 0x00;
	d->data[2u * 4096u + 33u * 128u + 57u + 2u * 5u] = 0x01;
	/* Real ios27 entry in 3rd 4 KiB GPT block (index 65) */
	write_gpt_entry(d, 2u, 65u, 128u, "ios27", 500u, 3499u, false);
	write_gpt_entry(d, 2u, 66u, 128u, "userdata", 3500u, 4000u, false);
	write_apfs_nxsb(d->data + 500u * 4096u, 4096u, 1500u);

	struct nami_blkdev_info info = {
		.block_size = 4096u,
		.max_xfer_bytes = 16u * 4096u,
		.total_blocks = d->total_blocks,
	};
	struct nami_blkdev_part part;
	uint8_t tiny_scratch[4096]; /* Forces 1-block chunked GPT reading across 4 blocks! */

	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "ios27", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == 0);
	assert(part.first_block == 500u);
	assert(part.nblocks == 3000u);
	assert(part.vol_blocks == 1500u);
	assert(part.writable == false); /* Always read-only until caller enables */

	/* Missing partition returns ENOENT */
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "nonexistent", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == ENOENT);

	/* Partition exceeding total_blocks rejected */
	write_gpt_entry(d, 2u, 67u, 128u, "overflow_part", 4000u, 5000u, false);
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "overflow_part", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == ENXIO);

	/* Corrupt GPT header rejected */
	d->data[1u * 4096u] = 'X';
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "ios27", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == ENXIO);

	/* Raw / NO_GPT mode */
	info.flags = NAMI_BLKDEV_F_NO_GPT;
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "ios27", &part,
	    tiny_scratch, sizeof(tiny_scratch)) == 0);
	assert(part.first_block == 0u && part.nblocks == d->total_blocks);
	mock_disk_destroy(d);

	/* 512 B native block disk (virtio-blk / eMMC style) */
	struct mock_disk *d512 = mock_disk_create(20000u, 512u, 8192u, 0x5A);
	write_gpt_header(d512, 2u, 128u, 128u);
	write_gpt_entry(d512, 2u, 10u, 128u, "ios27", 1000u, 18999u, false);
	write_apfs_nxsb(d512->data + 1000u * 512u, 4096u, 500u); /* 500 * 4KiB = 4000 * 512B */
	struct nami_blkdev_info info512 = {
		.block_size = 512u,
		.max_xfer_bytes = 8192u,
		.total_blocks = d512->total_blocks,
	};
	uint8_t scratch4k[4096];
	assert(nami_blkdev_discover_partition(&mock_ops, d512, &info512, "ios27", &part,
	    scratch4k, sizeof(scratch4k)) == 0);
	assert(part.first_block == 1000u);
	assert(part.nblocks == 18000u);
	assert(part.vol_blocks == 4000u);
	mock_disk_destroy(d512);

	/* Crafted GPT header overflow check (nent * esz wraps 32-bit) */
	uint8_t bad_hdr[4096];
	memset(bad_hdr, 0, sizeof(bad_hdr));
	memcpy(bad_hdr, "EFI PART", 8);
	put_le32(bad_hdr + 12, 92u);
	put_le64(bad_hdr + 72, 2u);
	put_le32(bad_hdr + 80, 0x02000001u); /* 0x02000001 * 128 wraps 32-bit to 128! */
	put_le32(bad_hdr + 84, 128u);
	struct nami_gpt_header_info gpt_info;
	assert(nami_blkdev_parse_gpt_header(bad_hdr, 4096u, &gpt_info) == ENXIO);

	printf("  [PASS] GPT discovery (4 KiB + 512 B + chunked + corrupt/overflow)\n");
}

static void
test_write_guard_safety(void)
{
	/*
	 * Simulate Pixel 5 UFS partition layout:
	 *   LBA 0..499:     MBR, GPT, Android partitions (boot_a, xbl, abl, modem, ...)
	 *   LBA 500..3499:  ios27 partition (nblocks = 3000, vol_blocks = 1500)
	 *     rel 0..1499:      APFS volume (allowed for FS)
	 *     rel 1500..1846:   unallocated partition space beyond APFS volume (guard blocks FS)
	 *     rel 1847..1957:   reserved shim rescue + scratch (1153 tail = nblocks - 1153 = 1847)
	 *     rel 1958..1974:   17-block SWEETCR1 crash slot (nblocks - 1025 - 17 = 1958)
	 *     rel 1975..2999:   1025-block SWEETLOG ring (nblocks - 1025 = 1975)
	 *   LBA 3500..4095: Android partitions after ios27 + backup GPT
	 */
	assert(nami_blkdev_tail_blocks(4096u) == 1153u);
	assert(nami_blkdev_log_tail_blocks(4096u) == 1025u);
	assert(nami_blkdev_crash_blocks(4096u) == 17u);

	struct nami_blkdev_part part = {
		.first_block = 500u,
		.nblocks = 3000u,
		.vol_blocks = 1500u,
		.block_size = 4096u,
		.max_xfer_bytes = 256u * 4096u,
		.secsize = 512u,
		.writable = false,
	};
	uint32_t hits = 0;
	bool viol = false;
	uint64_t lo = 0, hi = 0;

	/* 1. Read-only partition refuses ALL writes even in mode 0 */
	assert(nami_blkdev_check_write(&part, 500u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_OFF, &hits, &viol, &lo, &hi) == EPERM);
	assert(nami_blkdev_check_write(&part, 500u + 2999u, 1u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_OFF, &hits, &viol, &lo, &hi) == EPERM);

	part.writable = true;

	/* 2. Hard partition bounds ALWAYS refuse protected Android partitions, EVEN IN GUARD MODE 0! */
	int modes[3] = { NAMI_BLKDEV_GUARD_OFF, NAMI_BLKDEV_GUARD_LOG, NAMI_BLKDEV_GUARD_ENFORCE };
	for (int m = 0; m < 3; m++) {
		int gm = modes[m];
		/* MBR / GPT / pre-partition Android partitions */
		assert(nami_blkdev_check_write(&part, 0u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 1u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 499u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 499u, 2u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		/* Post-partition Android partitions & boundary crossing */
		assert(nami_blkdev_check_write(&part, 3500u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 3499u, 2u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 3500u, 1u, NAMI_BLKDEV_W_LOG, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 3499u, 2u, NAMI_BLKDEV_W_LOG, gm, &hits, &viol, NULL, NULL) == EPERM);
		/* Zero count & integer wraparound */
		assert(nami_blkdev_check_write(&part, 500u, 0u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, UINT64_MAX, 1u, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EPERM);
		assert(nami_blkdev_check_write(&part, 500u, UINT32_MAX, NAMI_BLKDEV_W_FS, gm, &hits, &viol, NULL, NULL) == EINVAL);
	}
	assert(hits == 0); /* Out-of-partition refusals are hard errors, not inner-guard hits */

	/* 3. Valid FS writes inside volume [0, 1500) */
	assert(nami_blkdev_check_write(&part, 500u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol && lo == 0u && hi == 1500u);
	assert(nami_blkdev_check_write(&part, 500u + 1499u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol);

	/* 4. FS write crossing volume end (rel 1499, count 2 -> end 1501 > 1500) */
	assert(nami_blkdev_check_write(&part, 500u + 1499u, 2u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == EPERM);
	assert(viol && hits == 1u);

	/* Log-only mode (1) logs violation and increments hits, returns 0 */
	assert(nami_blkdev_check_write(&part, 500u + 1500u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_LOG, &hits, &viol, &lo, &hi) == 0);
	assert(viol && hits == 2u);

	/* Off mode (0) allows inner partition write with no violation */
	assert(nami_blkdev_check_write(&part, 500u + 1500u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_OFF, &hits, &viol, &lo, &hi) == 0);
	assert(!viol && hits == 2u);

	/* 5. FS write into reserved tail even when vol_blocks == 0 (unknown volume size) */
	struct nami_blkdev_part part_novol = part;
	part_novol.vol_blocks = 0;
	/* Last allowed FS block = 3000 - 1153 - 1 = 1846 */
	assert(nami_blkdev_check_write(&part_novol, 500u + 1846u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol && hi == 1847u);
	/* First reserved tail block = 1847 -> REFUSED */
	assert(nami_blkdev_check_write(&part_novol, 500u + 1847u, 1u, NAMI_BLKDEV_W_FS,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == EPERM);
	assert(viol && hits == 3u);

	/* 6. LOG writer: allowed ONLY in [1958, 3000) (crash slot + SWEETLOG) */
	assert(nami_blkdev_check_write(&part, 500u + 1958u, 17u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol && lo == 1958u && hi == 3000u);
	assert(nami_blkdev_check_write(&part, 500u + 1975u, 256u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == 0);
	assert(!viol);
	/* LOG writer 1 block below crash slot (1957) -> REFUSED */
	assert(nami_blkdev_check_write(&part, 500u + 1957u, 1u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == EPERM);
	assert(viol && hits == 4u);
	/* LOG writer touching block 0 (filesystem) -> REFUSED */
	assert(nami_blkdev_check_write(&part, 500u, 1u, NAMI_BLKDEV_W_LOG,
	    NAMI_BLKDEV_GUARD_ENFORCE, &hits, &viol, &lo, &hi) == EPERM);
	assert(viol && hits == 5u);

	printf("  [PASS] write-guard & hard partition-bounds safety\n");
}

static void
test_framing_rmw_and_canaries(void)
{
	/*
	 * 4 KiB native blocks, 512 B logical sectors.
	 * Android canary bytes (0xC3) fill [0..500) and [3500..4096) blocks.
	 */
	const uint64_t part_first = 500u;
	const uint64_t part_nblocks = 3000u;
	struct mock_disk *d = mock_disk_create(4096u, 4096u, 4u * 4096u, 0xC3);
	write_gpt_header(d, 2u, 128u, 128u);
	write_gpt_entry(d, 2u, 0u, 128u, "ios27", part_first, part_first + part_nblocks - 1u, false);

	/* Fill partition with deterministic byte pattern, plus APFS NXSB at block 0 */
	for (uint64_t b = 0; b < part_nblocks; b++) {
		memset(d->data + (part_first + b) * 4096u, (int)(b & 0x7fu), 4096u);
	}
	write_apfs_nxsb(d->data + part_first * 4096u, 4096u, 1500u);

	/* Save snapshot of protected regions before & after partition */
	size_t pre_bytes = (size_t)(part_first * 4096u);
	size_t post_off  = (size_t)((part_first + part_nblocks) * 4096u);
	size_t post_bytes = (size_t)((d->total_blocks - (part_first + part_nblocks)) * 4096u);
	uint8_t *pre_snap = (uint8_t *)malloc(pre_bytes);
	uint8_t *post_snap = (uint8_t *)malloc(post_bytes);
	assert(pre_snap != NULL && post_snap != NULL);
	memcpy(pre_snap, d->data, pre_bytes);
	memcpy(post_snap, d->data + post_off, post_bytes);

	struct nami_blkdev_info info = {
		.block_size = 4096u,
		.max_xfer_bytes = 4u * 4096u, /* 16 KiB max xfer to force multi-chunk splits */
		.total_blocks = d->total_blocks,
	};
	struct nami_blkdev_part part;
	uint8_t scratch[4096];
	assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "ios27", &part,
	    scratch, sizeof(scratch)) == 0);
	part.writable = true;

	uint32_t hits = 0, done = 0;

	/* 1. Unaligned 512 B write inside block 10 at offset +1536 */
	uint8_t w512[512], r4k[4096];
	memset(w512, 0xEE, sizeof(w512));
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    10u * 4096u + 1536u, 512u, w512, false, scratch, &done) == 0);
	assert(done == 512u);

	/* Read full block 10 and confirm surrounding bytes were preserved intact */
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    10u * 4096u, 4096u, r4k, true, scratch, &done) == 0);
	assert(done == 4096u);
	for (size_t i = 0; i < 4096u; i++) {
		uint8_t expected = (i >= 1536u && i < 2048u) ? 0xEE : 10u;
		assert(r4k[i] == expected);
	}

	/* 2. Cross-block unaligned transfer: head (3584 B) + 6 aligned blocks (24 KiB, split across 16 KiB max_xfer) + tail (1024 B) */
	const uint32_t span_off = 20u * 4096u + 512u;
	const uint32_t span_len = 3584u + 6u * 4096u + 1024u;
	uint8_t *wspan = (uint8_t *)malloc(span_len);
	uint8_t *rspan = (uint8_t *)malloc(span_len);
	assert(wspan != NULL && rspan != NULL);
	for (uint32_t i = 0; i < span_len; i++) {
		wspan[i] = (uint8_t)((i * 31u + 7u) & 0xffu);
	}
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    span_off, span_len, wspan, false, scratch, &done) == 0);
	assert(done == span_len);

	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    span_off, span_len, rspan, true, scratch, &done) == 0);
	assert(done == span_len);
	assert(memcmp(wspan, rspan, span_len) == 0);

	/* Check unaligned head prefix (first 512 B of block 20) and tail suffix (last 3072 B of block 27) untouched */
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    20u * 4096u, 512u, r4k, true, scratch, &done) == 0);
	for (size_t i = 0; i < 512u; i++) {
		assert(r4k[i] == 20u);
	}
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    27u * 4096u + 1024u, 3072u, r4k, true, scratch, &done) == 0);
	for (size_t i = 0; i < 3072u; i++) {
		assert(r4k[i] == 27u);
	}
	free(wspan);
	free(rspan);

	/* 3. Aligned multi-block write performs ZERO extra read_blocks calls */
	uint8_t w24k[6u * 4096u];
	memset(w24k, 0x77, sizeof(w24k));
	uint32_t reads_before = d->read_calls;
	uint32_t writes_before = d->write_calls;
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    100u * 4096u, sizeof(w24k), w24k, false, scratch, &done) == 0);
	assert(done == sizeof(w24k));
	assert(d->read_calls == reads_before);        /* Zero RMW reads on aligned path */
	assert(d->write_calls == writes_before + 2u); /* 4 blocks + 2 blocks (max_xfer = 4 blocks) */

	/* 4. Guard enforcement refuses unaligned write into reserved/beyond-vol region BEFORE touching disk */
	uint8_t before_byte = d->data[(part_first + 1600u) * 4096u + 512u];
	uint32_t w_before = d->write_calls;
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    1600u * 4096u + 512u, 512u, w512, false, scratch, &done) == EPERM);
	assert(done == 0);
	assert(hits == 1u);
	assert(d->write_calls == w_before);
	assert(d->data[(part_first + 1600u) * 4096u + 512u] == before_byte);

	/* 5. Block-0 APFS resize write dynamically updates part.vol_blocks */
	uint8_t new_nxsb[4096];
	write_apfs_nxsb(new_nxsb, 4096u, 1700u);
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    0u, 4096u, new_nxsb, false, scratch, &done) == 0);
	assert(part.vol_blocks == 1700u);
	/* Now block 1600 is inside the grown volume and succeeds! */
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_ENFORCE, &hits, NULL,
	    1600u * 4096u + 512u, 512u, w512, false, scratch, &done) == 0);
	assert(done == 512u);

	/* 6. Out-of-partition offset refused cleanly */
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_OFF, &hits, NULL,
	    part_nblocks * 4096u, 512u, w512, false, scratch, &done) == EINVAL);
	assert(nami_blkdev_xfer_core(&mock_ops, d, &part, NAMI_BLKDEV_GUARD_OFF, &hits, NULL,
	    part_nblocks * 4096u - 512u, 1024u, w512, false, scratch, &done) == EINVAL);

	/* 7. Protected Android canary regions before & after ios27 are 100% byte-identical */
	assert(memcmp(d->data, pre_snap, pre_bytes) == 0);
	assert(memcmp(d->data + post_off, post_snap, post_bytes) == 0);

	free(pre_snap);
	free(post_snap);
	mock_disk_destroy(d);
	printf("  [PASS] 512 B <-> 4 KiB framing, RMW, fast-path, resize & canary integrity\n");
}

/* --------------------------------------------------------------------------
 * KRN-22: Full Primary + Backup GPT builder, standalone validator, & tests
 * -------------------------------------------------------------------------- */

static uint32_t
test_hdr_crc(const uint8_t *hdr, uint32_t hsz)
{
	uint8_t tmp[512];
	assert(hsz <= sizeof(tmp));
	memcpy(tmp, hdr, hsz);
	memset(tmp + 16, 0, 4);
	return nami_blkdev_crc32(0u, tmp, hsz);
}

static void
build_dual_gpt_disk(struct mock_disk *d, uint32_t nent, uint32_t boot_a_idx, uint64_t boot_a_attrs,
    uint32_t boot_b_idx, uint64_t boot_b_attrs, bool abl_bak_ent_lba_quirk)
{
	const uint32_t bs = d->block_size;
	const uint32_t esz = 128u;
	const uint32_t ent_blocks = (nent * esz + bs - 1u) / bs;
	const uint64_t pri_ent_lba = 2u;
	const uint64_t first_usable = pri_ent_lba + ent_blocks;
	const uint64_t bak_hdr_lba = d->total_blocks - 1u;
	const uint64_t bak_ent_lba = bak_hdr_lba - ent_blocks;
	const uint64_t last_usable = bak_ent_lba - 1u;

	memset(d->data + pri_ent_lba * bs, 0, (size_t)ent_blocks * bs);
	if (boot_a_idx != UINT32_MAX) {
		write_gpt_entry(d, pri_ent_lba, boot_a_idx, esz, "boot_a", first_usable, first_usable + 15u, false);
		put_le64(d->data + pri_ent_lba * bs + (size_t)boot_a_idx * esz + 48u, boot_a_attrs);
	}
	if (boot_b_idx != UINT32_MAX) {
		write_gpt_entry(d, pri_ent_lba, boot_b_idx, esz, "boot_b", first_usable + 16u, first_usable + 31u, false);
		put_le64(d->data + pri_ent_lba * bs + (size_t)boot_b_idx * esz + 48u, boot_b_attrs);
	}
	/* Also place userdata after boot_b so ordinary root-partition guards can be verified */
	uint32_t ud_idx = (nent > 18u) ? 18u : (nent - 1u);
	if (ud_idx != boot_a_idx && ud_idx != boot_b_idx) {
		write_gpt_entry(d, pri_ent_lba, ud_idx, esz, "userdata", first_usable + 64u, last_usable, false);
	}

	/* Mirror entry array to physical backup location */
	memcpy(d->data + bak_ent_lba * bs, d->data + pri_ent_lba * bs, (size_t)ent_blocks * bs);
	uint32_t ecrc = nami_blkdev_crc32(0u, d->data + pri_ent_lba * bs, (size_t)nent * esz);

	/* Primary GPT header at LBA 1 */
	uint8_t *ph = d->data + 1u * bs;
	memset(ph, 0, bs);
	memcpy(ph, "EFI PART", 8);
	put_le32(ph + 8, 0x00010000u);
	put_le32(ph + 12, 92u);
	put_le64(ph + 24, 1u);
	put_le64(ph + 32, bak_hdr_lba);
	put_le64(ph + 40, first_usable);
	put_le64(ph + 48, last_usable);
	for (unsigned i = 0; i < 16u; i++) {
		ph[56u + i] = (uint8_t)(0x40u + i);
	}
	put_le64(ph + 72, pri_ent_lba);
	put_le32(ph + 80, nent);
	put_le32(ph + 84, esz);
	put_le32(ph + 88, ecrc);
	put_le32(ph + 16, test_hdr_crc(ph, 92u));

	/* Backup GPT header at last LBA */
	uint8_t *bh = d->data + bak_hdr_lba * bs;
	memset(bh, 0, bs);
	memcpy(bh, "EFI PART", 8);
	put_le32(bh + 8, 0x00010000u);
	put_le32(bh + 12, 92u);
	put_le64(bh + 24, bak_hdr_lba);
	put_le64(bh + 32, 1u);
	put_le64(bh + 40, first_usable);
	put_le64(bh + 48, last_usable);
	memcpy(bh + 56u, ph + 56u, 16u);
	put_le64(bh + 72, abl_bak_ent_lba_quirk ? pri_ent_lba : bak_ent_lba);
	put_le32(bh + 80, nent);
	put_le32(bh + 84, esz);
	put_le32(bh + 88, ecrc);
	put_le32(bh + 16, test_hdr_crc(bh, 92u));
}

/* Independent single-copy GPT validator (returns true iff that copy is self-consistent). */
static bool
single_gpt_copy_valid(const struct mock_disk *d, bool is_backup, uint64_t *boot_a_attrs_out)
{
	const uint32_t bs = d->block_size;
	uint64_t hdr_lba = is_backup ? (d->total_blocks - 1u) : 1u;
	const uint8_t *h = d->data + hdr_lba * bs;
	if (memcmp(h, "EFI PART", 8) != 0) {
		return false;
	}
	uint32_t hsz = (uint32_t)h[12] | ((uint32_t)h[13] << 8) | ((uint32_t)h[14] << 16) | ((uint32_t)h[15] << 24);
	uint32_t hcrc = (uint32_t)h[16] | ((uint32_t)h[17] << 8) | ((uint32_t)h[18] << 16) | ((uint32_t)h[19] << 24);
	if (hsz < 92u || hsz > bs || test_hdr_crc(h, hsz) != hcrc) {
		return false;
	}
	uint32_t nent = (uint32_t)h[80] | ((uint32_t)h[81] << 8) | ((uint32_t)h[82] << 16) | ((uint32_t)h[83] << 24);
	uint32_t esz  = (uint32_t)h[84] | ((uint32_t)h[85] << 8) | ((uint32_t)h[86] << 16) | ((uint32_t)h[87] << 24);
	uint32_t ecrc = (uint32_t)h[88] | ((uint32_t)h[89] << 8) | ((uint32_t)h[90] << 16) | ((uint32_t)h[91] << 24);
	uint32_t ent_blocks = (nent * esz + bs - 1u) / bs;
	uint64_t ent_lba = is_backup ? (hdr_lba - ent_blocks) : 2u;
	uint32_t calc = nami_blkdev_crc32(0u, d->data + ent_lba * bs, (size_t)nent * esz);
	if (calc != ecrc) {
		return false;
	}
	if (boot_a_attrs_out != NULL) {
		const uint8_t *e = d->data + ent_lba * bs + 5u * esz;
		uint64_t a = 0;
		for (int i = 7; i >= 0; i--) {
			a = (a << 8) | e[48 + i];
		}
		*boot_a_attrs_out = a;
	}
	return true;
}

static void
test_krn22_gpt_slot_mark_and_powercut(void)
{
	/*
	 * 1. Pixel 5 exact 4 KiB layout (nent=32, esz=128, boot_a=idx 5, boot_b=idx 6),
	 *    tested in BOTH standard UEFI backup ent_lba AND Pixel 5 ABL quirk (bak ent_lba==2).
	 */
	const uint64_t boot_a_init = 0x000f000000000000ULL; /* prio=3 active=1 tries=1 succ=0 unb=0 */
	const uint64_t boot_b_init = 0x00c2000000000000ULL; /* prio=2 active=0 tries=0 succ=1 unb=1 */
	const uint64_t boot_a_want = 0x005f000000000000ULL; /* prio=3 active=1 tries=3 succ=1 unb=0 */

	for (int quirk = 0; quirk < 2; quirk++) {
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_b_init, quirk == 1);

		size_t disk_bytes = (size_t)(d->total_blocks * d->block_size);
		uint8_t *before = (uint8_t *)malloc(disk_bytes);
		assert(before != NULL);
		memcpy(before, d->data, disk_bytes);

		struct nami_blkdev_info info = {
			.block_size = 4096u,
			.max_xfer_bytes = 16u * 4096u,
			.total_blocks = d->total_blocks,
		};
		uint8_t scratch[4u * 4096u];
		struct nami_gpt_slot_status st;

		/* Read-only inspect */
		assert(nami_blkdev_inspect_boot_slots(&mock_ops, d, &info, &st, scratch, sizeof(scratch)) == 0);
		assert(st.pri_valid && st.bak_valid && st.tables_match);
		assert(st.has_boot_a && st.has_boot_b);
		assert(st.active_slot == 'a' && st.active_count == 1u);
		assert(st.boot_a_attrs == boot_a_init && st.boot_b_attrs == boot_b_init);
		assert(d->gpt_write_calls == 0 && d->write_calls == 0);

		/* Dry-run performs ZERO writes */
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, true, &st, scratch, sizeof(scratch)) == 0);
		assert(st.dry_run && !st.wrote_backup && !st.wrote_primary && !st.already_marked);
		assert(st.old_attrs == boot_a_init && st.new_attrs == boot_a_want);
		assert(d->gpt_write_calls == 0 && memcmp(d->data, before, disk_bytes) == 0);

		/* Real mark updates Backup GPT then Primary GPT */
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) == 0);
		assert(!st.dry_run && st.wrote_backup && st.wrote_primary && !st.already_marked);
		assert(d->gpt_write_calls == 4u && d->write_calls == 0);
		assert(d->flush_calls >= 4u);

		/* Re-inspect after mark: both copies valid & identical, boot_a marked, boot_b unchanged */
		struct nami_gpt_slot_status st2;
		assert(nami_blkdev_inspect_boot_slots(&mock_ops, d, &info, &st2, scratch, sizeof(scratch)) == 0);
		assert(st2.boot_a_attrs == boot_a_want && st2.boot_b_attrs == boot_b_init);
		assert(st2.bak_hdr_ent_lba_raw == (quirk ? 2u : (d->total_blocks - 2u)));

		/* Verify ONLY the exact allowed bytes changed across the entire disk image! */
		size_t diff_bytes = 0;
		for (size_t off = 0; off < disk_bytes; off++) {
			if (d->data[off] == before[off]) {
				continue;
			}
			diff_bytes++;
			uint64_t lba = off / 4096u;
			uint32_t in_blk = (uint32_t)(off % 4096u);
			bool ok_pri_hdr = (lba == 1u) && ((in_blk >= 16u && in_blk < 20u) || (in_blk >= 88u && in_blk < 92u));
			bool ok_bak_hdr = (lba == d->total_blocks - 1u) && ((in_blk >= 16u && in_blk < 20u) || (in_blk >= 88u && in_blk < 92u));
			bool ok_pri_ent = (lba == 2u) && (in_blk >= 5u * 128u + 48u && in_blk < 5u * 128u + 56u);
			bool ok_bak_ent = (lba == d->total_blocks - 2u) && (in_blk >= 5u * 128u + 48u && in_blk < 5u * 128u + 56u);
			assert(ok_pri_hdr || ok_bak_hdr || ok_pri_ent || ok_bak_ent);
		}
		assert(diff_bytes > 0);

		/* Second mark is an idempotent no-op with ZERO writes */
		uint32_t gw_before = d->gpt_write_calls;
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st2, scratch, sizeof(scratch)) == 0);
		assert(st2.already_marked && !st2.wrote_backup && !st2.wrote_primary);
		assert(d->gpt_write_calls == gw_before);

		/* Ordinary root-partition write guard STILL refuses EVERY block outside userdata! */
		struct nami_blkdev_part ud_part;
		assert(nami_blkdev_discover_partition(&mock_ops, d, &info, "userdata", &ud_part, scratch, sizeof(scratch)) == 0);
		ud_part.writable = true;
		uint32_t hits = 0;
		for (int gm = 0; gm <= 2; gm++) {
			assert(nami_blkdev_check_write(&ud_part, 0u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, NULL, NULL, NULL) == EPERM);
			assert(nami_blkdev_check_write(&ud_part, 1u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, NULL, NULL, NULL) == EPERM);
			assert(nami_blkdev_check_write(&ud_part, 2u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, NULL, NULL, NULL) == EPERM);
			assert(nami_blkdev_check_write(&ud_part, ud_part.first_block - 1u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, NULL, NULL, NULL) == EPERM);
			assert(nami_blkdev_check_write(&ud_part, d->total_blocks - 2u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, NULL, NULL, NULL) == EPERM);
			assert(nami_blkdev_check_write(&ud_part, d->total_blocks - 1u, 1u, NAMI_BLKDEV_W_FS, gm, &hits, NULL, NULL, NULL) == EPERM);
		}

		free(before);
		mock_disk_destroy(d);
	}

	/*
	 * 2. Simulated power-cut after EVERY single block write (k = 1, 2, 3, 4),
	 *    verifying at least one complete GPT copy ALWAYS survives valid!
	 */
	for (uint32_t cut = 0; cut <= 4u; cut++) {
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_b_init, true);
		if (cut < 4u) {
			d->power_cut_armed = true;
			d->power_cut_after_gpt_writes = cut;
		}
		struct nami_blkdev_info info = {
			.block_size = 4096u,
			.max_xfer_bytes = 16u * 4096u,
			.total_blocks = d->total_blocks,
		};
		uint8_t scratch[4u * 4096u];
		struct nami_gpt_slot_status st;
		int rc = nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch));
		if (cut == 4u) {
			assert(rc == 0);
		} else {
			assert(rc != 0);
		}
		uint64_t pri_a = 0, bak_a = 0;
		bool pri_ok = single_gpt_copy_valid(d, false, &pri_a);
		bool bak_ok = single_gpt_copy_valid(d, true, &bak_a);
		/* Invariant: at least ONE complete GPT copy is ALWAYS valid! */
		assert(pri_ok || bak_ok);
		if (cut == 0u) {
			assert(pri_ok && bak_ok && pri_a == boot_a_init && bak_a == boot_a_init);
		} else if (cut == 1u) {
			assert(pri_ok && pri_a == boot_a_init && !bak_ok);
		} else if (cut == 2u) {
			assert(pri_ok && pri_a == boot_a_init && bak_ok && bak_a == boot_a_want);
		} else if (cut == 3u) {
			assert(!pri_ok && bak_ok && bak_a == boot_a_want);
		} else {
			assert(pri_ok && pri_a == boot_a_want && bak_ok && bak_a == boot_a_want);
		}
		mock_disk_destroy(d);
	}

	/*
	 * 3. Read-back corruption on Copy 1 (Backup GPT) MUST abort before touching Primary GPT!
	 */
	for (uint32_t bad_w = 1u; bad_w <= 2u; bad_w++) {
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_b_init, true);
		uint8_t pri_hdr_snap[4096], pri_ent_snap[4096];
		memcpy(pri_hdr_snap, d->data + 1u * 4096u, 4096u);
		memcpy(pri_ent_snap, d->data + 2u * 4096u, 4096u);
		d->corrupt_gpt_write_num = bad_w;

		struct nami_blkdev_info info = {
			.block_size = 4096u,
			.max_xfer_bytes = 16u * 4096u,
			.total_blocks = d->total_blocks,
		};
		uint8_t scratch[4u * 4096u];
		struct nami_gpt_slot_status st;
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) != 0);
		assert(!st.wrote_backup && !st.wrote_primary);
		/* Primary GPT MUST be 100% untouched! */
		assert(memcmp(d->data + 1u * 4096u, pri_hdr_snap, 4096u) == 0);
		assert(memcmp(d->data + 2u * 4096u, pri_ent_snap, 4096u) == 0);
		assert(single_gpt_copy_valid(d, false, NULL));
		mock_disk_destroy(d);
	}

	/*
	 * 4. Multi-block GPT table (128 entries = 4 x 4 KiB blocks, boot_b active in block 2).
	 */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		uint64_t b_act = 0x0017000000000000ULL; /* prio=3 active=1 tries=2 succ=0 unb=0 */
		uint64_t b_want = 0x005f000000000000ULL; /* prio=3 active=1 tries=3 succ=1 unb=0 */
		build_dual_gpt_disk(d, 128u, 70u, 0x00c2000000000000ULL, 71u, b_act, false);
		struct nami_blkdev_info info = {
			.block_size = 4096u,
			.max_xfer_bytes = 16u * 4096u,
			.total_blocks = d->total_blocks,
		};
		uint8_t scratch[4u * 4096u];
		struct nami_gpt_slot_status st;
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) == 0);
		assert(st.active_slot == 'b' && st.wrote_backup && st.wrote_primary && st.new_attrs == b_want);
		assert(nami_blkdev_inspect_boot_slots(&mock_ops, d, &info, &st, scratch, sizeof(scratch)) == 0);
		assert(st.boot_b_attrs == b_want && st.boot_a_attrs == 0x00c2000000000000ULL);
		mock_disk_destroy(d);
	}

	/*
	 * 5. Refusal cases: bad CRC, disagreement, dual-active, zero-active, missing,
	 *    unbootable active, bad esz, bad bak_ent_lba, NULL write_gpt_block -> ZERO writes!
	 */
	struct nami_blkdev_info info = { .block_size = 4096u, .max_xfer_bytes = 16u * 4096u, .total_blocks = 512u };
	uint8_t scratch[4u * 4096u];
	struct nami_gpt_slot_status st;

	/* 5a. Bad primary header CRC */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_b_init, true);
		d->data[1u * 4096u + 16u] ^= 0xffu;
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) != 0);
		assert(d->gpt_write_calls == 0);
		mock_disk_destroy(d);
	}
	/* 5b. Bad backup header CRC */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_b_init, true);
		d->data[511u * 4096u + 16u] ^= 0xffu;
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) != 0);
		assert(d->gpt_write_calls == 0);
		mock_disk_destroy(d);
	}
	/* 5c. Bad entry-array CRC (both copies corrupted identically) */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_b_init, true);
		d->data[2u * 4096u + 60u] ^= 0x01u;
		d->data[510u * 4096u + 60u] ^= 0x01u;
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) != 0);
		assert(d->gpt_write_calls == 0);
		mock_disk_destroy(d);
	}
	/* 5d. Primary vs Backup entry-array disagreement */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_b_init, true);
		d->data[510u * 4096u + 5u * 128u + 48u] ^= 0x01u;
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) != 0);
		assert(d->gpt_write_calls == 0);
		mock_disk_destroy(d);
	}
	/* 5e. Dual-active (both boot_a and boot_b active) */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_a_init, true);
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) == EINVAL);
		assert(st.active_count == 2u && d->gpt_write_calls == 0);
		mock_disk_destroy(d);
	}
	/* 5f. Zero-active (neither boot_a nor boot_b active) */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_b_init, 6u, boot_b_init, true);
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) == ENOENT);
		assert(st.active_count == 0u && d->gpt_write_calls == 0);
		mock_disk_destroy(d);
	}
	/* 5g. Missing boot_a and boot_b */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, UINT32_MAX, 0, UINT32_MAX, 0, true);
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) == ENOENT);
		assert(d->gpt_write_calls == 0);
		mock_disk_destroy(d);
	}
	/* 5h. Active slot has unbootable bit set */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init | NAMI_GPT_ATTR_UNBOOTABLE, 6u, boot_b_init, true);
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) == EPERM);
		assert(d->gpt_write_calls == 0);
		mock_disk_destroy(d);
	}
	/* 5i. Unexpected bak_hdr.ent_lba pointing into usable area */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_b_init, false);
		uint8_t *bh = d->data + 511u * 4096u;
		put_le64(bh + 72u, 100u);
		put_le32(bh + 16u, test_hdr_crc(bh, 92u));
		assert(nami_blkdev_mark_boot_slot_successful(&mock_ops, d, &info, false, &st, scratch, sizeof(scratch)) == ENXIO);
		assert(d->gpt_write_calls == 0);
		mock_disk_destroy(d);
	}
	/* 5j. NULL write_gpt_block returns ENOTSUP */
	{
		struct mock_disk *d = mock_disk_create(512u, 4096u, 16u * 4096u, 0x5A);
		build_dual_gpt_disk(d, 32u, 5u, boot_a_init, 6u, boot_b_init, true);
		struct nami_blkdev_ops no_gpt_ops = mock_ops;
		no_gpt_ops.write_gpt_block = NULL;
		assert(nami_blkdev_mark_boot_slot_successful(&no_gpt_ops, d, &info, false, &st, scratch, sizeof(scratch)) == ENOTSUP);
		assert(d->gpt_write_calls == 0 && d->write_calls == 0);
		mock_disk_destroy(d);
	}

	/*
	 * 6. Step 5 FDT androidboot.bootreason, slot_successful & auto-mark eligibility tests.
	 */
	char reason[48];
	assert(nami_blkdev_bootreason_is_bootloader(
	    "rootwait androidboot.bootreason=reboot,bootloader androidboot.slot_suffix=_a",
	    reason, sizeof(reason)) == true);
	assert(strcmp(reason, "reboot,bootloader") == 0);
	assert(nami_blkdev_bootreason_is_bootloader(
	    "androidboot.bootreason=bootloader", reason, sizeof(reason)) == true);
	assert(nami_blkdev_bootreason_is_bootloader(
	    "androidboot.bootreason=cold,fastboot", reason, sizeof(reason)) == true);
	assert(nami_blkdev_bootreason_is_bootloader(
	    "rootwait androidboot.bootreason=reboot androidboot.slot_suffix=_a",
	    reason, sizeof(reason)) == false);
	assert(strcmp(reason, "reboot") == 0);
	assert(nami_blkdev_bootreason_is_bootloader(
	    "androidboot.bootreason=cold,powerkey", reason, sizeof(reason)) == false);
	assert(nami_blkdev_bootreason_is_bootloader(NULL, reason, sizeof(reason)) == false);
	assert(reason[0] == '\0');

	bool known = false;
	assert(nami_blkdev_bootargs_slot_successful("androidboot.slot_successful=yes", &known) == true && known);
	assert(nami_blkdev_bootargs_slot_successful("androidboot.slot_successful=no", &known) == false && known);
	assert(nami_blkdev_bootargs_slot_successful("androidboot.slot_successful=1", &known) == true && known);
	assert(nami_blkdev_bootargs_slot_successful("androidboot.slot_successful=0", &known) == false && known);
	assert(nami_blkdev_bootargs_slot_successful("androidboot.slot_suffix=_a", &known) == false && !known);

	const char *ba_slot_unmarked = "androidboot.slot_suffix=_a androidboot.slot_successful=no androidboot.bootreason=reboot";
	const char *ba_slot_marked   = "androidboot.slot_suffix=_a androidboot.slot_successful=yes androidboot.bootreason=reboot";
	const char *ba_ram_unmarked  = "androidboot.slot_suffix=_a androidboot.slot_successful=no androidboot.bootreason=reboot,bootloader";
	const char *ba_no_br         = "androidboot.slot_suffix=_a androidboot.slot_successful=no";

	assert(nami_blkdev_eval_auto_mark(0, true, true, ba_slot_unmarked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_DISABLED);
	assert(nami_blkdev_eval_auto_mark(1, false, true, ba_slot_unmarked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_READONLY);
	assert(nami_blkdev_eval_auto_mark(1, true, false, ba_slot_unmarked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_READONLY);
	assert(nami_blkdev_eval_auto_mark(1, true, true, NULL, reason, sizeof(reason)) == NAMI_SLOT_AUTO_NO_BOOTREASON);
	assert(nami_blkdev_eval_auto_mark(1, true, true, ba_no_br, reason, sizeof(reason)) == NAMI_SLOT_AUTO_NO_BOOTREASON);
	assert(nami_blkdev_eval_auto_mark(1, true, true, ba_ram_unmarked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_RAM_BOOT);
	assert(nami_blkdev_eval_auto_mark(1, true, true, ba_slot_marked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_ALREADY_SUCCESSFUL);
	assert(nami_blkdev_eval_auto_mark(1, true, true, ba_slot_unmarked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_ARM);
	assert(strcmp(reason, "reboot") == 0);

	/*
	 * 7. SYS-52: device.toml [storage].ab_backend gating (fail-closed for none / unknown backends).
	 */
	assert(nami_blkdev_parse_ab_backend("qcom_gpt") == NAMI_AB_BACKEND_QCOM_GPT);
	assert(nami_blkdev_parse_ab_backend("none") == NAMI_AB_BACKEND_NONE);
	assert(nami_blkdev_parse_ab_backend("") == NAMI_AB_BACKEND_NONE);
	assert(nami_blkdev_parse_ab_backend(NULL) == NAMI_AB_BACKEND_NONE);
	assert(nami_blkdev_parse_ab_backend("aosp_misc") == NAMI_AB_BACKEND_UNSUPPORTED);
	assert(nami_blkdev_parse_ab_backend("emmc_misc") == NAMI_AB_BACKEND_UNSUPPORTED);
	assert(strcmp(nami_blkdev_ab_backend_name(NAMI_AB_BACKEND_QCOM_GPT), "qcom_gpt") == 0);
	assert(strcmp(nami_blkdev_ab_backend_name(NAMI_AB_BACKEND_NONE), "none") == 0);
	assert(strcmp(nami_blkdev_ab_backend_name(NAMI_AB_BACKEND_UNSUPPORTED), "unsupported") == 0);

	assert(nami_blkdev_eval_auto_mark_for_backend(NAMI_AB_BACKEND_NONE, 1, true, true,
	    ba_slot_unmarked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_UNSUPPORTED_BACKEND);
	assert(nami_blkdev_eval_auto_mark_for_backend(NAMI_AB_BACKEND_UNSUPPORTED, 1, true, true,
	    ba_slot_unmarked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_UNSUPPORTED_BACKEND);
	assert(nami_blkdev_eval_auto_mark_for_backend(NAMI_AB_BACKEND_QCOM_GPT, 1, true, true,
	    ba_slot_unmarked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_ARM);
	assert(nami_blkdev_eval_auto_mark_for_backend(NAMI_AB_BACKEND_QCOM_GPT, 1, true, true,
	    ba_ram_unmarked, reason, sizeof(reason)) == NAMI_SLOT_AUTO_RAM_BOOT);

	printf("  [PASS] KRN-22 GPT slot inspect/mark, ABL quirk, power-cut atomicity & ab_backend gating\n");
}

int
main(void)
{
	printf("Running nami_blkdev host unit tests...\n");
	test_registration();
	test_volume_probe();
	test_gpt_discovery_4k_and_512();
	test_write_guard_safety();
	test_framing_rmw_and_canaries();
	test_krn22_gpt_slot_mark_and_powercut();
	printf("ALL nami_blkdev HOST UNIT TESTS PASSED.\n");
	return 0;
}
