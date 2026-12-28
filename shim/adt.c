/*
 * Minimal, freestanding, unaligned-safe Apple Device Tree (ADT) reader and
 * /chosen/<child> property patcher (SYS-51).
 *
 * ADT binary format (little-endian):
 *   node = { u32 nprops, u32 nchildren, prop[nprops], child[nchildren] }
 *   prop = { char name[32], u32 size (bit 31 = placeholder flag), u8 val[size], pad to 4B }
 */
#include "adt.h"

#define ADT_PROP_NAME_LEN	32U
#define ADT_PROP_HDR_LEN	36U
#define ADT_MAX_DEPTH		32

static inline uint8_t rd_u8(uintptr_t a)
{
	return *(volatile const uint8_t *)a;
}

static inline void wr_u8(uintptr_t a, uint8_t v)
{
	*(volatile uint8_t *)a = v;
}

static uint32_t rd_le32(uintptr_t a)
{
	return (uint32_t)rd_u8(a) |
	       ((uint32_t)rd_u8(a + 1) << 8) |
	       ((uint32_t)rd_u8(a + 2) << 16) |
	       ((uint32_t)rd_u8(a + 3) << 24);
}

static uint64_t rd_le64(uintptr_t a)
{
	return (uint64_t)rd_le32(a) | ((uint64_t)rd_le32(a + 4) << 32);
}

static void wr_le32(uintptr_t a, uint32_t v)
{
	wr_u8(a, (uint8_t)(v & 0xffU));
	wr_u8(a + 1, (uint8_t)((v >> 8) & 0xffU));
	wr_u8(a + 2, (uint8_t)((v >> 16) & 0xffU));
	wr_u8(a + 3, (uint8_t)((v >> 24) & 0xffU));
}

static inline uint32_t align4_u32(uint32_t n)
{
	return (n + 3U) & ~3U;
}

static int prop_name_eq(uintptr_t name_addr, const char *want)
{
	for (uint32_t i = 0; i < ADT_PROP_NAME_LEN; i++) {
		uint8_t c = rd_u8(name_addr + i);
		uint8_t w = (uint8_t)want[i];
		if (c != w)
			return 0;
		if (w == 0)
			return 1;
	}
	return 0;
}

static int prop_val_eq_cstr(uintptr_t val_addr, uint32_t val_len, const char *want)
{
	uint32_t i = 0;
	while (i < val_len && want[i]) {
		if (rd_u8(val_addr + i) != (uint8_t)want[i])
			return 0;
		i++;
	}
	if (want[i] != 0)
		return 0;
	return (i == val_len) || (rd_u8(val_addr + i) == 0);
}

/* Skip a single ADT node (and its entire subtree) starting at *off. Returns 1 on success. */
static int skip_node(uintptr_t adt, uint32_t adt_size, uint32_t *off)
{
	uint32_t rem[ADT_MAX_DEPTH];
	int sp = 0;
	rem[sp++] = 1;

	while (sp > 0) {
		if (rem[sp - 1] == 0) {
			sp--;
			continue;
		}
		rem[sp - 1]--;

		if (*off + 8U > adt_size)
			return 0;
		uint32_t nprops = rd_le32(adt + *off);
		uint32_t nchildren = rd_le32(adt + *off + 4U);
		*off += 8U;

		for (uint32_t i = 0; i < nprops; i++) {
			if (*off + ADT_PROP_HDR_LEN > adt_size)
				return 0;
			uint32_t sz = rd_le32(adt + *off + ADT_PROP_NAME_LEN) & 0x7fffffffU;
			uint32_t al = align4_u32(sz);
			if (al > adt_size - (*off + ADT_PROP_HDR_LEN))
				return 0;
			*off += ADT_PROP_HDR_LEN + al;
		}
		if (nchildren > 0) {
			if (sp >= ADT_MAX_DEPTH)
				return 0;
			rem[sp++] = nchildren;
		}
	}
	return 1;
}

struct adt_node_loc {
	uint32_t node_off;	/* offset of { nprops, nchildren } */
	uint32_t nprops;
	uint32_t props_start;	/* node_off + 8 */
	uint32_t props_end;	/* offset right after last property */
};

/*
 * Scan a node's header & properties at `node_off`, check if its "name" property
 * equals `want_name` (if non-NULL), and return its property list span.
 */
static int inspect_node(uintptr_t adt, uint32_t adt_size, uint32_t node_off,
			const char *want_name, struct adt_node_loc *loc, int *name_matched,
			uint32_t *out_nchildren)
{
	if (node_off + 8U > adt_size)
		return 0;
	uint32_t nprops = rd_le32(adt + node_off);
	uint32_t nchildren = rd_le32(adt + node_off + 4U);
	uint32_t off = node_off + 8U;
	int matched = (want_name == (const char *)0);

	for (uint32_t i = 0; i < nprops; i++) {
		if (off + ADT_PROP_HDR_LEN > adt_size)
			return 0;
		uint32_t sz = rd_le32(adt + off + ADT_PROP_NAME_LEN) & 0x7fffffffU;
		uint32_t al = align4_u32(sz);
		if (al > adt_size - (off + ADT_PROP_HDR_LEN))
			return 0;
		if (want_name && !matched && prop_name_eq(adt + off, "name")) {
			if (prop_val_eq_cstr(adt + off + ADT_PROP_HDR_LEN, sz, want_name))
				matched = 1;
		}
		off += ADT_PROP_HDR_LEN + al;
	}

	if (loc) {
		loc->node_off = node_off;
		loc->nprops = nprops;
		loc->props_start = node_off + 8U;
		loc->props_end = off;
	}
	if (name_matched)
		*name_matched = matched;
	if (out_nchildren)
		*out_nchildren = nchildren;
	return 1;
}

/* Locate `/chosen/<child_name>` inside `adt`. Returns 1 if found. */
static int find_chosen_child(uintptr_t adt, uint32_t adt_size, const char *child_name,
			     struct adt_node_loc *out_loc)
{
	if (!adt || adt_size < 8U || !child_name || !child_name[0])
		return 0;

	/* Root node (depth 0). */
	struct adt_node_loc root_loc;
	uint32_t root_children = 0;
	if (!inspect_node(adt, adt_size, 0, (const char *)0, &root_loc, (int *)0, &root_children))
		return 0;

	/* Scan depth-1 children of root for "chosen". */
	uint32_t off = root_loc.props_end;
	struct adt_node_loc chosen_loc;
	uint32_t chosen_children = 0;
	int found_chosen = 0;

	for (uint32_t i = 0; i < root_children; i++) {
		int is_chosen = 0;
		uint32_t nc = 0;
		if (!inspect_node(adt, adt_size, off, "chosen", &chosen_loc, &is_chosen, &nc))
			return 0;
		if (is_chosen) {
			chosen_children = nc;
			found_chosen = 1;
			break;
		}
		if (!skip_node(adt, adt_size, &off))
			return 0;
	}
	if (!found_chosen)
		return 0;

	/* Scan depth-2 children of /chosen for `child_name`. */
	off = chosen_loc.props_end;
	for (uint32_t i = 0; i < chosen_children; i++) {
		int matched = 0;
		struct adt_node_loc cloc;
		if (!inspect_node(adt, adt_size, off, child_name, &cloc, &matched, (uint32_t *)0))
			return 0;
		if (matched) {
			*out_loc = cloc;
			return 1;
		}
		if (!skip_node(adt, adt_size, &off))
			return 0;
	}
	return 0;
}

int adt_read_chosen_child_prop(uintptr_t adt, uint32_t adt_size,
			       const char *child_name, const char *prop_name,
			       void *out, uint32_t max_len, uint32_t *out_len)
{
	if (!prop_name || !prop_name[0])
		return 0;
	struct adt_node_loc loc;
	if (!find_chosen_child(adt, adt_size, child_name, &loc))
		return 0;

	uint32_t off = loc.props_start;
	for (uint32_t i = 0; i < loc.nprops; i++) {
		uint32_t sz = rd_le32(adt + off + ADT_PROP_NAME_LEN) & 0x7fffffffU;
		uint32_t al = align4_u32(sz);
		if (prop_name_eq(adt + off, prop_name)) {
			if (out && max_len) {
				uint32_t n = sz < max_len ? sz : max_len;
				uint8_t *dst = (uint8_t *)out;
				for (uint32_t k = 0; k < n; k++)
					dst[k] = rd_u8(adt + off + ADT_PROP_HDR_LEN + k);
			}
			if (out_len)
				*out_len = sz;
			return 1;
		}
		off += ADT_PROP_HDR_LEN + al;
	}
	return 0;
}

int adt_board_u64(uintptr_t adt, uint32_t adt_size, const char *prop_name, uint64_t *out)
{
	uint8_t buf[8];
	uint32_t len = 0;
	if (!adt_read_chosen_child_prop(adt, adt_size, "nami-board", prop_name, buf, sizeof(buf), &len))
		return 0;
	if (len == 8U) {
		if (out)
			*out = rd_le64((uintptr_t)buf);
		return 1;
	}
	if (len == 4U) {
		if (out)
			*out = (uint64_t)rd_le32((uintptr_t)buf);
		return 1;
	}
	return 0;
}

int adt_board_u32(uintptr_t adt, uint32_t adt_size, const char *prop_name, uint32_t *out)
{
	uint8_t buf[4];
	uint32_t len = 0;
	if (!adt_read_chosen_child_prop(adt, adt_size, "nami-board", prop_name, buf, sizeof(buf), &len))
		return 0;
	if (len != 4U)
		return 0;
	if (out)
		*out = rd_le32((uintptr_t)buf);
	return 1;
}

int adt_board_u32_cells(uintptr_t adt, uint32_t adt_size, const char *prop_name,
			uint32_t *a, uint32_t *b)
{
	uint8_t buf[8];
	uint32_t len = 0;
	if (!adt_read_chosen_child_prop(adt, adt_size, "nami-board", prop_name, buf, sizeof(buf), &len))
		return 0;
	if (len == 4U) {
		if (a) *a = rd_le32((uintptr_t)buf);
		if (b) *b = 0;
		return 1;
	}
	if (len == 8U) {
		if (a) *a = rd_le32((uintptr_t)buf);
		if (b) *b = rd_le32((uintptr_t)(buf + 4));
		return 2;
	}
	return 0;
}

static void memmove_dev(uintptr_t dst, uintptr_t src, uint32_t len)
{
	if (dst == src || len == 0)
		return;
	if (dst < src) {
		for (uint32_t i = 0; i < len; i++)
			wr_u8(dst + i, rd_u8(src + i));
	} else {
		for (uint32_t i = len; i > 0; i--)
			wr_u8(dst + i - 1, rd_u8(src + i - 1));
	}
}

static void write_prop_entry(uintptr_t at, const char *prop_name, const void *val, uint32_t val_len)
{
	uint32_t i = 0;
	while (i < ADT_PROP_NAME_LEN && prop_name[i]) {
		wr_u8(at + i, (uint8_t)prop_name[i]);
		i++;
	}
	while (i < ADT_PROP_NAME_LEN)
		wr_u8(at + i++, 0);
	wr_le32(at + ADT_PROP_NAME_LEN, val_len);
	const uint8_t *src = (const uint8_t *)val;
	for (uint32_t k = 0; k < val_len; k++)
		wr_u8(at + ADT_PROP_HDR_LEN + k, src[k]);
	uint32_t al = align4_u32(val_len);
	for (uint32_t k = val_len; k < al; k++)
		wr_u8(at + ADT_PROP_HDR_LEN + k, 0);
}

int adt_set_chosen_child_prop(uintptr_t adt, uint32_t *adt_size, uint32_t max_size,
			      const char *child_name, const char *prop_name,
			      const void *val, uint32_t val_len)
{
	if (!adt || !adt_size || !prop_name || !prop_name[0] || (!val && val_len))
		return 0;
	/* Ensure prop_name fits in ADT's 32-byte fixed NUL-terminated slot. */
	uint32_t nlen = 0;
	while (nlen < ADT_PROP_NAME_LEN && prop_name[nlen])
		nlen++;
	if (nlen == 0 || nlen >= ADT_PROP_NAME_LEN)
		return 0;

	uint32_t cur_size = *adt_size;
	struct adt_node_loc loc;
	if (!find_chosen_child(adt, cur_size, child_name, &loc))
		return 0;

	uint32_t new_al = align4_u32(val_len);

	/* 1. Check if property already exists in `/chosen/<child_name>`. */
	uint32_t off = loc.props_start;
	for (uint32_t i = 0; i < loc.nprops; i++) {
		uint32_t old_sz = rd_le32(adt + off + ADT_PROP_NAME_LEN) & 0x7fffffffU;
		uint32_t old_al = align4_u32(old_sz);
		if (prop_name_eq(adt + off, prop_name)) {
			uint32_t old_end = off + ADT_PROP_HDR_LEN + old_al;
			uint32_t new_end = off + ADT_PROP_HDR_LEN + new_al;
			uint32_t tail_len = cur_size - old_end;
			if (new_al > old_al) {
				uint32_t grow = new_al - old_al;
				if (grow > max_size - cur_size)
					return 0;
				memmove_dev(adt + new_end, adt + old_end, tail_len);
				*adt_size = cur_size + grow;
			} else if (new_al < old_al) {
				uint32_t shrink = old_al - new_al;
				memmove_dev(adt + new_end, adt + old_end, tail_len);
				*adt_size = cur_size - shrink;
			}
			write_prop_entry(adt + off, prop_name, val, val_len);
			return 1;
		}
		off += ADT_PROP_HDR_LEN + old_al;
	}

	/* 2. Insert new property at the end of `/chosen/<child_name>`'s property list. */
	uint32_t entry_bytes = ADT_PROP_HDR_LEN + new_al;
	if (entry_bytes > max_size - cur_size)
		return 0;
	uint32_t insert_off = loc.props_end;
	uint32_t tail_len = cur_size - insert_off;
	memmove_dev(adt + insert_off + entry_bytes, adt + insert_off, tail_len);
	write_prop_entry(adt + insert_off, prop_name, val, val_len);
	wr_le32(adt + loc.node_off, loc.nprops + 1U);
	*adt_size = cur_size + entry_bytes;
	return 1;
}
