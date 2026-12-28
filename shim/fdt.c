/*
 * Freestanding, zero-allocation, Device-memory-safe Flattened Device Tree (FDT)
 * parser for the NamiOS ARM64 boot shim.
 *
 * All 32-bit loads are 4-byte aligned via volatile accesses; strings are read
 * byte-by-byte so this stays safe with the MMU off (-mstrict-align) and also
 * dual-compiles directly on the host for unit tests.
 *
 * No pointer tables in static storage (preserves zero R_AARCH64_ABS64 relocs).
 */
#include "fdt.h"

#define FDT_MAGIC		0xd00dfeedU
#define FDT_BEGIN_NODE		1U
#define FDT_END_NODE		2U
#define FDT_PROP		3U
#define FDT_NOP			4U
#define FDT_END			9U

#define FDT_MAX_DEPTH		16
#define FDT_DEFAULT_MAX_SIZE	(8U * 1024U * 1024U)
#define LINUX_KEY_VOLUMEUP	115U	/* 0x73 */

static inline uint8_t rd_u8(uintptr_t a)
{
	return *(volatile const uint8_t *)a;
}

static inline uint32_t be32(uintptr_t a)
{
	return __builtin_bswap32(*(volatile const uint32_t *)a);
}

static inline uintptr_t align4(uintptr_t a)
{
	return (a + 3UL) & ~3UL;
}

static int streq_dev(uintptr_t dev_s, uintptr_t limit, const char *want)
{
	while (dev_s < limit) {
		uint8_t c = rd_u8(dev_s++);
		uint8_t w = (uint8_t)*want++;
		if (c != w)
			return 0;
		if (c == 0)
			return 1;
	}
	return 0;
}

static int strprefix_dev(uintptr_t dev_s, uintptr_t limit, const char *prefix)
{
	while (*prefix) {
		if (dev_s >= limit || rd_u8(dev_s++) != (uint8_t)*prefix++)
			return 0;
	}
	return 1;
}

static int strcontains_dev(uintptr_t dev_s, uint32_t len, const char *sub)
{
	if (!sub[0])
		return 1;
	for (uint32_t i = 0; i < len; i++) {
		uint32_t j = 0;
		while (sub[j] && i + j < len && rd_u8(dev_s + i + j) == (uint8_t)sub[j])
			j++;
		if (!sub[j])
			return 1;
	}
	return 0;
}

static int strlist_has(uintptr_t prop, uint32_t len, const char *want)
{
	uint32_t pos = 0;
	while (pos < len) {
		uint32_t start = pos;
		while (pos < len && rd_u8(prop + pos) != 0)
			pos++;
		uint32_t slen = pos - start;
		uint32_t k = 0;
		while (k < slen && want[k] && rd_u8(prop + start + k) == (uint8_t)want[k])
			k++;
		if (k == slen && want[k] == 0)
			return 1;
		if (pos < len)
			pos++;
	}
	return 0;
}

static int strlist_contains(uintptr_t prop, uint32_t len, const char *sub)
{
	uint32_t pos = 0;
	while (pos < len) {
		uint32_t start = pos;
		while (pos < len && rd_u8(prop + pos) != 0)
			pos++;
		if (strcontains_dev(prop + start, pos - start, sub))
			return 1;
		if (pos < len)
			pos++;
	}
	return 0;
}

static int strlist_index(uintptr_t prop, uint32_t len, const char *want)
{
	int idx = 0;
	uint32_t pos = 0;
	while (pos < len) {
		uint32_t start = pos;
		while (pos < len && rd_u8(prop + pos) != 0)
			pos++;
		uint32_t slen = pos - start;
		uint32_t k = 0;
		while (k < slen && want[k] && rd_u8(prop + start + k) == (uint8_t)want[k])
			k++;
		if (k == slen && want[k] == 0)
			return idx;
		idx++;
		if (pos < len)
			pos++;
	}
	return -1;
}

static uintptr_t skip_str_bounded(uintptr_t p, uintptr_t end)
{
	while (p < end && rd_u8(p) != 0)
		p++;
	return p < end ? p + 1 : end;
}

static uint64_t read_cells(uintptr_t p, uint32_t ncells)
{
	if (ncells == 1)
		return (uint64_t)be32(p);
	if (ncells == 2)
		return ((uint64_t)be32(p) << 32) | (uint64_t)be32(p + 4);
	/* Support >2 cells by taking the low 64 bits. */
	uintptr_t lo = p + (uintptr_t)(ncells - 2U) * 4UL;
	return ((uint64_t)be32(lo) << 32) | (uint64_t)be32(lo + 4);
}

static int fdt_bounds(uintptr_t fdt, uintptr_t *struct_start, uintptr_t *struct_end,
		      uintptr_t *strings, uintptr_t *strings_end)
{
	uint32_t total = fdt_totalsize(fdt, FDT_DEFAULT_MAX_SIZE);
	if (!total)
		return 0;
	uint32_t off_struct = be32(fdt + 8);
	uint32_t off_strings = be32(fdt + 12);
	uint32_t sz_strings = be32(fdt + 32);
	uint32_t sz_struct = be32(fdt + 36);

	if ((off_struct & 3U) || off_struct > total || sz_struct > total - off_struct)
		return 0;
	if (off_strings > total || sz_strings > total - off_strings)
		return 0;
	*struct_start = fdt + off_struct;
	*struct_end = fdt + off_struct + (sz_struct ? sz_struct : total - off_struct);
	*strings = fdt + off_strings;
	*strings_end = fdt + off_strings + (sz_strings ? sz_strings : total - off_strings);
	return 1;
}

uint32_t fdt_totalsize(uintptr_t fdt, uint32_t max_size)
{
	if (!fdt || (fdt & 3UL) || be32(fdt) != FDT_MAGIC)
		return 0;
	uint32_t total = be32(fdt + 4);
	uint32_t off_struct = be32(fdt + 8);
	uint32_t off_strings = be32(fdt + 12);
	if (total < 40 || total > max_size || off_struct < 40 || off_struct >= total ||
	    off_strings < 40 || off_strings > total)
		return 0;
	return total;
}

uintptr_t fdt_find_appended_dtb(uintptr_t base, uintptr_t len)
{
	if (!base || len < 40UL)
		return FDT_APPENDED_NOT_FOUND;
	uintptr_t start = (0UL - base) & 3UL;
	for (uintptr_t off = start; off + 40UL <= len; off += 4UL) {
		uintptr_t remaining = len - off;
		uint32_t max_size = remaining > 0xffffffffUL ? 0xffffffffU
							     : (uint32_t)remaining;
		uint32_t total = fdt_totalsize(base + off, max_size);
		if (total && (uintptr_t)total <= remaining)
			return off;
	}
	return FDT_APPENDED_NOT_FOUND;
}

int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out)
{
	uintptr_t p, end, strings, str_end;
	if (!fdt_bounds(fdt, &p, &end, &strings, &str_end))
		return 0;
	int depth = 0, in_chosen = 0;

	while (p + 4 <= end) {
		uint32_t tok = be32(p);
		p += 4;
		switch (tok) {
		case FDT_BEGIN_NODE: {
			uintptr_t name = p;
			depth++;
			in_chosen = (depth == 2 && streq_dev(name, end, "chosen"));
			p = align4(skip_str_bounded(p, end));
			break;
		}
		case FDT_END_NODE:
			if (in_chosen)
				return 0;
			if (depth > 0)
				depth--;
			break;
		case FDT_PROP: {
			if (p + 8 > end)
				return 0;
			uint32_t len = be32(p), nameoff = be32(p + 4);
			uintptr_t val = p + 8;
			if (len > end - val)
				return 0;
			if (in_chosen && nameoff < str_end - strings &&
			    streq_dev(strings + nameoff, str_end, prop)) {
				if (len == 4)
					*out = be32(val);
				else if (len == 8)
					*out = ((uint64_t)be32(val) << 32) | be32(val + 4);
				else
					return 0;
				return 1;
			}
			p = align4(val + len);
			break;
		}
		case FDT_NOP:
			break;
		default:
			return 0;
		}
	}
	return 0;
}

int fdt_chosen_u32_cells(uintptr_t fdt, const char *prop, uint32_t *a, uint32_t *b)
{
	uintptr_t p, end, strings, str_end;
	if (!fdt_bounds(fdt, &p, &end, &strings, &str_end))
		return 0;
	int depth = 0, in_chosen = 0;

	while (p + 4 <= end) {
		uint32_t tok = be32(p);
		p += 4;
		switch (tok) {
		case FDT_BEGIN_NODE: {
			uintptr_t name = p;
			depth++;
			in_chosen = (depth == 2 && streq_dev(name, end, "chosen"));
			p = align4(skip_str_bounded(p, end));
			break;
		}
		case FDT_END_NODE:
			if (in_chosen)
				return 0;
			if (depth > 0)
				depth--;
			break;
		case FDT_PROP: {
			if (p + 8 > end)
				return 0;
			uint32_t len = be32(p), nameoff = be32(p + 4);
			uintptr_t val = p + 8;
			if (len > end - val)
				return 0;
			if (in_chosen && nameoff < str_end - strings &&
			    streq_dev(strings + nameoff, str_end, prop)) {
				if (len == 4) {
					if (a) *a = be32(val);
					if (b) *b = 0;
					return 1;
				}
				if (len == 8) {
					if (a) *a = be32(val);
					if (b) *b = be32(val + 4);
					return 2;
				}
				return 0;
			}
			p = align4(val + len);
			break;
		}
		case FDT_NOP:
			break;
		default:
			return 0;
		}
	}
	return 0;
}

/* --- Structured single-pass tree walker with ancestor cells/ranges --- */

struct fdt_level {
	uint32_t addr_cells;
	uint32_t size_cells;
	uintptr_t ranges_ptr;
	uint32_t ranges_len;
	int has_ranges;
	int disabled;
	int is_reserved_mem;
	int is_gpio_keys;
	int is_spmi_pmic;
	uint32_t pmic_sid;
};

struct fdt_node_view {
	int depth;
	uintptr_t name_ptr;
	uintptr_t name_end;
	uintptr_t compat_ptr;
	uint32_t compat_len;
	uintptr_t status_ptr;
	uint32_t status_len;
	uintptr_t devtype_ptr;
	uint32_t devtype_len;
	uintptr_t label_ptr;
	uint32_t label_len;
	uintptr_t reg_ptr;
	uint32_t reg_len;
	uintptr_t reg_names_ptr;
	uint32_t reg_names_len;
	uintptr_t model_ptr;
	uint32_t model_len;
	uintptr_t format_ptr;
	uint32_t format_len;
	uintptr_t gpios_ptr;
	uint32_t gpios_len;
	uint32_t phandle;
	int has_phandle;
	uint32_t width, height, stride;
	int has_width, has_height, has_stride;
	uint32_t qcom_ee;
	int has_qcom_ee;
	uint64_t gicr_stride;
	int has_gicr_stride;
	uint32_t linux_code;
	int has_linux_code;
	uintptr_t method_ptr;
	uint32_t method_len;
	uint32_t sys_reset_id;
	int has_sys_reset_id;
	int has_qcom_sys_reset;
	int has_qcom_store_reason;
};

static void clear_view(struct fdt_node_view *v, int depth, uintptr_t name, uintptr_t end)
{
	v->depth = depth;
	v->name_ptr = name;
	v->name_end = end;
	v->compat_ptr = 0; v->compat_len = 0;
	v->status_ptr = 0; v->status_len = 0;
	v->devtype_ptr = 0; v->devtype_len = 0;
	v->label_ptr = 0; v->label_len = 0;
	v->reg_ptr = 0; v->reg_len = 0;
	v->reg_names_ptr = 0; v->reg_names_len = 0;
	v->model_ptr = 0; v->model_len = 0;
	v->format_ptr = 0; v->format_len = 0;
	v->gpios_ptr = 0; v->gpios_len = 0;
	v->phandle = 0; v->has_phandle = 0;
	v->width = 0; v->height = 0; v->stride = 0;
	v->has_width = 0; v->has_height = 0; v->has_stride = 0;
	v->qcom_ee = 0; v->has_qcom_ee = 0;
	v->gicr_stride = 0; v->has_gicr_stride = 0;
	v->linux_code = 0; v->has_linux_code = 0;
	v->method_ptr = 0; v->method_len = 0;
	v->sys_reset_id = 0; v->has_sys_reset_id = 0;
	v->has_qcom_sys_reset = 0;
	v->has_qcom_store_reason = 0;
}

static int node_is_disabled(const struct fdt_node_view *v)
{
	if (!v->status_ptr || !v->status_len)
		return 0;
	if (strlist_has(v->status_ptr, v->status_len, "okay") ||
	    strlist_has(v->status_ptr, v->status_len, "ok"))
		return 0;
	return 1;
}

/* Translate a child address at `depth` through ancestor `ranges` up to CPU PA. */
static uint64_t translate_addr(const struct fdt_level *stack, int depth, uint64_t addr)
{
	for (int lvl = depth - 1; lvl >= 2; lvl--) {
		const struct fdt_level *bus = &stack[lvl];
		if (!bus->has_ranges || bus->ranges_len == 0)
			continue;
		uint32_t cac = bus->addr_cells ? bus->addr_cells : 2;
		uint32_t pac = stack[lvl - 1].addr_cells ? stack[lvl - 1].addr_cells : 2;
		uint32_t csc = bus->size_cells ? bus->size_cells : 1;
		uint32_t entry_bytes = (cac + pac + csc) * 4U;
		if (!entry_bytes)
			continue;
		for (uint32_t off = 0; off + entry_bytes <= bus->ranges_len; off += entry_bytes) {
			uintptr_t ep = bus->ranges_ptr + off;
			uint64_t cbase = read_cells(ep, cac);
			uint64_t pbase = read_cells(ep + (uintptr_t)cac * 4UL, pac);
			uint64_t rlen = read_cells(ep + (uintptr_t)(cac + pac) * 4UL, csc);
			if (addr >= cbase && (rlen == 0 || addr - cbase < rlen)) {
				addr = pbase + (addr - cbase);
				break;
			}
		}
	}
	return addr;
}

static int read_reg_entry(const struct fdt_level *stack, const struct fdt_node_view *v,
			  uint32_t index, int translate, uint64_t *out_pa, uint64_t *out_size)
{
	if (!v->reg_ptr || !v->reg_len || v->depth < 2 || v->depth >= FDT_MAX_DEPTH)
		return 0;
	uint32_t ac = stack[v->depth - 1].addr_cells;
	uint32_t sc = stack[v->depth - 1].size_cells;
	if (!ac || ac > 4 || sc > 4)
		return 0;
	uint32_t stride = (ac + sc) * 4U;
	uint64_t off = (uint64_t)index * stride;
	if (off + stride > v->reg_len)
		return 0;
	uint64_t addr = read_cells(v->reg_ptr + (uintptr_t)off, ac);
	uint64_t sz = sc ? read_cells(v->reg_ptr + (uintptr_t)off + (uintptr_t)ac * 4UL, sc) : 0;
	if (translate)
		addr = translate_addr(stack, v->depth, addr);
	if (out_pa)
		*out_pa = addr;
	if (out_size)
		*out_size = sz;
	return 1;
}

typedef int (*fdt_visit_fn)(const struct fdt_level *stack, const struct fdt_node_view *v, void *ctx);

static void fdt_walk(uintptr_t fdt, fdt_visit_fn fn, void *ctx)
{
	uintptr_t p, end, strings, str_end;
	if (!fdt_bounds(fdt, &p, &end, &strings, &str_end))
		return;

	struct fdt_level stack[FDT_MAX_DEPTH];
	struct fdt_node_view cur;
	int depth = 0;
	int cur_pending = 0;

	/* Slot 0 is synthetic parent of root. */
	stack[0].addr_cells = 2;
	stack[0].size_cells = 1;
	stack[0].ranges_ptr = 0;
	stack[0].ranges_len = 0;
	stack[0].has_ranges = 0;
	stack[0].disabled = 0;
	stack[0].is_reserved_mem = 0;
	stack[0].is_gpio_keys = 0;
	stack[0].is_spmi_pmic = 0;
	stack[0].pmic_sid = 0;

	while (p + 4 <= end) {
		uint32_t tok = be32(p);
		p += 4;
		if (tok == FDT_BEGIN_NODE) {
			if (cur_pending && depth > 0 && depth < FDT_MAX_DEPTH) {
				stack[depth].disabled = stack[depth - 1].disabled || node_is_disabled(&cur);
				stack[depth].is_reserved_mem = (depth == 2 &&
					strprefix_dev(cur.name_ptr, cur.name_end, "reserved-memory"));
				stack[depth].is_gpio_keys = (cur.compat_ptr &&
					strlist_has(cur.compat_ptr, cur.compat_len, "gpio-keys"));
				stack[depth].is_spmi_pmic = (cur.compat_ptr &&
					strlist_has(cur.compat_ptr, cur.compat_len, "qcom,spmi-pmic"));
				if (stack[depth].is_spmi_pmic && cur.reg_ptr && cur.reg_len >= 4)
					stack[depth].pmic_sid = be32(cur.reg_ptr);
				cur_pending = 0;
				if (!stack[depth].disabled && fn(stack, &cur, ctx))
					return;
			}
			uintptr_t name = p;
			p = align4(skip_str_bounded(p, end));
			depth++;
			if (depth < FDT_MAX_DEPTH) {
				stack[depth].addr_cells = 2;
				stack[depth].size_cells = 1;
				stack[depth].ranges_ptr = 0;
				stack[depth].ranges_len = 0;
				stack[depth].has_ranges = 0;
				stack[depth].disabled = stack[depth - 1].disabled;
				stack[depth].is_reserved_mem = 0;
				stack[depth].is_gpio_keys = 0;
				stack[depth].is_spmi_pmic = 0;
				stack[depth].pmic_sid = 0;
				clear_view(&cur, depth, name, p);
				cur_pending = 1;
			} else {
				cur_pending = 0;
			}
		} else if (tok == FDT_END_NODE) {
			if (cur_pending && depth > 0 && depth < FDT_MAX_DEPTH) {
				stack[depth].disabled = stack[depth - 1].disabled || node_is_disabled(&cur);
				cur_pending = 0;
				if (!stack[depth].disabled && fn(stack, &cur, ctx))
					return;
			}
			if (depth > 0)
				depth--;
			cur_pending = 0;
		} else if (tok == FDT_PROP) {
			if (p + 8 > end)
				return;
			uint32_t len = be32(p), nameoff = be32(p + 4);
			uintptr_t val = p + 8;
			if (len > end - val)
				return;
			if (cur_pending && depth > 0 && depth < FDT_MAX_DEPTH &&
			    nameoff < str_end - strings) {
				uintptr_t pn = strings + nameoff;
				if (streq_dev(pn, str_end, "#address-cells") && len == 4) {
					stack[depth].addr_cells = be32(val);
				} else if (streq_dev(pn, str_end, "#size-cells") && len == 4) {
					stack[depth].size_cells = be32(val);
				} else if (streq_dev(pn, str_end, "ranges")) {
					stack[depth].has_ranges = 1;
					stack[depth].ranges_ptr = val;
					stack[depth].ranges_len = len;
				} else if (streq_dev(pn, str_end, "compatible")) {
					cur.compat_ptr = val;
					cur.compat_len = len;
				} else if (streq_dev(pn, str_end, "status")) {
					cur.status_ptr = val;
					cur.status_len = len;
				} else if (streq_dev(pn, str_end, "device_type")) {
					cur.devtype_ptr = val;
					cur.devtype_len = len;
				} else if (streq_dev(pn, str_end, "label")) {
					cur.label_ptr = val;
					cur.label_len = len;
				} else if (streq_dev(pn, str_end, "reg")) {
					cur.reg_ptr = val;
					cur.reg_len = len;
				} else if (streq_dev(pn, str_end, "reg-names")) {
					cur.reg_names_ptr = val;
					cur.reg_names_len = len;
				} else if (streq_dev(pn, str_end, "model")) {
					cur.model_ptr = val;
					cur.model_len = len;
				} else if (streq_dev(pn, str_end, "format")) {
					cur.format_ptr = val;
					cur.format_len = len;
				} else if (streq_dev(pn, str_end, "gpios")) {
					cur.gpios_ptr = val;
					cur.gpios_len = len;
				} else if ((streq_dev(pn, str_end, "phandle") ||
					    streq_dev(pn, str_end, "linux,phandle")) && len == 4) {
					cur.phandle = be32(val);
					cur.has_phandle = 1;
				} else if (streq_dev(pn, str_end, "width") && len == 4) {
					cur.width = be32(val);
					cur.has_width = 1;
				} else if (streq_dev(pn, str_end, "height") && len == 4) {
					cur.height = be32(val);
					cur.has_height = 1;
				} else if (streq_dev(pn, str_end, "stride") && len == 4) {
					cur.stride = be32(val);
					cur.has_stride = 1;
				} else if (streq_dev(pn, str_end, "qcom,ee") && len == 4) {
					cur.qcom_ee = be32(val);
					cur.has_qcom_ee = 1;
				} else if (streq_dev(pn, str_end, "redistributor-stride") &&
					   (len == 4 || len == 8)) {
					cur.gicr_stride = (len == 8) ? read_cells(val, 2) : be32(val);
					cur.has_gicr_stride = 1;
				} else if (streq_dev(pn, str_end, "linux,code") && len == 4) {
					cur.linux_code = be32(val);
					cur.has_linux_code = 1;
				} else if (streq_dev(pn, str_end, "method")) {
					cur.method_ptr = val;
					cur.method_len = len;
				} else if (streq_dev(pn, str_end, "sys_reset") && len == 4) {
					cur.sys_reset_id = be32(val);
					cur.has_sys_reset_id = 1;
				} else if (streq_dev(pn, str_end, "qcom,system-reset")) {
					cur.has_qcom_sys_reset = 1;
				} else if (streq_dev(pn, str_end, "qcom,store-hard-reset-reason")) {
					cur.has_qcom_store_reason = 1;
				}
			}
			p = align4(val + len);
		} else if (tok == FDT_NOP) {
			continue;
		} else {
			return;
		}
	}
}

/* --- Public query helpers --- */

struct root_str_ctx {
	char *out;
	uint32_t cap;
	uint32_t len;
	int want_compat;
};

static int visit_root_str(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	(void)stack;
	struct root_str_ctx *c = (struct root_str_ctx *)arg;
	if (v->depth != 1)
		return 1;	/* past root */
	uintptr_t src = c->want_compat ? v->compat_ptr : v->model_ptr;
	uint32_t slen = c->want_compat ? v->compat_len : v->model_len;
	if (!src || !slen || c->cap < 2)
		return 1;
	uint32_t max_copy = c->want_compat ? (c->cap - 2) : (c->cap - 1);
	uint32_t n = slen < max_copy ? slen : max_copy;
	for (uint32_t i = 0; i < n; i++)
		c->out[i] = (char)rd_u8(src + i);
	if (c->want_compat) {
		c->out[n] = 0;
		c->out[n + 1] = 0;
		c->len = n;
	} else {
		while (n > 0 && c->out[n - 1] == 0)
			n--;
		c->out[n] = 0;
		c->len = n;
	}
	return 1;
}

uint32_t fdt_root_model(uintptr_t fdt, char *out, uint32_t cap)
{
	if (!out || cap == 0)
		return 0;
	out[0] = 0;
	struct root_str_ctx ctx = { out, cap, 0, 0 };
	fdt_walk(fdt, visit_root_str, &ctx);
	return ctx.len;
}

uint32_t fdt_root_compat(uintptr_t fdt, char *out, uint32_t cap)
{
	if (!out || cap < 2)
		return 0;
	out[0] = 0;
	out[1] = 0;
	struct root_str_ctx ctx = { out, cap, 0, 1 };
	fdt_walk(fdt, visit_root_str, &ctx);
	return ctx.len;
}

struct compat_sub_ctx {
	const char *sub;
	int found;
};

static int visit_root_compat_sub(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	(void)stack;
	struct compat_sub_ctx *c = (struct compat_sub_ctx *)arg;
	if (v->depth != 1)
		return 1;
	if (v->compat_ptr && v->compat_len)
		c->found = strlist_contains(v->compat_ptr, v->compat_len, c->sub);
	return 1;
}

int fdt_root_compat_contains(uintptr_t fdt, const char *substr)
{
	if (!substr)
		return 0;
	struct compat_sub_ctx ctx = { substr, 0 };
	fdt_walk(fdt, visit_root_compat_sub, &ctx);
	return ctx.found;
}

struct mem_ctx {
	struct fdt_mem_region *out;
	int max_regions;
	int count;
};

static int visit_memory(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct mem_ctx *c = (struct mem_ctx *)arg;
	if (v->depth != 2 || !v->reg_ptr || !v->reg_len)
		return 0;
	int is_mem = 0;
	if (v->devtype_ptr && strlist_has(v->devtype_ptr, v->devtype_len, "memory"))
		is_mem = 1;
	else if (streq_dev(v->name_ptr, v->name_end, "memory") ||
		 strprefix_dev(v->name_ptr, v->name_end, "memory@"))
		is_mem = 1;
	if (!is_mem)
		return 0;

	uint32_t ac = stack[1].addr_cells ? stack[1].addr_cells : 2;
	uint32_t sc = stack[1].size_cells ? stack[1].size_cells : 2;
	uint32_t stride = (ac + sc) * 4U;
	if (!stride)
		return 0;
	uint32_t n = v->reg_len / stride;
	for (uint32_t i = 0; i < n && c->count < c->max_regions; i++) {
		uint64_t base = 0, size = 0;
		if (read_reg_entry(stack, v, i, 0, &base, &size) && size != 0) {
			c->out[c->count].base = base;
			c->out[c->count].size = size;
			c->count++;
		}
	}
	return 0;
}

int fdt_memory_ranges(uintptr_t fdt, struct fdt_mem_region *out, int max_regions)
{
	if (!out || max_regions <= 0)
		return 0;
	struct mem_ctx ctx = { out, max_regions, 0 };
	fdt_walk(fdt, visit_memory, &ctx);
	return ctx.count;
}

static int visit_reserved_memory(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct mem_ctx *c = (struct mem_ctx *)arg;
	if (v->depth < 3 || !stack[v->depth - 1].is_reserved_mem || !v->reg_ptr || !v->reg_len)
		return 0;
	uint32_t ac = stack[v->depth - 1].addr_cells;
	uint32_t sc = stack[v->depth - 1].size_cells;
	if (!ac || ac > 4 || !sc || sc > 4)
		return 0;
	uint32_t stride = (ac + sc) * 4U;
	uint32_t n = v->reg_len / stride;
	for (uint32_t i = 0; i < n && c->count < c->max_regions; i++) {
		uint64_t base = 0, size = 0;
		if (read_reg_entry(stack, v, i, 1, &base, &size) && size != 0 && base + size > base) {
			c->out[c->count].base = base;
			c->out[c->count].size = size;
			c->count++;
		}
	}
	return 0;
}

int fdt_reserved_ranges(uintptr_t fdt, struct fdt_mem_region *out, int max_regions)
{
	if (!out || max_regions <= 0)
		return 0;
	uint32_t total = fdt_totalsize(fdt, FDT_DEFAULT_MAX_SIZE);
	if (!total)
		return 0;

	struct mem_ctx ctx = { out, max_regions, 0 };

	/* 1. FDT header /memreserve/ block (off_mem_rsvmap at +16): BE (u64 addr, u64 size) pairs. */
	uint32_t off_rsv = be32(fdt + 16);
	if (off_rsv >= 40U && (off_rsv & 3U) == 0 && off_rsv < total) {
		uintptr_t p = fdt + off_rsv;
		uintptr_t limit = fdt + total;
		while (p + 16 <= limit) {
			uint64_t addr = read_cells(p, 2);
			uint64_t size = read_cells(p + 8, 2);
			p += 16;
			if (addr == 0 && size == 0)
				break;
			if (size != 0 && addr + size > addr && ctx.count < ctx.max_regions) {
				ctx.out[ctx.count].base = addr;
				ctx.out[ctx.count].size = size;
				ctx.count++;
			}
		}
	}

	/* 2. Fixed `reg` children under /reserved-memory. */
	fdt_walk(fdt, visit_reserved_memory, &ctx);
	return ctx.count;
}

struct compat_reg_ctx {
	const char *compat;
	const char *reg_name;
	uint32_t reg_index;
	uint64_t pa;
	uint64_t size;
	int found;
};

static int visit_compat_reg(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct compat_reg_ctx *c = (struct compat_reg_ctx *)arg;
	if (!v->compat_ptr || !strlist_has(v->compat_ptr, v->compat_len, c->compat))
		return 0;
	uint32_t idx = c->reg_index;
	if (c->reg_name) {
		if (v->reg_names_ptr && v->reg_names_len) {
			int named = strlist_index(v->reg_names_ptr, v->reg_names_len, c->reg_name);
			if (named >= 0)
				idx = (uint32_t)named;
			else if (idx == 0xffffffffU)
				return 0;
		} else if (idx == 0xffffffffU) {
			return 0;
		}
	}
	if (read_reg_entry(stack, v, idx, 1, &c->pa, &c->size)) {
		c->found = 1;
		return 1;
	}
	return 0;
}

int fdt_find_compat_reg(uintptr_t fdt, const char *compat, const char *reg_name,
			uint32_t reg_index, uint64_t *out_pa, uint64_t *out_size)
{
	if (!compat)
		return 0;
	struct compat_reg_ctx ctx = { compat, reg_name, reg_index, 0, 0, 0 };
	fdt_walk(fdt, visit_compat_reg, &ctx);
	if (!ctx.found)
		return 0;
	if (out_pa)
		*out_pa = ctx.pa;
	if (out_size)
		*out_size = ctx.size;
	return 1;
}

struct simple_fb_ctx {
	struct fdt_fb_info *out;
	int found;
};

static int visit_simple_fb(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct simple_fb_ctx *c = (struct simple_fb_ctx *)arg;
	if (!v->compat_ptr || !strlist_has(v->compat_ptr, v->compat_len, "simple-framebuffer"))
		return 0;
	if (!v->has_width || !v->has_height || v->width < 64 || v->height < 64)
		return 0;
	if (v->format_ptr && v->format_len) {
		if (!strlist_has(v->format_ptr, v->format_len, "a8r8g8b8") &&
		    !strlist_has(v->format_ptr, v->format_len, "x8r8g8b8") &&
		    !strlist_has(v->format_ptr, v->format_len, "a8b8g8r8") &&
		    !strlist_has(v->format_ptr, v->format_len, "x8b8g8r8"))
			return 0;
	}
	uint64_t base = 0, size = 0;
	if (!read_reg_entry(stack, v, 0, 1, &base, &size) || !base)
		return 0;
	uint32_t stride = v->has_stride && v->stride ? v->stride : v->width * 4U;
	if (stride < v->width * 4U)
		return 0;
	uint64_t min_size = (uint64_t)stride * v->height;
	if (size == 0)
		size = min_size;
	if (size < min_size)
		return 0;
	c->out->base = base;
	c->out->size = size;
	c->out->width = v->width;
	c->out->height = v->height;
	c->out->stride = stride;
	c->out->bpp = 32;
	c->out->is_simple_fb = 1;
	c->found = 1;
	return 1;
}

int fdt_find_simple_fb(uintptr_t fdt, struct fdt_fb_info *out)
{
	if (!out)
		return 0;
	struct simple_fb_ctx ctx = { out, 0 };
	fdt_walk(fdt, visit_simple_fb, &ctx);
	return ctx.found;
}

struct splash_ctx {
	uint64_t base;
	uint64_t size;
	int found;
};

static int visit_cont_splash(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct splash_ctx *c = (struct splash_ctx *)arg;
	if (v->depth < 3 || !stack[v->depth - 1].is_reserved_mem)
		return 0;
	int match = strprefix_dev(v->name_ptr, v->name_end, "cont_splash_region");
	if (!match && v->label_ptr && strlist_has(v->label_ptr, v->label_len, "cont_splash_region"))
		match = 1;
	if (!match)
		return 0;
	if (read_reg_entry(stack, v, 0, 1, &c->base, &c->size) && c->base && c->size) {
		c->found = 1;
		return 1;
	}
	return 0;
}

int fdt_find_cont_splash(uintptr_t fdt, uint64_t *out_base, uint64_t *out_size)
{
	struct splash_ctx ctx = { 0, 0, 0 };
	fdt_walk(fdt, visit_cont_splash, &ctx);
	if (!ctx.found)
		return 0;
	if (out_base)
		*out_base = ctx.base;
	if (out_size)
		*out_size = ctx.size;
	return 1;
}

int fdt_find_framebuffer(uintptr_t fdt, struct fdt_fb_info *out)
{
	if (!out)
		return 0;
	if (fdt_find_simple_fb(fdt, out))
		return 1;
	uint64_t base = 0, size = 0;
	if (fdt_find_cont_splash(fdt, &base, &size)) {
		out->base = base;
		out->size = size;
		out->width = 0;
		out->height = 0;
		out->stride = 0;
		out->bpp = 0;
		out->is_simple_fb = 0;
		return 1;
	}
	return 0;
}

struct spmi_ctx {
	struct fdt_spmi_info *out;
	int found;
};

static int visit_spmi(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct spmi_ctx *c = (struct spmi_ctx *)arg;
	if (!v->compat_ptr || !strlist_has(v->compat_ptr, v->compat_len, "qcom,spmi-pmic-arb"))
		return 0;
	int idx_core = 0, idx_chnls = 1, idx_obs = 2, idx_cnfg = 4;
	if (v->reg_names_ptr && v->reg_names_len) {
		idx_core = strlist_index(v->reg_names_ptr, v->reg_names_len, "core");
		idx_chnls = strlist_index(v->reg_names_ptr, v->reg_names_len, "chnls");
		idx_obs = strlist_index(v->reg_names_ptr, v->reg_names_len, "obsrvr");
		idx_cnfg = strlist_index(v->reg_names_ptr, v->reg_names_len, "cnfg");
		if (idx_core < 0 || idx_chnls < 0 || idx_obs < 0 || idx_cnfg < 0)
			return 0;
	}
	uint64_t core = 0, chnls = 0, obs = 0, cnfg = 0;
	if (!read_reg_entry(stack, v, (uint32_t)idx_core, 1, &core, 0) ||
	    !read_reg_entry(stack, v, (uint32_t)idx_chnls, 1, &chnls, 0) ||
	    !read_reg_entry(stack, v, (uint32_t)idx_obs, 1, &obs, 0) ||
	    !read_reg_entry(stack, v, (uint32_t)idx_cnfg, 1, &cnfg, 0))
		return 0;
	c->out->core = core;
	c->out->chnls = chnls;
	c->out->obsrvr = obs;
	c->out->cnfg = cnfg;
	c->out->ee = (v->has_qcom_ee && v->qcom_ee < 16U) ? v->qcom_ee : 0U;
	c->found = 1;
	return 1;
}

int fdt_find_spmi(uintptr_t fdt, struct fdt_spmi_info *out)
{
	if (!out)
		return 0;
	struct spmi_ctx ctx = { out, 0 };
	fdt_walk(fdt, visit_spmi, &ctx);
	return ctx.found;
}

struct gic_ctx {
	struct fdt_gic_info *out;
	int found;
};

static int visit_gic(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct gic_ctx *c = (struct gic_ctx *)arg;
	if (!v->compat_ptr || !strlist_has(v->compat_ptr, v->compat_len, "arm,gic-v3"))
		return 0;
	uint64_t gicd = 0, gicr = 0, gicr_sz = 0;
	if (!read_reg_entry(stack, v, 0, 1, &gicd, 0) ||
	    !read_reg_entry(stack, v, 1, 1, &gicr, &gicr_sz))
		return 0;
	c->out->gicd = gicd;
	c->out->gicr = gicr;
	c->out->gicr_size = gicr_sz;
	c->out->gicr_stride = (v->has_gicr_stride && v->gicr_stride) ? v->gicr_stride : 0x20000ULL;
	c->found = 1;
	return 1;
}

int fdt_find_gic(uintptr_t fdt, struct fdt_gic_info *out)
{
	if (!out)
		return 0;
	struct gic_ctx ctx = { out, 0 };
	fdt_walk(fdt, visit_gic, &ctx);
	return ctx.found;
}

struct volup_key_ctx {
	uint32_t phandle;
	uint32_t pin;
	uint32_t flags;
	int found;
};

static int visit_volup_key(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct volup_key_ctx *c = (struct volup_key_ctx *)arg;
	if (v->depth < 2 || !stack[v->depth - 1].is_gpio_keys)
		return 0;
	if (!v->has_linux_code || v->linux_code != LINUX_KEY_VOLUMEUP)
		return 0;
	if (!v->gpios_ptr || v->gpios_len < 8)
		return 0;
	c->phandle = be32(v->gpios_ptr);
	c->pin = be32(v->gpios_ptr + 4);
	c->flags = v->gpios_len >= 12 ? be32(v->gpios_ptr + 8) : 0;
	c->found = 1;
	return 1;
}

struct volup_ctrl_ctx {
	uint32_t phandle;
	uint32_t pin;
	uint32_t flags;
	struct fdt_volup_info *out;
	int found;
};

static int visit_volup_ctrl(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct volup_ctrl_ctx *c = (struct volup_ctrl_ctx *)arg;
	if (!v->has_phandle || v->phandle != c->phandle)
		return 0;
	if (!v->compat_ptr || !strlist_has(v->compat_ptr, v->compat_len, "qcom,spmi-gpio"))
		return 1;	/* matched phandle, but not a PMIC SPMI GPIO controller */
	if (!v->reg_ptr || v->reg_len < 4 || c->pin < 1U || c->pin > 32U)
		return 1;
	uint32_t base = be32(v->reg_ptr);
	for (int anc = v->depth - 1; anc >= 1; anc--) {
		if (stack[anc].is_spmi_pmic && stack[anc].pmic_sid <= 15U) {
			c->out->sid = stack[anc].pmic_sid;
			c->out->gpio_base = base + (c->pin - 1U) * 0x100U;
			c->out->active_low = (c->flags & 1U) != 0;
			c->found = 1;
			return 1;
		}
	}
	return 1;
}

int fdt_find_pmic_volup(uintptr_t fdt, struct fdt_volup_info *out)
{
	if (!out)
		return 0;
	struct volup_key_ctx kctx = { 0, 0, 0, 0 };
	fdt_walk(fdt, visit_volup_key, &kctx);
	if (!kctx.found || !kctx.phandle)
		return 0;
	struct volup_ctrl_ctx cctx = { kctx.phandle, kctx.pin, kctx.flags, out, 0 };
	fdt_walk(fdt, visit_volup_ctrl, &cctx);
	return cctx.found;
}

struct pon_ctx {
	struct fdt_pmic_pon_info *out;
	int found;
};

static int visit_pmic_pon(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	struct pon_ctx *c = (struct pon_ctx *)arg;
	if (!v->compat_ptr || !v->reg_ptr || v->reg_len < 4)
		return 0;
	int is_pon = strlist_has(v->compat_ptr, v->compat_len, "qcom,qpnp-power-on") ||
		     strlist_has(v->compat_ptr, v->compat_len, "qcom,pm8916-pon") ||
		     strlist_has(v->compat_ptr, v->compat_len, "qcom,pm8998-pon") ||
		     strlist_has(v->compat_ptr, v->compat_len, "qcom,pmk8350-pon");
	if (!is_pon)
		return 0;
	uint32_t base = be32(v->reg_ptr);
	if (!base)
		return 0;
	for (int anc = v->depth - 1; anc >= 1; anc--) {
		if (stack[anc].is_spmi_pmic && stack[anc].pmic_sid <= 15U) {
			c->out->sid = stack[anc].pmic_sid;
			c->out->base = base;
			c->out->has_system_reset = v->has_qcom_sys_reset;
			c->out->has_store_reason = v->has_qcom_store_reason;
			c->out->pshold_ctl = v->has_qcom_sys_reset ? (base + 0x5aU) : 0U;
			c->out->pshold_ctl2 = v->has_qcom_sys_reset ? (base + 0x5bU) : 0U;
			c->out->spare_reg = v->has_qcom_store_reason ? (base + 0x8fU) : 0U;
			c->found = 1;
			return 1;
		}
	}
	return 0;
}

int fdt_find_pmic_pon(uintptr_t fdt, struct fdt_pmic_pon_info *out)
{
	if (!out)
		return 0;
	out->sid = 0;
	out->base = 0;
	out->spare_reg = 0;
	out->pshold_ctl = 0;
	out->pshold_ctl2 = 0;
	out->has_system_reset = 0;
	out->has_store_reason = 0;
	struct pon_ctx ctx = { out, 0 };
	fdt_walk(fdt, visit_pmic_pon, &ctx);
	return ctx.found;
}

struct psci_ctx {
	struct fdt_psci_info *out;
	int found;
};

static int visit_psci(const struct fdt_level *stack, const struct fdt_node_view *v, void *arg)
{
	(void)stack;
	struct psci_ctx *c = (struct psci_ctx *)arg;
	int match = (v->depth == 2 && (streq_dev(v->name_ptr, v->name_end, "psci") ||
				       strprefix_dev(v->name_ptr, v->name_end, "psci@")));
	if (!match && v->compat_ptr) {
		match = strlist_has(v->compat_ptr, v->compat_len, "arm,psci-1.0") ||
			strlist_has(v->compat_ptr, v->compat_len, "arm,psci-0.2") ||
			strlist_has(v->compat_ptr, v->compat_len, "arm,psci");
	}
	if (!match)
		return 0;
	c->out->found = 1;
	c->out->use_hvc = (v->method_ptr && strlist_has(v->method_ptr, v->method_len, "hvc")) ? 1 : 0;
	c->out->sys_reset_id = v->has_sys_reset_id ? v->sys_reset_id : 0U;
	c->found = 1;
	return 1;
}

int fdt_find_psci(uintptr_t fdt, struct fdt_psci_info *out)
{
	if (!out)
		return 0;
	out->found = 0;
	out->use_hvc = 0;
	out->sys_reset_id = 0;
	struct psci_ctx ctx = { out, 0 };
	fdt_walk(fdt, visit_psci, &ctx);
	return ctx.found;
}

int fdt_psci_is_hvc(uintptr_t fdt)
{
	struct fdt_psci_info info;
	return fdt_find_psci(fdt, &info) ? info.use_hvc : 0;
}
