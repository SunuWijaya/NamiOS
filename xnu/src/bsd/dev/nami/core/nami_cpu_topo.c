/*
 * nami_cpu_topo.c — Generic ARMv8 multi-cluster FDT CPU topology parser (SYS-21).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (no dynamic
 * allocation; safe during PE_init_platform(FALSE) before arm_vm_init()).
 *
 * Layering: lives in bsd/dev/nami/core/ and uses only generic nami_fdt_*
 * primitives. Zero SoC-specific addresses or Qualcomm assumptions.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <libkern/libkern.h>
#include <string.h>
#else
#include <stdio.h>
#include <string.h>
#endif

#include "nami_fdt.h"
#include "nami_cpu_topo.h"

static inline uint32_t
nami_ct_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t
nami_ct_be64(const uint8_t *p)
{
	return ((uint64_t)nami_ct_be32(p) << 32) | (uint64_t)nami_ct_be32(p + 4);
}

static int
nami_ct_find_by_phandle(const struct nami_cpu_topo *topo, uint32_t ph)
{
	if (ph == 0) {
		return -1;
	}
	for (uint32_t i = 0; i < topo->num_cpus; i++) {
		if (topo->cpus[i].phandle == ph) {
			return (int)i;
		}
	}
	return -1;
}

static void
nami_ct_scan_cluster_node(struct nami_cpu_topo *topo, nami_fdt_node_t cl_node, uint8_t hw_cl_idx)
{
	for (nami_fdt_node_t core = nami_fdt_first_child(cl_node);
	    core != NAMI_FDT_NODE_INVALID;
	    core = nami_fdt_next_sibling(core)) {
		uint32_t ph = 0;
		if (nami_fdt_get_u32(core, "cpu", &ph)) {
			int idx = nami_ct_find_by_phandle(topo, ph);
			if (idx >= 0) {
				topo->cpus[idx].hw_cluster = hw_cl_idx;
				topo->has_cpu_map = true;
			}
			continue;
		}
		/* SMT / thread* children under core* */
		for (nami_fdt_node_t thr = nami_fdt_first_child(core);
		    thr != NAMI_FDT_NODE_INVALID;
		    thr = nami_fdt_next_sibling(thr)) {
			if (nami_fdt_get_u32(thr, "cpu", &ph)) {
				int idx = nami_ct_find_by_phandle(topo, ph);
				if (idx >= 0) {
					topo->cpus[idx].hw_cluster = hw_cl_idx;
					topo->has_cpu_map = true;
				}
			}
		}
	}
}

static void
nami_ct_parse_cpu_map(struct nami_cpu_topo *topo, nami_fdt_node_t map_node)
{
	uint32_t next_cl = 0;
	for (nami_fdt_node_t ch = nami_fdt_first_child(map_node);
	    ch != NAMI_FDT_NODE_INVALID;
	    ch = nami_fdt_next_sibling(ch)) {
		if (nami_fdt_node_name_has_prefix(ch, "cluster")) {
			nami_ct_scan_cluster_node(topo, ch, (uint8_t)next_cl);
			next_cl++;
		} else if (nami_fdt_node_name_has_prefix(ch, "socket")) {
			for (nami_fdt_node_t sub = nami_fdt_first_child(ch);
			    sub != NAMI_FDT_NODE_INVALID;
			    sub = nami_fdt_next_sibling(sub)) {
				if (nami_fdt_node_name_has_prefix(sub, "cluster")) {
					nami_ct_scan_cluster_node(topo, sub, (uint8_t)next_cl);
					next_cl++;
				}
			}
		}
	}
	if (topo->has_cpu_map && next_cl > 0) {
		topo->num_hw_clusters = next_cl;
	}
}

bool
nami_cpu_topo_parse_fdt(struct nami_cpu_topo *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (!nami_fdt_available()) {
		return false;
	}

	nami_fdt_node_t cpus = nami_fdt_find_path("/cpus");
	if (cpus == NAMI_FDT_NODE_INVALID) {
		return false;
	}

	uint32_t addr_cells = 1;
	(void)nami_fdt_get_u32(cpus, "#address-cells", &addr_cells);
	if (addr_cells != 1 && addr_cells != 2) {
		addr_cells = 1;
	}

	for (nami_fdt_node_t ch = nami_fdt_first_child(cpus);
	    ch != NAMI_FDT_NODE_INVALID && out->num_cpus < NAMI_CPU_TOPO_MAX_CPUS;
	    ch = nami_fdt_next_sibling(ch)) {
		const char *dt = nami_fdt_get_string(ch, "device_type");
		if (dt == NULL || strcmp(dt, "cpu") != 0) {
			continue;
		}
		if (!nami_fdt_node_enabled(ch)) {
			continue;
		}

		uint32_t rlen = 0;
		const uint8_t *rprop = (const uint8_t *)nami_fdt_get_prop(ch, "reg", &rlen);
		if (rprop == NULL) {
			continue;
		}
		uint64_t mpidr = 0;
		if (addr_cells == 2 && rlen >= 8) {
			mpidr = nami_ct_be64(rprop);
		} else if (rlen >= 4) {
			mpidr = (uint64_t)nami_ct_be32(rprop);
		} else {
			continue;
		}

		struct nami_cpu_info *ci = &out->cpus[out->num_cpus];
		ci->mpidr = mpidr;
		if (!nami_fdt_get_u32(ch, "phandle", &ci->phandle)) {
			(void)nami_fdt_get_u32(ch, "linux,phandle", &ci->phandle);
		}
		if (nami_fdt_get_u32(ch, "capacity-dmips-mhz", &ci->dmips) && ci->dmips > 0) {
			out->has_dmips = true;
		}
		uint32_t clen = 0;
		const uint8_t *cprop = (const uint8_t *)nami_fdt_get_prop(ch, "clock-frequency", &clen);
		if (cprop != NULL) {
			if (clen >= 8) {
				uint64_t hz64 = nami_ct_be64(cprop);
				ci->clock_hz = hz64 > 0xffffffffULL ? 0xffffffffu : (uint32_t)hz64;
			} else if (clen >= 4) {
				ci->clock_hz = nami_ct_be32(cprop);
			}
		}
		ci->hw_cluster = 0xffu;
		out->num_cpus++;
	}

	if (out->num_cpus == 0) {
		return false;
	}

	nami_fdt_node_t map = nami_fdt_find_path("/cpus/cpu-map");
	if (map != NAMI_FDT_NODE_INVALID) {
		nami_ct_parse_cpu_map(out, map);
	}

	/* Collect sorted unique capacity values to classify 1-, 2-, or 3+-tier topologies. */
	uint32_t metric[NAMI_CPU_TOPO_MAX_CPUS];
	bool use_clock = false;
	if (!out->has_dmips) {
		uint32_t first_clk = 0;
		for (uint32_t i = 0; i < out->num_cpus; i++) {
			if (out->cpus[i].clock_hz == 0) {
				continue;
			}
			if (first_clk == 0) {
				first_clk = out->cpus[i].clock_hz;
			} else if (out->cpus[i].clock_hz != first_clk) {
				use_clock = true;
				break;
			}
		}
	}

	uint32_t tiers[NAMI_CPU_TOPO_MAX_CLUSTERS];
	uint32_t ntiers = 0;
	for (uint32_t i = 0; i < out->num_cpus; i++) {
		uint32_t v = out->has_dmips ? out->cpus[i].dmips :
		    (use_clock ? out->cpus[i].clock_hz : 0u);
		metric[i] = v;
		if (v == 0) {
			continue;
		}
		bool seen = false;
		for (uint32_t t = 0; t < ntiers; t++) {
			if (tiers[t] == v) {
				seen = true;
				break;
			}
		}
		if (!seen && ntiers < NAMI_CPU_TOPO_MAX_CLUSTERS) {
			tiers[ntiers++] = v;
		}
	}

	/* Insertion sort tiers ascending: tiers[0] = lowest capacity, tiers[ntiers-1] = highest. */
	for (uint32_t i = 1; i < ntiers; i++) {
		uint32_t key = tiers[i];
		uint32_t j = i;
		while (j > 0 && tiers[j - 1] > key) {
			tiers[j] = tiers[j - 1];
			j--;
		}
		tiers[j] = key;
	}

	out->num_tiers = (ntiers > 0) ? ntiers : 1u;

	for (uint32_t i = 0; i < out->num_cpus; i++) {
		struct nami_cpu_info *ci = &out->cpus[i];
		uint32_t tidx = 0;
		if (ntiers > 1 && metric[i] > 0) {
			for (uint32_t t = 0; t < ntiers; t++) {
				if (tiers[t] == metric[i]) {
					tidx = t;
					break;
				}
			}
		}
		ci->tier_index = (uint8_t)tidx;
		if (ci->hw_cluster == 0xffu) {
			ci->hw_cluster = (uint8_t)tidx;
		}
		if (out->num_tiers <= 1) {
			ci->tier_char = 'S';
			ci->xnu_type = 0;
			out->e_mask |= (1ULL << i);
		} else if (tidx == 0) {
			ci->tier_char = 'E';
			ci->xnu_type = 'E';
			out->e_mask |= (1ULL << i);
		} else {
			ci->tier_char = (out->num_tiers >= 3 && tidx + 1u < out->num_tiers) ? 'M' : 'P';
			ci->xnu_type = 'P';
			out->p_mask |= (1ULL << i);
		}
	}

	if (!out->has_cpu_map) {
		out->num_hw_clusters = out->num_tiers;
	}
	out->valid = true;
	return true;
}

int
nami_cpu_topo_lookup_xnu_type(const struct nami_cpu_topo *topo, uint64_t mpidr, uint32_t cpu_id)
{
	if (topo == NULL || !topo->valid) {
		return -1;
	}
	for (uint32_t i = 0; i < topo->num_cpus; i++) {
		if (topo->cpus[i].mpidr == mpidr) {
			return (int)(unsigned char)topo->cpus[i].xnu_type;
		}
	}
	if (cpu_id < topo->num_cpus) {
		return (int)(unsigned char)topo->cpus[cpu_id].xnu_type;
	}
	return -1;
}

int
nami_cpu_topo_lookup_tier_index(const struct nami_cpu_topo *topo, uint64_t mpidr, uint32_t cpu_id)
{
	if (topo == NULL || !topo->valid) {
		return -1;
	}
	for (uint32_t i = 0; i < topo->num_cpus; i++) {
		if (topo->cpus[i].mpidr == mpidr) {
			return (int)topo->cpus[i].tier_index;
		}
	}
	if (cpu_id < topo->num_cpus) {
		return (int)topo->cpus[cpu_id].tier_index;
	}
	return -1;
}

static const struct nami_cpu_info *
nami_ct_match_fdt(const struct nami_cpu_topo *fdt_topo, uint64_t mpidr, uint32_t cpu_id)
{
	if (fdt_topo == NULL || !fdt_topo->valid) {
		return NULL;
	}
	for (uint32_t i = 0; i < fdt_topo->num_cpus; i++) {
		if (fdt_topo->cpus[i].mpidr == mpidr) {
			return &fdt_topo->cpus[i];
		}
	}
	if (cpu_id < fdt_topo->num_cpus) {
		return &fdt_topo->cpus[cpu_id];
	}
	return NULL;
}

static size_t
nami_ct_append(char *buf, size_t cap, size_t at, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static size_t
nami_ct_append(char *buf, size_t cap, size_t at, const char *fmt, ...)
{
	if (cap == 0 || at + 1 >= cap) {
		return at;
	}
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf + at, cap - at, fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return at;
	}
	if (at + (size_t)n >= cap) {
		return cap - 1;
	}
	return at + (size_t)n;
}

size_t
nami_cpu_topo_format(const struct nami_cpu_topo *fdt_topo,
    const struct nami_cpu_runtime *rt_cpus, uint32_t rt_ncpus,
    uint32_t rt_num_clusters, const char *src_tag, char *buf, size_t cap)
{
	if (buf == NULL || cap == 0) {
		return 0;
	}
	buf[0] = '\0';

	bool have_rt = (rt_cpus != NULL && rt_ncpus > 0);
	uint32_t ncpus = have_rt ? rt_ncpus : ((fdt_topo && fdt_topo->valid) ? fdt_topo->num_cpus : 0u);
	uint64_t e_mask = 0, p_mask = 0;
	for (uint32_t i = 0; i < ncpus && i < 64u; i++) {
		char xt = have_rt ? rt_cpus[i].xnu_type : fdt_topo->cpus[i].xnu_type;
		uint32_t cid = have_rt ? rt_cpus[i].cpu_id : i;
		if (cid < 64u) {
			if (xt == 'P' || xt == 'M') {
				p_mask |= (1ULL << cid);
			} else {
				e_mask |= (1ULL << cid);
			}
		}
	}

	uint32_t xnu_clusters = have_rt ? rt_num_clusters :
	    ((fdt_topo && fdt_topo->valid) ? (fdt_topo->num_tiers > 1 ? 2u : 1u) : 0u);
	uint32_t hw_clusters = (fdt_topo && fdt_topo->valid) ? fdt_topo->num_hw_clusters : xnu_clusters;
	uint32_t tiers = (fdt_topo && fdt_topo->valid) ? fdt_topo->num_tiers : xnu_clusters;

	size_t at = 0;
	at = nami_ct_append(buf, cap, at,
	    "src=%s ncpus=%u clusters=%u(hw=%u,tiers=%u) e_mask=0x%llx p_mask=0x%llx |",
	    src_tag ? src_tag : "none", ncpus, xnu_clusters, hw_clusters, tiers,
	    (unsigned long long)e_mask, (unsigned long long)p_mask);

	for (uint32_t i = 0; i < ncpus; i++) {
		uint32_t cid = have_rt ? rt_cpus[i].cpu_id : i;
		uint64_t mpidr = have_rt ? rt_cpus[i].mpidr : fdt_topo->cpus[i].mpidr;
		uint32_t xcl = have_rt ? rt_cpus[i].xnu_cluster_id :
		    ((fdt_topo->cpus[i].xnu_type == 'P') ? 1u : 0u);
		char xt = have_rt ? rt_cpus[i].xnu_type : fdt_topo->cpus[i].xnu_type;
		char xt_ch = (xt == 'E' || xt == 'P' || xt == 'M') ? xt : 'S';

		const struct nami_cpu_info *fi = have_rt ?
		    nami_ct_match_fdt(fdt_topo, mpidr, cid) : &fdt_topo->cpus[i];
		uint32_t hwcl = fi ? (uint32_t)fi->hw_cluster : xcl;
		char tier_ch = fi ? fi->tier_char : xt_ch;
		uint32_t dmips = fi ? fi->dmips : 0u;

		at = nami_ct_append(buf, cap, at,
		    " cpu%u:mpidr=0x%llx cl=%u(%c) hwcl=%u(%c) dmips=%u",
		    cid, (unsigned long long)mpidr, xcl, xt_ch, hwcl, tier_ch, dmips);
	}
	return at;
}

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
