/*
 * nami_qcom_fdt.c — Qualcomm SoC FDT extensions for core/nami_fdt.c (SYS-19).
 *
 * Registers Qualcomm-specific FDT resolvers with the vendor-neutral FDT core:
 *   1. Interrupt domain: Qualcomm PDC (`qcom,pdc-ranges` pin -> GIC SPI INTID)
 *   2. Regulator naming: downstream `qcom,resource-name` / `qcom,init-voltage`
 *      and upstream `qcom,pmic-id` + child `ldoN`/`smpsN`/`bob`
 *   3. SYS-11 board-schema resolvers (`NAMI_PA_*`, `NAMI_IRQ_*`, `NAMI_STREAM_*`)
 *
 * Dual-compiles in XNU (gated by `optional config_nami_drivers` in
 * `xnu/src/bsd/conf/files`) and standalone host unit tests. In XNU, registers
 * via NAMI_FDT_EARLY_RESOLVER (__DATA_CONST,__nami_fdt) so Qualcomm resolvers
 * are active in PE_init_platform(FALSE) during nami_board_init_dt(), well
 * before STARTUP(TUNABLES).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <string.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#else
#include <string.h>
#endif

#include "nami_fdt.h"

static void
qcom_copy_cstr(char *dst, size_t dst_len, const char *src)
{
	if (dst_len == 0) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= dst_len) {
		n = dst_len - 1;
	}
	memcpy(dst, src, n);
	dst[n] = '\0';
}

/* =========================================================================
 * 1. Qualcomm PDC interrupt-controller domain (`qcom,pdc-ranges`)
 * ========================================================================= */

static bool
qcom_pdc_translate_irq(nami_fdt_node_t ic, const uint32_t *cells, uint32_t cell_count, uint32_t *out_intid)
{
	if (ic < 0 || cells == NULL || cell_count != 2U || out_intid == NULL) {
		return false;
	}
	uint32_t n = nami_fdt_u32_count(ic, "qcom,pdc-ranges");
	if (n < 3U) {
		return false;
	}
	uint32_t pin = cells[0];
	for (uint32_t i = 0; i + 2U < n; i += 3U) {
		uint32_t pin_base = 0, spi_base = 0, count = 0;
		if (!nami_fdt_get_u32_index(ic, "qcom,pdc-ranges", i, &pin_base) ||
		    !nami_fdt_get_u32_index(ic, "qcom,pdc-ranges", i + 1U, &spi_base) ||
		    !nami_fdt_get_u32_index(ic, "qcom,pdc-ranges", i + 2U, &count)) {
			return false;
		}
		if (pin >= pin_base && (pin - pin_base) < count) {
			*out_intid = 32U + spi_base + (pin - pin_base);
			return true;
		}
	}
	return false;
}

/* =========================================================================
 * 2. Qualcomm RPMh regulator extractor (downstream Android + upstream Linux)
 * ========================================================================= */

static bool
qcom_extract_regulator(nami_fdt_node_t reg_node, bool require_bounds,
    char *res_out, size_t res_cap, uint32_t *min_uv_out, uint32_t *max_uv_out)
{
	if (reg_node < 0) {
		return false;
	}

	uint32_t min_uv = 0, max_uv = 0, init_uv = 0;
	bool has_min = nami_fdt_get_u32(reg_node, "regulator-min-microvolt", &min_uv);
	bool has_max = nami_fdt_get_u32(reg_node, "regulator-max-microvolt", &max_uv);
	bool has_init = false;
	if (!has_min && !has_max) {
		has_init = nami_fdt_get_u32(reg_node, "qcom,init-voltage", &init_uv);
	}
	if (require_bounds && !has_min && !has_max && !has_init) {
		return false;
	}

	char name_buf[32];
	name_buf[0] = '\0';

	/* Downstream Android DT: qcom,resource-name on regulator node or its parent. */
	const char *rname = nami_fdt_get_string(reg_node, "qcom,resource-name");
	nami_fdt_node_t par = nami_fdt_parent(reg_node);
	if ((rname == NULL || rname[0] == '\0') && par >= 0) {
		rname = nami_fdt_get_string(par, "qcom,resource-name");
	}
	if (rname != NULL && rname[0] != '\0') {
		qcom_copy_cstr(name_buf, sizeof(name_buf), rname);
	} else if (par >= 0) {
		/* Upstream Linux DT: parent has qcom,pmic-id ("a", "c", ...) and child is ldoN/smpsN/bob. */
		const char *pmic_id = nami_fdt_get_string(par, "qcom,pmic-id");
		const char *nname = nami_fdt_node_name(reg_node);
		if (pmic_id != NULL && pmic_id[0] != '\0' && pmic_id[1] == '\0' && nname != NULL) {
			const char *pfx = NULL;
			const char *num = NULL;
			if (strncmp(nname, "ldo", 3) == 0 && nname[3] >= '0' && nname[3] <= '9') {
				pfx = "ldo";
				num = nname + 3;
			} else if (strncmp(nname, "smps", 4) == 0 && nname[4] >= '0' && nname[4] <= '9') {
				pfx = "smp";
				num = nname + 4;
			} else if (strcmp(nname, "bob") == 0) {
				pfx = "bob";
				num = "1";
			} else if (strncmp(nname, "bob", 3) == 0 && nname[3] >= '0' && nname[3] <= '9') {
				pfx = "bob";
				num = nname + 3;
			}
			if (pfx != NULL && num != NULL) {
				size_t pos = 0;
				while (pfx[pos] != '\0' && pos + 1 < sizeof(name_buf)) {
					name_buf[pos] = pfx[pos];
					pos++;
				}
				if (pos + 1 < sizeof(name_buf)) {
					name_buf[pos++] = pmic_id[0];
				}
				while (*num >= '0' && *num <= '9' && pos + 1 < sizeof(name_buf)) {
					name_buf[pos++] = *num++;
				}
				name_buf[pos] = '\0';
			}
		}
	}

	if (name_buf[0] == '\0') {
		return false;
	}
	if (res_out != NULL && res_cap > 0) {
		qcom_copy_cstr(res_out, res_cap, name_buf);
	}
	if (has_init) {
		min_uv = init_uv;
		max_uv = init_uv;
	} else {
		if (!has_min) {
			min_uv = max_uv;
		}
		if (!has_max) {
			max_uv = min_uv;
		}
	}
	if (min_uv_out != NULL) {
		*min_uv_out = min_uv;
	}
	if (max_uv_out != NULL) {
		*max_uv_out = max_uv;
	}
	return true;
}

/* =========================================================================
 * 3. Qualcomm SYS-11 Board Schema Resolvers (NAMI_PA_* / IRQ_* / STREAM_*)
 * ========================================================================= */
#if defined(KERNEL) || defined(NAMI_FDT_WITH_BOARD_SCHEMA)

typedef bool (*qcom_node_match_fn)(nami_fdt_node_t node, const void *ctx);

static bool
find_nth_pa_by_addr(qcom_node_match_fn match, const void *ctx, uint32_t reg_idx, uint32_t nth, uint64_t *out_pa)
{
	uint64_t hits[16];
	uint32_t nhits = 0;
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n) || !match(n, ctx)) {
			continue;
		}
		uint64_t pa = 0;
		if (!nami_fdt_get_reg(n, reg_idx, &pa, NULL)) {
			continue;
		}
		bool dup = false;
		for (uint32_t i = 0; i < nhits; i++) {
			if (hits[i] == pa) {
				dup = true;
				break;
			}
		}
		if (!dup && nhits < 16U) {
			hits[nhits++] = pa;
		}
	}
	if (nth >= nhits) {
		return false;
	}
	/* Insertion sort hits ascending so nth is deterministic regardless of DT order. */
	for (uint32_t i = 1U; i < nhits; i++) {
		uint64_t v = hits[i];
		uint32_t j = i;
		while (j > 0 && hits[j - 1U] > v) {
			hits[j] = hits[j - 1U];
			j--;
		}
		hits[j] = v;
	}
	*out_pa = hits[nth];
	return true;
}

static bool
match_compat_exact(nami_fdt_node_t n, const void *ctx)
{
	return nami_fdt_node_is_compatible(n, (const char *)ctx);
}

static bool
match_compat_prefix(nami_fdt_node_t n, const void *ctx)
{
	return nami_fdt_node_compatible_has_prefix(n, (const char *)ctx);
}

static bool
match_compat_substr(nami_fdt_node_t n, const void *ctx)
{
	return nami_fdt_node_compatible_contains(n, (const char *)ctx);
}

static bool
match_name_prefix(nami_fdt_node_t n, const void *ctx)
{
	return nami_fdt_node_name_has_prefix(n, (const char *)ctx);
}

static bool
match_pinctrl_main(nami_fdt_node_t n, const void *ctx)
{
	(void)ctx;
	return (nami_fdt_node_compatible_contains(n, "-pinctrl") ||
	        nami_fdt_node_compatible_contains(n, "-tlmm")) &&
	       !nami_fdt_node_compatible_contains(n, "lpi-pinctrl") &&
	       !nami_fdt_node_compatible_contains(n, "cdc-pinctrl") &&
	       !nami_fdt_node_compatible_contains(n, "spmi-gpio");
}

static bool
match_pdc(nami_fdt_node_t n, const void *ctx)
{
	(void)ctx;
	return nami_fdt_node_compatible_contains(n, "-pdc") ||
	       nami_fdt_node_is_compatible(n, "qcom,pdc");
}

static bool
match_csiphy(nami_fdt_node_t n, const void *ctx)
{
	(void)ctx;
	return nami_fdt_node_is_compatible(n, "qcom,csiphy") ||
	       nami_fdt_node_name_has_prefix(n, "qcom,csiphy@");
}

static bool
match_llcc_ctrl(nami_fdt_node_t n, const void *ctx)
{
	(void)ctx;
	return nami_fdt_node_compatible_has_prefix(n, "qcom,llcc-") &&
	       !nami_fdt_node_compatible_contains(n, "pmu") &&
	       !nami_fdt_node_compatible_contains(n, "edac");
}

static bool
resolve_reg_by_compat(const char *compat, uint32_t reg_idx, uint64_t *out_pa)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
	return (n >= 0) && nami_fdt_get_reg(n, reg_idx, out_pa, NULL);
}

static bool
resolve_reg_by_name_prefix(const char *prefix, uint32_t reg_idx, uint64_t *out_pa)
{
	nami_fdt_node_t n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, prefix);
	return (n >= 0) && nami_fdt_get_reg(n, reg_idx, out_pa, NULL);
}

static bool
resolve_regname_by_compat(const char *compat, const char *rname, uint64_t *out_pa)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
	return (n >= 0) && nami_fdt_get_reg_by_name(n, rname, out_pa, NULL);
}

static bool
resolve_mem_by_compat_or_name(const char *key, const char *prop, bool want_size, uint64_t *out_val)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, key);
	if (n < 0) {
		n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, key);
	}
	if (n < 0) {
		return false;
	}
	uint64_t pa = 0, sz = 0;
	if (!nami_fdt_get_memory_region(n, prop, 0U, &pa, &sz)) {
		return false;
	}
	*out_val = want_size ? sz : pa;
	return true;
}

static bool
resolve_parent_reg(const char *child_compat, const char *required_parent_compat, uint64_t *out_pa)
{
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n) || !nami_fdt_node_is_compatible(n, child_compat)) {
			continue;
		}
		nami_fdt_node_t par = nami_fdt_parent(n);
		if (par < 0 || !nami_fdt_node_enabled(par)) {
			continue;
		}
		if (required_parent_compat != NULL &&
		    !nami_fdt_node_is_compatible(par, required_parent_compat)) {
			continue;
		}
		if (nami_fdt_get_reg(par, 0U, out_pa, NULL)) {
			return true;
		}
	}
	return false;
}

static nami_fdt_node_t
find_compat_with_label(const char *compat, const char *label)
{
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n) || !nami_fdt_node_is_compatible(n, compat)) {
			continue;
		}
		const char *lbl = nami_fdt_get_string(n, "label");
		if (lbl != NULL && strcmp(lbl, label) == 0) {
			return n;
		}
	}
	return NAMI_FDT_NODE_INVALID;
}

static bool
resolve_lmh_cdev(const char *cdev_name, uint32_t fallback_idx, uint64_t *out_pa)
{
	nami_fdt_node_t cdev = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, cdev_name);
	if (cdev >= 0) {
		uint32_t ph = 0;
		if (nami_fdt_get_u32_index(cdev, "cooling-device", 0U, &ph)) {
			nami_fdt_node_t lmh = nami_fdt_find_phandle(ph);
			if (lmh >= 0 && nami_fdt_get_reg(lmh, 0U, out_pa, NULL)) {
				return true;
			}
		}
	}
	/* Fallback: N-th qcom,lmh-cpu-vdd in DT order. */
	uint32_t idx = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, NULL);
	     n >= 0; n = nami_fdt_next_node(n, NULL)) {
		if (!nami_fdt_node_enabled(n) || !nami_fdt_node_is_compatible(n, "qcom,lmh-cpu-vdd")) {
			continue;
		}
		if (idx == fallback_idx) {
			return nami_fdt_get_reg(n, 0U, out_pa, NULL);
		}
		idx++;
	}
	return false;
}

static bool
qcom_resolve_pa(nami_pa_id_t id, uint64_t *out_pa)
{
	uint64_t val = 0;
	bool ok = false;

	switch (id) {
	case NAMI_PA_SMEM:
		ok = resolve_mem_by_compat_or_name("qcom,smem", "memory-region", false, &val);
		break;
	case NAMI_PA_SMEM_SIZE:
		ok = resolve_mem_by_compat_or_name("qcom,smem", "memory-region", true, &val);
		break;
	case NAMI_PA_TCSR_MUTEX: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,smem");
		ok = (n >= 0) && nami_fdt_get_hwlock(n, 0U, &val, NULL);
		break;
	}
	case NAMI_PA_SMEM_LOCK: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,smem");
		ok = (n >= 0) && nami_fdt_get_hwlock(n, 0U, NULL, &val);
		break;
	}
	case NAMI_PA_APPS_SMMU:
		ok = resolve_reg_by_name_prefix("apps-smmu@", 0U, &val);
		break;
	case NAMI_PA_AOSS_QMP:
		ok = resolve_reg_by_compat("qcom,qmp-mbox", 0U, &val);
		break;
	case NAMI_PA_IPCC:
		ok = resolve_reg_by_compat("qcom,ipcc", 0U, &val);
		break;
	case NAMI_PA_TSENS0_TM:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,tsens", 1U, 0U, &val);
		break;
	case NAMI_PA_TSENS1_TM:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,tsens", 1U, 1U, &val);
		break;
	case NAMI_PA_GPU:
		ok = resolve_reg_by_compat("qcom,kgsl-3d0", 0U, &val);
		break;
	case NAMI_PA_GPU_RSCC:
		ok = resolve_regname_by_compat("qcom,kgsl-3d0", "rscc", &val);
		break;
	case NAMI_PA_GPUCC:
		ok = find_nth_pa_by_addr(match_compat_substr, "gpucc", 0U, 0U, &val);
		break;
	case NAMI_PA_GPU_SMMU:
		ok = resolve_reg_by_name_prefix("kgsl-smmu@", 0U, &val);
		break;
	case NAMI_PA_GPU_ZAP:
		ok = resolve_reg_by_name_prefix("pil_gpu_region", 0U, &val);
		break;
	case NAMI_PA_KREGISTRY:
		ok = resolve_reg_by_name_prefix("kregistry_mem", 0U, &val);
		break;
	case NAMI_PA_ADSP_MEM:
		ok = resolve_mem_by_compat_or_name("qcom,lpass@", "memory-region", false, &val);
		break;
	case NAMI_PA_ADSP_MEM_SIZE:
		ok = resolve_mem_by_compat_or_name("qcom,lpass@", "memory-region", true, &val);
		break;
	case NAMI_PA_MPSS_MEM:
		ok = resolve_mem_by_compat_or_name("qcom,mss@", "memory-region", false, &val);
		break;
	case NAMI_PA_MPSS_MEM_SIZE:
		ok = resolve_mem_by_compat_or_name("qcom,mss@", "memory-region", true, &val);
		break;
	case NAMI_PA_WLAN_MSA:
		ok = resolve_mem_by_compat_or_name("qcom,icnss", "qcom,wlan-msa-fixed-region", false, &val);
		break;
	case NAMI_PA_WLAN_WCSS:
		ok = resolve_reg_by_compat("qcom,icnss", 0U, &val);
		break;
	case NAMI_PA_QUP0_WRAPPER:
		ok = find_nth_pa_by_addr(match_compat_exact, "qcom,qupv3-geni-se", 0U, 0U, &val) ||
		     find_nth_pa_by_addr(match_compat_exact, "qcom,geni-se-qup", 0U, 0U, &val);
		break;
	case NAMI_PA_BT_UART_SE:
		ok = resolve_reg_by_compat("qcom,msm-geni-serial-hs", 0U, &val);
		break;
	case NAMI_PA_HAPTICS_SE:
		ok = resolve_parent_reg("ti,drv2624", NULL, &val) ||
		     resolve_parent_reg("cirrus,cs40l25a", NULL, &val);
		break;
	case NAMI_PA_GCC:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,gcc-", 0U, 0U, &val) ||
		     find_nth_pa_by_addr(match_compat_substr, "-gcc", 0U, 0U, &val);
		break;
	case NAMI_PA_CAMCC:
		ok = find_nth_pa_by_addr(match_compat_substr, "camcc", 0U, 0U, &val);
		break;
	case NAMI_PA_SPMI_CORE:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "core", &val);
		break;
	case NAMI_PA_SPMI_CHNLS:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "chnls", &val);
		break;
	case NAMI_PA_SPMI_OBS:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "obsrvr", &val);
		break;
	case NAMI_PA_SPMI_INTR:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "intr", &val);
		break;
	case NAMI_PA_SPMI_CNFG:
		ok = resolve_regname_by_compat("qcom,spmi-pmic-arb", "cnfg", &val);
		break;
	case NAMI_PA_TLMM:
		ok = find_nth_pa_by_addr(match_pinctrl_main, NULL, 0U, 0U, &val);
		break;
	case NAMI_PA_CMD_DB:
		ok = resolve_reg_by_compat("qcom,cmd-db", 0U, &val) ||
		     resolve_reg_by_name_prefix("cmd_db", 0U, &val);
		break;
	case NAMI_PA_RPMH_RSC: {
		/* Prefer APPS RSC (label "apps_rsc" or drv-2 reg-name); fallback to reg[0]. */
		nami_fdt_node_t n = find_compat_with_label("qcom,rpmh-rsc", "apps_rsc");
		if (n >= 0) {
			ok = nami_fdt_get_reg_by_name(n, "drv-2", &val, NULL) ||
			     nami_fdt_get_reg(n, 0U, &val, NULL);
		}
		if (!ok) {
			for (n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, NULL);
			     n >= 0; n = nami_fdt_next_node(n, NULL)) {
				if (!nami_fdt_node_enabled(n) ||
				    !nami_fdt_node_is_compatible(n, "qcom,rpmh-rsc")) {
					continue;
				}
				if (nami_fdt_get_reg_by_name(n, "drv-2", &val, NULL)) {
					ok = true;
					break;
				}
			}
		}
		if (!ok) {
			ok = resolve_reg_by_compat("qcom,rpmh-rsc", 0U, &val);
		}
		break;
	}
	case NAMI_PA_PDC:
		ok = find_nth_pa_by_addr(match_pdc, NULL, 0U, 0U, &val);
		break;
	case NAMI_PA_CPUFREQ_SILVER:
		ok = resolve_reg_by_compat("qcom,cpufreq-hw", 0U, &val);
		break;
	case NAMI_PA_CPUFREQ_GOLD:
		ok = resolve_reg_by_compat("qcom,cpufreq-hw", 1U, &val);
		break;
	case NAMI_PA_CPUFREQ_PRIME:
		ok = resolve_reg_by_compat("qcom,cpufreq-hw", 2U, &val);
		break;
	case NAMI_PA_LMH_SILVER:
		ok = resolve_lmh_cdev("lmh_cpu0_cdev", 0U, &val);
		break;
	case NAMI_PA_LMH_GOLD:
		ok = resolve_lmh_cdev("lmh_cpu6_cdev", 1U, &val);
		break;
	case NAMI_PA_UFS_PHY:
		ok = resolve_reg_by_name_prefix("ufsphy_mem@", 0U, &val);
		break;
	case NAMI_PA_KLOG_LL:
		ok = resolve_reg_by_name_prefix("alt_ramoops_region", 0U, &val);
		break;
	case NAMI_PA_USB_DWC3:
		ok = resolve_reg_by_compat("snps,dwc3", 0U, &val) ||
		     resolve_reg_by_compat("qcom,dwc-usb3-msm", 0U, &val);
		break;
	case NAMI_PA_USB_QUSB2:
		ok = resolve_reg_by_name_prefix("qusb@", 0U, &val) ||
		     resolve_regname_by_compat("qcom,usb-hsphy-snps-femto", "eud_enable_reg", &val) ||
		     resolve_regname_by_compat("qcom,msm-eud", "eud_mode_mgr2", &val);
		break;
	case NAMI_PA_USB_HSPHY:
		ok = resolve_reg_by_name_prefix("hsphy@", 0U, &val);
		break;
	case NAMI_PA_USB_QMP:
		ok = resolve_reg_by_name_prefix("ssphy@", 0U, &val);
		break;
	case NAMI_PA_IPA_REG: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,ipa");
		if (n >= 0) {
			if (nami_fdt_get_reg_by_name(n, "ipa-shared", &val, NULL)) {
				ok = true;
			} else {
				uint64_t base = 0, sz = 0;
				if (nami_fdt_get_reg_by_name(n, "ipa-base", &base, &sz)) {
					val = (sz >= 0x50000ULL) ? (base + 0x40000ULL) : base;
					ok = true;
				}
			}
		}
		break;
	}
	case NAMI_PA_IPA_GSI:
		ok = resolve_regname_by_compat("qcom,ipa", "gsi-base", &val) ||
		     resolve_regname_by_compat("qcom,ipa", "gsi", &val);
		break;
	case NAMI_PA_IPA_FW_MEM:
		ok = resolve_reg_by_name_prefix("pil_ipa_fw_", 0U, &val);
		break;
	case NAMI_PA_LLCC:
		ok = find_nth_pa_by_addr(match_llcc_ctrl, NULL, 0U, 0U, &val);
		break;
	case NAMI_PA_LLCC_BCAST:
		ok = find_nth_pa_by_addr(match_llcc_ctrl, NULL, 1U, 0U, &val);
		break;
	case NAMI_PA_LPI_TLMM: {
		int depth = 0;
		for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
		     n >= 0; n = nami_fdt_next_node(n, &depth)) {
			if (!nami_fdt_node_enabled(n) ||
			    !nami_fdt_node_compatible_contains(n, "lpi-pinctrl")) {
				continue;
			}
			uint32_t reg0 = 0;
			if (nami_fdt_get_reg(n, 0U, &val, NULL) ||
			    nami_fdt_get_reg_raw(n, 0U, &val, NULL)) {
				ok = (val != 0);
				break;
			}
			if (nami_fdt_get_u32_index(n, "reg", 0U, &reg0) && reg0 != 0U) {
				val = (uint64_t)reg0;
				ok = true;
				break;
			}
		}
		break;
	}
	case NAMI_PA_MIC_SE:
		ok = resolve_parent_reg("realtek,rt5514", "qcom,i2c-geni", &val) ||
		     resolve_parent_reg("realtek,rt5514", "qcom,geni-i2c", &val) ||
		     resolve_parent_reg("st,st21nfc", "qcom,i2c-geni", &val) ||
		     resolve_parent_reg("st,st21nfc", "qcom,geni-i2c", &val);
		break;
	case NAMI_PA_TOUCH_SE:
		ok = resolve_parent_reg("sec,sec_ts", NULL, &val) ||
		     resolve_parent_reg("st,fts", NULL, &val);
		break;
	case NAMI_PA_APSS_WDT:
		ok = resolve_reg_by_compat("qcom,msm-watchdog", 0U, &val) ||
		     find_nth_pa_by_addr(match_compat_prefix, "qcom,kpss-wdt", 0U, 0U, &val);
		break;
	case NAMI_PA_PS_HOLD:
		ok = resolve_reg_by_compat("qcom,pshold", 0U, &val);
		break;
	case NAMI_PA_IMEM_REASON:
		ok = resolve_reg_by_compat("qcom,msm-imem-restart_reason", 0U, &val);
		break;
	case NAMI_PA_SPLASH_FB:
		ok = resolve_reg_by_name_prefix("cont_splash_region", 0U, &val);
		break;
	case NAMI_PA_MDSS:
		ok = resolve_reg_by_compat("qcom,sde-kms", 0U, &val) ||
		     resolve_reg_by_compat("qcom,mdss", 0U, &val);
		break;
	case NAMI_PA_DSI0:
		ok = resolve_reg_by_compat("qcom,mdss-dsi-ctrl", 0U, &val) ||
		     find_nth_pa_by_addr(match_compat_prefix, "qcom,dsi-ctrl-hw", 0U, 0U, &val);
		break;
	case NAMI_PA_CAM_IFE_LITE:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,vfe-lite", 0U, 0U, &val) ||
		     resolve_reg_by_name_prefix("qcom,ife-lite@", 0U, &val);
		break;
	case NAMI_PA_CAM_CSID_LITE:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,csid-lite", 0U, 0U, &val) ||
		     resolve_reg_by_name_prefix("qcom,csid-lite@", 0U, &val);
		break;
	case NAMI_PA_CAM_IFE0:          /* the full IFEs: "qcom,vfe175_130" (the lite one is "qcom,vfe-lite175") */
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,vfe1", 0U, 0U, &val);
		break;
	case NAMI_PA_CAM_CSID0:
		ok = find_nth_pa_by_addr(match_compat_prefix, "qcom,csid1", 0U, 0U, &val);
		break;
	case NAMI_PA_CAM_CSIPHY0:
		ok = find_nth_pa_by_addr(match_csiphy, NULL, 0U, 0U, &val);
		break;
	case NAMI_PA_CAM_REFGEN:
		ok = find_nth_pa_by_addr(match_compat_substr, "refgen", 0U, 0U, &val) ||
		     resolve_reg_by_name_prefix("qcom,refgen@", 0U, &val);
		break;
	case NAMI_PA_CAM_ICP_SIERRA:
		ok = resolve_regname_by_compat("qcom,cam-a5", "a5_sierra", &val) ||
		     resolve_reg_by_name_prefix("qcom,a5@", 0U, &val);
		break;
	case NAMI_PA_CAM_ICP_CPAS:
		ok = resolve_reg_by_compat("qcom,cam-cpas", 0U, &val) ||
		     resolve_reg_by_name_prefix("qcom,cam-cpas@", 0U, &val);
		break;
	case NAMI_PA_VENUS_CORE:
		ok = resolve_reg_by_compat("qcom,msm-vidc", 0U, &val);
		break;
	case NAMI_PA_VENUS_VCC:
		ok = find_nth_pa_by_addr(match_compat_substr, "videocc", 0U, 0U, &val);
		break;
	case NAMI_PA_VENUS_TBU:
		ok = resolve_reg_by_name_prefix("apps-smmu@", 1U, &val);
		break;
	case NAMI_PA_VENUS_FW_MEM:
		ok = resolve_reg_by_name_prefix("pil_video_region", 0U, &val);
		break;
	case NAMI_PA_EFUSE: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,qfprom");
		if (n < 0) {
			n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "qfprom@");
		}
		if (n >= 0) {
			uint64_t base = 0, sz = 0;
			if (nami_fdt_get_reg(n, 0U, &base, &sz)) {
				/*
				 * Downstream QCOM FDT exposes raw+corrected QFPROM (size 0x7000)
				 * with corrected video fuse `iris@6008` at +0x6000; upstream FDT
				 * exposes corrected QFPROM directly (size <= 0x4000).
				 */
				uint64_t page_off = 0;
				bool found_iris = false;
				for (nami_fdt_node_t ch = nami_fdt_first_child(n);
				     ch >= 0; ch = nami_fdt_next_sibling(ch)) {
					if (nami_fdt_node_name_has_prefix(ch, "iris@")) {
						uint64_t coff = 0;
						if (nami_fdt_get_child_addr(ch, 0U, &coff)) {
							page_off = coff & ~0xfffULL;
							found_iris = true;
							break;
						}
					}
				}
				if (found_iris) {
					val = base + page_off;
				} else if (sz >= 0x7000ULL) {
					val = base + 0x6000ULL;
				} else {
					val = base;
				}
				ok = true;
			}
		}
		break;
	}
	default:
		return false;
	}

	if (ok && val != 0) {
		*out_pa = val;
		return true;
	}
	return false;
}

static bool
resolve_irq_by_compat(const char *compat, uint32_t idx, uint32_t *out_intid)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
	return (n >= 0) && nami_fdt_get_irq(n, idx, out_intid);
}

static bool
resolve_irq_by_match(qcom_node_match_fn match, const void *ctx, uint32_t idx, uint32_t *out_intid)
{
	int depth = 0;
	for (nami_fdt_node_t n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth);
	     n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (!nami_fdt_node_enabled(n) || !match(n, ctx)) {
			continue;
		}
		if (nami_fdt_get_irq(n, idx, out_intid)) {
			return true;
		}
	}
	return false;
}

static bool
qcom_resolve_irq(nami_irq_id_t id, uint32_t *out_intid)
{
	uint32_t val = 0;
	bool ok = false;

	switch (id) {
	case NAMI_IRQ_APSS_WDT:
		ok = resolve_irq_by_compat("qcom,msm-watchdog", 0U, &val) ||
		     resolve_irq_by_match(match_compat_prefix, "qcom,kpss-wdt", 0U, &val);
		break;
	case NAMI_IRQ_MDSS:
		ok = resolve_irq_by_compat("qcom,sde-kms", 0U, &val) ||
		     resolve_irq_by_compat("qcom,mdss", 0U, &val);
		break;
	case NAMI_IRQ_TOUCH:
		ok = resolve_irq_by_match(match_pinctrl_main, NULL, 0U, &val);
		break;
	case NAMI_IRQ_IPCC:
		ok = resolve_irq_by_compat("qcom,ipcc", 0U, &val);
		break;
	case NAMI_IRQ_UFS:
		ok = resolve_irq_by_compat("qcom,ufshc", 0U, &val) ||
		     resolve_irq_by_match(match_name_prefix, "ufshc@", 0U, &val);
		break;
	case NAMI_IRQ_GPU:
		ok = resolve_irq_by_compat("qcom,kgsl-3d0", 0U, &val);
		break;
	case NAMI_IRQ_IPA_GSI: {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,ipa");
		if (n >= 0) {
			ok = nami_fdt_get_irq_by_name(n, "gsi-irq", &val) ||
			     nami_fdt_get_irq_by_name(n, "gsi", &val);
		}
		break;
	}
	case NAMI_IRQ_CAM_ICP:
		ok = resolve_irq_by_compat("qcom,cam-a5", 0U, &val) ||
		     resolve_irq_by_match(match_name_prefix, "qcom,a5@", 0U, &val);
		break;
	case NAMI_IRQ_PMIC:
		ok = resolve_irq_by_compat("qcom,spmi-pmic-arb", 0U, &val);
		break;
	case NAMI_IRQ_BT_UART:
		ok = resolve_irq_by_compat("qcom,msm-geni-serial-hs", 0U, &val);
		break;
	case NAMI_IRQ_WLAN_CE0:  ok = resolve_irq_by_compat("qcom,icnss",  0U, &val); break;
	case NAMI_IRQ_WLAN_CE1:  ok = resolve_irq_by_compat("qcom,icnss",  1U, &val); break;
	case NAMI_IRQ_WLAN_CE2:  ok = resolve_irq_by_compat("qcom,icnss",  2U, &val); break;
	case NAMI_IRQ_WLAN_CE3:  ok = resolve_irq_by_compat("qcom,icnss",  3U, &val); break;
	case NAMI_IRQ_WLAN_CE4:  ok = resolve_irq_by_compat("qcom,icnss",  4U, &val); break;
	case NAMI_IRQ_WLAN_CE5:  ok = resolve_irq_by_compat("qcom,icnss",  5U, &val); break;
	case NAMI_IRQ_WLAN_CE6:  ok = resolve_irq_by_compat("qcom,icnss",  6U, &val); break;
	case NAMI_IRQ_WLAN_CE7:  ok = resolve_irq_by_compat("qcom,icnss",  7U, &val); break;
	case NAMI_IRQ_WLAN_CE8:  ok = resolve_irq_by_compat("qcom,icnss",  8U, &val); break;
	case NAMI_IRQ_WLAN_CE9:  ok = resolve_irq_by_compat("qcom,icnss",  9U, &val); break;
	case NAMI_IRQ_WLAN_CE10: ok = resolve_irq_by_compat("qcom,icnss", 10U, &val); break;
	case NAMI_IRQ_WLAN_CE11: ok = resolve_irq_by_compat("qcom,icnss", 11U, &val); break;
	default:
		return false;
	}

	if (ok && val != 0) {
		*out_intid = val;
		return true;
	}
	return false;
}

static bool
resolve_iommu_by_compat(const char *compat, uint32_t idx, uint32_t *out_sid, uint32_t *out_mask)
{
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, compat);
	return (n >= 0) && nami_fdt_get_iommu(n, idx, out_sid, out_mask, NULL);
}

static bool
resolve_iommu_by_name_prefix(const char *prefix, uint32_t idx, uint32_t *out_sid, uint32_t *out_mask)
{
	nami_fdt_node_t n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, prefix);
	return (n >= 0) && nami_fdt_get_iommu(n, idx, out_sid, out_mask, NULL);
}

static bool
resolve_icp_stream(uint32_t idx, uint32_t *out_sid, uint32_t *out_mask)
{
	nami_fdt_node_t n = find_compat_with_label("qcom,msm-cam-smmu-cb", "icp");
	if (n < 0) {
		return resolve_iommu_by_name_prefix("qcom,a5@", idx, out_sid, out_mask);
	}
	/*
	 * Deduplicate SMR-equivalent entries (where (sid & ~mask, mask) matches an
	 * earlier entry — e.g. <0x1300 0x20> and <0x1320 0x20> on SM7250).
	 */
	uint32_t sids[16], masks[16];
	uint32_t uniq = 0;
	uint32_t cnt = nami_fdt_get_iommu_count(n);
	for (uint32_t i = 0; i < cnt && uniq < 16U; i++) {
		uint32_t s = 0, m = 0;
		if (!nami_fdt_get_iommu(n, i, &s, &m, NULL)) {
			break;
		}
		uint32_t canon = s & ~m;
		bool dup = false;
		for (uint32_t j = 0; j < uniq; j++) {
			if ((sids[j] & ~masks[j]) == canon && masks[j] == m) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			sids[uniq] = canon;
			masks[uniq] = m;
			uniq++;
		}
	}
	if (idx >= uniq) {
		return false;
	}
	*out_sid = sids[idx];
	*out_mask = masks[idx];
	return true;
}

static bool
resolve_venus_ns_stream(uint32_t idx, uint32_t *out_sid, uint32_t *out_mask)
{
	nami_fdt_node_t n = find_compat_with_label("qcom,msm-vidc,context-bank", "venus_ns");
	if (n < 0) {
		return resolve_iommu_by_compat("qcom,msm-vidc", idx, out_sid, out_mask);
	}
	/*
	 * Expand compact masked entries (e.g. <0x1380 0x60> -> 0x1380, 0x13a0, 0x13c0, 0x13e0)
	 * into individual SMR stream IDs, matching sweet_venus.c's 5-slot table.
	 */
	uint32_t sids[16], masks[16];
	uint32_t out_n = 0;
	uint32_t cnt = nami_fdt_get_iommu_count(n);
	for (uint32_t i = 0; i < cnt && out_n < 16U; i++) {
		uint32_t s = 0, m = 0;
		if (!nami_fdt_get_iommu(n, i, &s, &m, NULL)) {
			break;
		}
		uint32_t bits[4];
		uint32_t nbits = 0;
		for (uint32_t b = 0; b < 32U && nbits <= 3U; b++) {
			if ((m & (1U << b)) != 0U) {
				bits[nbits++] = 1U << b;
			}
		}
		if (nbits > 0U && nbits <= 3U) {
			uint32_t base = s & ~m;
			uint32_t combos = 1U << nbits;
			for (uint32_t c = 0; c < combos && out_n < 16U; c++) {
				uint32_t v = base;
				for (uint32_t k = 0; k < nbits; k++) {
					if ((c & (1U << k)) != 0U) {
						v |= bits[k];
					}
				}
				sids[out_n] = v;
				masks[out_n] = 0U;
				out_n++;
			}
		} else {
			sids[out_n] = s;
			masks[out_n] = m;
			out_n++;
		}
	}
	if (idx >= out_n) {
		return false;
	}
	*out_sid = sids[idx];
	*out_mask = masks[idx];
	return true;
}

static bool
qcom_resolve_stream(nami_stream_id_t id, uint32_t *out_sid, uint32_t *out_mask)
{
	uint32_t sid = 0, mask = 0;
	bool ok = false;

	switch (id) {
	case NAMI_STREAM_IPA_AP:
		ok = resolve_iommu_by_compat("qcom,ipa-smmu-ap-cb", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("qcom,ipa", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_IPA_UC:
		ok = resolve_iommu_by_compat("qcom,ipa-smmu-uc-cb", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("qcom,ipa", 1U, &sid, &mask);
		break;
	case NAMI_STREAM_WLAN:
		ok = resolve_iommu_by_compat("qcom,icnss", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_USB_DWC3:
		ok = resolve_iommu_by_compat("qcom,dwc-usb3-msm", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("snps,dwc3", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_AUDIO:
		ok = resolve_iommu_by_compat("qcom,msm-audio-ion", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_FASTRPC_CB0:
		ok = resolve_iommu_by_name_prefix("qcom,msm_fastrpc_compute_cb10", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_FASTRPC_CB1:
		ok = resolve_iommu_by_name_prefix("qcom,msm_fastrpc_compute_cb11", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_FASTRPC_CB2:
		ok = resolve_iommu_by_name_prefix("qcom,msm_fastrpc_compute_cb12", 0U, &sid, &mask);
		break;
	case NAMI_STREAM_CAM_IFE: {
		nami_fdt_node_t n = find_compat_with_label("qcom,msm-cam-smmu-cb", "ife");
		if (n >= 0 && nami_fdt_get_iommu(n, 0U, &sid, &mask, NULL)) {
			/* Canonicalize sid by clearing masked bits (e.g. 0x900/0x5e0 -> 0x800/0x5e0). */
			sid &= ~mask;
			ok = true;
		} else {
			ok = resolve_iommu_by_name_prefix("qcom,ife-lite@", 0U, &sid, &mask);
		}
		break;
	}
	case NAMI_STREAM_CAM_ICP0: ok = resolve_icp_stream(0U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP1: ok = resolve_icp_stream(1U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP2: ok = resolve_icp_stream(2U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP3: ok = resolve_icp_stream(3U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP4: ok = resolve_icp_stream(4U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP5: ok = resolve_icp_stream(5U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP6: ok = resolve_icp_stream(6U, &sid, &mask); break;
	case NAMI_STREAM_CAM_ICP7: ok = resolve_icp_stream(7U, &sid, &mask); break;
	case NAMI_STREAM_VENUS0:   ok = resolve_venus_ns_stream(0U, &sid, &mask); break;
	case NAMI_STREAM_VENUS1:   ok = resolve_venus_ns_stream(1U, &sid, &mask); break;
	case NAMI_STREAM_VENUS2:   ok = resolve_venus_ns_stream(2U, &sid, &mask); break;
	case NAMI_STREAM_VENUS3:   ok = resolve_venus_ns_stream(3U, &sid, &mask); break;
	case NAMI_STREAM_VENUS4:   ok = resolve_venus_ns_stream(4U, &sid, &mask); break;
	case NAMI_STREAM_VENUS_NP: {
		nami_fdt_node_t n = find_compat_with_label("qcom,msm-vidc,context-bank", "venus_sec_non_pixel");
		if (n >= 0) {
			ok = nami_fdt_get_iommu(n, 0U, &sid, &mask, NULL);
		} else {
			ok = resolve_iommu_by_compat("qcom,msm-vidc", 5U, &sid, &mask);
		}
		break;
	}
	case NAMI_STREAM_GPU_USER: {
		nami_fdt_node_t n = find_compat_with_label("qcom,smmu-kgsl-cb", "gfx3d_user");
		if (n >= 0) {
			ok = nami_fdt_get_iommu(n, 0U, &sid, &mask, NULL);
		} else {
			ok = resolve_iommu_by_compat("qcom,kgsl-3d0", 0U, &sid, &mask);
		}
		break;
	}
	case NAMI_STREAM_GMU_KERNEL:
		ok = resolve_iommu_by_compat("qcom,smmu-gmu-kernel-cb", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("qcom,kgsl-3d0", 1U, &sid, &mask);
		break;
	case NAMI_STREAM_GMU_AUX:
		ok = resolve_iommu_by_compat("qcom,smmu-gmu-user-cb", 0U, &sid, &mask) ||
		     resolve_iommu_by_compat("qcom,kgsl-3d0", 2U, &sid, &mask);
		break;
	default:
		return false;
	}

	if (ok) {
		*out_sid = sid;
		*out_mask = mask;
		return true;
	}
	return false;
}

static const struct nami_fdt_soc_resolver g_qcom_soc_resolver = {
	NAMI_OPS_INIT(NAMI_FDT_SOC_RESOLVER_ABI_VERSION, struct nami_fdt_soc_resolver),
	.name           = "qcom",
	.resolve_pa     = qcom_resolve_pa,
	.resolve_irq    = qcom_resolve_irq,
	.resolve_stream = qcom_resolve_stream,
};
#endif /* KERNEL || NAMI_FDT_WITH_BOARD_SCHEMA */

#ifdef KERNEL
static void
nami_qcom_fdt_register(void)
#else
void nami_qcom_fdt_register(void);
void
nami_qcom_fdt_register(void)
#endif
{
	(void)nami_fdt_register_irq_domain("qcom-pdc", qcom_pdc_translate_irq);
	(void)nami_fdt_register_regulator_resolver("qcom-rpmh", qcom_extract_regulator);
#if defined(KERNEL) || defined(NAMI_FDT_WITH_BOARD_SCHEMA)
	(void)nami_fdt_register_soc_resolver(&g_qcom_soc_resolver);
#endif
}

#ifdef KERNEL
NAMI_FDT_EARLY_RESOLVER("qcom", nami_qcom_fdt_register);
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
