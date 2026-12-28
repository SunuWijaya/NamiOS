/*
 * nami_dsu.c — Android DSU rootfs block backend (MUNCH-15).
 *
 * A DSU installation puts the NamiOS APFS rootfs image inside the liblp
 * partition "userdata_gsi" whose extents live in the userdata GPT partition.
 * The metadata blob (lp_metadata) sits in the raw metadata GPT partition.
 * This backend scans that partition for lp_metadata at boot, maps userdata_gsi
 * extents as a synthetic whole-disk block device named "dsu"
 * (NAMI_BLKDEV_F_NO_GPT), and registers it with core/nami_blkdev.  Selecting
 * root_part=dsu makes /dev/namiroot0 the DSU volume while Android's own GPT
 * and userdata filesystem metadata are never modified outside the extents
 * allocated to userdata_gsi.
 *
 * Raw UFS access is provided by qcom/nami_ufs.c; every physical block this
 * backend touches is bounds-checked against the GPT userdata partition and
 * the validated userdata_gsi extents.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/kalloc.h>
#include <kern/startup.h>
#include <libkern/libkern.h>

#include "nami_blkdev.h"
#include "nami_liblp.h"
#include "nami_ufs.h"

#define DSU_BLOCK        4096u
#define DSU_MAX_XFER     (1u << 20)
#define DSU_WINDOW_BLKS  (DSU_MAX_XFER / DSU_BLOCK)
#define DSU_OVERLAP_BLKS 128u          /* 512 KiB: covers any lp_metadata copy inside the window */
#define DSU_STEP_BLKS    (DSU_WINDOW_BLKS - DSU_OVERLAP_BLKS)

struct nami_dsu_state {
	struct nami_liblp_extent extents[NAMI_LIBLP_MAX_EXTENTS];
	size_t   n_extents;
	uint64_t data_first_block;   /* userdata GPT partition first 4 KiB block */
	uint64_t total_blocks;       /* virtual 4 KiB blocks in userdata_gsi */
	uint64_t total_bytes;
	bool     mapped;
};

static struct nami_dsu_state dsu;

static int
nami_dsu_raw_read_cb(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
#pragma unused(ctx)
	return nami_ufs_raw_read(lba, count, buf);
}

static int
nami_dsu_raw_write_cb(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
#pragma unused(ctx)
	return nami_ufs_raw_write(lba, count, buf);
}

/* Binary search the extent covering image byte offset `off`. */
static const struct nami_liblp_extent *
nami_dsu_extent_at(uint64_t off)
{
	size_t lo = 0, hi = dsu.n_extents;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		const struct nami_liblp_extent *e = &dsu.extents[mid];
		uint64_t len = e->count * 512u;
		if (off < e->vbyte) {
			hi = mid;
		} else if (off >= e->vbyte + len) {
			lo = mid + 1;
		} else {
			return e;
		}
	}
	return NULL;
}

static int
nami_dsu_xfer(uint64_t lba, uint32_t count, void *buf, bool write)
{
	if (!dsu.mapped) {
		return ENXIO;
	}
	if (count == 0 || lba >= dsu.total_blocks || count > dsu.total_blocks - lba ||
	    (uint64_t)count * DSU_BLOCK > DSU_MAX_XFER) {
		return EINVAL;
	}
	uint64_t off = lba * DSU_BLOCK;
	uint64_t remaining = (uint64_t)count * DSU_BLOCK;
	uint8_t *p = (uint8_t *)buf;
	while (remaining > 0) {
		const struct nami_liblp_extent *e = nami_dsu_extent_at(off);
		if (e == NULL) {
			return EIO;
		}
		uint64_t ext_len = e->count * 512u;
		uint64_t in_ext = off - e->vbyte;
		uint64_t piece = ext_len - in_ext;
		if (piece > remaining) {
			piece = remaining;
		}
		if ((piece % DSU_BLOCK) != 0 || (in_ext % DSU_BLOCK) != 0) {
			return EIO;
		}
		uint64_t phys_lba = dsu.data_first_block + (e->sector / 8u) + (in_ext / DSU_BLOCK);
		uint32_t piece_blocks = (uint32_t)(piece / DSU_BLOCK);
		int err = write ? nami_ufs_raw_write(phys_lba, piece_blocks, p) :
		    nami_ufs_raw_read(phys_lba, piece_blocks, p);
		if (err != 0) {
			printf("NAMI DSU: %s failed at virtual block 0x%llx (%d blocks, phys 0x%llx): %d\n",
			    write ? "write" : "read", (unsigned long long)(off / DSU_BLOCK),
			    piece_blocks, (unsigned long long)phys_lba, err);
			return err;
		}
		off += piece;
		p += piece;
		remaining -= piece;
	}
	return 0;
}

static int
dsu_blk_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
#pragma unused(ctx)
	return nami_dsu_xfer(lba, count, buf, false);
}

static int
dsu_blk_write(void *ctx, uint64_t lba, uint32_t count, const void *buf)
{
#pragma unused(ctx)
	return nami_dsu_xfer(lba, count, (void *)buf, true);
}

static int
dsu_blk_flush(void *ctx)
{
#pragma unused(ctx)
	if (!dsu.mapped) {
		return ENXIO;
	}
	return nami_ufs_raw_flush();
}

static int
dsu_blk_probe(void *ctx, struct nami_blkdev_info *info_out)
{
#pragma unused(ctx)
	if (dsu.mapped) {
		info_out->block_size = DSU_BLOCK;
		info_out->max_xfer_bytes = DSU_MAX_XFER;
		info_out->total_blocks = dsu.total_blocks;
		info_out->flags = NAMI_BLKDEV_F_NO_GPT;
		info_out->lun = 0;
		return 0;
	}
	int err = nami_ufs_raw_ensure();
	if (err != 0) {
		printf("NAMI DSU: UFS not ready (%d), skipping\n", err);
		return ENODEV;
	}
	uint8_t *buf = kalloc_data(DSU_MAX_XFER, Z_WAITOK);
	if (buf == NULL) {
		return ENOMEM;
	}
	const size_t ext_bytes = NAMI_LIBLP_MAX_EXTENTS * sizeof(struct nami_liblp_extent);
	struct nami_liblp_extent *scan = kalloc_data(ext_bytes, Z_WAITOK);
	struct nami_liblp_extent *scratch = kalloc_data(ext_bytes, Z_WAITOK);
	if (scan == NULL || scratch == NULL) {
		kfree_data(buf, DSU_MAX_XFER);
		if (scan != NULL) {
			kfree_data(scan, ext_bytes);
		}
		if (scratch != NULL) {
			kfree_data(scratch, ext_bytes);
		}
		return ENOMEM;
	}

	struct nami_blkdev_ops raw_ops;
	memset(&raw_ops, 0, sizeof(raw_ops));
	NAMI_ABI_SET(&raw_ops, NAMI_BLKDEV_OPS_ABI_VERSION);
	raw_ops.name = "ufsraw";
	raw_ops.read_blocks = nami_dsu_raw_read_cb;
	raw_ops.write_blocks = nami_dsu_raw_write_cb;
	struct nami_blkdev_info rawinfo;
	memset(&rawinfo, 0, sizeof(rawinfo));
	rawinfo.block_size = DSU_BLOCK;
	rawinfo.max_xfer_bytes = DSU_MAX_XFER;

	struct nami_blkdev_part meta, data;
	memset(&meta, 0, sizeof(meta));
	memset(&data, 0, sizeof(data));
	err = nami_blkdev_discover_partition(&raw_ops, NULL, &rawinfo, "metadata", &meta, buf, DSU_MAX_XFER);
	if (err == 0) {
		err = nami_blkdev_discover_partition(&raw_ops, NULL, &rawinfo, "userdata", &data, buf, DSU_MAX_XFER);
	}
	if (err != 0) {
		printf("NAMI DSU: GPT partition lookup failed (%d)\n", err);
		goto out_free;
	}
	if (data.nblocks > UINT64_MAX / 8u) {
		err = EOVERFLOW;
		goto out_free;
	}
	uint64_t userdata_sectors = data.nblocks * 8u;

	bool found = false;
	size_t found_n = 0;
	for (uint64_t base = 0; base < meta.nblocks; base += DSU_STEP_BLKS) {
		uint64_t left = meta.nblocks - base;
		uint32_t take = (uint32_t)(left < DSU_WINDOW_BLKS ? left : DSU_WINDOW_BLKS);
		err = nami_ufs_raw_read(meta.first_block + base, take, buf);
		if (err != 0) {
			printf("NAMI DSU: metadata read failed at block 0x%llx (%d)\n",
			    (unsigned long long)(meta.first_block + base), err);
			goto out_free;
		}
		size_t n = 0;
		int ferr = nami_liblp_find(buf, (size_t)take * DSU_BLOCK, DSU_BLOCK,
		    "userdata_gsi", userdata_sectors, scan, NAMI_LIBLP_MAX_EXTENTS,
		    scratch, NAMI_LIBLP_MAX_EXTENTS, &n);
		if (ferr == ENODEV) {
			continue;
		}
		if (ferr != 0) {
			printf("NAMI DSU: lp_metadata scan failed (%d) at metadata block 0x%llx\n",
			    ferr, (unsigned long long)base);
			err = ferr;
			goto out_free;
		}
		if (!found) {
			if (n == 0 || n > NAMI_LIBLP_MAX_EXTENTS) {
				err = EINVAL;
				goto out_free;
			}
			memcpy(dsu.extents, scan, n * sizeof(dsu.extents[0]));
			found_n = n;
			found = true;
		} else {
			if (n != found_n ||
			    memcmp(dsu.extents, scan, n * sizeof(dsu.extents[0])) != 0) {
				printf("NAMI DSU: conflicting lp_metadata copies, refusing\n");
				err = EINVAL;
				goto out_free;
			}
		}
	}
	if (!found) {
		printf("NAMI DSU: no lp_metadata with userdata_gsi in metadata partition\n");
		err = ENODEV;
		goto out_free;
	}

	uint64_t total_blocks = 0;
	for (size_t i = 0; i < found_n; i++) {
		struct nami_liblp_extent *e = &dsu.extents[i];
		if ((e->sector % 8u) != 0 || (e->count % 8u) != 0 || e->count == 0) {
			printf("NAMI DSU: extent %u not 4 KiB aligned (sector 0x%llx count 0x%llx)\n",
			    (unsigned)i, (unsigned long long)e->sector, (unsigned long long)e->count);
			err = EINVAL;
			goto out_free;
		}
		uint64_t blocks = e->count / 8u;
		if (total_blocks > UINT64_MAX - blocks) {
			err = EOVERFLOW;
			goto out_free;
		}
		total_blocks += blocks;
	}
	if (total_blocks == 0) {
		err = EINVAL;
		goto out_free;
	}

	dsu.n_extents = found_n;
	dsu.data_first_block = data.first_block;
	dsu.total_blocks = total_blocks;
	dsu.total_bytes = total_blocks * DSU_BLOCK;
	dsu.mapped = true;
	printf("NAMI DSU: userdata_gsi %u extents, %llu MiB (%llu blocks), first sector 0x%llx\n",
	    (unsigned)dsu.n_extents, (unsigned long long)(dsu.total_bytes >> 20),
	    (unsigned long long)dsu.total_blocks, (unsigned long long)dsu.extents[0].sector);
	info_out->block_size = DSU_BLOCK;
	info_out->max_xfer_bytes = DSU_MAX_XFER;
	info_out->total_blocks = dsu.total_blocks;
	info_out->flags = NAMI_BLKDEV_F_NO_GPT;
	info_out->lun = 0;
	err = 0;

out_free:
	kfree_data(buf, DSU_MAX_XFER);
	kfree_data(scan, ext_bytes);
	kfree_data(scratch, ext_bytes);
	if (err != 0) {
		memset(&dsu, 0, sizeof(dsu));
	}
	return err;
}

static const struct nami_blkdev_ops dsu_blkdev_ops = {
	NAMI_OPS_INIT(NAMI_BLKDEV_OPS_ABI_VERSION, struct nami_blkdev_ops),
	.name          = "dsu",
	.probe         = dsu_blk_probe,
	.read_blocks   = dsu_blk_read,
	.write_blocks  = dsu_blk_write,
	.flush         = dsu_blk_flush,
};

static void
nami_dsu_register_blkdev(void)
{
	(void)nami_blkdev_register(&dsu_blkdev_ops, NULL, NULL);
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, nami_dsu_register_blkdev);
#endif /* ARM64_BOARD_CONFIG_NAMI */
