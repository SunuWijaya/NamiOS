/*
 * nami_cpu_topo.h — Generic ARMv8 multi-cluster FDT CPU topology parser and
 * runtime PAC feature decode (SYS-21).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (zero heap
 * allocation; uses only generic nami_fdt_* primitives).
 *
 * Maps 1-, 2-, and 3-cluster ARM64 SoCs (from FDT /cpus capacity-dmips-mhz,
 * clock-frequency, and cpu-map) into XNU's E / P (or SMP) cluster types while
 * preserving per-CPU MPIDR, hardware cluster index, performance tier, and
 * DMIPS capacity for nami.sched.cpu_topology.
 */
#ifndef _NAMI_CPU_TOPO_H_
#define _NAMI_CPU_TOPO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_CPU_TOPO_MAX_CPUS      32u
#define NAMI_CPU_TOPO_MAX_CLUSTERS  8u

/*
 * Logical performance tier within the SoC:
 *   'S' = symmetric (1-cluster homogeneous SoC -> XNU CLUSTER_TYPE_SMP / 0)
 *   'E' = lowest capacity tier (efficiency -> XNU CLUSTER_TYPE_E / 'E')
 *   'M' = intermediate capacity tier on 3+ cluster SoC (-> XNU CLUSTER_TYPE_P / 'P')
 *   'P' = highest capacity tier (performance/prime -> XNU CLUSTER_TYPE_P / 'P')
 */
struct nami_cpu_info {
	uint64_t mpidr;          /* raw reg value from FDT /cpus/cpu@* (Aff3:Aff2:Aff1:Aff0) */
	uint32_t phandle;        /* FDT phandle of CPU node (0 if absent) */
	uint32_t dmips;          /* capacity-dmips-mhz (0 if absent) */
	uint32_t clock_hz;       /* clock-frequency fallback if dmips absent (0 if absent) */
	uint8_t  hw_cluster;     /* hardware cluster index from cpu-map (or tier_index) */
	uint8_t  tier_index;     /* 0 = lowest capacity tier .. num_tiers - 1 */
	char     tier_char;      /* 'S', 'E', 'M', or 'P' */
	char     xnu_type;       /* 0 (SMP), 'E', or 'P' */
};

struct nami_cpu_topo {
	bool                 valid;
	bool                 has_dmips;
	bool                 has_cpu_map;
	uint32_t             num_cpus;
	uint32_t             num_hw_clusters;
	uint32_t             num_tiers;       /* 1 = symmetric, 2 = big.LITTLE, 3 = tri-cluster */
	uint64_t             e_mask;          /* bitmask of CPUs mapped to E (or all CPUs if 1-tier) */
	uint64_t             p_mask;          /* bitmask of CPUs mapped to P (0 if 1-tier) */
	struct nami_cpu_info cpus[NAMI_CPU_TOPO_MAX_CPUS];
};

/* Active runtime CPU view (populated from XNU's ml_topology_info_t or host test fixture). */
struct nami_cpu_runtime {
	uint32_t cpu_id;
	uint64_t mpidr;
	uint32_t xnu_cluster_id;
	char     xnu_type;       /* 0/'S' (SMP), 'E', 'M', or 'P' */
};

/* Parse /cpus (and optional /cpus/cpu-map) from the initialized nami_fdt blob. */
bool nami_cpu_topo_parse_fdt(struct nami_cpu_topo *out);

/*
 * Look up XNU cluster type (0 = SMP, 'E', or 'P') for a CPU by MPIDR (with cpu_id fallback).
 * Returns -1 when topo is NULL or invalid.
 */
int nami_cpu_topo_lookup_xnu_type(const struct nami_cpu_topo *topo, uint64_t mpidr, uint32_t cpu_id);

/*
 * Look up 0-based performance tier index (0 .. num_tiers-1) for a CPU by MPIDR (with cpu_id fallback).
 * Returns -1 when topo is NULL or invalid.
 */
int nami_cpu_topo_lookup_tier_index(const struct nami_cpu_topo *topo, uint64_t mpidr, uint32_t cpu_id);

/*
 * Format a concise human- and machine-readable summary for nami.sched.cpu_topology.
 * Returns number of bytes written (excluding NUL).
 */
size_t nami_cpu_topo_format(const struct nami_cpu_topo *fdt_topo,
    const struct nami_cpu_runtime *rt_cpus, uint32_t rt_ncpus,
    uint32_t rt_num_clusters, const char *src_tag, char *buf, size_t cap);

/*
 * Runtime ARMv8.3+ / ARMv8.6+ / ARMv9 Pointer Authentication (PAC) capability decode.
 *   ID_AA64ISAR1_EL1: APA[7:4], API[11:8], GPA[27:24], GPI[31:28] (QARMA5 / impl-def)
 *   ID_AA64ISAR2_EL1: GPA3[11:8], APA3[15:12] (ARMv8.6/v9 QARMA3: Cortex-X3/X4/A715/A720/A520)
 */
#define NAMI_ISAR1_PAC_MASK (((0xfULL << 4) | (0xfULL << 8) | (0xfULL << 24) | (0xfULL << 28)))
#define NAMI_ISAR2_PAC_MASK (((0xfULL << 8) | (0xfULL << 12)))

static inline bool
nami_pac_isar1_has_pac(uint64_t isar1)
{
	return (isar1 & NAMI_ISAR1_PAC_MASK) != 0;
}

static inline bool
nami_pac_isar2_has_pac(uint64_t isar2)
{
	return (isar2 & NAMI_ISAR2_PAC_MASK) != 0;
}

static inline bool
nami_pac_has_pac(uint64_t isar1, uint64_t isar2)
{
	return nami_pac_isar1_has_pac(isar1) || nami_pac_isar2_has_pac(isar2);
}

static inline bool
nami_pac_compute_nopac_compat(bool hw_pac, bool force_nopac)
{
	return !hw_pac || force_nopac;
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_CPU_TOPO_H_ */
