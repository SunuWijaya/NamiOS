/*
 * nami_liblp.c — liblp metadata parser for DSU userdata_gsi extents.
 *
 * Pure C11, dual-compiles in XNU and host tests.  All multi-byte fields are
 * read byte-wise little-endian because extent entries are packed (the 64-bit
 * target_data field starts at +12, which is not 8-byte aligned).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(KERNEL)
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#include "nami_liblp.h"

#define LP_GEOMETRY_SIZE 4096u
#define LP_HEADER_MIN    128u
#define LP_HEADER_MAX    256u
#define LP_PART_NAME_LEN 36u
#define LP_PART_ENTRY_MIN 52u
#define LP_EXTENT_ENTRY_MIN 24u

static uint32_t
lp_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
lp_le64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--) {
		v = (v << 8) | p[i];
	}
	return v;
}

static bool
lp_name_eq(const uint8_t *entry_name, const char *want)
{
	size_t want_len = 0;
	while (want[want_len] != '\0' && want_len < LP_PART_NAME_LEN) {
		want_len++;
	}
	if (want_len == LP_PART_NAME_LEN && want[want_len] != '\0') {
		return false;
	}
	for (size_t i = 0; i < LP_PART_NAME_LEN; i++) {
		uint8_t w = i < want_len ? (uint8_t)want[i] : 0;
		if (entry_name[i] != w) {
			return false;
		}
	}
	return true;
}

int
nami_liblp_parse(const uint8_t *payload, size_t len, const char *part_name,
    uint64_t userdata_sectors, struct nami_liblp_extent *out, size_t max_out,
    size_t *out_n)
{
	if (out_n == NULL) {
		return EINVAL;
	}
	*out_n = 0;
	if (payload == NULL || part_name == NULL || out == NULL || max_out == 0) {
		return EINVAL;
	}
	if (len < LP_GEOMETRY_SIZE + LP_HEADER_MIN) {
		return EINVAL;
	}
	if (lp_le32(payload) != NAMI_LIBLP_GEOMETRY_MAGIC) {
		return EINVAL;
	}
	const uint8_t *h = payload + LP_GEOMETRY_SIZE;
	if (lp_le32(h) != NAMI_LIBLP_HEADER_MAGIC) {
		return EINVAL;
	}
	uint32_t header_size = lp_le32(h + 8);
	uint32_t tables_size = lp_le32(h + 44);
	if (header_size < LP_HEADER_MIN || header_size > LP_HEADER_MAX) {
		return EINVAL;
	}
	if ((size_t)LP_GEOMETRY_SIZE + (size_t)header_size > len) {
		return EINVAL;
	}
	size_t room = len - LP_GEOMETRY_SIZE - (size_t)header_size;
	if ((size_t)tables_size > room) {
		return EINVAL;
	}
	const uint8_t *t = h + header_size;
	uint32_t po = lp_le32(h + 80), pn = lp_le32(h + 84), ps = lp_le32(h + 88);
	uint32_t eo = lp_le32(h + 92), en = lp_le32(h + 96), es = lp_le32(h + 100);
	if (ps < LP_PART_ENTRY_MIN || es < LP_EXTENT_ENTRY_MIN) {
		return EINVAL;
	}
	if ((uint64_t)po + (uint64_t)pn * ps > tables_size ||
	    (uint64_t)eo + (uint64_t)en * es > tables_size) {
		return EINVAL;
	}
	for (uint32_t i = 0; i < pn; i++) {
		const uint8_t *e = t + po + (uint64_t)i * ps;
		if (!lp_name_eq(e, part_name)) {
			continue;
		}
		uint32_t first = lp_le32(e + 40);
		uint32_t n = lp_le32(e + 44);
		if (n == 0 || first > en || n > en - first) {
			return EINVAL;
		}
		if (n > max_out) {
			return ENOSPC;
		}
		uint64_t vbyte = 0;
		for (uint32_t x = 0; x < n; x++) {
			const uint8_t *ex = t + eo + (uint64_t)(first + x) * es;
			uint64_t count = lp_le64(ex);
			uint32_t target_type = lp_le32(ex + 8);
			uint64_t sector = lp_le64(ex + 12);
			if (target_type != 0 || count == 0 ||
			    count > userdata_sectors ||
			    sector > userdata_sectors - count) {
				return EINVAL;
			}
			uint64_t bytes = count * 512u;
			if (bytes / 512u != count || vbyte > UINT64_MAX - bytes) {
				return ERANGE;
			}
			if (out != NULL) {
				out[x].sector = sector;
				out[x].count = count;
				out[x].vbyte = vbyte;
			}
			vbyte += bytes;
		}
		*out_n = n;
		return 0;
	}
	return ENOENT;
}

static bool
lp_extents_equal(const struct nami_liblp_extent *a, const struct nami_liblp_extent *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (a[i].sector != b[i].sector || a[i].count != b[i].count ||
		    a[i].vbyte != b[i].vbyte) {
			return false;
		}
	}
	return true;
}

int
nami_liblp_find(const uint8_t *buf, size_t len, size_t step,
    const char *part_name, uint64_t userdata_sectors,
    struct nami_liblp_extent *out, size_t max_out,
    struct nami_liblp_extent *scratch, size_t max_scratch,
    size_t *out_n)
{
	if (out_n == NULL) {
		return EINVAL;
	}
	*out_n = 0;
	if (buf == NULL || part_name == NULL || out == NULL ||
	    scratch == NULL || max_out == 0 || max_scratch == 0 ||
	    step == 0 || step > len) {
		return EINVAL;
	}
	if (max_out > NAMI_LIBLP_MAX_EXTENTS) {
		max_out = NAMI_LIBLP_MAX_EXTENTS;
	}
	if (max_scratch < max_out) {
		max_out = max_scratch;
	}
	if (max_out == 0) {
		return EINVAL;
	}
	bool found = false;
	size_t found_n = 0;
	size_t pos = 0;
	while (pos < len && len - pos >= LP_GEOMETRY_SIZE + LP_HEADER_MIN) {
		if (lp_le32(buf + pos) == NAMI_LIBLP_GEOMETRY_MAGIC &&
		    lp_le32(buf + pos + LP_GEOMETRY_SIZE) == NAMI_LIBLP_HEADER_MAGIC) {
			size_t n = 0;
			int err = nami_liblp_parse(buf + pos, len - pos, part_name,
			    userdata_sectors, scratch, max_out, &n);
			if (err == 0) {
				if (!found) {
					for (size_t i = 0; i < n; i++) {
						out[i] = scratch[i];
					}
					found = true;
					found_n = n;
				} else if (n != found_n || !lp_extents_equal(out, scratch, n)) {
					return EINVAL;
				}
			} else if (err == ENOSPC) {
				return err;
			}
		}
		if (len - pos <= step) {
			break;
		}
		pos += step;
	}
	if (!found) {
		return ENODEV;
	}
	*out_n = found_n;
	return 0;
}
