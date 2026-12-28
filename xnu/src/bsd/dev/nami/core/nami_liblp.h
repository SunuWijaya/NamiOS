/*
 * nami_liblp.h — Android dynamic-partition (liblp) metadata parser for DSU
 * images stored in userdata_gsi (MUNCH-15).
 *
 * Pure C11, dual-compiles in XNU and standalone host tests.  The on-disk
 * layout understood here is Android's liblp metadata as written by gsi_tool:
 *   geometry (4 KiB, magic 0x616c4467) + metadata header (magic 0x414c5030
 *   at +4096, header size 128..256) + partition/extent/group/block tables.
 * Extent sectors are 512-byte sectors relative to the userdata GPT partition.
 */
#ifndef _NAMI_LIBLP_H_
#define _NAMI_LIBLP_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_LIBLP_GEOMETRY_MAGIC 0x616c4467u
#define NAMI_LIBLP_HEADER_MAGIC   0x414c5030u
#define NAMI_LIBLP_MAX_EXTENTS    8192u

struct nami_liblp_extent {
	uint64_t sector;      /* first 512-byte sector in userdata */
	uint64_t count;       /* length in 512-byte sectors */
	uint64_t vbyte;       /* byte offset of this extent in the linear image */
};

/*
 * Parse one lp_metadata geometry+header at `payload`.
 * Looks up partition `part_name` and validates all of its extents against
 * `userdata_sectors` (the size of the userdata partition in 512-byte sectors).
 * Returns 0 and fills out[0..*out_n] on success, ENOENT when the partition is
 * absent, ENOSPC when it needs more than max_out extents, EINVAL/ERANGE when
 * the metadata or extents are malformed.
 */
int nami_liblp_parse(const uint8_t *payload, size_t len, const char *part_name,
    uint64_t userdata_sectors, struct nami_liblp_extent *out, size_t max_out,
    size_t *out_n);

/*
 * Scan `buf[0..len)` at `step`-byte intervals for lp_metadata copies that
 * describe `part_name`.  Returns 0 with the extents of the single accepted
 * copy, EINVAL if two valid copies disagree, or ENODEV if none is found.
 */
int nami_liblp_find(const uint8_t *buf, size_t len, size_t step,
    const char *part_name, uint64_t userdata_sectors,
    struct nami_liblp_extent *out, size_t max_out,
    struct nami_liblp_extent *scratch, size_t max_scratch,
    size_t *out_n);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_LIBLP_H_ */
