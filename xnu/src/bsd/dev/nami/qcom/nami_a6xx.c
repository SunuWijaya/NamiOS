/*
 * Adreno 640 core (see sweet_a6xx.h). The bring-up follows shim/gpuprobe.c,
 * which first worked on the phone; that file has the reasoning behind each
 * register value (offsets from mainline a6xx_gmu.c/a6xx_gpu.c, a6xx.xml,
 * gpucc-sm8150.c, sm8150.dtsi).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)
#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#else
#include <string.h>
#endif
#include "nami_a6xx.h"
#include "nami_a6xx_profile.h"
#include "../core/nami_fdt.h"
#include "../core/nami_profile.h"
#ifdef KERNEL
#include "../core/nami_gpu.h"
#endif

int a6_submit_wfi;	/* 0157: CP_WAIT_FOR_IDLE after each client submit (boot-arg sweetwfi) */
/*
 * 0988: boot-arg sweetgputs=1: a submit's end stamp is written by CP_EVENT_WRITE RB_DONE_TS | TIMESTAMP (the
 * ALWAYS_ON counter once the rendering before it is done, as Turnip's A6XX timestamps) instead of CP_REG_TO_MEM,
 * and its start is max(its CP stamp, the previous submit's end). Without the 0157 WFI both CP stamps are taken when
 * the CP gets there, not when the GPU is done: the 5 s "GPU busy" sums measure the CP's progress, not the GPU's.
 */
int a6_submit_rbts;
/* 0999: the GPU interrupt for fence waits (sweet_gpu.c: boot-arg sweetgpuirq, p gpuirq); 0: none, as before */
uint32_t a6_irq_mask;
int a6_submit_irq;
int a6_preempt_mode = 3;	/* GPU-13 / GPU-22: 0=off (single-ring), 1=L0/yield, 2=L1+GMEM, 3=L2+GMEM (default), 4=L1 no-GMEM */
int a6_hwcg = 1;	/* GPU-39: Adreno 620 hardware clock gating (kern.sweet_gpu_hwcg) */
int a6_cp_protect = 1;	/* GPU-39: Adreno 650-family CP_PROTECT (kern.sweet_gpu_protect) */
unsigned a6_submit_max = A6_SUBMIT_MAX;	/* 1038 */

#ifdef KERNEL
extern unsigned long a6_preempt_lock(void);
extern void a6_preempt_unlock(unsigned long flags);
#else
static inline unsigned long a6_preempt_lock(void) { return 0; }
static inline void a6_preempt_unlock(unsigned long flags) { (void)flags; }
#endif

#define rd32		a6_rd
#define wr32		a6_wr

static void wr64(uint64_t pa, uint64_t v)
{
	wr32(pa, (uint32_t)v);
	wr32(pa + 4, (uint32_t)(v >> 32));
}

static int wait_bit(uint64_t pa, uint32_t mask, int set, unsigned ms)
{
	for (unsigned i = 0; i <= ms; i++) {
		if (!!(rd32(pa) & mask) == set)
			return 0;
		if (i < ms)
			a6_delay_ms(1);
	}
	return -1;
}

static void zero_pa(uint64_t pa, uint64_t size)
{
	static const uint8_t z[0x4000];
	for (uint64_t o = 0; o < size; o += sizeof(z))
		a6_write(pa + o, z, (size_t)(size - o < sizeof(z) ? size - o : sizeof(z)));
}

/* ---- registers ---- */

#include <pexpert/arm64/nami_board.h>

uint64_t a6_pa_gpu, a6_pa_gpucc, a6_pa_smmu, a6_pa_fb;
uint64_t a6_fb_size = 0x1400000ull;
uint64_t a6_fb_buf_off = 0xa00000ull;
static uint64_t a6_pa_gcc, a6_pa_rscc, a6_pa_pdc, a6_pa_cmddb;
static uint64_t a6_pa_rpmh_dict, a6_pa_zap, a6_pa_kregistry;
static uint32_t a6_sid_gpu, a6_mask_gpu, a6_sid_gmu, a6_mask_gmu, a6_sid_gmu_aux, a6_mask_gmu_aux;
static bool a6_addrs_ready;

static const struct nami_a6xx_profile *a6_chip;
static const char *a6_profile_owner = "none";
static uint32_t a6_detected_chip_id;
static const char *a6_chip_src = "uninit";

#define A6_FW_NAME_MAX 64
static char a6_fw_gmu[A6_FW_NAME_MAX];
static char a6_fw_sqe[A6_FW_NAME_MAX];
static char a6_fw_zap_mdt[A6_FW_NAME_MAX];
static char a6_fw_zap_b02[A6_FW_NAME_MAX];

static void a6_str_copy(char *dst, size_t cap, const char *src)
{
	if (cap == 0)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= cap)
		n = cap - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static bool a6_str_ends_with(const char *s, const char *suf)
{
	size_t sl = strlen(s), sufl = strlen(suf);
	return sl >= sufl && memcmp(s + sl - sufl, suf, sufl) == 0;
}

/* Parse upstream Linux compatible string "qcom,adreno-XYZ.P" into 0x0X0Y0Z0P. */
static uint32_t a6_parse_adreno_compat(const char *s)
{
	static const char pfx[] = "qcom,adreno-";
	const size_t plen = sizeof(pfx) - 1;
	if (strncmp(s, pfx, plen) != 0)
		return 0;
	const char *p = s + plen;
	if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9' || p[2] < '0' || p[2] > '9')
		return 0;
	uint32_t core = (uint32_t)(p[0] - '0');
	uint32_t major = (uint32_t)(p[1] - '0');
	uint32_t minor = (uint32_t)(p[2] - '0');
	uint32_t patch = 0;
	if (p[3] == '.' && p[4] >= '0' && p[4] <= '9') {
		const char *q = p + 4;
		while (*q >= '0' && *q <= '9') {
			patch = patch * 10u + (uint32_t)(*q - '0');
			q++;
		}
	}
	return (core << 24) | (major << 16) | (minor << 8) | (patch & 0xffu);
}

static nami_fdt_node_t a6_fdt_find_gpu_node(void)
{
	if (!nami_fdt_available())
		return NAMI_FDT_NODE_INVALID;
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,kgsl-3d0");
	if (n >= 0)
		return n;
	n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,kgsl-3d");
	if (n >= 0)
		return n;
	int depth = 0;
	for (n = nami_fdt_next_node(NAMI_FDT_NODE_INVALID, &depth); n >= 0; n = nami_fdt_next_node(n, &depth)) {
		if (nami_fdt_node_enabled(n) && nami_fdt_node_compatible_has_prefix(n, "qcom,adreno-"))
			return n;
	}
	return NAMI_FDT_NODE_INVALID;
}

static uint32_t a6_detect_chip_id(const char **src_out)
{
	uint32_t cid = 0;
#ifdef KERNEL
	if (PE_parse_boot_argn("sweetgpuchipid", &cid, sizeof(cid)) && cid != 0) {
		*src_out = "boot-arg";
		return cid;
	}
#endif
	nami_fdt_node_t gpu_node = a6_fdt_find_gpu_node();
	if (gpu_node >= 0) {
		if (nami_fdt_get_u32(gpu_node, "qcom,chipid", &cid) && cid != 0) {
			*src_out = "fdt:qcom,chipid";
			return cid;
		}
		uint32_t clen = 0;
		const char *comp = (const char *)nami_fdt_get_prop(gpu_node, "compatible", &clen);
		if (comp && clen > 0) {
			uint32_t pos = 0;
			while (pos < clen) {
				const char *s = comp + pos;
				uint32_t sl = 0;
				while (pos + sl < clen && s[sl] != '\0')
					sl++;
				if (pos + sl >= clen)
					break;
				cid = a6_parse_adreno_compat(s);
				if (cid != 0) {
					*src_out = "fdt:compatible";
					return cid;
				}
				pos += sl + 1u;
			}
		}
	}
#ifdef KERNEL
	DTEntry board = NULL;
	if (SecureDTLookupEntry(NULL, "/chosen/nami-board", &board) == kSuccess && board != NULL) {
		const void *prop = NULL;
		unsigned int sz = 0;
		if (SecureDTGetProperty(board, "gpu-chip-id", &prop, &sz) == kSuccess && prop && sz == sizeof(uint32_t)) {
			memcpy(&cid, prop, sizeof(cid));
			if (cid != 0) {
				*src_out = "adt:gpu-chip-id";
				return cid;
			}
		}
	}
	const char *model = nami_board_gpu_model();
	if (model && model[0] != '\0') {
		const struct nami_a6xx_profile *mp = (const struct nami_a6xx_profile *)
		    nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, model,
		        NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile));
		if (mp != NULL && mp->chip_id != 0) {
			*src_out = "adt:gpu-model";
			return mp->chip_id;
		}
	}
#endif
	*src_out = "none";
	return 0;
}

static void a6_resolve_fw_names(const struct nami_a6xx_profile *chip)
{
	a6_str_copy(a6_fw_gmu, sizeof(a6_fw_gmu), chip->gmu_fw);
	a6_str_copy(a6_fw_sqe, sizeof(a6_fw_sqe), chip->sqe_fw);
	a6_str_copy(a6_fw_zap_mdt, sizeof(a6_fw_zap_mdt), chip->zap_mdt);
	a6_str_copy(a6_fw_zap_b02, sizeof(a6_fw_zap_b02), chip->zap_b02);

#ifdef KERNEL
	DTEntry board = NULL;
	if (SecureDTLookupEntry(NULL, "/chosen/nami-board", &board) != kSuccess || board == NULL)
		return;
	const void *prop = NULL;
	unsigned int sz = 0;
	if (SecureDTGetProperty(board, "gpu-boot-files", &prop, &sz) == kSuccess && prop && sz > 0) {
		const char *p = (const char *)prop;
		unsigned int pos = 0;
		while (pos < sz) {
			const char *s = p + pos;
			unsigned int sl = 0;
			while (pos + sl < sz && s[sl] != '\0')
				sl++;
			if (sl > 0 && sl < A6_FW_NAME_MAX) {
				char tmp[A6_FW_NAME_MAX];
				memcpy(tmp, s, sl);
				tmp[sl] = '\0';
				if (a6_str_ends_with(tmp, "_gmu.bin"))
					a6_str_copy(a6_fw_gmu, sizeof(a6_fw_gmu), tmp);
				else if (a6_str_ends_with(tmp, "_sqe.fw"))
					a6_str_copy(a6_fw_sqe, sizeof(a6_fw_sqe), tmp);
				else if (a6_str_ends_with(tmp, ".mdt"))
					a6_str_copy(a6_fw_zap_mdt, sizeof(a6_fw_zap_mdt), tmp);
				else if (a6_str_ends_with(tmp, ".b02"))
					a6_str_copy(a6_fw_zap_b02, sizeof(a6_fw_zap_b02), tmp);
			}
			pos += sl + 1u;
		}
	}
	static const struct { const char *prop; char *dst; size_t cap; } ov[] = {
		{ "gpu-gmu-fw", a6_fw_gmu, sizeof(a6_fw_gmu) },
		{ "gpu-sqe-fw", a6_fw_sqe, sizeof(a6_fw_sqe) },
		{ "gpu-zap-mdt", a6_fw_zap_mdt, sizeof(a6_fw_zap_mdt) },
		{ "gpu-zap-b02", a6_fw_zap_b02, sizeof(a6_fw_zap_b02) },
	};
	for (unsigned i = 0; i < sizeof(ov) / sizeof(ov[0]); i++) {
		if (SecureDTGetProperty(board, ov[i].prop, &prop, &sz) == kSuccess && prop && sz > 1) {
			char tmp[A6_FW_NAME_MAX];
			size_t n = sz < sizeof(tmp) ? sz : sizeof(tmp) - 1;
			memcpy(tmp, prop, n);
			tmp[n] = '\0';
			if (tmp[0] != '\0')
				a6_str_copy(ov[i].dst, ov[i].cap, tmp);
		}
	}
#endif
}

uint32_t a6_chip_id(void)
{
	return a6_detected_chip_id;
}

const char *a6_chip_name(void)
{
	return a6_chip ? a6_chip->name : "unknown";
}

uint32_t a6_gmu_log_va(void)
{
	return a6_chip ? a6_chip->gmu_log_va : 0x60001000u;
}

void a6_bcm_names(const char **mc, const char **sh)
{
	if (mc)
		*mc = (a6_chip && a6_chip->bcm_mc) ? a6_chip->bcm_mc : "MC0";
	if (sh)
		*sh = (a6_chip && a6_chip->bcm_sh) ? a6_chip->bcm_sh : "SH0";
}

static void a6_opp_init_from_fdt(const struct nami_a6xx_profile *chip);

/*
 * Derive the GPU framebuffer alias (a6_pa_fb, a6_fb_size, a6_fb_buf_off) from
 * boot_args.Video and FDT /reserved-memory splash region (clamped by board
 * display carve-outs such as mdss_carve and dsi_pkt_mem).
 */
static bool a6_init_fb_alias(void)
{
	uint64_t fb_pa = 0;
	uint32_t w = 0, h = 0, stride = 0;
	const char *src = "boot_args.Video";
	if (nami_board_boot_video(&fb_pa, &w, &h, &stride) && fb_pa != 0) {
		fb_pa &= ~0xfffull;
	} else if (nami_soc_pa(NAMI_PA_SPLASH_FB, &fb_pa) && fb_pa != 0) {
		src = "board:splash_fb";
	} else {
		return false;
	}

	uint64_t one_buf = 0xa00000ull;
	if (w > 0 && h > 0) {
		uint32_t row = w * 4u;
		if (stride > row)
			row = stride;
		uint32_t pitch64 = (row + 63u) & ~63u;
		uint64_t bytes = (uint64_t)pitch64 * (uint64_t)h;
		one_buf = (bytes + 0x1fffffull) & ~0x1fffffull;
		if (one_buf < 0x200000ull)
			one_buf = 0x200000ull;
	}

	uint64_t splash_end = 0;
	if (nami_fdt_available()) {
		nami_fdt_node_t rsv = nami_fdt_find_path("/reserved-memory");
		if (rsv >= 0) {
			for (nami_fdt_node_t ch = nami_fdt_first_child(rsv); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
				uint64_t rpa = 0, rsz = 0;
				if (!(nami_fdt_get_reg(ch, 0, &rpa, &rsz) || nami_fdt_get_reg_raw(ch, 0, &rpa, &rsz)) || rsz == 0)
					continue;
				if (fb_pa >= rpa && fb_pa < rpa + rsz) {
					uint64_t end = rpa + rsz;
					if (end > splash_end)
						splash_end = end;
				}
			}
		}
	}
	uint64_t clamp_pa = 0;
	if (nami_soc_pa(NAMI_PA_MDSS_CARVE, &clamp_pa) && clamp_pa > fb_pa) {
		if (splash_end == 0 || clamp_pa < splash_end)
			splash_end = clamp_pa;
	}
	if (nami_soc_pa(NAMI_PA_DSI_PKT_MEM, &clamp_pa) && clamp_pa > fb_pa) {
		if (splash_end == 0 || clamp_pa < splash_end)
			splash_end = clamp_pa;
	}
	uint64_t avail = (splash_end > fb_pa) ? ((splash_end - fb_pa) & ~0x1fffffull) : one_buf;

	a6_pa_fb = fb_pa;
	if (avail >= 2ull * one_buf) {
		a6_fb_buf_off = one_buf;
		a6_fb_size = 2ull * one_buf;
	} else {
		a6_fb_buf_off = 0;
		a6_fb_size = one_buf;
	}
	a6_log("fb alias (%s): PA 0x%llx size 0x%llx buf_off 0x%llx (%ux%u stride %u)\n",
	    src, (unsigned long long)a6_pa_fb, (unsigned long long)a6_fb_size,
	    (unsigned long long)a6_fb_buf_off, w, h, stride);
	return true;
}

#ifdef KERNEL
static void
a6_publish_gpu_caps(const struct nami_a6xx_profile *chip, uint32_t cid)
{
	struct nami_gpu_caps caps;
	bzero(&caps, sizeof(caps));
	NAMI_ABI_SET(&caps, NAMI_GPU_CAPS_ABI_VERSION);
	caps.valid = 1;
	caps.chip_id = cid;
	a6_str_copy(caps.gpu_name, sizeof(caps.gpu_name), chip->name);
	caps.max_threads_per_threadgroup = chip->max_threads_per_threadgroup;
	caps.max_threadgroup_memory = chip->max_threadgroup_memory;
	caps.min_linear_texture_alignment = chip->min_linear_texture_alignment;
	caps.sample_count_mask = chip->sample_count_mask;
	caps.max_buffer_length = chip->max_buffer_length;
	caps.gmem_bytes = chip->gmem_size;
	caps.max_viewport_count = chip->max_viewport_count;
	if (chip->hw_feature_flags & A6_HW_CAP_UBWC)
		caps.hw_feature_flags |= NAMI_GPU_CAP_UBWC;
	if (chip->hw_feature_flags & A6_HW_CAP_XR10)
		caps.hw_feature_flags |= NAMI_GPU_CAP_XR10;
	if (chip->hw_feature_flags & A6_HW_CAP_ASTC)
		caps.hw_feature_flags |= NAMI_GPU_CAP_ASTC;
	if (chip->hw_feature_flags & A6_HW_CAP_NONUNIFORM_TG)
		caps.hw_feature_flags |= NAMI_GPU_CAP_NONUNIFORM_TG;
	if (chip->hw_feature_flags & A6_HW_CAP_3D)
		caps.hw_feature_flags |= NAMI_GPU_CAP_3D;
	nami_gpu_caps_register(&caps);
}
#endif

bool
a6_board_addrs_init(void)
{
	if (a6_addrs_ready) {
		return true;
	}
	uint32_t cid = a6_detect_chip_id(&a6_chip_src);
	struct nami_profile_info pinfo;
	memset(&pinfo, 0, sizeof(pinfo));
	const struct nami_a6xx_profile *chip = NULL;
	if (cid != 0) {
		char cid_key[16];
		snprintf(cid_key, sizeof(cid_key), "0x%08x", cid);
		chip = (const struct nami_a6xx_profile *)nami_profile_find_ex(
		    NAMI_A6XX_PROFILE_DOMAIN, cid_key,
		    NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile), &pinfo);
	}
#ifdef KERNEL
	if (chip == NULL) {
		const char *model = nami_board_gpu_model();
		if (model && model[0] != '\0') {
			chip = (const struct nami_a6xx_profile *)nami_profile_find_ex(
			    NAMI_A6XX_PROFILE_DOMAIN, model,
			    NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile), &pinfo);
			if (chip != NULL && cid == 0) {
				cid = chip->chip_id;
				a6_chip_src = "adt:gpu-model";
			}
		}
	}
#endif
	if (chip == NULL) {
		a6_log("no gpu.a6xx profile loaded for chip_id 0x%08x (src=%s); refusing GPU start\n",
		    cid, a6_chip_src);
		return false;
	}
	a6_chip = chip;
	a6_profile_owner = (pinfo.owner != NULL && pinfo.owner[0] != '\0') ? pinfo.owner : "profile";
	a6_detected_chip_id = cid;
	a6_resolve_fw_names(chip);
	a6_opp_init_from_fdt(chip);

	if (!a6_init_fb_alias() ||
	    !nami_soc_pa(NAMI_PA_GPU, &a6_pa_gpu) ||
	    !nami_soc_pa(NAMI_PA_GPUCC, &a6_pa_gpucc) ||
	    !nami_soc_pa(NAMI_PA_GPU_SMMU, &a6_pa_smmu) ||
	    !nami_soc_pa(NAMI_PA_GCC, &a6_pa_gcc) ||
	    !nami_soc_pa(NAMI_PA_GPU_RSCC, &a6_pa_rscc) ||
	    !nami_soc_pa(NAMI_PA_PDC, &a6_pa_pdc) ||
	    !nami_soc_pa(NAMI_PA_CMD_DB, &a6_pa_cmddb) ||
	    !nami_soc_pa(NAMI_PA_RPMH_DICT, &a6_pa_rpmh_dict) ||
	    !nami_soc_pa(NAMI_PA_GPU_ZAP, &a6_pa_zap) ||
	    !nami_soc_pa(NAMI_PA_KREGISTRY, &a6_pa_kregistry)) {
		a6_log("missing gpu board address, skipping\n");
		return false;
	}
	if (!nami_soc_stream(NAMI_STREAM_GPU_USER, &a6_sid_gpu, &a6_mask_gpu) ||
	    !nami_soc_stream(NAMI_STREAM_GMU_KERNEL, &a6_sid_gmu, &a6_mask_gmu) ||
	    !nami_soc_stream(NAMI_STREAM_GMU_AUX, &a6_sid_gmu_aux, &a6_mask_gmu_aux)) {
		a6_log("missing gpu/gmu board stream ID, skipping\n");
		return false;
	}
	a6_sid_gpu &= 0x7fffu;
	a6_mask_gpu &= 0x7fffu;
	a6_sid_gmu &= 0x7fffu;
	a6_mask_gmu &= 0x7fffu;
	a6_sid_gmu_aux &= 0x7fffu;
	a6_mask_gmu_aux &= 0x7fffu;
	a6_addrs_ready = true;
#ifdef KERNEL
	a6_publish_gpu_caps(chip, cid);
#endif
	a6_log("profile: %s (%s) chip_id 0x%08x (src=%s, verified=%d, hfi=v%u, gmem=%uKB, fw=%s/%s/%s)\n",
	    chip->name, a6_profile_owner, cid, a6_chip_src, chip->silicon_verified ? 1 : 0, chip->hfi_version,
	    chip->gmem_size >> 10, a6_fw_gmu, a6_fw_sqe, a6_fw_zap_mdt);
	return true;
}

#define GCC		a6_pa_gcc
#define GPUCC		A6_GPUCC
#define GPU		A6_GPU_BASE
#define GREG(o)		A6_GREG(o)
#define GMU_REG(o)	A6_GREG(o)
#define SMMU		A6_SMMU

#define GPUCC_CX_GDSCR	(a6_chip->gpucc.cx_gdscr)
#define GPUCC_GX_GDSCR	(a6_chip->gpucc.gx_gdscr)
#define GPUCC_GMU_RCG	(a6_chip->gpucc.gmu_rcg)
#define GPUCC_AHB	(a6_chip->gpucc.ahb)
#define GPUCC_CXO	(a6_chip->gpucc.cxo)
#define GPUCC_CX_GMU	(a6_chip->gpucc.cx_gmu)

#define GMU_ITCM	0x1b400
#define GMU_DTCM	0x1c400
#define GMU_FW_VERSION	0x1d3f8
#define GMU_INIT_RESULT	0x1f81c
#define GMU_RPMH_STATE	0x1f8ec
#define GMU_GENERAL_7	0x1f9cc
#define GMU_CX_BUSY	0x23b0c

#define SMMU_GR1	(SMMU + 0x1000)
#define SMMU_CB(n)	A6_SMMU_CB(n)
#define SMR(n)		(SMMU + 0x800 + 4 * (n))
#define S2CR(n)		(SMMU + 0xc00 + 4 * (n))
#define CBAR(n)		(SMMU_GR1 + 4 * (n))
#define CBA2R(n)	(SMMU_GR1 + 0x800 + 4 * (n))
#define CB_SCTLR	0x00
#define CB_TCR2		0x10
#define CB_TTBR0	0x20
#define CB_TCR		0x30
#define CB_MAIR0	0x38
#define CB_FSR		0x58
#define CB_FAR		0x60
#define CB_FSYNR0	0x68
#define CB_TLBIALL	0x618
#define CB_TLBSYNC	0x7f0
#define CB_TLBSTATUS	0x7f4
/*
 * TCR2: 40-bit PA, SEP = 7 (upstream bus size). SEP 0 (the reset value)
 * makes VA bit 31 select TTBR1, which is off: every GPU VA >= 2 GB faulted
 * at level 0. Linux's arm-smmu sets SEP_UPSTREAM too.
 */
#define TCR2_VAL	((7u << 15) | 2u)

/* GPU/GMU stream IDs loaded from NAMI_STREAM_{GPU_USER,GMU_KERNEL,GMU_AUX} (0 is valid for GPU_USER) */

#define GMEM_L1(g)	a6_pool_pa(g, 0x0000)
#define GMEM_L2_0(g)	a6_pool_pa(g, 0x1000)
#define GMEM_L2_1(g)	a6_pool_pa(g, 0x2000)
#define GMEM_L3_LOW(g)	a6_pool_pa(g, 0x3000)
#define GMEM_L3_6(g)	a6_pool_pa(g, 0x4000)
#define GMEM_ICACHE(g)	a6_pool_pa(g, 0x10000)
#define GMEM_DCACHE(g)	a6_pool_pa(g, 0x50000)
#define GMEM_DUMMY(g)	a6_pool_pa(g, 0x90000)
#define GMEM_LOG(g)	a6_pool_pa(g, A6_GMEM_LOG_OFF)
#define GMEM_HFI(g)	a6_pool_pa(g, 0x95000)

#define VA_ICACHE	0x4000u
#define VA_DCACHE	0x44000u
#define CACHE_SIZE	0x3c000u
#define VA_DUMMY	0x60000000u
#define VA_LOG		A6_GMU_LOG_VA
#define VA_HFI		0x60005000u

#define RSCC		a6_pa_rscc
#define RSCC_REG(o)	(RSCC + 4ull * (o))
#define PDC		(a6_pa_pdc + 0x70000ull)
#define PDC_REG(o)	(PDC + 4ull * (o))
#define PDC_SEQ		(a6_pa_pdc + 0x270000ull)

#define GMU_SYSRESET	0x1f800
#define GMU_BOOT_CFG	0x1f801
#define GMU_CM3_CFG	0x1f82d
#define GMU_PWRCOL_CTRL	0x1f8c0
#define GMU_RPMH_CTRL	0x1f8e8
#define GMU_CP_MSG	0x1f900
#define GMU_CP_RESP	0x1f901
#define GMU_HFI_CTRL	0x1f980	/* HFI_CTRL_STATUS */
#define GMU_HFI_CTRL_INIT	0x1f986
#define GMU_BOOT_SLUMBER_OPTION	0x1cbf8
#define GMU_GX_VOTE_IDX	0x1cbf9
#define GMU_MX_VOTE_IDX	0x1cbfa
#define GMU_GX_SPTPRAC_POWER_CONTROL	0x1a881
#define GMU_SPTPRAC_PWR_CLK_STATUS	0x1f8d0
#define GMU_DCVS_ACK_OPTION	0x1cbfc
#define GMU_DCVS_PERF_SETTING	0x1cbfd
#define GMU_DCVS_BW_SETTING	0x1cbfe
#define GMU_DCVS_RETURN	0x1cbff
#define GMU_SFR_ADDR	0x1f982
#define GMU_QTBL_INFO	0x1f984
#define GMU_QTBL_ADDR	0x1f985
#define GMU_SYS_BUS	0x1f40f
#define GMU_ICACHE_CFG	0x1f400
#define GMU_DCACHE_CFG	0x1f401
#define GMU_RSCC_REQ	0x23b07
#define GMU_RSCC_ACK	0x23b08
#define GMU_FENCE0	0x23b11
#define GMU_G2H_CLR	0x1f991
#define GMU_G2H_INFO	0x1f992
#define GMU_H2G_SET	0x1f994

#define RBBM_STATUS		0x210
#define RBBM_INT_STATUS		0x201
#define RBBM_INT_CLEAR_CMD	0x037	/* 0999 */
#define RBBM_INT_0_MASK		0x038	/* 0999 */
#define CP_RB_BASE		0x800
#define CP_RB_CNTL		0x802
#define CP_RB_RPTR_ADDR		0x804	/* GPU-13: 64-bit shadow rptr GPU VA */
#define CP_RB_RPTR		0x806
#define CP_RB_WPTR		0x807
#define CP_SQE_CNTL		0x808
#define CP_HW_FAULT		0x821
#define CP_STATUS_1		0x825
#define CP_SQE_INSTR_BASE	0x830
#define CP_CONTEXT_SWITCH_CNTL				0x8a0
#define CP_CONTEXT_SWITCH_SMMU_INFO			0x8a1
#define CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR	0x8a3
#define CP_CONTEXT_SWITCH_PRIV_SECURE_RESTORE_ADDR	0x8a5
#define CP_CONTEXT_SWITCH_NON_PRIV_RESTORE_ADDR		0x8a7
#define CP_PREEMPT_THRESHOLD				0x8c0
#define A6_RB_CNTL_SHADOW	0x0000020cu	/* 32K ring, 32-byte blocks, RPTR shadow writeback enabled */
#define A6_RB_CNTL_NOSHADOW	0x0800020cu	/* 32K ring, 32-byte blocks, no rptr update */

static bool is_on(uint64_t gdscr)
{
	return (rd32(gdscr) >> 31) & 1;
}

static bool clk_on(uint64_t cbcr)
{
	return !(rd32(cbcr) >> 31);	/* CLK_OFF */
}

bool a6_cx_up(void)
{
	if (!a6_chip)
		return false;
	return is_on(GPUCC + GPUCC_CX_GDSCR) && clk_on(GPUCC + GPUCC_AHB) && clk_on(GPUCC + GPUCC_CX_GMU);
}

bool a6_gx_up(void)
{
	return a6_cx_up() && is_on(GPUCC + GPUCC_GX_GDSCR);
}

bool a6_cp_running(const struct a6_gpu *g)
{
	return a6_gx_up() && rd32(GREG(CP_SQE_INSTR_BASE)) == (uint32_t)A6_GVA_SQE && g->gpu_cb >= 0;
}

void a6_init_state(struct a6_gpu *g, uint64_t pool_pa)
{
	memset(g, 0, sizeof(*g));
	g->pool_pa = pool_pa;
	g->gmu_smr = g->gmu_cb = g->gmu_smr4 = g->gpu_smr = g->gpu_cb = -1;
}

/* ---- stage 1: clocks and CX power ---- */

/*
 * GPU-32: kern.sweet_gpu_wake_fast (default 1). ~236 of the ~300 ms a slumber wake took were timeouts of two waits that
 * cannot succeed: branches whose clock only runs once the CX GDSC is up (10 ms each, before it is), and the RSC's
 * wake acknowledge (200 ms), which only answers after a sleep sequence that a6_slumber does not run. 0: as before.
 */
int a6_wake_fast = 1;

/* A branch that cannot leave halt before the CX GDSC is on: set, not waited for. */
static void branch_on_later(const char *name, uint64_t reg);

static void branch_on(const char *name, uint64_t reg)
{
	wr32(reg, rd32(reg) | 1);
	int rc = wait_bit(reg, 1u << 31, 0, 10);
	a6_log("%s = %x%s\n", name, rd32(reg), rc ? " (still halted)" : "");
}

static void branch_on_later(const char *name, uint64_t reg)
{
	if (!a6_wake_fast) {
		branch_on(name, reg);
		return;
	}
	wr32(reg, rd32(reg) | 1);
	(void)rd32(reg);
}

static int power_cx(void)
{
	branch_on("gcc gpu_cfg_ahb", GCC + a6_chip->gcc.cfg_ahb);
	a6_log("before: cx_gdsc %x gx_gdsc %x gmu_rcg %x/%x ahb %x cxo %x cx_gmu %x\n",
	       rd32(GPUCC + GPUCC_CX_GDSCR), rd32(GPUCC + GPUCC_GX_GDSCR), rd32(GPUCC + GPUCC_GMU_RCG),
	       rd32(GPUCC + GPUCC_GMU_RCG + 4), rd32(GPUCC + GPUCC_AHB), rd32(GPUCC + GPUCC_CXO),
	       rd32(GPUCC + GPUCC_CX_GMU));
	branch_on("gcc ddrss_gpu_axi", GCC + a6_chip->gcc.ddrss_gpu_axi);
	branch_on_later("gcc gpu_memnoc_gfx", GCC + a6_chip->gcc.memnoc_gfx);
	branch_on_later("gcc gpu_snoc_dvm_gfx", GCC + a6_chip->gcc.snoc_dvm_gfx);
	if (a6_chip->gpucc.hlos1_vote_smmu)
		branch_on_later("gpucc hlos1_vote_gpu_smmu", GPUCC + a6_chip->gpucc.hlos1_vote_smmu);

	uint64_t gdsc = GPUCC + GPUCC_CX_GDSCR;
	wr32(gdsc, rd32(gdsc) & ~1u);
	int rc = wait_bit(gdsc, 1u << 31, 1, 100);
	a6_log("cx gdsc -> %x %s\n", rd32(gdsc), rc ? "TIMEOUT" : "on");
	if (rc)
		return -1;

	uint64_t rcg = GPUCC + GPUCC_GMU_RCG;
	wr32(rcg + 4, (rd32(rcg + 4) & ~0x71fu) | 1u);
	wr32(rcg, rd32(rcg) | 1u);
	rc = wait_bit(rcg, 1, 0, 10);
	a6_log("gmu rcg %x cfg %x %s\n", rd32(rcg), rd32(rcg + 4), rc ? "UPDATE TIMEOUT" : "");

	branch_on("gpucc ahb", GPUCC + GPUCC_AHB);
	branch_on("gpucc cxo", GPUCC + GPUCC_CXO);
	branch_on("gpucc cx_gmu", GPUCC + GPUCC_CX_GMU);
	if (!a6_cx_up())
		return -1;
	a6_log("gmu fw_version %x init_result %x rpmh_state %x; smmu idr0 %x\n",
	       rd32(GMU_REG(GMU_FW_VERSION)), rd32(GMU_REG(GMU_INIT_RESULT)), rd32(GMU_REG(GMU_RPMH_STATE)),
	       rd32(SMMU + 0x20));
	return 0;
}

/* ---- SMMU ---- */

/* 4K pages for the GMU windows; priv: AP=00 (GMU code), else AP=01. */
static void map_gmu_pages(uint64_t l3, uint32_t va, uint64_t pa, uint32_t size, int priv)
{
	for (uint32_t o = 0; o < size; o += 0x1000) {
		uint32_t idx = ((va + o) >> 12) & 0x1ff;
		wr64(l3 + 8 * idx, (pa + o) | (1u << 10) | (3u << 8) | (priv ? 0 : (1u << 6)) | 3u);
	}
}

/* T0SZ: 32 (4 GB) for the GMU, 25 (39-bit) for the GPU; walks start at level 1 either way. */
static void smmu_bank(int smr, int cb, uint64_t ttbr0, bool is_gpu, uint32_t sid, uint32_t mask)
{
	uint32_t t0sz = is_gpu ? 25 : 32;
	uint64_t c = SMMU_CB(cb);
	wr32(c + CB_SCTLR, 0);
	wr32(CBA2R(cb), 1);					/* AArch64 descriptors */
	wr32(CBAR(cb), (1u << 16) | (0xfu << 12) | (3u << 8) | (uint32_t)(cb + 1));
	wr32(c + CB_TCR2, TCR2_VAL);
	wr64(c + CB_TTBR0, ttbr0);
	wr32(c + CB_TCR, t0sz | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
	wr32(c + CB_MAIR0, 0x0000ff44);
	wr32(c + CB_FSR, 0xffffffff);
	wr32(c + CB_SCTLR, 1 | 2 | 4 | 0x20 | 0x40);		/* M TRE AFE CFRE CFIE */
	wr32(SMMU + 0x68, 0);					/* TLBIALLNSNH */
	wr32(SMMU + 0x70, 0);					/* TLBGSYNC */
	wait_bit(SMMU + 0x74, 1, 0, 10);
	/* redfin's kgsl-smmu node has no attach-impl-defs (qsmmu-v500, qcom,skip-init): nothing to write */
	wr32(S2CR(smr), (uint32_t)cb);
	wr32(SMR(smr), (1u << 31) | (mask << 16) | sid);
	if (mask && rd32(SMR(smr)) != ((1u << 31) | (mask << 16) | sid)) {
		/* sunfish's hypervisor dropped masked SMRs (0141): take the exact SID instead */
		a6_log("smmu: smr%d with mask %x reads %x; exact sid %u instead\n", smr, mask, rd32(SMR(smr)), sid);
		wr32(SMR(smr), (1u << 31) | sid);
	}
	uint32_t impl6000 = 0;	/* 0904: no reads of implementation-defined SMMU space under lito's hypervisor */
	a6_log("smmu: scr0 %x sgfsr %x s2cr%d %x impl6000 %x; smr0-4 %x %x %x %x %x\n", rd32(SMMU), rd32(SMMU + 0x48),
	    smr, rd32(S2CR(smr)), impl6000, rd32(SMR(0)), rd32(SMR(1)), rd32(SMR(2)), rd32(SMR(3)), rd32(SMR(4)));
	a6_log("smmu: smr%d %x -> cb%d cbar %x sctlr %x tcr %x tcr2 %x\n", smr, rd32(SMR(smr)), cb,
	       rd32(CBAR(cb)), rd32(c + CB_SCTLR), rd32(c + CB_TCR), rd32(c + CB_TCR2));
}

static int smmu_pick(int32_t *smr_out, int32_t *cb_out, int cb_min)
{
	int smr = -1, cb = -1;
	uint32_t used_cb = 0;
	/* SMR count from IDR0.NUMSMRG: redfin's kgsl-smmu has 5 ("stream matching with 5 register groups") */
	int nsmr = 6;
	nsmr = (int)(rd32(SMMU + 0x20) & 0xff);
	if (nsmr <= 0 || nsmr > 6)
		nsmr = 5;
	for (int i = 0; i < nsmr; i++) {
		uint32_t m = rd32(SMR(i)), c = rd32(S2CR(i));
		if ((m >> 31) && ((c >> 16) & 3) == 0)
			used_cb |= 1u << (c & 0xff);
		if (smr < 0 && !(m >> 31))
			smr = i;
	}
	for (int i = cb_min; i < 5; i++)
		if (cb < 0 && !(used_cb & (1u << i)) && !(rd32(SMMU_CB(i) + CB_SCTLR) & 1))
			cb = i;
	*smr_out = smr;
	*cb_out = cb;
	return smr < 0 || cb < 0 ? -1 : 0;
}

void a6_tlb_flush(const struct a6_gpu *g)
{
	if (!a6_cx_up() || g->gpu_cb < 0)
		return;
	uint64_t c = SMMU_CB(g->gpu_cb);
	wr32(c + CB_TLBIALL, 0);
	wr32(c + CB_TLBSYNC, 0);
	wait_bit(c + CB_TLBSTATUS, 1, 0, 10);
}

uint32_t a6_fault_status(const struct a6_gpu *g, uint64_t *far, uint32_t *fsynr0)
{
	if (g->gpu_cb < 0)
		return 0;
	uint64_t c = SMMU_CB(g->gpu_cb);
	if (far)
		*far = rd32(c + CB_FAR) | ((uint64_t)rd32(c + CB_FAR + 4) << 32);
	if (fsynr0)
		*fsynr0 = rd32(c + CB_FSYNR0);
	return rd32(c + CB_FSR) & A6_FSR_FAULT;
}

/*
 * A translation fault blocks the GPU's later writes (the fence never lands)
 * until the context bank's FSR is cleared; clearing it is enough to go on.
 */
int a6_clear_fault(const struct a6_gpu *g)
{
	uint64_t far;
	uint32_t syn, fsr = a6_fault_status(g, &far, &syn);
	if (!fsr)
		return 0;
	a6_log("clearing smmu cb%d fault: fsr %x far %llx fsynr0 %x\n", g->gpu_cb, fsr,
	       (unsigned long long)far, syn);
	wr32(SMMU_CB(g->gpu_cb) + CB_FSR, rd32(SMMU_CB(g->gpu_cb) + CB_FSR));
	return 1;
}

/* ---- stage 2: GMU boot ---- */

/*
 * A650 family (A620): the GMU's address map is kgsl's gmu_vma, not gmu_vma_legacy: ITCM at 0, one cache
 * window from 16 KB to 16 MB, DTCM at 256 MB + 16 KB. a650_gmu.bin starts with zero-length blocks that
 * ask for the cache memory it needs (type 1 PREALLOC_REQ, value = size; redfin's: 0x4000 + 0x8000,
 * 0x144000 + 0x13000, 0x157000 + 0x9000), as kgsl's gmu_prealloc_req serves them. They are mapped here
 * from pool + 0x10000 up to the dummy page (0x80000 bytes), and fw_load copies cache blocks through this
 * table. Type 7 (PREALLOC_PERSIST) at 0x60000000 is the dummy page, mapped anyway.
 */
#define GMU_VA_DTCM	0x10004000u
#define GMU_CACHE_END	0x1000000u
#define GMU_CACHE_POOL	0x10000u
#define GMU_CACHE_POOL_END 0x90000u
#define GMU_PREALLOC_MAX 8
static struct { uint32_t va, size; uint64_t pa; } gmu_prealloc[GMU_PREALLOC_MAX];
static unsigned gmu_nprealloc;

static int gmu_prealloc_map(struct a6_gpu *g)
{
	if (!a6_chip->gmu_vma_a650) {
		map_gmu_pages(GMEM_L3_LOW(g), VA_ICACHE, GMEM_ICACHE(g), CACHE_SIZE, 1);
		map_gmu_pages(GMEM_L3_LOW(g), VA_DCACHE, GMEM_DCACHE(g), CACHE_SIZE, 0);
		return 0;
	}
	uint32_t len;
	const uint8_t *fw = a6_firmware(a6_fw_gmu, &len);
	if (!fw)
		return -1;
	uint32_t next = GMU_CACHE_POOL;
	gmu_nprealloc = 0;
	for (uint32_t o = 0; o + 16 <= len; o += 16) {
		uint32_t blk[4];
		memcpy(blk, fw + o, 16);	/* addr, size, type, value */
		if (blk[1])
			break;			/* zero-length metadata blocks come first */
		if (blk[2] != 1 || blk[0] < VA_ICACHE || blk[0] >= GMU_CACHE_END)
			continue;		/* ITCM/DTCM ranges, versions, the persistent dummy page */
		uint32_t va = blk[0] & ~0xfffu, size = (blk[0] + blk[3] - va + 0xfff) & ~0xfffu;
		if (gmu_nprealloc == GMU_PREALLOC_MAX || va + size > 0x200000 || next + size > GMU_CACHE_POOL_END) {
			a6_log("gmu: prealloc %x + %x does not fit (pool next %x)\n", blk[0], blk[3], next);
			return -1;
		}
		gmu_prealloc[gmu_nprealloc].va = va;
		gmu_prealloc[gmu_nprealloc].size = size;
		gmu_prealloc[gmu_nprealloc].pa = a6_pool_pa(g, next);
		map_gmu_pages(GMEM_L3_LOW(g), va, a6_pool_pa(g, next), size, 1);
		a6_log("gmu: cache %x + %x -> pool + %x\n", va, size, next);
		gmu_nprealloc++;
		next += size;
	}
	return gmu_nprealloc ? 0 : -1;
}

/* Pool PA for a GMU cache-window address range, 0 if no prealloc covers it */
static uint64_t gmu_prealloc_pa(uint32_t addr, uint32_t size)
{
	for (unsigned i = 0; i < gmu_nprealloc; i++)
		if (addr >= gmu_prealloc[i].va && addr + size <= gmu_prealloc[i].va + gmu_prealloc[i].size)
			return gmu_prealloc[i].pa + (addr - gmu_prealloc[i].va);
	return 0;
}

static int gmu_smmu(struct a6_gpu *g)
{
	if (smmu_pick(&g->gmu_smr, &g->gmu_cb, 0)) {
		a6_log("smmu: no free smr/cb\n");
		return -1;
	}
	zero_pa(g->pool_pa, 0x100000);
	wr64(GMEM_L1(g) + 0, GMEM_L2_0(g) | 3);
	wr64(GMEM_L1(g) + 8, GMEM_L2_1(g) | 3);
	wr64(GMEM_L2_0(g) + 0, GMEM_L3_LOW(g) | 3);
	wr64(GMEM_L2_1(g) + 8 * ((VA_DUMMY >> 21) & 0x1ff), GMEM_L3_6(g) | 3);
	if (gmu_prealloc_map(g))
		return -1;
	map_gmu_pages(GMEM_L3_6(g), VA_DUMMY, GMEM_DUMMY(g), 0x1000, 0);
	map_gmu_pages(GMEM_L3_6(g), VA_LOG, GMEM_LOG(g), A6_GMU_LOG_SIZE, 0);
	map_gmu_pages(GMEM_L3_6(g), VA_HFI, GMEM_HFI(g), 0x5000, 0);	/* table + 4 queues */
	smmu_bank(g->gmu_smr, g->gmu_cb, GMEM_L1(g), false, a6_sid_gmu, a6_mask_gmu);
	/* 0142: the GMU also has an auxiliary SID (DT gmu_user cb); route it to the same bank */
	int32_t smr4, cb_unused;
	if (!smmu_pick(&smr4, &cb_unused, g->gmu_cb + 1)) {
		g->gmu_smr4 = smr4;
		wr32(S2CR(smr4), (uint32_t)g->gmu_cb);
		wr32(SMR(smr4), (1u << 31) | (a6_mask_gmu_aux << 16) | a6_sid_gmu_aux);
		a6_log("smmu: smr%d %x (gmu aux sid %u) -> cb%d\n", smr4, rd32(SMR(smr4)), a6_sid_gmu_aux, g->gmu_cb);
	}
	return 0;
}

static uint32_t cmddb_addr(const char *id);

/*
 * a6xx_gmu_rpmh_init: kgsl _load_gmu_rpmh_ucode. The TCS addresses are cmd-db's mx.lvl, cx.lvl and xo.lvl
 * (flame's were 0x30010, 0x30000, 0x30090; flame and sunfish wrote them as constants, kept for those).
 * TCS3 cmd1 data: 2 on the A618 and the A650 family (A620), 3 on the A640.
 * A650 family (0904): the RSCC is its own block (DT "rscc", RSCC above), its sequencer has other words, and
 * the A620 adds a fourth command per TCS for vrm.soc + 4 when cmd-db has it (enable banks stay 7, as kgsl).
 */
static void rpmh_init(void)
{
	uint32_t mx = 0x30010, cx = 0x30000, xo = 0x30090, vrm = 0;
	uint32_t a;
	if ((a = cmddb_addr("mx.lvl")) != 0)
		mx = a;
	if ((a = cmddb_addr("cx.lvl")) != 0)
		cx = a;
	if ((a = cmddb_addr("xo.lvl")) != 0)
		xo = a;
	vrm = a6_chip->has_vrm_soc ? cmddb_addr("vrm.soc") : 0;
	a6_log("rpmh: cmd-db mx.lvl %x cx.lvl %x xo.lvl %x vrm.soc %x\n", mx, cx, xo, vrm);
	const uint32_t tcs3_cx = a6_chip->tcs3_cx_val;
	const uint32_t pdc[][2] = {
		{ 0x1573, 7 }, { 0x1574, 0 }, { 0x1572, 0 }, { 0x1575, 0x10108 }, { 0x1576, mx },
		{ 0x1577, 1 }, { 0x1579, 0x10108 }, { 0x157a, cx }, { 0x157b, 0 }, { 0x157d, 0x10108 },
		{ 0x157e, xo }, { 0x157f, 0 },
		{ 0x15d7, 7 }, { 0x15d8, 0 }, { 0x15d6, 0 }, { 0x15d9, 0x10108 }, { 0x15da, mx },
		{ 0x15db, 2 }, { 0x15dd, 0x10108 }, { 0x15de, cx }, { 0x15df, tcs3_cx }, { 0x15e1, 0x10108 },
		{ 0x15e2, xo }, { 0x15e3, 3 },
	};
	if (a6_chip->rscc_regs != NULL) {
		for (uint32_t i = 0; i < a6_chip->rscc_reg_count; i++)
			wr32(RSCC_REG(a6_chip->rscc_regs[i].reg), a6_chip->rscc_regs[i].val);
	}
	if (a6_chip->rsc_seq != NULL) {
		for (uint32_t i = 0; i < a6_chip->rsc_seq_count; i++)
			wr32(RSCC_REG(0x0180 + i), a6_chip->rsc_seq[i]);
	}
	if (a6_chip->pdc_seq != NULL) {
		for (uint32_t i = 0; i < a6_chip->pdc_seq_count; i++)
			wr32(PDC_SEQ + 4 * i, a6_chip->pdc_seq[i]);
	}
	for (unsigned i = 0; i < sizeof(pdc) / sizeof(pdc[0]); i++)
		wr32(PDC_REG(pdc[i][0]), pdc[i][1]);
	if (vrm) {
		/* TCS1/TCS3 cmd3 (PDC_CMD_OFFSET 4 words per command) */
		wr32(PDC_REG(0x1575 + 12), 0x10108);
		wr32(PDC_REG(0x1576 + 12), vrm + 4);
		wr32(PDC_REG(0x1577 + 12), 0);
		wr32(PDC_REG(0x15d9 + 12), 0x10108);
		wr32(PDC_REG(0x15da + 12), vrm + 4);
		wr32(PDC_REG(0x15db + 12), 1);
	}
	wr32(PDC_REG(0x1148), 0);		/* PDC_GPU_SEQ_START_ADDR */
	wr32(PDC_REG(0x1140), 0x80000001);	/* PDC_GPU_ENABLE_PDC */
}

static void hfi_table(struct a6_gpu *g)
{
	uint64_t t = GMEM_HFI(g);
	/* kgsl hfi_init: HFI_QUEUE_MAX = 4 queues (the 4th, dispatch, disabled),
	 * sizes in dwords (flame wrote bytes for 3 queues; the A640 fw tolerated it). */
	const uint32_t nq = 4;
	wr32(t + 0, 0);
	wr32(t + 4, (6 * 4 + nq * 12 * 4) / 4);
	wr32(t + 8, 6);
	wr32(t + 12, 12);
	wr32(t + 16, nq);
	wr32(t + 20, nq);
	for (uint32_t q = 0; q < nq; q++) {
		uint64_t h = t + 24 + 48 * q;
		wr32(h + 0, q < 3 ? 1 : 0);	/* the dispatch queue is disabled */
		wr32(h + 4, VA_HFI + 0x1000 * (q + 1));
		/* QUEUE_HDR_TYPE(idx, pri): cmd 0/10, msg 1/10, dbg 2/40, dsp0 3/20 (kgsl_hfi.h) */
		static const uint32_t pri[4] = { 10, 10, 40, 20 };
		wr32(h + 8, (pri[q] << 8) | q);
		wr32(h + 12, 0x1000 >> 2);
		wr32(h + 24, 1);
		wr32(h + 28, 1);
		wr32(h + 32, 1);
	}
}

static int fw_load(struct a6_gpu *g)
{
	uint32_t len;
	const uint8_t *fw = a6_firmware(a6_fw_gmu, &len);
	if (!fw)
		return -1;
	const uint8_t *p = fw, *end = fw + len;
	int n = 0;
	while (p + 16 <= end) {
		uint32_t addr, size;
		memcpy(&addr, p, 4);
		memcpy(&size, p + 4, 4);
		const uint8_t *data = p + 16;
		uint64_t dst = 0;
		if (size == 0) {		/* metadata (kgsl load_gmu_fw skips zero-size blocks) */
			p = data;
			continue;
		}
		if (addr < 0x4000)
			dst = GMU_REG(GMU_ITCM) + addr;
		else if (addr >= GMU_VA_DTCM && addr + size <= GMU_VA_DTCM + 0x4000)
			dst = GMU_REG(GMU_DTCM) + (addr - GMU_VA_DTCM);
		else if (addr >= VA_ICACHE && addr + size <= GMU_CACHE_END)
			dst = gmu_prealloc_pa(addr, size);
		else if (addr >= 0x40000 && addr < 0x44000)
			dst = GMU_REG(GMU_DTCM) + (addr - 0x40000);
		else if (addr >= VA_ICACHE && addr + size <= VA_ICACHE + CACHE_SIZE)
			dst = GMEM_ICACHE(g) + (addr - VA_ICACHE);
		else if (addr >= VA_DCACHE && addr + size <= VA_DCACHE + CACHE_SIZE)
			dst = GMEM_DCACHE(g) + (addr - VA_DCACHE);
		if (!dst || data + size > end) {
			a6_log("gmu fw: bad block %x size %x\n", addr, size);
			return -1;
		}
		a6_write(dst, data, (size + 3) & ~3u);
		p = data + size;
		n++;
	}
	return n;
}

static int gmu_boot_core(struct a6_gpu *g)
{
	rpmh_init();
	hfi_table(g);

	/* kgsl a6xx_gmu_fw_start: veto_fal10 -> GPU_GMU_CX_GMU_CX_FAL_INTF = 1 */
	if (a6_chip->veto_fal10)
		wr32(GMU_REG(0x1f8f0), 1);
	wr32(GMU_REG(GMU_GENERAL_7), 1);
	wr32(GMU_REG(GMU_RSCC_REQ), 1u << 1);
	(void)wait_bit(GMU_REG(GMU_RSCC_ACK), 1u << 1, 1, a6_wake_fast ? 1 : 200);	/* never acks: see a6_wake_fast */
	(void)wait_bit(RSCC_REG(0x0101), 0xffffffff, 0, 10);
	wr32(GMU_REG(GMU_RSCC_REQ), 0);

	int nblk = fw_load(g);
	a6_log("gmu: %d firmware blocks loaded\n", nblk);
	if (nblk <= 0)
		return -1;

	wr32(GMU_REG(GMU_INIT_RESULT), 0);
	wr32(GMU_REG(GMU_BOOT_CFG), 2);
	wr32(GMU_REG(GMU_QTBL_ADDR), VA_HFI);
	wr32(GMU_REG(GMU_QTBL_INFO), 1);
	wr32(GMU_REG(GMU_FENCE0), (1u << 31) | (0xau << 18) | 0xa0);
	wr32(GMU_REG(GMU_CM3_CFG), 0x4052);
	/* kgsl: (chipid & 0xffff0000) | minor << 12 | patch << 8 (A640 0x06040001 -> 0x06040100, A618 -> 0x06018000) */
	wr32(GMU_REG(GMU_SFR_ADDR), (uint32_t)((a6_detected_chip_id & 0xffff0000u) |
	    (((a6_detected_chip_id >> 8) & 0xffu) << 12) | ((a6_detected_chip_id & 0xffu) << 8)));
	for (uint32_t i = 0; i < 4; i++)
		wr32(GPU + 4 * (0x3c03 + i), 0x00071620);
	wr32(GMU_REG(GMU_CP_MSG), VA_LOG | (A6_GMU_LOG_SIZE / 0x1000 - 1));
	wr32(GMU_REG(GMU_SYS_BUS), 1);
	wr32(GMU_REG(GMU_ICACHE_CFG), 1);
	wr32(GMU_REG(GMU_DCACHE_CFG), 1);
	wr32(GMU_REG(GMU_PWRCOL_CTRL), 0x9c40400);
	wr32(GMU_REG(GMU_RPMH_CTRL), rd32(GMU_REG(GMU_RPMH_CTRL)) |
	     1 | (1u << 4) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11));

	uint32_t v = rd32(GMU_REG(GMU_DTCM) + 0xff8 * 4);
	uint32_t mask = v <= 0x20010004 ? 0xffffffff : 0x1ff;
	uint32_t want = v <= 0x20010004 ? 0xbabeface : 0x100;
	wr32(GMU_REG(GMU_SYSRESET), 1);
	wr32(GMU_REG(GMU_CP_RESP), 0);
	/* kgsl a6xx_gmu_start: CX_GMU_WFI_CONFIG 0 and GBIF out of halt before releasing the CM3 */
	wr32(GMU_REG(0x1f802), 0);
	wr32(GREG(0x3c45), 0);			/* GBIF_HALT (CX) */
	wr32(GMU_REG(GMU_SYSRESET), 0);
	uint32_t r = 0;
	bool ok = false;
	for (int i = 0; i < 2000 && !ok; i++) {
		r = rd32(GMU_REG(GMU_INIT_RESULT));
		ok = (r & mask) == want;
		if (!ok)
			a6_delay_ms(1);
	}
	a6_log("gmu: init result %x %s, hfi_ctrl %x\n", r, ok ? "BOOTED" : "timeout", rd32(GMU_REG(GMU_HFI_CTRL)));
	return ok ? 0 : -1;
}

static int gmu_boot(struct a6_gpu *g)
{
	if (gmu_smmu(g))
		return -1;
	return gmu_boot_core(g);
}

/* ---- stage 3: HFI, GX power ---- */

#define HFI_Q_CMD	0
#define HFI_Q_RESP	1
#define QHDR(g, q)	(GMEM_HFI(g) + 24 + 48 * (q))
#define QDATA(g, q)	(GMEM_HFI(g) + 0x1000 * ((q) + 1))
#define QSIZE		1024

#define A6_MAX_GPU_OPPS	16
#define A6_MAX_GMU_OPPS	4

static uint32_t gpu_khz[A6_MAX_GPU_OPPS] = { 0, 275000, 400000, 500000, 625000 };
static uint32_t gpu_lvl[A6_MAX_GPU_OPPS] = { 0, A6_LVL_LOW_SVS, A6_LVL_SVS, A6_LVL_SVS_L1, A6_LVL_NOM };
static uint32_t gpu_nlvl = 5;
static uint32_t gmu_khz[A6_MAX_GMU_OPPS] = { 0, 200000 };
static uint32_t gmu_lvl[A6_MAX_GMU_OPPS] = { 0, A6_LVL_MIN_SVS };
static uint32_t gmu_nlvl = 2;
static const char *a6_gpu_opp_src = "catalog";
static const char *a6_gmu_opp_src = "catalog";

static uint32_t a6_opp_corner(const struct nami_fdt_opp *o)
{
	if (o->level != 0)
		return o->level;
	/* Downstream Qualcomm FDT encodes RPMh ARC corner levels (48..416) in opp-microvolt. */
	if (o->microvolt != 0 && o->microvolt <= 1024u)
		return o->microvolt;
	return 0;
}

static uint32_t a6_find_opp_corner(const struct nami_fdt_opp *tbl, uint32_t ntbl, uint64_t hz,
				   const struct nami_a6xx_profile *chip)
{
	for (uint32_t i = 0; i < ntbl; i++) {
		if (tbl[i].hz == hz) {
			uint32_t c = a6_opp_corner(&tbl[i]);
			if (c != 0)
				return c;
		}
	}
	uint32_t khz = (uint32_t)(hz / 1000ull);
	for (uint32_t i = 1; i < chip->fallback_gpu_n; i++) {
		if (chip->fallback_gpu_khz[i] == khz)
			return chip->fallback_gpu_lvl[i];
	}
	return 0;
}

static void a6_sort_opps(uint32_t *khz, uint32_t *lvl, uint32_t n)
{
	for (uint32_t i = 1; i < n; i++) {
		uint32_t k = khz[i], l = lvl[i];
		uint32_t j = i;
		while (j > 0 && khz[j - 1] > k) {
			khz[j] = khz[j - 1];
			lvl[j] = lvl[j - 1];
			j--;
		}
		khz[j] = k;
		lvl[j] = l;
	}
}

static nami_fdt_node_t a6_fdt_find_gmu_node(void)
{
	if (!nami_fdt_available())
		return NAMI_FDT_NODE_INVALID;
	nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,gpu-gmu");
	if (n >= 0)
		return n;
	n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,adreno-gmu");
	if (n >= 0)
		return n;
	n = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "qcom,gmu@");
	if (n >= 0)
		return n;
	return nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "gmu@");
}

static bool a6_parse_fdt_gpu_opps(const struct nami_a6xx_profile *chip)
{
	nami_fdt_node_t gpu_node = a6_fdt_find_gpu_node();
	if (gpu_node < 0)
		return false;

	struct nami_fdt_opp opp_tbl[32];
	uint32_t nopp = nami_fdt_get_opps(gpu_node, opp_tbl, 32u);

	/* Find qcom,gpu-pwrlevels (direct child) or qcom,gpu-pwrlevel-bins -> matching speed-bin child. */
	nami_fdt_node_t pwr_node = NAMI_FDT_NODE_INVALID;
	nami_fdt_node_t bins_node = NAMI_FDT_NODE_INVALID;
	for (nami_fdt_node_t ch = nami_fdt_first_child(gpu_node); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
		if (!nami_fdt_node_enabled(ch))
			continue;
		if (nami_fdt_node_is_compatible(ch, "qcom,gpu-pwrlevel-bins") ||
		    nami_fdt_node_name_has_prefix(ch, "qcom,gpu-pwrlevel-bins")) {
			bins_node = ch;
		} else if (nami_fdt_node_name_has_prefix(ch, "qcom,gpu-pwrlevels")) {
			pwr_node = ch;
		}
	}

	if (bins_node >= 0) {
		uint32_t want_bin = 0;
#ifdef KERNEL
		(void)PE_parse_boot_argn("sweetgpuspeedbin", &want_bin, sizeof(want_bin));
#endif
		nami_fdt_node_t first_bin = NAMI_FDT_NODE_INVALID;
		for (nami_fdt_node_t ch = nami_fdt_first_child(bins_node); ch >= 0; ch = nami_fdt_next_sibling(ch)) {
			if (!nami_fdt_node_enabled(ch) || !nami_fdt_node_name_has_prefix(ch, "qcom,gpu-pwrlevels"))
				continue;
			if (first_bin < 0)
				first_bin = ch;
			uint32_t bin = 0;
			if (nami_fdt_get_u32(ch, "qcom,speed-bin", &bin) && bin == want_bin) {
				pwr_node = ch;
				break;
			}
		}
		if (pwr_node < 0)
			pwr_node = first_bin;
	}

	uint32_t tmp_khz[A6_MAX_GPU_OPPS];
	uint32_t tmp_lvl[A6_MAX_GPU_OPPS];
	uint32_t cnt = 0;
	const char *src = NULL;

	if (pwr_node >= 0) {
		for (nami_fdt_node_t pl = nami_fdt_first_child(pwr_node);
		     pl >= 0 && cnt < A6_MAX_GPU_OPPS - 1u; pl = nami_fdt_next_sibling(pl)) {
			uint32_t freq_hz = 0;
			if (!nami_fdt_get_u32(pl, "qcom,gpu-freq", &freq_hz) || freq_hz == 0)
				continue;
			uint32_t khz = freq_hz / 1000u;
			uint32_t corner = a6_find_opp_corner(opp_tbl, nopp, (uint64_t)freq_hz, chip);
			if (corner == 0)
				(void)nami_fdt_get_u32(pl, "opp-level", &corner);
			if (corner == 0)
				return false;
			bool dup = false;
			for (uint32_t i = 0; i < cnt; i++) {
				if (tmp_khz[i] == khz) {
					dup = true;
					break;
				}
			}
			if (!dup) {
				tmp_khz[cnt] = khz;
				tmp_lvl[cnt] = corner;
				cnt++;
			}
		}
		src = "fdt:pwrlevels";
	} else if (nopp > 0) {
		for (uint32_t i = 0; i < nopp && cnt < A6_MAX_GPU_OPPS - 1u; i++) {
			uint32_t corner = a6_opp_corner(&opp_tbl[i]);
			if (opp_tbl[i].hz == 0 || corner == 0)
				continue;
			uint32_t khz = (uint32_t)(opp_tbl[i].hz / 1000ull);
			bool dup = false;
			for (uint32_t j = 0; j < cnt; j++) {
				if (tmp_khz[j] == khz) {
					dup = true;
					break;
				}
			}
			if (!dup) {
				tmp_khz[cnt] = khz;
				tmp_lvl[cnt] = corner;
				cnt++;
			}
		}
		src = "fdt:opp-v2";
	}

	if (cnt == 0)
		return false;

	a6_sort_opps(tmp_khz, tmp_lvl, cnt);
	gpu_khz[0] = 0;
	gpu_lvl[0] = 0;
	for (uint32_t i = 0; i < cnt; i++) {
		gpu_khz[i + 1] = tmp_khz[i];
		gpu_lvl[i + 1] = tmp_lvl[i];
	}
	gpu_nlvl = cnt + 1u;
	a6_gpu_opp_src = src;
	return true;
}

static bool a6_parse_fdt_gmu_opps(void)
{
	nami_fdt_node_t gmu_node = a6_fdt_find_gmu_node();
	if (gmu_node < 0)
		return false;
	struct nami_fdt_opp opp_tbl[8];
	uint32_t nopp = nami_fdt_get_opps(gmu_node, opp_tbl, 8u);
	if (nopp == 0)
		return false;
	uint32_t tmp_khz[A6_MAX_GMU_OPPS];
	uint32_t tmp_lvl[A6_MAX_GMU_OPPS];
	uint32_t cnt = 0;
	for (uint32_t i = 0; i < nopp && cnt < A6_MAX_GMU_OPPS - 1u; i++) {
		uint32_t corner = a6_opp_corner(&opp_tbl[i]);
		if (opp_tbl[i].hz == 0 || corner == 0)
			continue;
		tmp_khz[cnt] = (uint32_t)(opp_tbl[i].hz / 1000ull);
		tmp_lvl[cnt] = corner;
		cnt++;
	}
	if (cnt == 0)
		return false;
	a6_sort_opps(tmp_khz, tmp_lvl, cnt);
	gmu_khz[0] = 0;
	gmu_lvl[0] = 0;
	for (uint32_t i = 0; i < cnt; i++) {
		gmu_khz[i + 1] = tmp_khz[i];
		gmu_lvl[i + 1] = tmp_lvl[i];
	}
	gmu_nlvl = cnt + 1u;
	a6_gmu_opp_src = "fdt:opp-v2";
	return true;
}

static void a6_opp_init_from_fdt(const struct nami_a6xx_profile *chip)
{
	if (!a6_parse_fdt_gpu_opps(chip)) {
		uint32_t n = chip->fallback_gpu_n;
		if (n > A6_MAX_GPU_OPPS)
			n = A6_MAX_GPU_OPPS;
		for (uint32_t i = 0; i < n; i++) {
			gpu_khz[i] = chip->fallback_gpu_khz[i];
			gpu_lvl[i] = chip->fallback_gpu_lvl[i];
		}
		gpu_nlvl = n;
		a6_gpu_opp_src = "catalog";
	}
	if (!a6_parse_fdt_gmu_opps()) {
		gmu_khz[0] = 0;
		gmu_lvl[0] = 0;
		gmu_khz[1] = chip->gmu_default_khz;
		gmu_lvl[1] = chip->gmu_default_lvl;
		gmu_nlvl = 2;
		a6_gmu_opp_src = "catalog";
	}
	char line[192];
	int o = snprintf(line, sizeof(line), "opp (%s): %u levels [", a6_gpu_opp_src, gpu_nlvl > 0 ? gpu_nlvl - 1u : 0u);
	for (uint32_t i = 1; i < gpu_nlvl && o > 0 && (size_t)o < sizeof(line) - 24; i++)
		o += snprintf(line + o, sizeof(line) - (size_t)o, "%s%u@%u", i > 1 ? " " : "", gpu_khz[i] / 1000u, gpu_lvl[i]);
	o += snprintf(line + o, sizeof(line) - (size_t)o, "] MHz; gmu (%s): [", a6_gmu_opp_src);
	for (uint32_t i = 1; i < gmu_nlvl && o > 0 && (size_t)o < sizeof(line) - 16; i++)
		o += snprintf(line + o, sizeof(line) - (size_t)o, "%s%u@%u", i > 1 ? " " : "", gmu_khz[i] / 1000u, gmu_lvl[i]);
	(void)snprintf(line + o, sizeof(line) - (size_t)o, "] MHz");
	a6_log("%s\n", line);
}

void a6_chip_info_str(char *buf, size_t len)
{
	int o = snprintf(buf, len, "chip_id=0x%08x name=%s profile=%s src=%s verified=%d hfi=v%u gmem=%uKB fw=%s,%s,%s,%s opp(%s)=",
	    a6_detected_chip_id, a6_chip_name(), a6_profile_owner, a6_chip_src,
	    (a6_chip && a6_chip->silicon_verified) ? 1 : 0,
	    a6_chip ? a6_chip->hfi_version : 0u,
	    a6_chip ? (a6_chip->gmem_size >> 10) : 0u,
	    a6_fw_gmu, a6_fw_sqe, a6_fw_zap_mdt, a6_fw_zap_b02, a6_gpu_opp_src);
	for (uint32_t i = 1; i < gpu_nlvl && o > 0 && (size_t)o < len - 16; i++)
		o += snprintf(buf + o, len - (size_t)o, "%s%u@%u", i > 1 ? "," : "", gpu_khz[i] / 1000, gpu_lvl[i]);
	if (o > 0 && (size_t)o < len - 32) {
		o += snprintf(buf + o, len - (size_t)o, " gmu(%s)=", a6_gmu_opp_src);
		for (uint32_t i = 1; i < gmu_nlvl && o > 0 && (size_t)o < len - 16; i++)
			o += snprintf(buf + o, len - (size_t)o, "%s%u@%u", i > 1 ? "," : "", gmu_khz[i] / 1000, gmu_lvl[i]);
	}
	if (o > 0 && (size_t)o < len - 32)
		(void)snprintf(buf + o, len - (size_t)o, " fb=0x%llx+0x%llx/0x%llx",
		    (unsigned long long)a6_pa_fb, (unsigned long long)a6_fb_size, (unsigned long long)a6_fb_buf_off);
}

#define CMDDB_MAGIC	0x0c0330db

static uint64_t cmddb_base(void)
{
	if (a6_pa_cmddb != 0 && rd32(a6_pa_cmddb + 4) == CMDDB_MAGIC)
		return a6_pa_cmddb;
	if (a6_pa_rpmh_dict == 0)
		return 0;
	uint64_t db = rd32(a6_pa_rpmh_dict);
	if (db < 0x80000000ull || (db & 3))
		return 0;	/* no AOP locator (lito): do not read through a random address */
	return rd32(db + 4) == CMDDB_MAGIC ? db : 0;
}

/* cmd-db entry by name: its RPMh address and aux data (Linux cmd_db_read_addr / cmd_db_read_aux_data) */
static int cmddb_find(const char *id, uint32_t *addr, uint64_t *aux, uint32_t *len)
{
	uint64_t db = cmddb_base();
	if (!db)
		return -1;
	uint64_t data = db + 4 + 4 + 8 * 16 + 4 + 4;
	for (uint32_t r = 0; r < 8; r++) {
		uint64_t rh = db + 8 + 16 * r;
		uint32_t w0 = rd32(rh), w1 = rd32(rh + 4);
		uint32_t hoff = w0 >> 16, doff = w1 & 0xffff, cnt = w1 >> 16;
		for (uint32_t e = 0; e < cnt; e++) {
			uint64_t ent = data + hoff + 24 * e;
			char name[9];
			for (uint32_t i = 0; i < 8; i++)
				name[i] = (char)(rd32(ent + (i & ~3u)) >> (8 * (i & 3)));
			name[8] = 0;
			if (strncmp(name, id, 8))
				continue;
			uint32_t w5 = rd32(ent + 20);
			if (addr)
				*addr = rd32(ent + 16);
			if (len)
				*len = w5 & 0xffff;
			if (aux)
				*aux = data + doff + (w5 >> 16);
			return 0;
		}
	}
	return -1;
}

static uint32_t __attribute__((unused)) cmddb_addr(const char *id)
{
	uint32_t a = 0;
	return cmddb_find(id, &a, NULL, NULL) ? 0 : a;
}

static int cmddb_aux(const char *id, uint64_t *aux, uint32_t *len)
{
	return cmddb_find(id, NULL, aux, len);
}

static uint32_t aux16(uint64_t aux, uint32_t i)
{
	return (rd32(aux + 2 * (i & ~1u)) >> (16 * (i & 1))) & 0xffff;
}

static int arc_votes(uint32_t *votes, const uint32_t *lvl, int n, const char *pri_id, const char *sec_id)
{
	uint64_t pri, sec;
	uint32_t plen, slen;
	if (cmddb_aux(pri_id, &pri, &plen) || cmddb_aux(sec_id, &sec, &slen))
		return -1;
	plen /= 2;
	slen /= 2;
	for (int i = 0; i < n; i++) {
		uint32_t pindex = 0, sindex = 0, j;
		for (j = 0; j < plen; j++)
			if (aux16(pri, j) >= lvl[i]) {
				pindex = j;
				break;
			}
		if (j == plen)
			return -1;
		for (j = 0; j < slen; j++) {
			if (aux16(sec, j) >= lvl[i]) {
				sindex = j;
				break;
			} else if (aux16(sec, j)) {
				sindex = j;
			}
		}
		votes[i] = (aux16(pri, pindex) << 16) | (sindex << 8) | pindex;
	}
	return 0;
}

static int hfi_send_us(struct a6_gpu *g, uint32_t id, uint32_t *msg, uint32_t dwords, unsigned poll_us);
static int hfi_send(struct a6_gpu *g, uint32_t id, uint32_t *msg, uint32_t dwords)
{
	return hfi_send_us(g, id, msg, dwords, 1000);
}

/* 1036: poll_us = how often the ack is looked for (1000: as before; the DCVS votes look every 20 us, 1 s at most) */
static int hfi_send_us(struct a6_gpu *g, uint32_t id, uint32_t *msg, uint32_t dwords, unsigned poll_us)
{
	/* PWR-27: the header has 12 bits for it (kgsl MSG_HDR_SET_SEQNUM); unmasked, no ack matched from message 4096 on */
	uint32_t seq = ++g->hfi_seq & 0xfffu;
	msg[0] = (seq << 20) | (dwords << 8) | id;
	uint64_t h = QHDR(g, HFI_Q_CMD);
	uint32_t w = rd32(h + 44);
	for (uint32_t i = 0; i < dwords; i++) {
		wr32(QDATA(g, HFI_Q_CMD) + 4 * w, msg[i]);
		w = (w + 1) % QSIZE;
	}
	/* HFI v2 only (kgsl hfi_queue_write): legacy v1 firmware reads messages back to back and
	 * takes 0xfafafafa padding for a 250-dword message header (0144) */
	if (a6_chip->hfi_version >= 2) {
		for (; w % 4; w = (w + 1) % QSIZE)
			wr32(QDATA(g, HFI_Q_CMD) + 4 * w, 0xfafafafa);
	}
	wr32(h + 44, w);
	wr32(GMU_REG(GMU_H2G_SET), 1);

	if (poll_us == 0 || poll_us > 1000)
		poll_us = 1000;
	for (unsigned t = 0; t < 1000000u / poll_us; t++) {
		if (rd32(GMU_REG(GMU_G2H_INFO)) & 1) {
			wr32(GMU_REG(GMU_G2H_CLR), 1);
			uint64_t rh = QHDR(g, HFI_Q_RESP);
			while (rd32(rh + 40) != rd32(rh + 44)) {
				uint32_t r = rd32(rh + 40), hdr = rd32(QDATA(g, HFI_Q_RESP) + 4 * r);
				uint32_t n = (hdr >> 8) & 0xff, buf[24] = { 0 };
				for (uint32_t i = 0; i < n && i < 24; i++) {
					buf[i] = rd32(QDATA(g, HFI_Q_RESP) + 4 * r);
					r = (r + 1) % QSIZE;
				}
				if (a6_chip->hfi_version >= 2)
					r = ((r + 3) & ~3u) % QSIZE;
				wr32(rh + 40, r);
				if ((hdr & 0xff) != 100 && (buf[1] >> 20) == seq)
					return (int)buf[2];
			}
		}
		if (poll_us >= 1000)
			a6_delay_ms(1);
		else
			a6_delay_us(poll_us);
	}
	a6_log("hfi: msg %u seq %u: no ack (info %x)\n", id, seq, rd32(GMU_REG(GMU_G2H_INFO)));
	return -1;
}

/* redfin (0964): runtime GPU level vote for the thermal cap (sweet_gpu_level_cap); HFI v2 GMUs only. */
int a6_perf_vote(struct a6_gpu *g, uint32_t lvl);
int a6_perf_vote(struct a6_gpu *g, uint32_t lvl)
{
	static uint32_t msg[8];
	if (!a6_chip || a6_chip->hfi_version < 2 || lvl < 1 || lvl >= gpu_nlvl)
		return -1;
	msg[1] = 1;
	msg[2] = lvl;
	msg[3] = 0;
	return hfi_send(g, 30, msg, 4);
}

/*
 * 1036: GPU DCVS (sweet_gpu.c, kern.sweet_gpu_dcvs). The same vote with a 20 us ack poll; the level table; and the GMU's
 * busy counter as Linux a6xx_hw_init sets it up (GPU_GMU_AO_GPU_CX_BUSY_MASK 0xff000000, POWER_COUNTER_SELECT_0
 * countable 0x20 on XOCLK_0, POWER_COUNTER_ENABLE) and a6xx_gpu_busy reads it (XOCLK_0, 19.2 MHz ticks while busy).
 */
int a6_perf_vote_fast(struct a6_gpu *g, uint32_t lvl)
{
	static uint32_t msg[8];
	if (!a6_chip || a6_chip->hfi_version < 2 || lvl < 1 || lvl >= gpu_nlvl)
		return -1;
	msg[1] = 1;
	msg[2] = lvl;
	msg[3] = 0;
	return hfi_send_us(g, 30, msg, 4, 20);
}

uint32_t a6_level_khz(uint32_t lvl)
{
	return lvl < gpu_nlvl ? gpu_khz[lvl] : 0;
}

uint32_t a6_nlevels(void)
{
	return gpu_nlvl > 1 ? gpu_nlvl - 1 : 0;	/* levels 1..n */
}

#define GMU_AO_CX_BUSY_MASK	0x23b0e
#define GMU_PWR_CNT_ENABLE	0x1f840
#define GMU_PWR_CNT_SEL0	0x1f841
#define GMU_PWR_CNT_XO0_L	0x1f844
#define GMU_PWR_CNT_XO0_H	0x1f845

void a6_busy_counter_enable(void)
{
	wr32(GMU_REG(GMU_AO_CX_BUSY_MASK), 0xff000000u);
	wr32(GMU_REG(GMU_PWR_CNT_SEL0), (rd32(GMU_REG(GMU_PWR_CNT_SEL0)) & ~0xffu) | 0x20u);
	wr32(GMU_REG(GMU_PWR_CNT_ENABLE), 1);
	a6_log("dcvs: GMU busy counter on (sel0 %x enable %x mask %x)\n", rd32(GMU_REG(GMU_PWR_CNT_SEL0)),
	    rd32(GMU_REG(GMU_PWR_CNT_ENABLE)), rd32(GMU_REG(GMU_AO_CX_BUSY_MASK)));
}

uint64_t a6_busy_counter(void)
{
	uint32_t hi = rd32(GMU_REG(GMU_PWR_CNT_XO0_H)), lo = rd32(GMU_REG(GMU_PWR_CNT_XO0_L));
	uint32_t hi2 = rd32(GMU_REG(GMU_PWR_CNT_XO0_H));
	if (hi2 != hi)
		lo = rd32(GMU_REG(GMU_PWR_CNT_XO0_L));
	return (uint64_t)hi2 << 32 | lo;
}

static int gmu_hfi(struct a6_gpu *g)
{
	static uint32_t msg[256];
	uint32_t gx[A6_MAX_GPU_OPPS], cx[A6_MAX_GMU_OPPS];
	if (arc_votes(gx, gpu_lvl, (int)gpu_nlvl, "gfx.lvl", "mx.lvl") ||
	    arc_votes(cx, gmu_lvl, (int)gmu_nlvl, "cx.lvl", "mx.lvl")) {
		a6_log("hfi: cmd-db levels not found\n");
		return -1;
	}
	memset(msg, 0, sizeof(msg));
	msg[1] = gpu_nlvl;
	msg[2] = gmu_nlvl;
	int rc;
	if (a6_chip->hfi_version >= 2) {
		for (uint32_t i = 0; i < gpu_nlvl; i++) {	/* v2: struct opp_gx_desc { vote, acd, freq } x 16 */
			msg[3 + 3 * i] = gx[i];
			msg[4 + 3 * i] = 0xffffffff;
			msg[5 + 3 * i] = gpu_khz[i];
		}
		for (uint32_t i = 0; i < gmu_nlvl; i++) {
			msg[3 + 48 + 2 * i] = cx[i];
			msg[4 + 48 + 2 * i] = gmu_khz[i];
		}
		rc = hfi_send(g, 4, msg, 3 + 48 + 8);
	} else {
		for (uint32_t i = 0; i < gpu_nlvl; i++) {	/* v1: struct opp_gx_desc { vote, freq } x 16 */
			msg[3 + 2 * i] = gx[i];
			msg[4 + 2 * i] = gpu_khz[i];
		}
		for (uint32_t i = 0; i < gmu_nlvl; i++) {
			msg[3 + 32 + 2 * i] = cx[i];
			msg[4 + 32 + 2 * i] = gmu_khz[i];
		}
		rc = hfi_send(g, 4, msg, 3 + 32 + 8);
	}

	memset(msg, 0, sizeof(msg));
	static const uint32_t bw[][2] = {
		{ 1, 1 }, { 2, 3 }, { 3, 3 }, { 4, 1 }, { 5, 1 }, { 6, 0x50034 }, { 7, 0x5007c }, { 8, 0x5004c },
		{ 12, 0x40000000 }, { 14, 0x40000000 }, { 18, 0x60000001 }, { 19, 0x20000001 }, { 20, 0x60000001 },
		{ 24, 0x50000 }, { 25, 0x5003c }, { 26, 0x5000c }, { 32, 0x40000000 }, { 33, 0x40000000 },
		{ 34, 0x40000000 },
	};
	for (unsigned i = 0; i < sizeof(bw) / sizeof(bw[0]); i++)
		msg[bw[i][0]] = bw[i][1];
	{
		const char *ddr[3] = { a6_chip->bcm_mc, a6_chip->bcm_sh, a6_chip->bcm_acv };
		uint32_t cn0 = a6_chip->bcm_cn ? cmddb_addr(a6_chip->bcm_cn) : 0;
		uint32_t da[3] = { 0, 0, 0 }, nd = 0;
		for (unsigned i = 0; i < 3; i++)
			if (ddr[i] && (da[nd] = cmddb_addr(ddr[i])) != 0)
				nd++;
		a6_log("hfi: bw cmd-db %s %x, ddr %u found (%x %x %x)\n",
		    a6_chip->bcm_cn ? a6_chip->bcm_cn : "none", cn0, nd,
		    nd > 0 ? da[0] : 0, nd > 1 ? da[1] : 0, nd > 2 ? da[2] : 0);
		if (cn0 && nd) {
			memset(msg, 0, sizeof(msg));
			msg[1] = 1;
			msg[2] = 1;
			msg[3] = nd;
			msg[4] = 1;
			msg[5] = 1;
			msg[6] = cn0;
			msg[12] = 0x40000000;
			msg[18] = 0x60000001;
			for (uint32_t i = 0; i < nd; i++) {
				msg[24 + i] = da[i];
				msg[32 + i] = 0x40000000;
			}
		}
	}
	rc |= hfi_send(g, 3, msg, 32 + 128);
	msg[1] = 0;
	rc |= hfi_send(g, 14, msg, 2);
	rc |= hfi_send(g, 10, msg, 1);
	uint32_t lvl = g->perf_level >= 1 && g->perf_level < gpu_nlvl ? g->perf_level : 1;
	if (a6_chip->hfi_version >= 2) {
		msg[1] = 1;
		msg[2] = lvl;			/* index into gpu_khz */
		msg[3] = 0;
		rc |= hfi_send(g, 30, msg, 4);
	}
	a6_log("hfi: perf/bw tables, core fw start, start, perf vote %u MHz -> %d\n", gpu_khz[lvl] / 1000, rc);

	wr32(GMU_REG(GMU_H2G_SET), 1u << a6_chip->oob_gpu_set_bit);	/* OOB GPU_SET */
	int ack = wait_bit(GMU_REG(GMU_G2H_INFO), 1u << a6_chip->oob_gpu_ack_bit, 1, 1000);
	wr32(GMU_REG(GMU_G2H_CLR), 1u << a6_chip->oob_gpu_ack_bit);
	a6_log("oob gpu_set %s, gx gdsc %x\n", ack ? "TIMEOUT" : "acked", rd32(GPUCC + GPUCC_GX_GDSCR));
	if (!a6_gx_up()) {
		a6_log("GX not powered; not touching GPU registers\n");
		return -1;
	}
	return 0;
}

/* ---- zap shader through TrustZone PAS ---- */

#define PAS_GPU		13
/* redfin live DT pil_gpu_region (NAMI_PA_GPU_ZAP, 0x2000); zap loadable segment goes at its start */
#define ZAP_REGION	a6_pa_zap
#define ZAP_SIZE	0x2000u
#define SCM_PIL(cmd)	(0x42000000ull | (2u << 8) | (cmd))

static int64_t scm(uint32_t cmd, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *r1)
{
	uint64_t x[8] = { SCM_PIL(cmd), arginfo, a, b, c, 0, 0, 0 };
	a6_smc(x);
	if (r1)
		*r1 = x[1];
	return (int64_t)x[0];
}

/*
 * 0908 (redfin): r8's GPU log stopped at "zap: mem setup rc 4291821498" (0xffcfffba) for pil_gpu_region
 * 0x8bc15400. a620_zap.b02's program header asks for 1 MB alignment (p_align 0x100000; sunfish's a615
 * zap did not) and redfin's kgsl-hyp node has no memory-region, so Linux's PIL put it in memory it
 * allocated with that alignment. Tried in order: boot-arg sweetzappa=PA (if given), 0xc8100000 (1 MB
 * aligned HLOS RAM outside XNU and the GPU pool), then the DT region; between tries the PAS state is
 * reset (PAS_SHUTDOWN) and the image initialised again.
 */
static int zap_try(struct a6_gpu *g, uint64_t pa, const uint8_t *b02, uint32_t slen)
{
	uint64_t r1 = 0;
	int64_t rc = scm(1, 2 | (2u << 6), PAS_GPU, a6_pool_pa(g, A6_OFF_ZAP_META), 0, &r1);
	if (rc || r1) {
		a6_log("zap: init image rc %llx r1 %llx\n", (unsigned long long)rc, (unsigned long long)r1);
		return -1;
	}
	rc = scm(2, 3, PAS_GPU, pa, ZAP_SIZE, &r1);
	if (rc || r1) {
		a6_log("zap: mem setup at %llx rc %llx r1 %llx\n", (unsigned long long)pa, (unsigned long long)rc,
		    (unsigned long long)r1);
		return -2;
	}
	static uint8_t seg[ZAP_SIZE];
	memset(seg, 0, sizeof(seg));
	memcpy(seg, b02, slen);
	a6_write(pa, seg, ZAP_SIZE);
	rc = scm(5, 1, PAS_GPU, 0, 0, &r1);
	a6_log("zap: at %llx: auth and reset rc %llx r1 %llx\n", (unsigned long long)pa, (unsigned long long)rc,
	    (unsigned long long)r1);
	return rc || r1 ? -3 : 0;
}

static int zap_load(struct a6_gpu *g)
{
	uint32_t mlen, slen;
	const uint8_t *mdt = a6_firmware(a6_fw_zap_mdt, &mlen), *b02 = a6_firmware(a6_fw_zap_b02, &slen);
	if (!mdt || !b02 || slen > ZAP_SIZE)
		return -1;
	a6_write(a6_pool_pa(g, A6_OFF_ZAP_META), mdt, mlen);
	uint64_t try_pa[3] = { 0, a6_pa_kregistry ? (a6_pa_kregistry + 0x100000ull) : 0, ZAP_REGION };
#ifdef KERNEL
	uint64_t over = 0;
	if (PE_parse_boot_argn("sweetzappa", &over, sizeof(over)) && over && !(over & 0xfff))
		try_pa[0] = over;
#endif
	for (unsigned i = 0; i < 3; i++) {
		if (!try_pa[i])
			continue;
		int rc = zap_try(g, try_pa[i], b02, slen);
		if (rc == 0)
			return 0;
		uint64_t r1 = 0;
		int64_t src = scm(6, 1, PAS_GPU, 0, 0, &r1);	/* PAS_SHUTDOWN before the next try */
		a6_log("zap: try %u failed (%d); pas shutdown rc %llx\n", i, rc, (unsigned long long)src);
	}
	return -1;
}

/* ---- ring ---- */

static uint32_t pm4_parity(uint32_t v)
{
	return (0x9669 >> (0xf & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^ (v >> 20) ^
				  (v >> 24) ^ (v >> 28)))) & 1;
}

uint32_t a6_pkt7(uint32_t op, uint32_t cnt)
{
	return 0x70000000 | cnt | (pm4_parity(cnt) << 15) | ((op & 0x7f) << 16) | (pm4_parity(op) << 23);
}

uint32_t a6_pkt4(uint32_t reg, uint32_t cnt)
{
	return 0x40000000 | cnt | (pm4_parity(cnt) << 7) | ((reg & 0x3ffff) << 8) | (pm4_parity(reg) << 27);
}

/* ---- GPU-13: dual-ring & A620 preemption helpers ---- */

struct a6_preempt_record {
	uint32_t magic;
	uint32_t info;
	uint32_t errno_val;
	uint32_t data;
	uint32_t cntl;
	uint32_t rptr;
	uint32_t wptr;
	uint32_t _pad;
	uint64_t rptr_addr;
	uint64_t rbase;
	uint64_t counter;
};

static inline uint64_t a6_ring_off(unsigned ring)
{
	return (ring & 1u) ? A6_OFF_RING1 : A6_OFF_RING;
}

static inline uint64_t a6_preempt_rec_pa(const struct a6_gpu *g, unsigned ring)
{
	return g->preempt_pa + A6_PREEMPT_RING_STRIDE * (ring & 1u);
}

static inline uint64_t a6_preempt_rec_va(unsigned ring)
{
	return A6_GVA_PREEMPT + A6_PREEMPT_RING_STRIDE * (ring & 1u);
}

static inline uint64_t a6_preempt_np_va(unsigned ring)
{
	return a6_preempt_rec_va(ring) + A6_PREEMPT_NP_OFF;
}

static inline uint64_t a6_preempt_ctr_va(unsigned ring)
{
	return a6_pool_va(A6_OFF_SCRATCH + A6_PREEMPT_CTR_OFF(ring));
}

static inline uint64_t a6_rptr_va(unsigned ring)
{
	return a6_pool_va(A6_OFF_SCRATCH + A6_RPTR_OFF(ring));
}

static inline uint64_t a6_rptr_pa(const struct a6_gpu *g, unsigned ring)
{
	return a6_pool_pa(g, A6_OFF_SCRATCH + A6_RPTR_OFF(ring));
}

static void wr64_greg(uint32_t reg, uint64_t v)
{
	wr32(GREG(reg), (uint32_t)v);
	wr32(GREG(reg + 1), (uint32_t)(v >> 32));
}

uint32_t a6_ring_fence_read(const struct a6_gpu *g, unsigned ring)
{
	uint32_t v = 0;
	a6_read(a6_pool_pa(g, A6_OFF_SCRATCH + A6_FENCE_OFF(ring)), &v, 4);
	return v;
}

bool a6_ring_fence_done(const struct a6_gpu *g, unsigned ring, uint32_t seq)
{
	uint32_t done = a6_ring_fence_read(g, ring);
	return ((int32_t)((done - seq) << 1)) >= 0;
}

bool a6_all_fences_done(const struct a6_gpu *g)
{
	return a6_ring_fence_done(g, 0, g->rb[0].fence) && a6_ring_fence_done(g, 1, g->rb[1].fence);
}

uint32_t a6_ring_rptr(const struct a6_gpu *g, unsigned ring)
{
	ring &= 1u;
	if (ring == g->cur_ring && g->preempt_state == A6_PREEMPT_NONE)
		return rd32(GREG(CP_RB_RPTR));
	uint32_t v = 0;
	a6_read(a6_rptr_pa(g, ring), &v, 4);
	return v;
}

static uint32_t a6_preempt_cntl(int mode, bool cur_busy)
{
	/* STOP=1 triggers context switch; LEVEL bits 7:6; USES_GMEM bit 8 */
	uint32_t cntl = 1u;
	if (cur_busy) {
		if (mode == 2)
			cntl |= (1u << 6) | (1u << 8);	/* LEVEL=1 (draw/bin) + USES_GMEM */
		else if (mode == 3)
			cntl |= (2u << 6) | (1u << 8);	/* LEVEL=2 (instr/prim) + USES_GMEM */
		else if (mode == 4)
			cntl |= (1u << 6);		/* LEVEL=1 without USES_GMEM (diagnostic) */
	}
	return cntl;
}

/* Caller holds a6_preempt_lock(): append a 5-dword CP_CONTEXT_SWITCH_YIELD to cur_ring if idle & switch pending. */
static void a6_preempt_yield_cur_locked(struct a6_gpu *g)
{
	uint32_t cntl = rd32(GREG(CP_CONTEXT_SWITCH_CNTL));
	/* Only wake an idle cur_ring when STOP=1 (bit 0) is still pending and switch-in-progress (bit 4) is clear */
	if ((cntl & 0x11u) != 0x01u)
		return;
	uint32_t cur = g->cur_ring & 1u;
	uint32_t r = rd32(GREG(CP_RB_RPTR));
	uint32_t w = g->rb[cur].wptr;
	if (r != w)
		return;
	uint32_t ydw[5] = { a6_pkt7(A6_CP_CONTEXT_SWITCH_YIELD, 4), 0, 0, 0, 0 };
	uint64_t roff = a6_ring_off(cur);
	uint32_t first = 5u < A6_RING_DW - w ? 5u : A6_RING_DW - w;
	a6_write(a6_pool_pa(g, roff) + 4ull * w, ydw, 4ull * first);
	if (first < 5u)
		a6_write(a6_pool_pa(g, roff), ydw + first, 4ull * (5u - first));
	uint32_t nw = (w + 5u) % A6_RING_DW;
	g->rb[cur].wptr = nw;
	if (cur == 0)
		g->wptr = nw;
	wr32(GREG(CP_RB_WPTR), nw);
}

/* Caller holds a6_preempt_lock(), g->preempt_ready, g->preempt_state == A6_PREEMPT_NONE, next != g->cur_ring. */
static void a6_preempt_trigger_locked(struct a6_gpu *g, uint32_t next, bool cur_busy)
{
	uint32_t w = g->rb[next].wptr;
	a6_write(a6_preempt_rec_pa(g, next) + 0x18u, &w, 4);
	wr64_greg(CP_CONTEXT_SWITCH_SMMU_INFO, 0);
	wr64_greg(CP_CONTEXT_SWITCH_PRIV_NON_SECURE_RESTORE_ADDR, a6_preempt_rec_va(next));
	wr64_greg(CP_CONTEXT_SWITCH_PRIV_SECURE_RESTORE_ADDR, 0);
	wr64_greg(CP_CONTEXT_SWITCH_NON_PRIV_RESTORE_ADDR, a6_preempt_np_va(next));
	g->next_ring = next;
	g->preempt_state = A6_PREEMPT_TRIGGERED;
	g->preempt_start_ts = a6_timestamp(g);
	if (next == 0) {
		g->preempt_to_r0++;
		if (cur_busy)
			g->preempt_to_r0_busy++;
	} else {
		g->preempt_to_r1++;
	}
	wr32(GREG(CP_CONTEXT_SWITCH_CNTL), a6_preempt_cntl(a6_preempt_mode, cur_busy));
	/* If cur_ring is idle (rptr == wptr), SQE defers until CP_CONTEXT_SWITCH_YIELD; push one now to wake it. */
	a6_preempt_yield_cur_locked(g);
}

void a6_preempt_irq_sw(struct a6_gpu *g)
{
	if (!g->preempt_ready)
		return;
	unsigned long flags = a6_preempt_lock();
	if (g->preempt_state == A6_PREEMPT_TRIGGERED) {
		uint64_t dt = a6_timestamp(g) - g->preempt_start_ts;
		g->preempt_ticks_sum += dt;
		if (dt > g->preempt_ticks_max)
			g->preempt_ticks_max = dt;
		uint32_t old = g->cur_ring;
		g->cur_ring = g->next_ring;
		g->preempt_state = A6_PREEMPT_NONE;
		g->preempt_sw_irqs++;
		/* Read saved error & rptr from old ring's preemption record and mirror shadow rptr */
		uint32_t old_err = 0, old_rptr = 0;
		a6_read(a6_preempt_rec_pa(g, old) + 0x08u, &old_err, 4);
		a6_read(a6_preempt_rec_pa(g, old) + 0x14u, &old_rptr, 4);
		/* GPU-13: a650_sqe.fw writes 0xfadebac* section markers (e.g. 0xfadebac3 on L1 saves) at +0x08 */
		if (old_err && (old_err & 0xfffffff0u) != 0xfadebac0u) {
			g->preempt_errs++;
			g->preempt_last_err = old_err;
		}
		a6_write(a6_rptr_pa(g, old), &old_rptr, 4);
		/* Push latest wptr for the newly active ring (in case submits arrived mid-switch) */
		wr32(GREG(CP_RB_WPTR), g->rb[g->cur_ring].wptr);
		/* Check if an immediate follow-up switch is needed */
		if (g->cur_ring == 1 && !a6_ring_fence_done(g, 0, g->rb[0].fence)) {
			a6_preempt_trigger_locked(g, 0, !a6_ring_fence_done(g, 1, g->rb[1].fence));
		} else if (g->cur_ring == 0 && a6_ring_fence_done(g, 0, g->rb[0].fence) &&
		    !a6_ring_fence_done(g, 1, g->rb[1].fence)) {
			a6_preempt_trigger_locked(g, 1, false);
		}
	}
	a6_preempt_unlock(flags);
}

void a6_preempt_irq_ts(struct a6_gpu *g)
{
	if (!g->preempt_ready)
		return;
	unsigned long flags = a6_preempt_lock();
	if (g->preempt_state == A6_PREEMPT_NONE) {
		if (g->cur_ring == 1 && !a6_ring_fence_done(g, 0, g->rb[0].fence)) {
			a6_preempt_trigger_locked(g, 0, !a6_ring_fence_done(g, 1, g->rb[1].fence));
		} else if (g->cur_ring == 0 && a6_ring_fence_done(g, 0, g->rb[0].fence) &&
		    !a6_ring_fence_done(g, 1, g->rb[1].fence)) {
			a6_preempt_trigger_locked(g, 1, false);
		}
	} else if (g->preempt_state == A6_PREEMPT_TRIGGERED) {
		a6_preempt_yield_cur_locked(g);
	}
	a6_preempt_unlock(flags);
}

void a6_preempt_kick(struct a6_gpu *g)
{
	a6_preempt_irq_ts(g);
}

int a6_ring(struct a6_gpu *g, const uint32_t *dw, uint32_t n, const char *what, unsigned timeout_ms)
{
	if (n >= A6_RING_DW)
		return -1;
	uint32_t w = g->wptr, first = n < A6_RING_DW - w ? n : A6_RING_DW - w;
	a6_write(a6_pool_pa(g, A6_OFF_RING) + 4ull * w, dw, 4ull * first);
	if (first < n)
		a6_write(a6_pool_pa(g, A6_OFF_RING), dw + first, 4ull * (n - first));
	g->wptr = (w + n) % A6_RING_DW;
	g->rb[0].wptr = g->wptr;
	wr32(GREG(CP_RB_WPTR), g->wptr);
	/* poll: a few reads, then 20 us sleeps (1 ms ones made every submit take whole milliseconds) */
	unsigned i;
	for (i = 0; i < timeout_ms * 50 + 8; i++) {
		if (rd32(GREG(CP_RB_RPTR)) == g->wptr && !(rd32(GREG(RBBM_STATUS)) & (1u << 23)))
			break;
		if (i >= 8)
			a6_delay_us(20);
	}
	bool ok = i < timeout_ms * 50 + 8;
	if (what || !ok)
		a6_log("ring %s: rptr %x wptr %x status %x int %x hwfault %x cp_status1 %x %s\n",
		       what ? what : "", rd32(GREG(CP_RB_RPTR)), g->wptr, rd32(GREG(RBBM_STATUS)),
		       rd32(GREG(RBBM_INT_STATUS)), rd32(GREG(CP_HW_FAULT)), rd32(GREG(CP_STATUS_1)),
		       ok ? "idle" : "TIMEOUT");
	return ok ? 0 : -1;
}

uint32_t a6_fence_read(const struct a6_gpu *g)
{
	return a6_ring_fence_read(g, 0);
}

uint32_t a6_submit_ibs_async(struct a6_gpu *g, const uint64_t *iova, const uint32_t *dwords, unsigned nib,
			     unsigned timeout_ms)
{
	return a6_submit_ibs_ring(g, 0, iova, dwords, nib, timeout_ms, 0, 0);
}

/*
 * 0989: the same, with the CP first waiting until the word at GPU address wait_va is >= wait_ref (CP_WAIT_REG_MEM,
 * memory poll, WRITE_GE; wait_va 0: no wait). Whoever arms it must make sure the word gets there (sweet_gpu_scan_word).
 */
uint32_t a6_submit_ibs_async_wait(struct a6_gpu *g, const uint64_t *iova, const uint32_t *dwords, unsigned nib,
				  unsigned timeout_ms, uint64_t wait_va, uint32_t wait_ref)
{
	return a6_submit_ibs_ring(g, 0, iova, dwords, nib, timeout_ms, wait_va, wait_ref);
}

/*
 * GPU-13: registers wiped by SQE cluster resets (ctrl[0x8d]=0x19c7/0x8018 on switch-out
 * and 0x10 on YIELD/cold-restore). Restored both via KMD_AMBLE (type 3, protected mode OFF)
 * for mid-IB resume and inline in RB on submits while preemption is active.
 */
static uint32_t a6_emit_ctx_restore(uint32_t *dw)
{
	uint32_t n = 0;
	static const uint32_t fixed[][2] = {
		/* 64-bit addressing: VSC GRAS RB PC HLSQ VFD VPC UCHE SP TPL1 SECVID */
		{ 0x0c01, 1 }, { 0x8601, 1 }, { 0x8e05, 1 }, { 0x9e01, 1 }, { 0xbe05, 1 },
		{ 0xa601, 1 }, { 0x9601, 1 }, { 0x0e00, 1 }, { 0xae01, 1 }, { 0xb601, 1 },
		{ 0xf810, 1 },
		/* UCHE write/trap/wt ranges & filter/ways/client PF */
		{ 0x0e05, 0xffffffc0 }, { 0x0e06, 0x1ffff }, { 0x0e09, 0xfffff000 }, { 0x0e0a, 0x1ffff },
		{ 0x0e07, 0xfffff000 }, { 0x0e08, 0x1ffff },
		{ 0x0e0b, 0x100000 }, { 0x0e0c, 0 },
	};
	for (unsigned i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
		dw[n++] = a6_pkt4(fixed[i][0], 1);
		dw[n++] = fixed[i][1];
	}
	uint32_t gmem_end = 0x100000u + a6_chip->gmem_size - 1u;
	dw[n++] = a6_pkt4(0x0e0d, 1); dw[n++] = gmem_end;
	dw[n++] = a6_pkt4(0x0e0e, 1); dw[n++] = 0;
	dw[n++] = a6_pkt4(0x0e18, 1); dw[n++] = 0x804;
	dw[n++] = a6_pkt4(0x0e17, 1); dw[n++] = 0x4;
	dw[n++] = a6_pkt4(0x0e19, 1); dw[n++] = 4;
	dw[n++] = a6_pkt4(0x0e01, 1); dw[n++] = a6_chip->uche_mode_cntl;
	dw[n++] = a6_pkt4(0x9e00, 1); dw[n++] = a6_chip->pc_dbg_eco_cntl;
	if (a6_chip->has_bicubic) {
		dw[n++] = a6_pkt4(0xb608, 1); dw[n++] = 0;
		dw[n++] = a6_pkt4(0xb609, 1); dw[n++] = 0x3fe05ff4;
		dw[n++] = a6_pkt4(0xb60a, 1); dw[n++] = 0x3fa0ebee;
		dw[n++] = a6_pkt4(0xb60b, 1); dw[n++] = 0x3f5193ed;
		dw[n++] = a6_pkt4(0xb60c, 1); dw[n++] = 0x3f0243f0;
	}
	dw[n++] = a6_pkt4(0x8e08, 1); dw[n++] = a6_chip->rb_nc_mode_cntl;
	dw[n++] = a6_pkt4(0xb604, 1); dw[n++] = a6_chip->tpl1_nc_mode_cntl;
	dw[n++] = a6_pkt4(0xae02, 1); dw[n++] = a6_chip->sp_nc_mode_cntl;
	dw[n++] = a6_pkt4(0x8e50, 1); dw[n++] = 1;
	return n;
}

uint32_t a6_submit_ibs_ring(struct a6_gpu *g, unsigned ring, const uint64_t *iova, const uint32_t *dwords, unsigned nib,
			    unsigned timeout_ms, uint64_t wait_va, uint32_t wait_ref)
{
	ring &= 1u;
	if (ring != 0 && !g->preempt_ready)
		ring = 0;
	uint32_t seq = (g->rb[ring].fence + 1u) & 0x7fffffffu;
	if (seq == 0)
		seq = 1u;
	uint64_t fva = a6_pool_va(A6_OFF_SCRATCH + A6_FENCE_OFF(ring));
	uint64_t ts_base = ring ? A6_TS_OFF_R1 : A6_TS_OFF;
	/* GPU time of this submit: CP_ALWAYS_ON_COUNTER before the IBs and once they are idle (a6_submit_time) */
	uint64_t ts = a6_pool_va(A6_OFF_SCRATCH + ts_base) + 16ull * (seq % A6_TS_SLOTS);
	/* 0988: + the longer end stamp; 0989: + the wait; 1038: up to A6_SUBMIT_MAX_HW IBs; GPU-13: +preamble/markers/yield */
	static uint32_t dw[160 + 4 * A6_SUBMIT_MAX_HW];
	uint32_t n = 0;
	if (nib == 0 || nib > a6_submit_max || nib > A6_SUBMIT_MAX_HW)
		return 0;
	if (g->preempt_ready && (a6_preempt_mode > 0 || g->preempt_dirty)) {
		uint64_t r_rec = a6_preempt_rec_va(ring);
		uint64_t r_np  = a6_preempt_np_va(ring);
		uint64_t amble_va = a6_pool_va(A6_OFF_SCRATCH + A6_KMD_AMBLE_OFF);
		dw[n++] = a6_pkt7(A6_CP_SET_PROTECTED_MODE, 1);
		dw[n++] = 0;
		dw[n++] = a6_pkt7(A6_CP_WAIT_FOR_IDLE, 0);
		dw[n++] = a6_pkt7(A6_CP_SET_PSEUDO_REG, 15);
		dw[n++] = 0u; dw[n++] = 0u; dw[n++] = 0u;
		dw[n++] = 1u; dw[n++] = (uint32_t)r_rec; dw[n++] = (uint32_t)(r_rec >> 32);
		dw[n++] = 2u; dw[n++] = 0u; dw[n++] = 0u;
		dw[n++] = 3u; dw[n++] = (uint32_t)r_np;  dw[n++] = (uint32_t)(r_np >> 32);
		dw[n++] = 4u; dw[n++] = 0u; dw[n++] = 0u;
		if (g->kmd_amble_dw != 0) {
			dw[n++] = a6_pkt7(A6_CP_SET_AMBLE, 3);
			dw[n++] = (uint32_t)amble_va;
			dw[n++] = (uint32_t)(amble_va >> 32);
			dw[n++] = (g->kmd_amble_dw & 0xfffffu) | (3u << 20); /* KMD_AMBLE_TYPE */
		}
		n += a6_emit_ctx_restore(&dw[n]);
		dw[n++] = a6_pkt7(A6_CP_WAIT_FOR_IDLE, 0);
		dw[n++] = a6_pkt7(A6_CP_SET_PROTECTED_MODE, 1);
		dw[n++] = a6_cp_protect ? 1u : 0u;
		if (a6_preempt_mode > 0)
			g->preempt_dirty = true;
		else if (ring == 0)
			g->preempt_dirty = false;
	}
	if (wait_va != 0) {
		dw[n++] = a6_pkt7(0x3c, 6);		/* CP_WAIT_REG_MEM */
		dw[n++] = 5u | 1u << 4;			/* FUNCTION WRITE_GE, POLL memory */
		dw[n++] = (uint32_t)wait_va;
		dw[n++] = (uint32_t)(wait_va >> 32);
		dw[n++] = wait_ref;
		dw[n++] = 0xffffffffu;			/* MASK */
		dw[n++] = 16;				/* DELAY_LOOP_CYCLES */
	}
	dw[n++] = a6_pkt7(A6_CP_EVENT_WRITE, 1);
	dw[n++] = 0x18;				/* PC_CCU_INVALIDATE_DEPTH */
	dw[n++] = a6_pkt7(A6_CP_EVENT_WRITE, 1);
	dw[n++] = 0x19;				/* PC_CCU_INVALIDATE_COLOR */
	dw[n++] = a6_pkt7(0x3e, 3);		/* CP_REG_TO_MEM CP_ALWAYS_ON_COUNTER, 2 dwords -> ts */
	dw[n++] = 0x980 | 2u << 18;
	dw[n++] = (uint32_t)ts;
	dw[n++] = (uint32_t)(ts >> 32);
	if (g->preempt_ready) {
		/* GPU-13: RM6_IB1LIST_START sets SQE [0x120]=1 so LEVEL=1/2 hardware preemption triggers mid-IB */
		dw[n++] = a6_pkt7(A6_CP_SET_MARKER, 1);
		dw[n++] = 0x00du;
	}
	for (unsigned i = 0; i < nib; i++) {
		dw[n++] = a6_pkt7(A6_CP_INDIRECT_BUFFER, 3);
		dw[n++] = (uint32_t)iova[i];
		dw[n++] = (uint32_t)(iova[i] >> 32);
		dw[n++] = dwords[i] & 0xfffff;
	}
	if (g->preempt_ready) {
		/* GPU-13: RM6_IB1LIST_END clears SQE [0x120]=0 after the IB list */
		dw[n++] = a6_pkt7(A6_CP_SET_MARKER, 1);
		dw[n++] = 0x00eu;
	}
	/* 0157: no wait-for-idle between client submits (sweetwfi=1 brings it back): CACHE_FLUSH_TS below
	 * lands only once the work before it is done, and the CP may start the next submit meanwhile */
	if (a6_submit_wfi)
		dw[n++] = a6_pkt7(A6_CP_WAIT_FOR_IDLE, 0);
	if (a6_submit_rbts) {
		dw[n++] = a6_pkt7(A6_CP_EVENT_WRITE, 4);	/* 0988: RB_DONE_TS with the timestamp -> ts + 8 */
		dw[n++] = 0x16 | 1u << 30;
		dw[n++] = (uint32_t)(ts + 8);
		dw[n++] = (uint32_t)((ts + 8) >> 32);
		dw[n++] = 0;
	} else {
		dw[n++] = a6_pkt7(0x3e, 3);		/* ... -> ts + 8 */
		dw[n++] = 0x980 | 2u << 18;
		dw[n++] = (uint32_t)(ts + 8);
		dw[n++] = (uint32_t)((ts + 8) >> 32);
	}
	dw[n++] = a6_pkt7(A6_CP_EVENT_WRITE, 4);
	/* CACHE_FLUSH_TS: the fence lands once the caches are clean; 0999: and raises CP_CACHE_FLUSH_TS (bit 31 IRQ) */
	dw[n++] = 0x04 | (a6_submit_irq ? 1u << 31 : 0);
	dw[n++] = (uint32_t)fva;
	dw[n++] = (uint32_t)(fva >> 32);
	dw[n++] = seq;
	if (g->preempt_ready) {
		/* GPU-13: yield boundary on both Ring 0 and Ring 1 (no-op when CP_CONTEXT_SWITCH_CNTL==0) */
		dw[n++] = a6_pkt7(A6_CP_CONTEXT_SWITCH_YIELD, 4);
		dw[n++] = 0;
		dw[n++] = 0;
		dw[n++] = 0;
		dw[n++] = 0;
	}
	/* room in the ring: keep 64 dwords headroom for idle-ring yield kicks */
	for (unsigned i = 0; ; i++) {
		uint32_t r = a6_ring_rptr(g, ring), used = (g->rb[ring].wptr + A6_RING_DW - r) % A6_RING_DW;
		if (used + n + 64u < A6_RING_DW)
			break;
		if (i >= timeout_ms * 50)
			return 0;
		a6_delay_us(20);
	}
	uint64_t roff = a6_ring_off(ring);
	unsigned long flags = a6_preempt_lock();
	uint32_t w = g->rb[ring].wptr, first = n < A6_RING_DW - w ? n : A6_RING_DW - w;
	a6_write(a6_pool_pa(g, roff) + 4ull * w, dw, 4ull * first);
	if (first < n)
		a6_write(a6_pool_pa(g, roff), dw + first, 4ull * (n - first));
	uint32_t new_wptr = (w + n) % A6_RING_DW;
	g->rb[ring].wptr = new_wptr;
	g->rb[ring].fence = seq;
	g->rb[ring].submits++;
	if (ring == 0) {
		g->wptr = new_wptr;
		g->fence = seq;
	}
	if (g->preempt_state == A6_PREEMPT_NONE) {
		if (ring == g->cur_ring) {
			wr32(GREG(CP_RB_WPTR), new_wptr);
		} else if (ring == 0) {
			/* Ring 0 (high priority) arrived while Ring 1 is active: preempt now */
			a6_preempt_trigger_locked(g, 0, !a6_ring_fence_done(g, 1, g->rb[1].fence));
		} else if (a6_ring_fence_done(g, 0, g->rb[0].fence)) {
			/* Ring 1 arrived while Ring 0 is idle: switch to Ring 1 now */
			a6_preempt_trigger_locked(g, 1, false);
		}
	} else if (ring == g->cur_ring) {
		a6_preempt_yield_cur_locked(g);
	}
	a6_preempt_unlock(flags);
	return seq | (ring ? A6_FENCE_RING1 : 0u);
}

bool a6_rb_has_room_ring(struct a6_gpu *g, unsigned ring, uint32_t nibs)
{
	ring &= 1u;
	uint32_t need = 4u * nibs + 240u;
	uint32_t r = a6_ring_rptr(g, ring), used = (g->rb[ring].wptr + A6_RING_DW - r) % A6_RING_DW;
	return used + need < A6_RING_DW;
}

bool a6_rb_has_room(struct a6_gpu *g, uint32_t nibs)
{
	return a6_rb_has_room_ring(g, 0, nibs);
}

uint32_t a6_submit_ib_async(struct a6_gpu *g, uint64_t iova, uint32_t dwords, unsigned timeout_ms)
{
	return a6_submit_ibs_ring(g, 0, &iova, &dwords, 1, timeout_ms, 0, 0);
}

void a6_fence_force(struct a6_gpu *g)
{
	for (unsigned r = 0; r < A6_NRINGS; r++) {
		uint32_t v = g->rb[r].fence;
		a6_write(a6_pool_pa(g, A6_OFF_SCRATCH + A6_FENCE_OFF(r)), &v, 4);
	}
}

uint64_t a6_submit_time_ring(const struct a6_gpu *g, unsigned ring, uint32_t seq)
{
	ring &= 1u;
	uint64_t ts_base = ring ? A6_TS_OFF_R1 : A6_TS_OFF;
	uint64_t t[2] = { 0, 0 };
	a6_read(a6_pool_pa(g, A6_OFF_SCRATCH + ts_base) + 16ull * (seq % A6_TS_SLOTS), t, 16);
	if (a6_submit_rbts) {
		/* 0988: the GPU was on the submit before until its end */
		uint64_t p[2] = { 0, 0 };
		a6_read(a6_pool_pa(g, A6_OFF_SCRATCH + ts_base) + 16ull * ((seq - 1u) % A6_TS_SLOTS), p, 16);
		if (p[1] > t[0] && p[1] < t[1]) {
			t[0] = p[1];
		}
	}
	return t[1] > t[0] ? t[1] - t[0] : 0;
}

uint64_t a6_submit_time(const struct a6_gpu *g, uint32_t fence)
{
	return a6_submit_time_ring(g, A6_FENCE_RING(fence), A6_FENCE_SEQ(fence));
}

uint64_t a6_timestamp(const struct a6_gpu *g)
{
	(void)g;
	uint32_t hi = rd32(GREG(0x0981)), lo = rd32(GREG(0x0980)), hi2 = rd32(GREG(0x0981));
	if (hi2 != hi)
		lo = rd32(GREG(0x0980));
	return (uint64_t)hi2 << 32 | lo;
}

/* 0999: unmask these RBBM interrupts (0: all masked), stale status cleared first */
void a6_irq_enable(uint32_t mask)
{
	wr32(GREG(RBBM_INT_CLEAR_CMD), 0xffffffffu);
	wr32(GREG(RBBM_INT_0_MASK), mask);
}

/* 0999: from the interrupt handler: the RBBM status bits, cleared before the line is ended */
uint32_t a6_irq_ack(void)
{
	uint32_t st = rd32(GREG(RBBM_INT_STATUS));
	if (st)
		wr32(GREG(RBBM_INT_CLEAR_CMD), st);
	return st;
}

bool a6_fence_done(const struct a6_gpu *g, uint32_t fence)
{
	return a6_ring_fence_done(g, A6_FENCE_RING(fence), A6_FENCE_SEQ(fence));
}

int a6_submit_ib(struct a6_gpu *g, uint64_t iova, uint32_t dwords, unsigned timeout_ms)
{
	uint64_t fva = a6_pool_va(A6_OFF_SCRATCH);
	uint32_t fence = (g->rb[0].fence + 1u) & 0x7fffffffu;
	if (fence == 0)
		fence = 1u;
	g->rb[0].fence = g->fence = fence;
	uint32_t dw[] = {
		a6_pkt7(A6_CP_INDIRECT_BUFFER, 3), (uint32_t)iova, (uint32_t)(iova >> 32), dwords,
		a6_pkt7(A6_CP_WAIT_FOR_IDLE, 0),
		a6_pkt7(A6_CP_MEM_WRITE, 3), (uint32_t)fva, (uint32_t)(fva >> 32), fence,
	};
	int rc = a6_ring(g, dw, sizeof(dw) / 4, NULL, timeout_ms);
	return rc || a6_fence_read(g) != fence ? -1 : 0;
}

/* ---- GPU page tables ---- */

static void map_gpu_low(struct a6_gpu *g)
{
	uint64_t l1 = a6_pool_pa(g, A6_OFF_GT_L1), l2 = a6_pool_pa(g, A6_OFF_GT_L2);
	zero_pa(l1, 0x2000);
	wr64(l1 + 0, l2 | 3);		/* VA 0-1 GB */
	for (uint64_t o = 0; o < A6_POOL_SIZE; o += 0x200000)	/* AP=01, NC, 2 MB blocks */
		wr64(l2 + 8 * (((A6_GVA_POOL + o) >> 21) & 0x1ff),
		     (g->pool_pa + o) | (1u << 10) | (3u << 8) | (1u << 6) | 1u);
	/* GPU-13: map A6_OFF_SQE 2 MB block read-only (AP=11: EL1+EL0 RO, PXN=0/UXN=0) for privileged SQE ICACHE fetches */
	wr64(l2 + 8 * ((A6_GVA_SQE >> 21) & 0x1ff),
	     (g->pool_pa + A6_OFF_SQE) | (1u << 10) | (3u << 8) | (3u << 6) | 1u);
	for (uint64_t o = 0; o < A6_FB_SIZE; o += 0x200000)
		wr64(l2 + 8 * (((A6_GVA_FB + o) >> 21) & 0x1ff),
		     (A6_FB_PA + o) | (1u << 10) | (3u << 8) | (1u << 6) | 1u);
	if (g->preempt_pa != 0) {
		for (uint64_t o = 0; o < A6_PREEMPT_POOL_SIZE; o += 0x200000)
			wr64(l2 + 8 * (((A6_GVA_PREEMPT + o) >> 21) & 0x1ff),
			     (g->preempt_pa + o) | (1u << 10) | (3u << 8) | (1u << 6) | 1u);
	}
}

static uint64_t pt_alloc(struct a6_gpu *g)
{
	if (g->pt_free_head != 0) {
		uint64_t pa = g->pt_free_head, next = 0;
		a6_read(pa, &next, 8);
		g->pt_free_head = next;
		zero_pa(pa, 0x1000);
		return pa;
	}
	const uint32_t arena = (uint32_t)((A6_OFF_SQE - A6_OFF_PT_ARENA) / 0x1000);
	uint64_t pa = g->pt_next < arena ? a6_pool_pa(g, A6_OFF_PT_ARENA + 0x1000ull * g->pt_next) :
	    a6_pt_extra(g->pt_next - arena);
	if (!pa)
		return 0;
	g->pt_next++;
	zero_pa(pa, 0x1000);
	return pa;
}

static uint64_t pt_walk(struct a6_gpu *g, uint64_t table, unsigned idx)
{
	uint64_t e = 0;
	a6_read(table + 8ull * idx, &e, 8);
	if (e & 1)
		return (e & 3) == 3 ? e & 0xfffffff000ull : 0;	/* 0: a block */
	uint64_t t = pt_alloc(g);
	if (t)
		wr64(table + 8ull * idx, t | 3);
	return t;
}

int a6_map_check;	/* 1039 */
int a6_map_replaced;

/* 4K entries for [iova, iova + n * 4K) taking the physical address of each 4K page from pa_of. */
static int map_4k(struct a6_gpu *g, uint64_t iova, uint32_t n4k, uint64_t (*pa_of)(const void *, uint32_t),
		  const void *arg, bool ro)
{
	static uint64_t pte[512], old[512];
	const uint64_t ap = ro ? (3u << 6) : (1u << 6);	/* GPU-48 B6: AP=11 (RO) vs AP=01 (RW) */
	uint64_t l1 = a6_pool_pa(g, A6_OFF_GT_L1);
	a6_map_replaced = 0;
	for (uint32_t i = 0; i < n4k;) {
		uint64_t va = iova + 0x1000ull * i;
		uint64_t l2 = pt_walk(g, l1, (va >> 30) & 0x1ff);
		uint64_t l3 = l2 ? pt_walk(g, l2, (va >> 21) & 0x1ff) : 0;
		if (!l3) {
			a6_log("map: no page table for %llx (arena full, or a block there)\n", (unsigned long long)va);
			return -1;
		}
		unsigned first = (va >> 12) & 0x1ff, k = 0;
		while (first + k < 512 && i < n4k)
			pte[k++] = pa_of(arg, i++) | (1u << 10) | (3u << 8) | ap | 3u;
		if (a6_map_check && !a6_map_replaced) {
			/* 1039: an entry valid before may be in the SMMU's TLB: the caller must invalidate */
			a6_read(l3 + 8ull * first, old, 8ull * k);
			for (unsigned j = 0; j < k; j++)
				if (old[j] & 1) {
					a6_map_replaced = 1;
					break;
				}
		}
		a6_write(l3 + 8ull * first, pte, 8ull * k);
	}
	return 0;
}

static uint64_t linear_pa(const void *arg, uint32_t i)
{
	return *(const uint64_t *)arg + 0x1000ull * i;
}

int a6_map(struct a6_gpu *g, uint64_t iova, uint64_t pa, uint64_t size)
{
	return map_4k(g, iova, (uint32_t)((size + 0xfff) >> 12), linear_pa, &pa, false);
}

struct page_list {
	const uint64_t *pages;
	uint32_t shift;		/* log2(page_size / 4K) */
};

static uint64_t list_pa(const void *arg, uint32_t i)
{
	const struct page_list *l = arg;
	return l->pages[i >> l->shift] + 0x1000ull * (i & ((1u << l->shift) - 1));
}

int a6_map_pages_prot(struct a6_gpu *g, uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t page_size, bool ro)
{
	struct page_list l = { pages, 0 };
	while ((0x1000u << l.shift) < page_size)
		l.shift++;
	return map_4k(g, iova, npages << l.shift, list_pa, &l, ro);
}

int a6_map_pages(struct a6_gpu *g, uint64_t iova, const uint64_t *pages, uint32_t npages, uint32_t page_size)
{
	return a6_map_pages_prot(g, iova, pages, npages, page_size, false);
}

/* 1316: the 2 MB blocks the last a6_unmap cleared (their VAs, the first A6_UNMAP_BLOCKS_MAX), for per-VA TLB invalidates */
uint32_t a6_unmap_nblocks;
uint64_t a6_unmap_block_va[A6_UNMAP_BLOCKS_MAX];

/* Clear the 4K entries for [iova, iova + size) (tables stay, for the next mapping there). Then a6_tlb_flush. */
void a6_unmap(struct a6_gpu *g, uint64_t iova, uint64_t size)
{
	static const uint64_t zeros[512];
	a6_unmap_nblocks = 0;
	uint64_t l1 = a6_pool_pa(g, A6_OFF_GT_L1);
	uint64_t end = iova + ((size + 0xfff) & ~0xfffull);
	for (uint64_t va = iova & ~0xfffull; va < end;) {
		uint64_t e = 0, l2, l3;
		a6_read(l1 + 8 * ((va >> 30) & 0x1ff), &e, 8);
		l2 = (e & 3) == 3 ? e & 0xfffffff000ull : 0;
		e = 0;
		if (l2)
			a6_read(l2 + 8 * ((va >> 21) & 0x1ff), &e, 8);
		l3 = (e & 3) == 3 ? e & 0xfffffff000ull : 0;
		uint64_t next = (va | 0x1fffffull) + 1;
		if (next > end)
			next = end;
		if (l3) {
			uint64_t cnt = (next - va) >> 12;
			a6_write(l3 + 8 * ((va >> 12) & 0x1ff), zeros, (size_t)cnt * 8);
			/* GPU-36: reclaim empty L3 page tables (va >= 1 GB) so pt_next never exhausts and 2 MB blocks can reuse the slot.
			 * Caller runs CB_TLBIVA (non-leaf+leaf) + TLBSYNC under sweet_gpu_lock before any pt_alloc can reuse l3. */
			if (va >= 0x40000000ull) {
				bool empty = (cnt == 512);
				if (!empty) {
					static uint64_t chk[512];
					a6_read(l3, chk, sizeof(chk));
					empty = true;
					for (unsigned j = 0; j < 512; j++) {
						if (chk[j] & 1) {
							empty = false;
							break;
						}
					}
				}
				if (empty) {
					wr64(l2 + 8 * ((va >> 21) & 0x1ff), 0);
					a6_write(l3, &g->pt_free_head, 8);
					g->pt_free_head = l3;
					g->pt_reclaimed++;
				}
			}
		}
		else if (l2 && (e & 3) == 1 && va >= 0x40000000ull) {
			/* 1316: a 2 MB block (a6_map_pages_big; never below 1 GB, the boot-time pool/FB blocks) */
			wr64(l2 + 8 * ((va >> 21) & 0x1ff), 0);
			if (a6_unmap_nblocks < A6_UNMAP_BLOCKS_MAX)
				a6_unmap_block_va[a6_unmap_nblocks] = va & ~0x1fffffull;
			a6_unmap_nblocks++;
		}
		va = next;
	}
}

/*
 * 1316: 4K pages (their physical addresses) at iova with the biggest descriptors the addresses allow: a 2 MB block
 * where iova and the 512 pages are 2 MB-aligned and contiguous and the 2 MB slot holds nothing yet (no table: a table
 * stays, its pages are not lost to the arena), else 4K entries with the contiguous hint (bit 52) on every aligned
 * group of 16 that is contiguous and 64 KB-aligned in both (one TLB entry for 64 KB). Same attributes as map_4k
 * (AP=01, SH inner, AF, attr 0). a6_map_replaced as map_4k (blocks only replace invalid slots).
 */
uint32_t a6_map_big_blocks, a6_map_big_contig;
int a6_map_attridx;	/* 1317: MAIR index of the v2 mappings made here (2 = system cache, kern.sweet_gpu_llcc) */
int a6_map_pages_big_prot(struct a6_gpu *g, uint64_t iova, const uint64_t *pages, uint32_t npages, bool ro)
{
	static uint64_t pte[512], old[512];
	const uint64_t ap = ro ? (3u << 6) : (1u << 6);	/* GPU-48 B6: AP=11 (RO) vs AP=01 (RW) */
	const uint64_t attrs = (1u << 10) | (3u << 8) | ap | ((uint64_t)(a6_map_attridx & 7) << 2);
	uint64_t l1 = a6_pool_pa(g, A6_OFF_GT_L1);
	a6_map_replaced = 0;
	for (uint32_t i = 0; i < npages;) {
		uint64_t va = iova + 0x1000ull * i;
		uint64_t l2 = pt_walk(g, l1, (va >> 30) & 0x1ff);
		if (!l2) {
			a6_log("map: no level-2 table for %llx\n", (unsigned long long)va);
			return -1;
		}
		if ((va & 0x1fffffull) == 0 && npages - i >= 512 && (pages[i] & 0x1fffffull) == 0) {
			uint32_t k = 1;
			while (k < 512 && pages[i + k] == pages[i] + 0x1000ull * k)
				k++;
			uint64_t e = 0;
			a6_read(l2 + 8ull * ((va >> 21) & 0x1ff), &e, 8);
			if (k == 512 && (e & 1) == 0) {
				wr64(l2 + 8ull * ((va >> 21) & 0x1ff), pages[i] | attrs | 1u);
				a6_map_big_blocks++;
				i += 512;
				continue;
			}
		}
		uint64_t l3 = pt_walk(g, l2, (va >> 21) & 0x1ff);
		if (!l3) {
			a6_log("map: no page table for %llx (arena full, or a block there)\n", (unsigned long long)va);
			return -1;
		}
		unsigned first = (va >> 12) & 0x1ff, k = 0;
		while (first + k < 512 && i + k < npages) {
			pte[k] = pages[i + k] | attrs | 3u;
			k++;
		}
		for (unsigned j = 0; j + 16 <= k; j++) {
			uint64_t gva = va + 0x1000ull * j;
			if ((gva & 0xffffull) != 0 || (pages[i + j] & 0xffffull) != 0)
				continue;
			unsigned m = 1;
			while (m < 16 && pages[i + j + m] == pages[i + j] + 0x1000ull * m)
				m++;
			if (m == 16) {
				for (m = 0; m < 16; m++)
					pte[j + m] |= 1ull << 52;
				a6_map_big_contig++;
			}
			j += 15;
		}
		if (a6_map_check && !a6_map_replaced) {
			a6_read(l3 + 8ull * first, old, 8ull * k);
			for (unsigned j = 0; j < k; j++)
				if (old[j] & 1) {
					a6_map_replaced = 1;
					break;
				}
		}
		a6_write(l3 + 8ull * first, pte, 8ull * k);
		i += k;
	}
	return 0;
}

int a6_map_pages_big(struct a6_gpu *g, uint64_t iova, const uint64_t *pages, uint32_t npages)
{
	return a6_map_pages_big_prot(g, iova, pages, npages, false);
}

void a6_unmap_high(struct a6_gpu *g)
{
	static const uint64_t zeros[511];
	a6_write(a6_pool_pa(g, A6_OFF_GT_L1) + 8, zeros, sizeof(zeros));
	g->pt_next = 0;
	g->pt_free_head = 0;
	/* Banks set up before 39-bit iovas were needed had T0SZ 32 and SEP 0. */
	uint64_t c = SMMU_CB(g->gpu_cb);
	wr32(c + CB_TCR, 25 | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
	wr32(c + CB_TCR2, TCR2_VAL);
	a6_tlb_flush(g);
}

/* ---- stage 4: GPU SMMU bank, hw_init, SQE, CP ---- */

/* The zap shader is already in TrustZone after a GPU reset: tell TZ to resume it (Linux: SCM_GPU_ZAP_SHADER_RESUME) */
static int zap_resume(void)
{
	uint64_t x[8] = { 0x42000000ull | (1u << 8) | 0x0a, 2, 0 /* resume */, PAS_GPU, 0, 0, 0, 0 };
	a6_smc(x);
	a6_log("zap: resume rc %lld\n", (long long)x[0]);
	return x[0] ? -1 : 0;
}

static int gpu_cp_init(struct a6_gpu *g, bool resume);

static int gpu_cp(struct a6_gpu *g)
{
	if (smmu_pick(&g->gpu_smr, &g->gpu_cb, g->gmu_cb + 1)) {
		a6_log("smmu: no free smr/cb for the GPU\n");
		return -1;
	}
	map_gpu_low(g);
	smmu_bank(g->gpu_smr, g->gpu_cb, a6_pool_pa(g, A6_OFF_GT_L1), true, a6_sid_gpu, a6_mask_gpu);
	return gpu_cp_init(g, false);
}

/* After a hang or fault: soft reset of the GPU core, then the CP up again (page tables and SMMU banks kept). */
int a6_recover(struct a6_gpu *g)
{
	(void)a6_clear_fault(g);
	wr32(GREG(0x43), 1);			/* RBBM_SW_RESET_CMD */
	(void)rd32(GREG(0x43));
	a6_delay_us(100);
	wr32(GREG(0x43), 0);
	a6_delay_ms(1);
	(void)a6_clear_fault(g);
	int rc = gpu_cp_init(g, true);
	a6_log("recover: soft reset + CP init -> %d\n", rc);
	if (rc == 0)
		return 0;
	/*
	 * 0152: kgsl a6xx_halt_gbif before a reset: stop new GBIF transactions (GBIF_HALT, ack in GBIF_HALT_ACK),
	 * then the RBBM side, so the reset does not land mid-transaction; then reset and CP init again (it
	 * clears both halts).
	 */
	wr32(GREG(0x3c45), 0x3);		/* GBIF_HALT: client + arbiter */
	(void)wait_bit(GREG(0x3c46), 0x3, 1, 100);
	wr32(GREG(0x16), 1);			/* RBBM_GBIF_HALT */
	(void)wait_bit(GREG(0x17), 1, 1, 100);	/* RBBM_GBIF_HALT_ACK */
	wr32(GREG(0x43), 1);
	(void)rd32(GREG(0x43));
	a6_delay_us(100);
	wr32(GREG(0x43), 0);
	a6_delay_ms(10);
	(void)a6_clear_fault(g);
	rc = gpu_cp_init(g, true);
	a6_log("recover: GBIF halt + soft reset + CP init -> %d\n", rc);
	return rc;
}

/* GPU-39: Adreno A6xx hardware clock gating (driven from catalog hwcg_regs) */
#define GMU_GX_SPTPRAC_CLK_CTL	0x1a880u	/* 0x1a800 + REG_A6XX_GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL (0x80) */
#define GMU_AO_CGC_MODE_CNTL	0x23b09u	/* 0x1a800 + REG_A6XX_GPU_GMU_AO_GMU_CGC_MODE_CNTL (0x9309) */
#define GMU_AO_CGC_DELAY_CNTL	0x23b0au	/* 0x1a800 + REG_A6XX_GPU_GMU_AO_GMU_CGC_DELAY_CNTL (0x930a) */
#define GMU_AO_CGC_HYST_CNTL	0x23b0bu	/* 0x1a800 + REG_A6XX_GPU_GMU_AO_GMU_CGC_HYST_CNTL (0x930b) */
#define RBBM_CLOCK_CNTL_REG	0x00aeu

void a6_set_hwcg(bool on)
{
	if (!a6_chip || !a6_chip->hwcg_regs || a6_chip->hwcg_count == 0)
		return;
	wr32(GMU_REG(GMU_AO_CGC_MODE_CNTL), on ? a6_chip->gmu_cgc_mode : 0u);
	wr32(GMU_REG(GMU_AO_CGC_DELAY_CNTL), on ? a6_chip->gmu_cgc_delay : 0u);
	wr32(GMU_REG(GMU_AO_CGC_HYST_CNTL), on ? a6_chip->gmu_cgc_hyst : 0u);

	uint32_t cur = rd32(GREG(RBBM_CLOCK_CNTL_REG));
	if ((!on && !cur) || (on && cur == a6_chip->rbbm_clock_cntl_on))
		return;

	/* Disable SP clock before programming HWCG registers, then re-enable (Linux a6xx_set_hwcg). */
	wr32(GMU_REG(GMU_GX_SPTPRAC_CLK_CTL), rd32(GMU_REG(GMU_GX_SPTPRAC_CLK_CTL)) & ~1u);
	for (uint32_t i = 0; i < a6_chip->hwcg_count; i++)
		wr32(GREG(a6_chip->hwcg_regs[i].reg), on ? a6_chip->hwcg_regs[i].val : 0u);
	wr32(GMU_REG(GMU_GX_SPTPRAC_CLK_CTL), rd32(GMU_REG(GMU_GX_SPTPRAC_CLK_CTL)) | 1u);
	wr32(GREG(RBBM_CLOCK_CNTL_REG), on ? a6_chip->rbbm_clock_cntl_on : 0u);
}

/* GPU-39: Adreno A6xx CP_PROTECT (driven from catalog protect_regs) */
#define CP_PROTECT_CNTL_REG	0x084fu
#define CP_PROTECT_BASE_REG	0x0850u

void a6_set_cp_protect(bool on)
{
	if (!a6_chip || !a6_chip->protect_regs || a6_chip->protect_count == 0 || a6_chip->protect_slots == 0)
		return;
	if (!on) {
		wr32(GREG(CP_PROTECT_CNTL_REG), 0);
		return;
	}
	/* ACCESS_PROT_EN (1) | ACCESS_FAULT_ON_VIOL_EN (2) | LAST_SPAN_INF_RANGE (8) = 0xb */
	wr32(GREG(CP_PROTECT_CNTL_REG), 0x0000000bu);
	const uint32_t n = a6_chip->protect_count;
	for (uint32_t i = 0; i + 1 < n && i + 1 < a6_chip->protect_slots; i++)
		wr32(GREG(CP_PROTECT_BASE_REG + i), a6_chip->protect_regs[i]);
	wr32(GREG(CP_PROTECT_BASE_REG + a6_chip->protect_slots - 1), a6_chip->protect_regs[n - 1]);
}

static int gpu_cp_init(struct a6_gpu *g, bool resume)
{
	/* a6xx hw_init driven from runtime chip catalog: 64-bit addressing, HWCG, UCHE/ROQ/UBWC, CP_PROTECT, SQE & zap */
	wr32(GREG(0x3c45), 0);			/* GBIF_HALT */
	(void)rd32(GREG(0x3c45));
	wr32(GREG(0x16), 0);			/* RBBM_GBIF_HALT */
	(void)rd32(GREG(0x16));
	static const uint32_t init[][2] = {
		{ 0xf803, 0 }, { 0xf800, 0 }, { 0xf801, 0 }, { 0xf802, 0 },	/* SECVID TSB */
		/* 64-bit addressing: CP VSC GRAS RB PC HLSQ VFD VPC UCHE SP TPL1 SECVID */
		{ 0x0842, 1 }, { 0x0c01, 1 }, { 0x8601, 1 }, { 0x8e05, 1 }, { 0x9e01, 1 }, { 0xbe05, 1 },
		{ 0xa601, 1 }, { 0x9601, 1 }, { 0x0e00, 1 }, { 0xae01, 1 }, { 0xb601, 1 }, { 0xf810, 1 },
		{ 0x0011, 3 },				/* RBBM_GBIF_CLIENT_QOS_CNTL */
		{ 0x050b, 0xffffffff },			/* RBBM_PERFCTR_GPU_BUSY_MASKED */
		/* UCHE: write range max, trap base, write-through base (trap 0x1fffffffff000) */
		{ 0x0e05, 0xffffffc0 }, { 0x0e06, 0x1ffff }, { 0x0e09, 0xfffff000 }, { 0x0e0a, 0x1ffff },
		{ 0x0e07, 0xfffff000 }, { 0x0e08, 0x1ffff },
		{ 0x0e0b, 0x100000 }, { 0x0e0c, 0 },
		{ 0x0e18, 0x804 }, { 0x0e17, 0x4 },	/* UCHE_FILTER_CNTL, CACHE_WAYS */
		{ 0x08c2, 0x02000140 }, { 0x08c1, 0x8040362c }, { 0x08c3, 128 },	/* ROQ, mem pool */
		{ 0x098d, 1 }, { 0x0500, 1 },		/* CP_AHB_CNTL, RBBM_PERFCTR_CNTL */
		{ 0x0e19, 4 },				/* UCHE_CLIENT_PF (GPU-36: match Mesa/HakiosMetal=4) */
		{ 0x08d0, 0 },				/* CP_PERFCTR_CP_SEL[0]: always count */
		{ 0x0534, 0 },
		{ 0x8e50, 1 },				/* GPU-13: RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE */
	};
	for (unsigned i = 0; i < sizeof(init) / sizeof(init[0]); i++)
		wr32(GREG(init[i][0]), init[i][1]);
	/* Per-chip UCHE GMEM end, hang detect cycles, PC_DBG_ECO_CNTL, bicubic table, and UBWC NC_MODE_CNTL */
	wr32(GREG(0x0e0d), 0x100000u + a6_chip->gmem_size - 1u);
	wr32(GREG(0x0e0e), 0);
	wr32(GREG(0x001f), (1u << 30) | a6_chip->hang_detect_cycles);
	wr32(GREG(0x9e00), a6_chip->pc_dbg_eco_cntl);
	if (a6_chip->has_bicubic) {
		wr32(GREG(0xb608), 0);
		wr32(GREG(0xb609), 0x3fe05ff4u);
		wr32(GREG(0xb60a), 0x3fa0ebeeu);
		wr32(GREG(0xb60b), 0x3f5193edu);
		wr32(GREG(0xb60c), 0x3f0243f0u);
	}
	wr32(GREG(0x8e08), a6_chip->rb_nc_mode_cntl);
	wr32(GREG(0xb604), a6_chip->tpl1_nc_mode_cntl);
	wr32(GREG(0xae02), a6_chip->sp_nc_mode_cntl);
	wr32(GREG(0x0e01), a6_chip->uche_mode_cntl);
#ifdef KERNEL
	{
		int ba = 0;
		if (PE_parse_boot_argn("sweetgpuhwcg", &ba, sizeof(ba)))
			a6_hwcg = ba != 0 ? 1 : 0;
		if (PE_parse_boot_argn("sweetgpuprotect", &ba, sizeof(ba)))
			a6_cp_protect = ba != 0 ? 1 : 0;
	}
#endif
	if (a6_hwcg)
		a6_set_hwcg(true);
	if (a6_cp_protect)
		a6_set_cp_protect(true);
	if (a6_irq_mask)
		a6_irq_enable(a6_irq_mask);	/* 0999: a soft reset cleared it */

	uint32_t len;
	const uint8_t *sqe = a6_firmware(a6_fw_sqe, &len);
	if (!sqe || len < 8 || len > 0x10000)
		return -1;
	a6_write(a6_pool_pa(g, A6_OFF_SQE), sqe + 4, (len - 4 + 3) & ~3u);	/* minus the first dword */
	wr32(GREG(CP_SQE_INSTR_BASE), (uint32_t)A6_GVA_SQE);
	wr32(GREG(CP_SQE_INSTR_BASE + 1), 0);
	wr32(GREG(CP_RB_BASE), (uint32_t)a6_pool_va(A6_OFF_RING));
	wr32(GREG(CP_RB_BASE + 1), 0);
	unsigned long pflags = a6_preempt_lock();
	g->cur_ring = 0;
	g->next_ring = 0;
	g->preempt_state = A6_PREEMPT_NONE;
	g->preempt_ready = false;
	g->preempt_dirty = false;
	g->kmd_amble_dw = 0;
	g->wptr = 0;
	g->rb[0].wptr = 0;
	g->rb[1].wptr = 0;
	a6_preempt_unlock(pflags);
	uint32_t zero_rptr[2] = { 0, 0 };
	a6_write(a6_pool_pa(g, A6_OFF_SCRATCH + A6_RPTR_OFF(0)), zero_rptr, sizeof(zero_rptr));
	if (g->preempt_pa != 0 && a6_chip->preempt_rec_size <= A6_PREEMPT_NP_OFF) {
		wr64_greg(CP_RB_RPTR_ADDR, a6_rptr_va(0));
		wr32(GREG(CP_RB_CNTL), A6_RB_CNTL_SHADOW);
		wr32(GREG(CP_PREEMPT_THRESHOLD), 0x200000u);
	} else {
		wr32(GREG(CP_RB_CNTL), A6_RB_CNTL_NOSHADOW);	/* 32K ring, 32-byte blocks, no rptr update */
	}
	/* ADRENO_APRIV: CP_APRIV_CNTL = kgsl A6XX_APRIV_DEFAULT (CD write/read, RB rptr wb, priv level, fetch, icache) */
	if (a6_chip->has_apriv)
		wr32(GREG(0x0844), (1u << 6) | (1u << 5) | (1u << 3) | (1u << 2) | (1u << 1) | 1u);
	wr32(GREG(CP_SQE_CNTL), 1);

	uint32_t me_init[] = { a6_pkt7(A6_CP_ME_INIT, 8), 0x2f, 3, 0x20000000, 0, 0, 0, 0, 0 };
	if (a6_ring(g, me_init, 9, "me_init", 1000))
		return -1;
	if (resume ? zap_resume() : zap_load(g))
		return -1;
	uint32_t secure[] = { a6_pkt7(A6_CP_SET_SECURE_MODE, 1), 0 };
	if (a6_ring(g, secure, 2, "secure mode off", 1000))
		return -1;
	if (g->preempt_pa != 0 && a6_chip->preempt_rec_size <= A6_PREEMPT_NP_OFF) {
		/* GPU-13: initialize Ring 0 & Ring 1 preemption records and register Ring 0 save buffers */
		static const uint8_t zctr[128];
		a6_write(a6_pool_pa(g, A6_OFF_SCRATCH + A6_PREEMPT_CTR_OFF(0)), zctr, sizeof(zctr));
		for (unsigned r = 0; r < A6_NRINGS; r++) {
			struct a6_preempt_record rec;
			memset(&rec, 0, sizeof(rec));
			rec.magic = A6_PREEMPT_RECORD_MAGIC;
			rec.cntl = A6_RB_CNTL_SHADOW;
			rec.rptr_addr = a6_rptr_va(r);
			rec.rbase = a6_pool_va(a6_ring_off(r));
			rec.counter = 0;
			a6_write(a6_preempt_rec_pa(g, r), &rec, sizeof(rec));
		}
		/* Build KMD_AMBLE restore IB at A6_OFF_SCRATCH + A6_KMD_AMBLE_OFF (runs with protected mode OFF) */
		uint32_t amble[96];
		uint32_t aw = a6_emit_ctx_restore(amble);
		amble[aw++] = a6_pkt7(A6_CP_WAIT_FOR_IDLE, 0);
		a6_write(a6_pool_pa(g, A6_OFF_SCRATCH + A6_KMD_AMBLE_OFF), amble, 4ull * aw);
		g->kmd_amble_dw = aw;
		uint64_t amble_va = a6_pool_va(A6_OFF_SCRATCH + A6_KMD_AMBLE_OFF);
		uint64_t r0_rec = a6_preempt_rec_va(0);
		uint64_t r0_np  = a6_preempt_np_va(0);
		uint32_t pseudo[] = {
			a6_pkt7(A6_CP_SET_PSEUDO_REG, 15),
			0u, 0u, 0u,					/* SMMU_INFO = 0 (shared page table) */
			1u, (uint32_t)r0_rec, (uint32_t)(r0_rec >> 32),	/* NON_SECURE_SAVE_ADDR */
			2u, 0u, 0u,					/* SECURE_SAVE_ADDR = 0 */
			3u, (uint32_t)r0_np,  (uint32_t)(r0_np >> 32),	/* NON_PRIV_SAVE_ADDR */
			4u, 0u, 0u,					/* COUNTER = 0 (skip perf counter save/restore) */
			a6_pkt7(A6_CP_SET_AMBLE, 3),
			(uint32_t)amble_va, (uint32_t)(amble_va >> 32),
			(aw & 0xfffffu) | (3u << 20),			/* KMD_AMBLE_TYPE */
		};
		if (a6_ring(g, pseudo, 20, "preempt_init", 500) == 0) {
			g->preempt_ready = true;
			a6_log("preempt: dual-ring ready (rec0 0x%llx rec1 0x%llx amble 0x%llx/%udw, mode %d)\n",
			    r0_rec, a6_preempt_rec_va(1), amble_va, aw, a6_preempt_mode);
		} else {
			a6_log("preempt: CP_SET_PSEUDO_REG failed, staying single-ring\n");
		}
	}
	return 0;
}

int a6_power_up(struct a6_gpu *g)
{
	if (!a6_board_addrs_init())
		return -1;
	if (power_cx() || gmu_boot(g) || gmu_hfi(g) || gpu_cp(g))
		return -1;
	return 0;
}

static void branch_off(const char *name, uint64_t reg)
{
	wr32(reg, rd32(reg) & ~1u);
	int rc = wait_bit(reg, 1u << 31, 1, 10);
	if (rc)
		a6_log("%s off = %x (still on)\n", name, rd32(reg));
}

/* 1623 (PWR-02): Adreno 620 GMU slumber + GX/CX GDSC collapse (under sweet_gpu_lock). */
int a6_slumber(struct a6_gpu *g)
{
	if (!a6_cx_up())
		return 0;
	if (!a6_all_fences_done(g) || g->preempt_state != A6_PREEMPT_NONE)
		return -1;
	if (a6_gx_up() && wait_bit(GREG(RBBM_STATUS), 0xfffffffeu, 0, 100))
		return -1;
	a6_irq_enable(0);
	(void)a6_irq_ack();
	/* Clear OOB_GPU_SET and ask GMU to prepare slumber (HFI msg 33). */
	wr32(GMU_REG(GMU_H2G_SET), 1u << a6_chip->oob_gpu_clr_bit);
	uint32_t msg[4] = { 0, 0, 0, 0 };
	int hrc = hfi_send(g, 33, msg, 3);
	(void)wait_bit(GPUCC + GPUCC_GX_GDSCR, 1u << 31, 0, 200);
	(void)wait_bit(RSCC_REG(0x0101), 0xffffffffu, 0, 50);
	wr32(GMU_REG(GMU_SYSRESET), 1);
	branch_off("gpucc cx_gmu", GPUCC + GPUCC_CX_GMU);
	branch_off("gpucc cxo", GPUCC + GPUCC_CXO);
	branch_off("gpucc ahb", GPUCC + GPUCC_AHB);
	uint64_t gdsc = GPUCC + GPUCC_CX_GDSCR;
	wr32(gdsc, rd32(gdsc) | 1u);
	(void)wait_bit(gdsc, 1u << 31, 0, 100);
	uint32_t gx = rd32(GPUCC + GPUCC_GX_GDSCR);
	uint32_t cx = rd32(gdsc);
	if (a6_chip->gpucc.hlos1_vote_smmu)
		branch_off("gpucc hlos1_vote_gpu_smmu", GPUCC + a6_chip->gpucc.hlos1_vote_smmu);
	branch_off("gcc gpu_snoc_dvm_gfx", GCC + a6_chip->gcc.snoc_dvm_gfx);
	branch_off("gcc gpu_memnoc_gfx", GCC + a6_chip->gcc.memnoc_gfx);
	branch_off("gcc ddrss_gpu_axi", GCC + a6_chip->gcc.ddrss_gpu_axi);
	a6_log("slumber: hfi %d, gx_gdsc %x cx_gdsc %x\n", hrc, gx, cx);
	return 0;
}

/* 1623 (PWR-02): Wake Adreno 620 from GMU slumber (keeps g->pool_pa page tables & fence monotonic). */
int a6_wake(struct a6_gpu *g)
{
	a6_log("wake: power_cx\n");
	if (power_cx())
		return -1;
	smmu_bank(g->gmu_smr, g->gmu_cb, GMEM_L1(g), false, a6_sid_gmu, a6_mask_gmu);
	if (g->gmu_smr4 >= 0) {
		wr32(S2CR(g->gmu_smr4), (uint32_t)g->gmu_cb);
		wr32(SMR(g->gmu_smr4), (1u << 31) | (a6_mask_gmu_aux << 16) | a6_sid_gmu_aux);
	}
	smmu_bank(g->gpu_smr, g->gpu_cb, a6_pool_pa(g, A6_OFF_GT_L1), true, a6_sid_gpu, a6_mask_gpu);
	zero_pa(GMEM_HFI(g), 0x1000);
	g->hfi_seq = 0;
	if (gmu_boot_core(g) || gmu_hfi(g) || gpu_cp_init(g, true))
		return -1;
	a6_tlb_flush(g);
	return 0;
}

/* ---- 2D blit (turnip's r2d path for vkCmdBlitImage, captured on the A640) ---- */

/* The A640 state turnip writes before any work (tu6_init_hw + the device's magic registers). */
static const uint32_t blit_init[][2] = {
	/* 0904: Mesa freedreno_devices.py FD620 raw_magic_regs (PC/VFD power 0, TPL1 0x01008000, SP chicken 0x400,
	 * SP_DBG_ECO 0x01000000, RB_RBP_CNTL 0) instead of the A640's */
	{ 0x9804, 0x1f }, { 0x9805, 0 }, { 0xa0f8, 0 }, { 0xb600, 0x01008000 }, { 0x8600, 0 },
	{ 0xae03, 0x400 }, { 0xae00, 0x01000000 }, { 0xbe04, 0 }, { 0x9600, 0x2000000 }, { 0x0e12, 1 },
	{ 0x8e01, 0 }, { 0x8e04, 0x4100000 }, { 0xae04, 0 }, { 0xae0f, 0x3f }, { 0xb605, 0x44 },
	{ 0xbe00, 0x80 }, { 0xbe01, 0 }, { 0xab20, 0 }, { 0xb182, 0 }, { 0xbb11, 0 }, { 0xa9a8, 0 },
	{ 0xab00, 5 }, { 0xa009, 3 }, { 0x8811, 0x10 }, { 0x8110, 0 }, { 0x8818, 0 }, { 0x8819, 0 },
	{ 0x881a, 0 }, { 0x881b, 0 }, { 0x881c, 0 }, { 0x881d, 0 }, { 0x881e, 0 }, { 0x88f0, 0 },
	{ 0x9236, 0 }, { 0x9300, 0 }, { 0x9306, 1 }, { 0xb183, 0 }, { 0x80af, 0 }, { 0x8099, 0 },
	{ 0x980a, 0 }, { 0x9210, 0 }, { 0x9211, 0 }, { 0x9602, 0 }, { 0x9e72, 0 }, { 0xb309, 0xa2 },
	{ 0xb986, 0xfc }, { 0xa007, 0 }, { 0x8864, 0 }, { 0xb800, 0x102 },
};

#define EV_CACHE_FLUSH_TS	0x04
#define EV_PC_CCU_INVALIDATE_COLOR 0x19
#define EV_PC_CCU_FLUSH_DEPTH_TS 0x1c
#define EV_PC_CCU_FLUSH_COLOR_TS 0x1d
#define EV_CACHE_INVALIDATE	0x31

uint32_t a6_blit_begin(const struct a6_gpu *g, uint32_t *dw)
{
	(void)g;
	uint32_t n = 0;
	uint64_t border = a6_pool_va(A6_OFF_SCRATCH + 0x800), ts = a6_pool_va(A6_OFF_SCRATCH + 0x900);
#define EV(e)		do { dw[n++] = a6_pkt7(A6_CP_EVENT_WRITE, 1); dw[n++] = (e); } while (0)
#define EV_TS(e)	do { dw[n++] = a6_pkt7(A6_CP_EVENT_WRITE, 4); dw[n++] = (e); dw[n++] = (uint32_t)ts; \
			     dw[n++] = (uint32_t)(ts >> 32); dw[n++] = 0; } while (0)
#define REG(r, v)	do { dw[n++] = a6_pkt4((r), 1); dw[n++] = (v); } while (0)
	EV(EV_CACHE_INVALIDATE);
	REG(0xbb08, 0xfffff);		/* SP_UPDATE_CNTL */
	dw[n++] = a6_pkt7(A6_CP_WAIT_FOR_IDLE, 0);
	for (unsigned i = 0; i < sizeof(blit_init) / sizeof(blit_init[0]); i++)
		REG(blit_init[i][0], blit_init[i][1]);
	REG(0x8e07, a6_chip->rb_ccu_cntl);	/* RB_CCU_CNTL: sysmem CCU layout from catalog */
	dw[n++] = a6_pkt4(0xb302, 2);	/* TPL1_GFX_BORDER_COLOR_BASE */
	dw[n++] = (uint32_t)border;
	dw[n++] = (uint32_t)(border >> 32);
	dw[n++] = a6_pkt4(0xb180, 2);	/* TPL1_CS_BORDER_COLOR_BASE */
	dw[n++] = (uint32_t)border;
	dw[n++] = (uint32_t)(border >> 32);
	EV_TS(EV_PC_CCU_FLUSH_COLOR_TS);
	EV(EV_PC_CCU_INVALIDATE_COLOR);
	EV(EV_CACHE_INVALIDATE);
	dw[n++] = a6_pkt7(A6_CP_WAIT_FOR_IDLE, 0);
	return n;
}

uint32_t a6_blit_one(const struct a6_gpu *g, const struct a6_blit *b, uint32_t *dw, bool barrier)
{
	(void)g;
	uint32_t n = 0;
	uint64_t ts = a6_pool_va(A6_OFF_SCRATCH + 0x900);
	if (barrier) {
		EV_TS(EV_PC_CCU_FLUSH_COLOR_TS);
		dw[n++] = a6_pkt7(A6_CP_WAIT_FOR_IDLE, 0);
	}

	/*
	 * Blend: colour src * SRC_ALPHA + dst * ONE_MINUS_SRC_ALPHA, alpha src + dst * (1 - src alpha). RB_A2D_PIXEL_CNTL
	 * (Mesa a6xx.xml): PIXEL_OP 1:0 (1 blending), COLOR_SRC_FACTOR 10:6, COLOR_BLEND_OP 13:11, COLOR_DST_FACTOR 18:14,
	 * ALPHA_SRC_FACTOR 23:19, ALPHA_BLEND_OP 26:24, ALPHA_DST_FACTOR 31:27; factors ONE 1, SRC_ALPHA 6,
	 * ONE_MINUS_SRC_ALPHA 7, op ADD 0. 1263 premul: colour src * ONE (CA's surfaces are premultiplied).
	 */
	REG(0x8c01, !b->blend ? 0 : b->premul ? 0x3809c041 : 0x3809c181);	/* RB_A2D_PIXEL_CNTL */
	uint32_t cntl = 0x00f03000 | (b->clip ? 1u << 16 : 0);
	REG(0x8c00, cntl);		/* RB_A2D_BLT_CNTL: 8888 UNORM, mask f, SCISSOR */
	REG(0x8400, cntl);		/* GRAS_A2D_BLT_CNTL */
	if (b->clip) {
		dw[n++] = a6_pkt4(0x840a, 2);	/* GRAS_A2D_SCISSOR_TL, _BR (inclusive) */
		dw[n++] = b->cx0 | (b->cy0 << 16);
		dw[n++] = b->cx1 | (b->cy1 << 16);
	}
	REG(0xacc0, 0xf180);		/* SP_A2D_OUTPUT_INFO */
	dw[n++] = a6_pkt4(0x8405, 2);	/* GRAS_A2D_DEST_TL, _BR (inclusive) */
	dw[n++] = b->dx | (b->dy << 16);
	dw[n++] = (b->dx + b->dw - 1) | ((b->dy + b->dh - 1) << 16);
	dw[n++] = a6_pkt4(0x8401, 4);	/* GRAS_A2D_SRC_XMIN..YMAX, 24.8 fixed, inclusive */
	dw[n++] = b->sx << 8;
	dw[n++] = (b->sx + b->sw - 1) << 8;
	dw[n++] = b->sy << 8;
	dw[n++] = (b->sy + b->sh - 1) << 8;
	dw[n++] = a6_pkt4(0xb4c0, 5);	/* TPL1_A2D_SRC_TEXTURE_INFO, SIZE, BASE, PITCH */
	if (b->ubwc) {
		uint64_t data = b->src_iova + b->ubwc_data;
		uint64_t flag = b->src_iova + b->ubwc_meta;
		/* 1324: 8888, TILE6_3 (0x300), WZYX (0), FLAGS (0x1000), UNK20|UNK22 */
		dw[n++] = 0x00501330 | (b->filter ? 0x10000 : 0);
		dw[n++] = b->src_w | (b->src_h << 15);
		dw[n++] = (uint32_t)data;
		dw[n++] = (uint32_t)(data >> 32);
		dw[n++] = b->ubwc_data_pitch << 3;
		dw[n++] = a6_pkt4(0xb4ca, 3);	/* TPL1_A2D_SRC_TEXTURE_FLAG_BASE, _PITCH */
		dw[n++] = (uint32_t)flag;
		dw[n++] = (uint32_t)(flag >> 32);
		dw[n++] = (b->ubwc_meta_pitch >> 6) & 0xffu;
	} else {
		dw[n++] = 0x00500430 | (b->filter ? 0x10000 : 0);	/* 8888, linear, WXYZ, UNK20|UNK22 */
		dw[n++] = b->src_w | (b->src_h << 15);
		dw[n++] = (uint32_t)b->src_iova;
		dw[n++] = (uint32_t)(b->src_iova >> 32);
		dw[n++] = b->src_pitch << 3;
		dw[n++] = a6_pkt4(0xb4ca, 3);	/* TPL1_A2D_SRC_TEXTURE_FLAG_BASE, _PITCH */
		dw[n++] = (uint32_t)b->src_iova;
		dw[n++] = (uint32_t)(b->src_iova >> 32);
		dw[n++] = 0;
	}
	dw[n++] = a6_pkt4(0x8c17, 4);	/* RB_A2D_DEST_BUFFER_INFO, BASE, PITCH (64 B units) */
	dw[n++] = 0x430;
	dw[n++] = (uint32_t)b->dst_iova;
	dw[n++] = (uint32_t)(b->dst_iova >> 32);
	dw[n++] = b->dst_pitch >> 6;
	dw[n++] = a6_pkt4(0x8c20, 3);	/* RB_A2D_DEST_FLAG_BUFFER_BASE, _PITCH */
	dw[n++] = (uint32_t)b->dst_iova;
	dw[n++] = (uint32_t)(b->dst_iova >> 32);
	dw[n++] = 0;
	dw[n++] = a6_pkt7(A6_CP_BLIT, 1);
	dw[n++] = 3;			/* BLIT_OP_SCALE */
	return n;
}

uint32_t a6_blit_end(const struct a6_gpu *g, uint32_t *dw)
{
	(void)g;
	uint32_t n = 0;
	uint64_t ts = a6_pool_va(A6_OFF_SCRATCH + 0x900);
	EV_TS(EV_PC_CCU_FLUSH_COLOR_TS);
	EV_TS(EV_CACHE_FLUSH_TS);
#undef EV
#undef EV_TS
#undef REG
	return n;
}

uint32_t a6_blit_ib(const struct a6_gpu *g, const struct a6_blit *b, uint32_t *dw)
{
	uint32_t n = a6_blit_begin(g, dw);
	n += a6_blit_one(g, b, dw + n, false);
	n += a6_blit_end(g, dw + n);
	return n;
}
#endif
