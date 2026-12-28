/*
 * nami_board_dt.c — Runtime board metadata & SoC address/IRQ/stream table (SYS-11 + SYS-13).
 *
 * Reads /chosen/nami-board (ADT) and ABL's live Linux FDT (handed off via the
 * NAMIFDT trailer below shimlog) once in PE_init_platform(FALSE, ...) right
 * after SecureDTInit() (before arm_vm_init()), copying all values into static
 * kernel buffers.
 *
 * Precedence: /chosen/nami-board (device.toml) always wins over live FDT.
 * Live FDT fills every SoC PA, IRQ, and SMMU stream key not explicitly set in
 * /chosen/nami-board, and cross-checks keys present in both (recording any
 * disagreement in nami.board.fdt_diff).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI) || defined(ARM64_BOARD_CONFIG_SWEET)

#include <kern/debug.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/boot.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/nami_board.h>
#include <pexpert/arm64/nami_board_gen.h>
#include "../../bsd/dev/nami/core/nami_fdt.h"
#include "../../bsd/dev/nami/core/nami_cpu_topo.h"
#include "../../bsd/dev/nami/core/nami_battery_profile.h"

#define NAMI_BOARD_STR_MAX      128
#define NAMI_BOARD_DEFAULTS_MAX 1024

static char nami_dt_codename[64];
static char nami_dt_model[NAMI_BOARD_STR_MAX];
static char nami_dt_soc[64];
static char nami_dt_gpu_model[64];
static char nami_dt_boot_fish[32];
static char nami_dt_wlan_bdf[64];
static char nami_dt_defaults[NAMI_BOARD_DEFAULTS_MAX];
static char nami_dt_source[32] = "uninit";
static char nami_dt_missing[1024];
static bool nami_dt_missing_trunc = false;

static char nami_dt_fdt_counts[128];
static char nami_dt_fdt_diff[1024];
static bool nami_dt_fdt_diff_trunc = false;

static uint64_t nami_dt_pa[NAMI_PA_COUNT];
static bool nami_dt_pa_valid[NAMI_PA_COUNT];

static uint32_t nami_dt_irq[NAMI_IRQ_COUNT];
static bool nami_dt_irq_valid[NAMI_IRQ_COUNT];

static uint32_t nami_dt_stream_sid[NAMI_STREAM_COUNT];
static uint32_t nami_dt_stream_mask[NAMI_STREAM_COUNT];
static bool nami_dt_stream_valid[NAMI_STREAM_COUNT];

static bool nami_dt_initialized = false;

static uint64_t nami_boot_video_pa;
static uint32_t nami_boot_video_w;
static uint32_t nami_boot_video_h;
static uint32_t nami_boot_video_stride;
static uint64_t nami_boot_dram_base;
static uint64_t nami_boot_dram_size;

static struct nami_audio_cfg nami_dt_audio;
static bool nami_dt_audio_valid = false;

static struct nami_battery_profile nami_dt_batt;
static bool nami_dt_batt_valid = false;

static struct nami_cpu_topo nami_dt_cpu_topo;
static uint64_t nami_dt_isar1;
static uint64_t nami_dt_isar2;
static bool nami_dt_hw_pac = false;
static bool nami_dt_force_nopac = false;
static bool nami_dt_nopac_compat = true;

static const char *const nami_pa_dt_names[NAMI_PA_COUNT] = {
#define NAMI_PA_NAME(name, prop, val) [NAMI_PA_##name] = prop,
	NAMI_PA_LIST(NAMI_PA_NAME)
#undef NAMI_PA_NAME
};

static const char *const nami_irq_dt_names[NAMI_IRQ_COUNT] = {
#define NAMI_IRQ_NAME(name, prop, val) [NAMI_IRQ_##name] = prop,
	NAMI_IRQ_LIST(NAMI_IRQ_NAME)
#undef NAMI_IRQ_NAME
};

static const char *const nami_stream_dt_names[NAMI_STREAM_COUNT] = {
#define NAMI_STREAM_NAME(name, prop, sid, mask) [NAMI_STREAM_##name] = prop,
	NAMI_STREAM_LIST(NAMI_STREAM_NAME)
#undef NAMI_STREAM_NAME
};

static void
nami_copy_cstr(char *dst, size_t dst_len, const char *src)
{
	size_t n;

	if (dst_len == 0) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	n = strlen(src);
	if (n >= dst_len) {
		n = dst_len - 1;
	}
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static void
nami_copy_dt_str(DTEntry entry, const char *prop_name, char *dst, size_t dst_len)
{
	void const *prop = NULL;
	unsigned int size = 0;

	if (dst_len == 0) {
		return;
	}
	dst[0] = '\0';
	if (SecureDTGetProperty(entry, prop_name, &prop, &size) != kSuccess ||
	    prop == NULL || size == 0) {
		return;
	}
	if (size >= dst_len) {
		size = (unsigned int)(dst_len - 1);
	}
	memcpy(dst, prop, size);
	dst[size] = '\0';
}

static void
nami_buf_append_token(char *buf, size_t cap, bool *trunc, const char *tok)
{
	if (*trunc || tok == NULL) {
		return;
	}
	size_t cur = strlen(buf);
	size_t tlen = strlen(tok);
	size_t need = (cur ? 1 : 0) + tlen;
	if (cur + need + 5 >= cap) {
		if (cur + 5 <= cap) {
			memcpy(buf + cur, " ...", 5);
		}
		*trunc = true;
		return;
	}
	if (cur) {
		buf[cur++] = ' ';
	}
	memcpy(buf + cur, tok, tlen);
	buf[cur + tlen] = '\0';
}

static bool
nami_is_digit(char c)
{
	return c >= '0' && c <= '9';
}

static char
nami_tolower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool
nami_starts_with_ci(const char *s, const char *pfx)
{
	while (*pfx != '\0') {
		if (nami_tolower(*s++) != nami_tolower(*pfx++)) {
			return false;
		}
	}
	return true;
}

static bool
nami_board_is_qcom_soc(const char *soc)
{
	if (soc == NULL || soc[0] == '\0') {
		return false;
	}
	return nami_starts_with_ci(soc, "qcom") ||
	       (nami_starts_with_ci(soc, "sm") && nami_is_digit(soc[2])) ||
	       (nami_starts_with_ci(soc, "sc") && nami_is_digit(soc[2])) ||
	       (nami_starts_with_ci(soc, "sdm") && nami_is_digit(soc[3])) ||
	       (nami_starts_with_ci(soc, "msm") && nami_is_digit(soc[3])) ||
	       (nami_starts_with_ci(soc, "apq") && nami_is_digit(soc[3])) ||
	       (nami_starts_with_ci(soc, "mdm") && nami_is_digit(soc[3])) ||
	       (nami_starts_with_ci(soc, "qcs") && nami_is_digit(soc[3])) ||
	       (nami_starts_with_ci(soc, "qcm") && nami_is_digit(soc[3]));
}

static void
nami_append_missing(const char *key)
{
	nami_buf_append_token(nami_dt_missing, sizeof(nami_dt_missing),
	    &nami_dt_missing_trunc, key);
}

static char *
nami_fmt_u64(char *p, char *end, uint64_t val, bool hex)
{
	char tmp[24];
	int n = 0;
	if (hex) {
		if (p + 2 < end) {
			*p++ = '0';
			*p++ = 'x';
		}
		if (val == 0) {
			tmp[n++] = '0';
		} else {
			while (val != 0 && n < (int)sizeof(tmp)) {
				unsigned d = (unsigned)(val & 0xfULL);
				tmp[n++] = (char)(d < 10 ? ('0' + d) : ('a' + d - 10));
				val >>= 4;
			}
		}
	} else {
		if (val == 0) {
			tmp[n++] = '0';
		} else {
			while (val != 0 && n < (int)sizeof(tmp)) {
				tmp[n++] = (char)('0' + (val % 10ULL));
				val /= 10ULL;
			}
		}
	}
	while (n > 0 && p + 1 < end) {
		*p++ = tmp[--n];
	}
	*p = '\0';
	return p;
}

static char *
nami_fmt_str(char *p, char *end, const char *s)
{
	while (*s && p + 1 < end) {
		*p++ = *s++;
	}
	*p = '\0';
	return p;
}

static void
nami_append_fdt_diff_u64(const char *key, uint64_t adt_val, uint64_t fdt_val, bool hex)
{
	char item[128];
	char *p = item;
	char *end = item + sizeof(item);
	p = nami_fmt_str(p, end, key);
	p = nami_fmt_str(p, end, "(adt=");
	p = nami_fmt_u64(p, end, adt_val, hex);
	p = nami_fmt_str(p, end, ",fdt=");
	p = nami_fmt_u64(p, end, fdt_val, hex);
	p = nami_fmt_str(p, end, ")");
	nami_buf_append_token(nami_dt_fdt_diff, sizeof(nami_dt_fdt_diff),
	    &nami_dt_fdt_diff_trunc, item);
}

static void
nami_append_fdt_diff_stream(const char *key, uint32_t asid, uint32_t amask,
    uint32_t fsid, uint32_t fmask)
{
	char item[160];
	char *p = item;
	char *end = item + sizeof(item);
	p = nami_fmt_str(p, end, key);
	p = nami_fmt_str(p, end, "(adt=");
	p = nami_fmt_u64(p, end, asid, true);
	p = nami_fmt_str(p, end, "/");
	p = nami_fmt_u64(p, end, amask, true);
	p = nami_fmt_str(p, end, ",fdt=");
	p = nami_fmt_u64(p, end, fsid, true);
	p = nami_fmt_str(p, end, "/");
	p = nami_fmt_u64(p, end, fmask, true);
	p = nami_fmt_str(p, end, ")");
	nami_buf_append_token(nami_dt_fdt_diff, sizeof(nami_dt_fdt_diff),
	    &nami_dt_fdt_diff_trunc, item);
}

void
nami_board_init_dt(void)
{
	DTEntry entry = NULL;

	if (nami_dt_initialized) {
		return;
	}
	nami_dt_initialized = true;
	nami_dt_missing[0] = '\0';
	nami_dt_missing_trunc = false;
	nami_dt_fdt_diff[0] = '\0';
	nami_dt_fdt_diff_trunc = false;
	nami_dt_fdt_counts[0] = '\0';

	for (unsigned int i = 0; i < NAMI_PA_COUNT; i++) {
		nami_dt_pa[i] = 0;
		nami_dt_pa_valid[i] = false;
	}
	for (unsigned int i = 0; i < NAMI_IRQ_COUNT; i++) {
		nami_dt_irq[i] = 0;
		nami_dt_irq_valid[i] = false;
	}
	for (unsigned int i = 0; i < NAMI_STREAM_COUNT; i++) {
		nami_dt_stream_sid[i] = 0;
		nami_dt_stream_mask[i] = 0;
		nami_dt_stream_valid[i] = false;
	}

	/* Capture boot_args.Video and XNU DRAM range for drivers (PE_state is not in arm64 kext exports). */
	if (PE_state.bootArgs != NULL) {
		const boot_args *ba = (const boot_args *)PE_state.bootArgs;
		nami_boot_video_pa = (uint64_t)ba->Video.v_baseAddr;
		nami_boot_video_w = (uint32_t)ba->Video.v_width;
		nami_boot_video_h = (uint32_t)ba->Video.v_height;
		nami_boot_video_stride = (uint32_t)ba->Video.v_rowBytes;
		nami_boot_dram_base = ba->physBase;
		nami_boot_dram_size = ba->memSize;
	}

	/* Probe ARMv8.3+ / ARMv8.6+ / ARMv9 hardware PAC once at early boot (SYS-21, SYS-44).
	 * S3_0_C0_C6_2 is ID_AA64ISAR2_EL1 (RES0 on pre-v8.6 silicon, carries APA3/GPA3 QARMA3 PAC). */
	nami_dt_isar1 = __builtin_arm_rsr64("ID_AA64ISAR1_EL1");
	nami_dt_isar2 = __builtin_arm_rsr64("S3_0_C0_C6_2");
	nami_dt_hw_pac = nami_pac_has_pac(nami_dt_isar1, nami_dt_isar2);
	{
		uint32_t force_nopac = 0;
		(void)PE_parse_boot_argn("nami.sec.force_nopac", &force_nopac, sizeof(force_nopac));
		nami_dt_force_nopac = (force_nopac != 0);
	}
	nami_dt_nopac_compat = nami_pac_compute_nopac_compat(nami_dt_hw_pac, nami_dt_force_nopac);

	/* Parse ABL's live Linux FDT if the boot shim handed it over below shimlog. */
	bool has_fdt = nami_fdt_init_from_boot_args(PE_state.bootArgs, false);
	if (has_fdt) {
		(void)nami_cpu_topo_parse_fdt(&nami_dt_cpu_topo);
	} else {
		memset(&nami_dt_cpu_topo, 0, sizeof(nami_dt_cpu_topo));
	}

	if (SecureDTLookupEntry(NULL, "/chosen/nami-board", &entry) != kSuccess ||
	    entry == NULL) {
		nami_copy_cstr(nami_dt_source, sizeof(nami_dt_source), "missing");
		panic("NAMI BOARD: /chosen/nami-board missing from device tree (repack boot image with device.toml)");
	}

	bool had_missing = false;
	uint32_t adt_count = 0;
	uint32_t fdt_count = 0;
	uint32_t fdt_resolved = 0;
	uint32_t fdt_diffs = 0;

	nami_copy_dt_str(entry, "codename", nami_dt_codename, sizeof(nami_dt_codename));
	nami_copy_dt_str(entry, "model", nami_dt_model, sizeof(nami_dt_model));
	nami_copy_dt_str(entry, "soc", nami_dt_soc, sizeof(nami_dt_soc));
	nami_copy_dt_str(entry, "gpu-model", nami_dt_gpu_model, sizeof(nami_dt_gpu_model));
	nami_copy_dt_str(entry, "boot-fish", nami_dt_boot_fish, sizeof(nami_dt_boot_fish));
	nami_copy_dt_str(entry, "wlan-board-data", nami_dt_wlan_bdf, sizeof(nami_dt_wlan_bdf));
	nami_copy_dt_str(entry, "default-boot-args", nami_dt_defaults, sizeof(nami_dt_defaults));

	/* Optional [audio] board config packed by tools/mkadt.py (SYS-15). */
	nami_dt_audio_valid = false;
	memset(&nami_dt_audio, 0, sizeof(nami_dt_audio));
	{
		void const *aprop = NULL;
		unsigned int asz = 0;
		if (SecureDTGetProperty(entry, "audio-cfg", &aprop, &asz) == kSuccess &&
		    aprop != NULL && asz == NAMI_AUDIO_CFG_WORDS * sizeof(uint32_t)) {
			uint32_t w[NAMI_AUDIO_CFG_WORDS];
			memcpy(w, aprop, sizeof(w));
			if (w[0] == NAMI_AUDIO_CFG_MAGIC) {
				struct nami_audio_port_cfg *ports[2] = { &nami_dt_audio.rx, &nami_dt_audio.tx };
				for (unsigned p = 0; p < 2u; p++) {
					const uint32_t *pw = &w[1u + p * NAMI_AUDIO_PORT_WORDS];
					ports[p]->port_id         = (uint16_t)pw[0];
					ports[p]->group_id        = (uint16_t)pw[1];
					ports[p]->group_enable    = pw[2];
					ports[p]->group_slot_mask = pw[3];
					ports[p]->clk_id          = pw[4];
					ports[p]->rate            = pw[5];
					ports[p]->channels        = (uint16_t)pw[6];
					ports[p]->bits            = (uint16_t)pw[7];
					ports[p]->slots           = (uint16_t)pw[8];
					ports[p]->slot_bits       = (uint16_t)pw[9];
					ports[p]->slot_mask       = pw[10];
					ports[p]->pin_bus         = (uint8_t)pw[11];
					ports[p]->pin_first       = (uint8_t)pw[12];
					ports[p]->pin_count       = (uint8_t)pw[13];
					ports[p]->pin_func        = (uint8_t)pw[14];
					ports[p]->pin_drive       = (uint8_t)pw[15];
					ports[p]->pin_pull        = (uint8_t)pw[16];
					for (unsigned k = 0; k < NAMI_AUDIO_MAX_SLOTS_OFF; k++) {
						ports[p]->slot_offsets[k] = (uint16_t)pw[17u + k];
					}
				}
				const uint32_t *mw = &w[1u + 2u * NAMI_AUDIO_PORT_WORDS];
				nami_dt_audio.mic_codec_addr       = mw[0];
				nami_dt_audio.mic_codec_reset_pin  = mw[1];
				nami_dt_audio.mic_codec_ldo_sid    = mw[2];
				nami_dt_audio.mic_codec_ldo_periph = mw[3];
				nami_copy_dt_str(entry, "audio-mic-codec",
				    nami_dt_audio.mic_codec, sizeof(nami_dt_audio.mic_codec));
				nami_dt_audio_valid = true;
			}
		}
	}

	/* Optional [battery] cell & charge chemistry profile packed by tools/mkadt.py (SYS-17). */
	nami_dt_batt_valid = false;
	memset(&nami_dt_batt, 0, sizeof(nami_dt_batt));
	{
		void const *bprop = NULL;
		unsigned int bsz = 0;
		if (SecureDTGetProperty(entry, "battery-profile", &bprop, &bsz) == kSuccess &&
		    bprop != NULL && bsz == sizeof(nami_dt_batt)) {
			memcpy(&nami_dt_batt, bprop, sizeof(nami_dt_batt));
			if (nami_battery_profile_valid(&nami_dt_batt)) {
				nami_dt_batt_valid = true;
			} else {
				memset(&nami_dt_batt, 0, sizeof(nami_dt_batt));
			}
		}
	}

	if (nami_dt_codename[0] == '\0') {
		nami_append_missing("codename");
		had_missing = true;
	}
	if (nami_dt_model[0] == '\0') {
		if (has_fdt && nami_fdt_model()[0] != '\0') {
			nami_copy_cstr(nami_dt_model, sizeof(nami_dt_model), nami_fdt_model());
		} else {
			nami_append_missing("model");
			had_missing = true;
		}
	}
	if (nami_dt_soc[0] == '\0') {
		nami_append_missing("soc");
		had_missing = true;
	}
	bool is_qcom = nami_board_is_qcom_soc(nami_dt_soc);
	if (nami_dt_defaults[0] == '\0' && is_qcom) {
		nami_append_missing("default-boot-args");
		had_missing = true;
	}

	for (unsigned int i = 0; i < NAMI_PA_COUNT; i++) {
		void const *prop = NULL;
		unsigned int size = 0;
		const char *name = nami_pa_dt_names[i];
		if (name == NULL) {
			continue;
		}
		bool adt_ok = false;
		uint64_t adt_val = 0;
		if (SecureDTGetProperty(entry, name, &prop, &size) == kSuccess &&
		    prop != NULL && size == sizeof(uint64_t)) {
			memcpy(&adt_val, prop, sizeof(adt_val));
			adt_ok = (adt_val != 0);
		}
		bool fdt_ok = false;
		uint64_t fdt_val = 0;
		if (has_fdt && nami_fdt_resolve_pa((nami_pa_id_t)i, &fdt_val)) {
			fdt_ok = true;
			fdt_resolved++;
		}
		if (adt_ok) {
			nami_dt_pa[i] = adt_val;
			nami_dt_pa_valid[i] = true;
			adt_count++;
			if (fdt_ok && fdt_val != adt_val) {
				nami_append_fdt_diff_u64(name, adt_val, fdt_val, true);
				fdt_diffs++;
			}
		} else if (fdt_ok) {
			nami_dt_pa[i] = fdt_val;
			nami_dt_pa_valid[i] = true;
			fdt_count++;
		} else if (is_qcom) {
			nami_append_missing(name);
			had_missing = true;
		}
	}

	for (unsigned int i = 0; i < NAMI_IRQ_COUNT; i++) {
		void const *prop = NULL;
		unsigned int size = 0;
		const char *name = nami_irq_dt_names[i];
		if (name == NULL) {
			continue;
		}
		bool adt_ok = false;
		uint32_t adt_val = 0;
		if (SecureDTGetProperty(entry, name, &prop, &size) == kSuccess &&
		    prop != NULL && size == sizeof(uint32_t)) {
			memcpy(&adt_val, prop, sizeof(adt_val));
			adt_ok = (adt_val != 0);
		}
		bool fdt_ok = false;
		uint32_t fdt_val = 0;
		if (has_fdt && nami_fdt_resolve_irq((nami_irq_id_t)i, &fdt_val)) {
			fdt_ok = true;
			fdt_resolved++;
		}
		if (adt_ok) {
			nami_dt_irq[i] = adt_val;
			nami_dt_irq_valid[i] = true;
			adt_count++;
			if (fdt_ok && fdt_val != adt_val) {
				nami_append_fdt_diff_u64(name, adt_val, fdt_val, false);
				fdt_diffs++;
			}
		} else if (fdt_ok) {
			nami_dt_irq[i] = fdt_val;
			nami_dt_irq_valid[i] = true;
			fdt_count++;
		} else if (is_qcom) {
			nami_append_missing(name);
			had_missing = true;
		}
	}

	for (unsigned int i = 0; i < NAMI_STREAM_COUNT; i++) {
		void const *prop = NULL;
		unsigned int size = 0;
		const char *name = nami_stream_dt_names[i];
		if (name == NULL) {
			continue;
		}
		/*
		 * 0 is a valid stream ID (e.g. GPU gfx3d_user = 0):
		 * presence is determined solely by the property existing.
		 */
		bool adt_ok = false;
		uint32_t pair[2] = { 0, 0 };
		if (SecureDTGetProperty(entry, name, &prop, &size) == kSuccess &&
		    prop != NULL && size == 2 * sizeof(uint32_t)) {
			memcpy(pair, prop, sizeof(pair));
			adt_ok = true;
		}
		bool fdt_ok = false;
		uint32_t fsid = 0, fmask = 0;
		if (has_fdt && nami_fdt_resolve_stream((nami_stream_id_t)i, &fsid, &fmask)) {
			fdt_ok = true;
			fdt_resolved++;
		}
		if (adt_ok) {
			nami_dt_stream_sid[i] = pair[0];
			nami_dt_stream_mask[i] = pair[1];
			nami_dt_stream_valid[i] = true;
			adt_count++;
			if (fdt_ok && (fsid != pair[0] || fmask != pair[1])) {
				nami_append_fdt_diff_stream(name, pair[0], pair[1], fsid, fmask);
				fdt_diffs++;
			}
		} else if (fdt_ok) {
			nami_dt_stream_sid[i] = fsid;
			nami_dt_stream_mask[i] = fmask;
			nami_dt_stream_valid[i] = true;
			fdt_count++;
		} else if (is_qcom) {
			nami_append_missing(name);
			had_missing = true;
		}
	}

	{
		char *p = nami_dt_fdt_counts;
		char *end = nami_dt_fdt_counts + sizeof(nami_dt_fdt_counts);
		p = nami_fmt_str(p, end, "adt=");
		p = nami_fmt_u64(p, end, adt_count, false);
		p = nami_fmt_str(p, end, " fdt=");
		p = nami_fmt_u64(p, end, fdt_count, false);
		p = nami_fmt_str(p, end, " fdt_resolved=");
		p = nami_fmt_u64(p, end, fdt_resolved, false);
		p = nami_fmt_str(p, end, " diff=");
		p = nami_fmt_u64(p, end, fdt_diffs, false);
	}

	const char *src = "adt";
	if (fdt_count > 0 && adt_count > 0) {
		src = had_missing ? "adt+fdt-partial" : "adt+fdt";
	} else if (fdt_count > 0) {
		src = had_missing ? "fdt-partial" : "fdt";
	} else {
		src = had_missing ? "adt-partial" : "adt";
	}
	nami_copy_cstr(nami_dt_source, sizeof(nami_dt_source), src);
}

bool
nami_soc_pa(nami_pa_id_t id, uint64_t *out_pa)
{
	if ((unsigned int)id >= NAMI_PA_COUNT || !nami_dt_pa_valid[id] || nami_dt_pa[id] == 0) {
		return false;
	}
	if (out_pa != NULL) {
		*out_pa = nami_dt_pa[id];
	}
	return true;
}

bool
nami_soc_irq(nami_irq_id_t id, uint32_t *out_intid)
{
	if ((unsigned int)id >= NAMI_IRQ_COUNT || !nami_dt_irq_valid[id] || nami_dt_irq[id] == 0) {
		return false;
	}
	if (out_intid != NULL) {
		*out_intid = nami_dt_irq[id];
	}
	return true;
}

bool
nami_soc_stream(nami_stream_id_t id, uint32_t *out_sid, uint32_t *out_mask)
{
	if ((unsigned int)id >= NAMI_STREAM_COUNT || !nami_dt_stream_valid[id]) {
		return false;
	}
	if (out_sid != NULL) {
		*out_sid = nami_dt_stream_sid[id];
	}
	if (out_mask != NULL) {
		*out_mask = nami_dt_stream_mask[id];
	}
	return true;
}

bool
nami_board_boot_video(uint64_t *out_pa, uint32_t *out_width, uint32_t *out_height, uint32_t *out_stride)
{
	if (nami_boot_video_pa == 0) {
		return false;
	}
	if (out_pa != NULL) {
		*out_pa = nami_boot_video_pa;
	}
	if (out_width != NULL) {
		*out_width = nami_boot_video_w;
	}
	if (out_height != NULL) {
		*out_height = nami_boot_video_h;
	}
	if (out_stride != NULL) {
		*out_stride = nami_boot_video_stride;
	}
	return true;
}

bool
nami_board_dram(uint64_t *out_phys_base, uint64_t *out_mem_size)
{
	if (nami_boot_dram_size == 0) {
		return false;
	}
	if (out_phys_base != NULL) {
		*out_phys_base = nami_boot_dram_base;
	}
	if (out_mem_size != NULL) {
		*out_mem_size = nami_boot_dram_size;
	}
	return true;
}

bool
nami_board_audio_cfg(struct nami_audio_cfg *out)
{
	if (!nami_dt_audio_valid) {
		return false;
	}
	if (out != NULL) {
		*out = nami_dt_audio;
	}
	return true;
}

const struct nami_battery_profile *
nami_board_battery_profile(void)
{
	return nami_dt_batt_valid ? &nami_dt_batt : NULL;
}

const struct nami_cpu_topo *
nami_board_fdt_cpu_topo(void)
{
	return nami_dt_cpu_topo.valid ? &nami_dt_cpu_topo : NULL;
}

int
nami_board_cpu_cluster_type(uint64_t mpidr, uint32_t cpu_id)
{
	return nami_cpu_topo_lookup_xnu_type(&nami_dt_cpu_topo, mpidr, cpu_id);
}

int
nami_board_cpu_tier_index(uint64_t mpidr, uint32_t cpu_id)
{
	return nami_cpu_topo_lookup_tier_index(&nami_dt_cpu_topo, mpidr, cpu_id);
}

bool
nami_sec_hw_pac(void)
{
	return nami_dt_hw_pac;
}

bool
nami_sec_nopac_compat(void)
{
	return nami_dt_nopac_compat;
}

static bool
nami_board_lookup_entry(DTEntry *out)
{
	DTEntry entry = NULL;
	if (!nami_dt_initialized || out == NULL) {
		return false;
	}
	if (SecureDTLookupEntry(NULL, "/chosen/nami-board", &entry) != kSuccess || entry == NULL) {
		return false;
	}
	*out = entry;
	return true;
}

bool
nami_board_prop_u64(const char *key, uint64_t *out)
{
	DTEntry entry = NULL;
	void const *prop = NULL;
	unsigned int size = 0;

	if (key == NULL || key[0] == '\0' || !nami_board_lookup_entry(&entry)) {
		return false;
	}
	if (SecureDTGetProperty(entry, key, &prop, &size) != kSuccess || prop == NULL) {
		return false;
	}
	uint64_t val = 0;
	if (size == sizeof(uint64_t)) {
		memcpy(&val, prop, sizeof(val));
	} else if (size == sizeof(uint32_t)) {
		uint32_t v32 = 0;
		memcpy(&v32, prop, sizeof(v32));
		val = v32;
	} else {
		return false;
	}
	if (out != NULL) {
		*out = val;
	}
	return true;
}

bool
nami_board_prop_u32(const char *key, uint32_t *out)
{
	DTEntry entry = NULL;
	void const *prop = NULL;
	unsigned int size = 0;

	if (key == NULL || key[0] == '\0' || !nami_board_lookup_entry(&entry)) {
		return false;
	}
	if (SecureDTGetProperty(entry, key, &prop, &size) != kSuccess ||
	    prop == NULL || size != sizeof(uint32_t)) {
		return false;
	}
	if (out != NULL) {
		memcpy(out, prop, sizeof(*out));
	}
	return true;
}

bool
nami_board_prop_u32_pair(const char *key, uint32_t *a, uint32_t *b)
{
	DTEntry entry = NULL;
	void const *prop = NULL;
	unsigned int size = 0;

	if (key == NULL || key[0] == '\0' || !nami_board_lookup_entry(&entry)) {
		return false;
	}
	if (SecureDTGetProperty(entry, key, &prop, &size) != kSuccess ||
	    prop == NULL || size != 2 * sizeof(uint32_t)) {
		return false;
	}
	uint32_t pair[2];
	memcpy(pair, prop, sizeof(pair));
	if (a != NULL) {
		*a = pair[0];
	}
	if (b != NULL) {
		*b = pair[1];
	}
	return true;
}

bool
nami_board_prop_str(const char *key, char *buf, size_t cap)
{
	DTEntry entry = NULL;
	void const *prop = NULL;
	unsigned int size = 0;

	if (key == NULL || key[0] == '\0' || buf == NULL || cap == 0 ||
	    !nami_board_lookup_entry(&entry)) {
		return false;
	}
	if (SecureDTGetProperty(entry, key, &prop, &size) != kSuccess ||
	    prop == NULL || size == 0) {
		return false;
	}
	size_t n = size;
	const char *s = (const char *)prop;
	while (n > 0 && s[n - 1] == '\0') {
		n--;
	}
	if (n >= cap) {
		n = cap - 1;
	}
	memcpy(buf, s, n);
	buf[n] = '\0';
	return true;
}

uint64_t
nami_sec_isar1(void)
{
	return nami_dt_isar1;
}

uint64_t
nami_sec_isar2(void)
{
	return nami_dt_isar2;
}

const char *
nami_board_codename(void)
{
	return nami_dt_codename;
}

const char *
nami_board_model(void)
{
	return nami_dt_model;
}

const char *
nami_board_soc(void)
{
	return nami_dt_soc;
}

const char *
nami_board_gpu_model(void)
{
	return nami_dt_gpu_model;
}

const char *
nami_board_boot_fish(void)
{
	return nami_dt_boot_fish;
}

const char *
nami_board_wlan_bdf(void)
{
	return nami_dt_wlan_bdf;
}

const char *
nami_board_default_bootargs(void)
{
	if (!nami_dt_initialized) {
		return "";
	}
	return nami_dt_defaults;
}

/*
 * Map a boot-arg between its legacy "sweet<tail>" and NamiOS "nami<tail>"
 * spellings so both forms work interchangeably on the boot cmdline and in
 * device.toml defaults (SYS-30). Dotted names like "nami.nodefaults" have no
 * alias.
 */
const char *
nami_bootarg_alias(const char *arg_string, char *buf, size_t buflen)
{
	if (arg_string == NULL || buf == NULL || buflen < 6) {
		return NULL;
	}
	const char *prefix = NULL;
	const char *tail = NULL;
	if (strncmp(arg_string, "sweet", 5) == 0 && arg_string[5] != '\0') {
		prefix = "nami";
		tail = arg_string + 5;
	} else if (strncmp(arg_string, "nami", 4) == 0 && arg_string[4] != '\0' && arg_string[4] != '.') {
		prefix = "sweet";
		tail = arg_string + 4;
	} else {
		return NULL;
	}
	size_t plen = strlen(prefix);
	size_t tlen = strlen(tail);
	if (plen + tlen + 1 > buflen) {
		return NULL;
	}
	memcpy(buf, prefix, plen);
	memcpy(buf + plen, tail, tlen + 1);
	return buf;
}

const char *
nami_board_source(void)
{
	return nami_dt_source;
}

const char *
nami_board_missing(void)
{
	return nami_dt_missing;
}

uint32_t
nami_board_fdt_size(void)
{
	return nami_fdt_size();
}

const char *
nami_board_fdt_model(void)
{
	return nami_fdt_model();
}

const char *
nami_board_fdt_compat(void)
{
	return nami_fdt_compatible();
}

const char *
nami_board_fdt_counts(void)
{
	return nami_dt_fdt_counts;
}

const char *
nami_board_fdt_diff(void)
{
	return nami_dt_fdt_diff;
}

#endif /* ARM64_BOARD_CONFIG_NAMI || ARM64_BOARD_CONFIG_SWEET */
