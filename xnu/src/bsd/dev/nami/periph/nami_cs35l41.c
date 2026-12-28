/*
 * redfin (Pixel 5): the two Cirrus Logic CS35L41 speaker amplifiers. Patch 0953 (WS-A).
 *
 * Where they are (live DT i2c@98c000, lito-redbull-audio.dtsi): I2C 0x40 (cs35l41_l, "cirrus,left-channel-amp",
 * ASP RX slot 0; heard as the TOP/earpiece speaker, r29b) and 0x41 (cs35l41_r, prefix "R", slot 1; heard as the BOTTOM one) on
 * QUPv3 SE9, the DRV2624's bus: every transfer goes through bsd/dev/sweet_haptic.c's
 * sweet_se9_xfer(), under its lock (so sweethaptic=1 must have brought the bus up). Reset lines:
 * PM8150L GPIO11 (0x40, SID 4 peripheral 0xca) and PM7250B GPIO11 (0x41, SID 2 peripheral 0xca): the 0x41
 * node's reset-gpios still names PM8150L GPIO10, but on production redfin (lito-redfin-proto1_1-audio.dtsi,
 * lito-v2-redfin-evt-audio.dtsi, the live DT) that pin's pinctrl is disabled and its pinctrl-0 drives
 * reset_pin_bottom_default1_1 = PM7250B GPIO11 output-high instead -- that is the real reset line; boost 1.0 uH / 15 uF / 3700 mA peak, ASP SDOUT hi-Z 3, HW noise gate 0x3f.
 *
 * How they are set up: the redbull kernel's sound/soc/codecs/cs35l41.c without its DSP: probe (OTP boot
 * done, DEVID 0x35a40, REVID, the per-revision errata patch, the OTP trim unpack with
 * cs35l41-tables.c's map, Halo core held), cs35l41_set_pdata() (boost K1/K2/slope/LBST/IPK, hi-Z,
 * noise gate), the DAI as kona.c sets it for QUIN_TDM_RX (DSP_A, codec slave, NB/NF; 48 kHz, 32-bit
 * slots, 24-bit words), SCLK 6.144 MHz as the PLL reference (cs35l41_pll_sysclk 0x28) and the FS
 * monitor window for it, "PCM Source" ASP (0x08: the ASP's RX1 straight to the amplifier: bypass, no
 * speaker-protection firmware), "AMP PCM Gain" 17 as Android's mixer paths, the digital volume as
 * "how far under Android's level" (Digital PCM Volume 817 = 0 dB, 1/8 dB steps), DRE on; power-up
 * as cs35l41_main_amp_event() (the pup patch, GLOBAL_EN) and power-down (GLOBAL_EN off, PDN_DONE,
 * the pdn patch). Errors (amp short, boost short/OVP/UVP, over-temperature) power both down at once.
 *
 * The reset lines are PMIC GPIOs: a write to them is an SPMI write, so it happens only with boot-arg
 * sndgpio=1 (allow-list: PM8150L GPIO11, PM7250B GPIO11 and PM7250B GPIO6, the microphones' LDO, nothing else, and
 * only on channels this EE owns, as sweet_haptic.c does for PM7250B GPIO1). Without it the amplifiers
 * are probed as the boot chain left them, and if they do not answer the line states are only read.
 *
 * Log lines: "SWEET AMP: ...".
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include "nami_pmic.h"
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"
#include <sys/redwood_audio.h>

#include <kern/startup.h>
#include "nami_audio.h"
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_fw.h"

static nami_i2c_bus_t *amp_bus;
static uint64_t amp_se_pa;

static nami_i2c_bus_t *
amp_i2c_bus(void)
{
	if (amp_bus == NULL && amp_se_pa != 0) {
		amp_bus = nami_i2c_open_by_fdt_pa(amp_se_pa, 400u, 0u);
	}
	return amp_bus;
}

bool sweet_amp_prepare(void);
bool sweet_amp_start(void);
bool sweet_amp_volume(uint32_t below);
bool sweet_amp_healthy(void);
void sweet_amp_stop(void);
bool sweet_amp_ready(void);
void sweet_amp_status(void);
void sweet_amp_reprobe(void);
void sweet_amp_select(uint32_t mask);
bool sweet_amp_dsp_active(void);
int sweet_amp_set_dsp(int on);
int sweet_audio_pmic_gpio(unsigned sid, unsigned peripheral, int high);

#define SAY(...)                printf("SWEET AMP: " __VA_ARGS__)

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

/* ---- PMIC / TLMM GPIOs discovered from FDT, driven via shared sweet_spmi / nami_tlmm ---- */

#define CS_MAX_PMIC_GPIOS 6u

struct cs_pmic_gpio {
	unsigned sid;
	unsigned peripheral;
	bool     has_vin;
	uint8_t  vin;
	char     name[48];
};

static struct cs_pmic_gpio pmic_gpios[CS_MAX_PMIC_GPIOS];
static unsigned n_pmic_gpios;
static uint32_t pmic_writes = 0;                /* boot-arg sndgpio */
static LCK_GRP_DECLARE(amp_lock_group, "sweet-amp");
static LCK_MTX_DECLARE(spmi_lock, &amp_lock_group);
static bool cs_fdt_probed;

static void cs_probe_fdt_once(void);

static bool
cs_fdt_pmic_sid(nami_fdt_node_t node, unsigned *out_sid)
{
	for (nami_fdt_node_t cur = nami_fdt_parent(node); cur >= 0; cur = nami_fdt_parent(cur)) {
		if (nami_fdt_node_is_compatible(cur, "qcom,spmi-pmic")) {
			uint32_t sid = 0;
			if (nami_fdt_get_u32_index(cur, "reg", 0, &sid) && sid <= 15u) {
				*out_sid = sid;
				return true;
			}
		}
	}
	return false;
}

static bool
cs_parse_gpio_pin_name(const char *pins, unsigned *out_pin)
{
	if (!pins || strncmp(pins, "gpio", 4) != 0) {
		return false;
	}
	unsigned val = 0;
	const char *p = pins + 4;
	if (*p < '0' || *p > '9') {
		return false;
	}
	while (*p >= '0' && *p <= '9') {
		val = val * 10u + (unsigned)(*p - '0');
		p++;
	}
	if (*p != '\0' || val == 0 || val > 64u) {
		return false;
	}
	*out_pin = val;
	return true;
}

static int
cs_register_pmic_gpio(unsigned sid, unsigned peripheral, bool has_vin, uint8_t vin, const char *label)
{
	for (unsigned i = 0; i < n_pmic_gpios; i++) {
		if (pmic_gpios[i].sid == sid && pmic_gpios[i].peripheral == peripheral) {
			return (int)i;
		}
	}
	if (n_pmic_gpios >= CS_MAX_PMIC_GPIOS) {
		return -1;
	}
	unsigned idx = n_pmic_gpios++;
	pmic_gpios[idx].sid = sid;
	pmic_gpios[idx].peripheral = peripheral;
	pmic_gpios[idx].has_vin = has_vin;
	pmic_gpios[idx].vin = vin;
	snprintf(pmic_gpios[idx].name, sizeof(pmic_gpios[idx].name), "%s (%u:%#x)",
	    label ? label : "PMIC GPIO", sid, peripheral << 8);
	unsigned base = peripheral << 8;
	(void)nami_pmic_register_range(sid, base, base | 0xffu,
	    NAMI_PMIC_PERM_READ | NAMI_PMIC_PERM_WRITE_QUIET);
	return (int)idx;
}

static int
spmi_rd_reg(unsigned which, unsigned reg, uint8_t *val)
{
	if (which >= n_pmic_gpios || nami_pmic_init() != 0) {
		return -1;
	}
	return nami_pmic_read(pmic_gpios[which].sid, (pmic_gpios[which].peripheral << 8) | (reg & 0xffu), val);
}

static int
spmi_wr_reg(unsigned which, unsigned reg, uint8_t val)
{
	if (which >= n_pmic_gpios || nami_pmic_init() != 0) {
		return -1;
	}
	return nami_pmic_write_quiet(pmic_gpios[which].sid, (pmic_gpios[which].peripheral << 8) | (reg & 0xffu), val);
}

static void
gpio_look(unsigned which)
{
	if (which >= n_pmic_gpios) {
		return;
	}
	uint8_t type = 0, sub = 0, st = 0, mode = 0, vin = 0, src = 0, en = 0;

	lck_mtx_lock(&spmi_lock);
	(void)spmi_rd_reg(which, 0x04, &type);
	(void)spmi_rd_reg(which, 0x05, &sub);
	(void)spmi_rd_reg(which, 0x08, &st);
	(void)spmi_rd_reg(which, 0x40, &mode);
	(void)spmi_rd_reg(which, 0x41, &vin);
	(void)spmi_rd_reg(which, 0x44, &src);
	(void)spmi_rd_reg(which, 0x46, &en);
	lck_mtx_unlock(&spmi_lock);
	SAY("%s: type %#x sub %#x status %#x mode %#x vin %#x out-src %#x en %#x\n", pmic_gpios[which].name,
	    type, sub, st, mode, vin, src, en);
}

/*
 * One of the FDT-discovered audio PMIC GPIOs as an output, high or low (high < 0: only looked at).
 * Only with sndgpio=1. DIG_VIN_CTL 0x41 (when power-source is present in FDT),
 * DIG_OUT_SOURCE_CTL 0x44 = 0x80 high / 0 low, MODE_CTL 0x40 = 1, EN_CTL 0x46 = 0x80.
 */
int
sweet_audio_pmic_gpio(unsigned sid, unsigned peripheral, int high)
{
	unsigned which;
	uint8_t type = 0;
	int err = 0;

	cs_probe_fdt_once();
	PE_parse_boot_argn("sndgpio", &pmic_writes, sizeof(pmic_writes));
	for (which = 0; which < n_pmic_gpios &&
	    (pmic_gpios[which].sid != sid || pmic_gpios[which].peripheral != peripheral); which++) {
	}
	if (which >= n_pmic_gpios) {
		SAY("PMIC GPIO %u:%#x is not in FDT audio allow-list\n", sid, peripheral);
		return EPERM;
	}
	if (high < 0 || !pmic_writes) {
		gpio_look(which);
		if (high >= 0) {
			SAY("%s NOT driven %s: SPMI writes need sndgpio=1\n", pmic_gpios[which].name, high ? "high" : "low");
			return EPERM;
		}
		return 0;
	}
	lck_mtx_lock(&spmi_lock);
	if (spmi_rd_reg(which, 0x04, &type) || type != 0x10) {
		SAY("%s: type %#x, not a GPIO: not written\n", pmic_gpios[which].name, type);
		err = ENXIO;
	} else {
		if (pmic_gpios[which].has_vin) {
			err |= spmi_wr_reg(which, 0x41, pmic_gpios[which].vin);
		}
		err |= spmi_wr_reg(which, 0x44, high ? 0x80 : 0x00);
		err |= spmi_wr_reg(which, 0x40, 0x01);
		err |= spmi_wr_reg(which, 0x46, 0x80);
	}
	lck_mtx_unlock(&spmi_lock);
	SAY("%s driven %s -> %s\n", pmic_gpios[which].name, high ? "HIGH" : "low", err ? "FAILED" : "ok");
	return err ? EIO : 0;
}

/* ---- the amplifiers' registers (32-bit addresses and values, big-endian, on I2C) --------------------------- */

#define CS_MAX_AMPS             2u

#define CS_DEVID                0x00000000u
#define CS_REVID                0x00000004u
#define CS_OTPID                0x00000010u
#define CS_TEST_KEY_CTL         0x00000040u
#define CS_OTP_MEM0             0x00000400u
#define CS_PWR_CTRL1            0x00002014u
#define CS_PWR_CTRL2            0x00002018u
#define CS_PWR_CTRL3            0x0000201cu
#define CS_AMP_OUT_MUTE         0x00002024u
#define CS_PLL_CLK_CTRL         0x00002c04u
#define CS_GLOBAL_CLK_CTRL      0x00002c0cu
#define CS_TST_FS_MON0          0x00002d10u
#define CS_BSTCVRT_PEAK_CUR     0x00003808u
#define CS_BSTCVRT_COEFF        0x00003810u
#define CS_BSTCVRT_SLOPE_LBST   0x00003814u
#define CS_SP_ENABLES           0x00004800u
#define CS_SP_RATE_CTRL         0x00004804u
#define CS_SP_FORMAT            0x00004808u
#define CS_SP_HIZ_CTRL          0x0000480cu
#define CS_SP_FRAME_RX_SLOT     0x00004820u
#define CS_SP_RX_WL             0x00004840u
#define CS_DAC_PCM1_SRC         0x00004c00u
#define CS_AMP_DIG_VOL_CTRL     0x00006000u
#define CS_NG_CFG               0x00006808u
#define CS_AMP_GAIN_CTRL        0x00006c04u
#define CS_IRQ1_STATUS1         0x00010010u
#define CS_IRQ1_STATUS3         0x00010018u
#define CS_IRQ1_STATUS4         0x0001001cu
#define CS_IRQ1_MASK1           0x00010110u
#define CS_DSP1_RX1_SRC         0x00004c40u
#define CS_DSP1_RX2_SRC         0x00004c44u
#define CS_DSP1_RX3_SRC         0x00004c48u
#define CS_DSP1_RX4_SRC         0x00004c4cu
#define CS_DSP1_RX5_SRC         0x00004c50u
#define CS_DSP1_RX6_SRC         0x00004c54u
#define CS_DSP1_RX7_SRC         0x00004c58u
#define CS_DSP1_RX8_SRC         0x00004c5cu
#define CS_DSP1_RX1_RATE        0x02b80080u
#define CS_DSP1_TX1_RATE        0x02b80280u
#define CS_DSP_MBOX_2           0x00013004u
#define CS_DSP_VIRT1_MBOX_1     0x00013020u
#define CS_DSP1_XMEM_PACK_0     0x02000000u
#define CS_DSP1_XMEM_UNPACK24_0 0x02800000u
#define CS_DSP1_CORE_SOFT_RST   0x02b80010u
#define CS_DSP1_SCRATCH1        0x02b805c0u
#define CS_DSP1_SCRATCH2        0x02b805c8u
#define CS_DSP1_SCRATCH3        0x02b805d0u
#define CS_DSP1_SCRATCH4        0x02b805d8u
#define CS_DSP1_CCM_CORE_CTRL   0x02bc1000u
#define CS_DSP1_MPU_REG_0       0x02bc3000u     /* CS35L41 internal DSP1 MPU register block offset */
#define CS_DSP1_MPU_LOCK_CFG    0x02bc3140u
#define CS_DSP1_WDT_CTRL        0x02bc7000u
#define CS_DSP1_YMEM_PACK_0     0x02c00000u
#define CS_DSP1_YMEM_UNPACK24_0 0x03400000u
#define CS_DSP1_PMEM_0          0x03800000u

#define CS_PCM_SRC_ASP          0x08u
#define CS_PCM_SRC_DSP1TX1      0x32u
#define CS_HALO_CORE_EN         0x00000001u
#define CS_HALO_CORE_RESET      0x00000200u
#define CS_CSPL_MBOX_PAUSE      1u
#define CS_CSPL_MBOX_RESUME     2u
#define CS_CSPL_STS_RUNNING     0u
#define CS_CSPL_STS_PAUSED      1u

#define CS_CHIP_ID              0x35a40u
#define CS_CHIP_ID_R            0x35b40u
#define CS_OTP_BOOT_DONE        0x02u
#define CS_OTP_BOOT_ERR         0x80000000u
#define CS_PDN_DONE             0x00800000u
#define CS_INT1_MASK_DEFAULT    0x7ffcee3fu
#define CS_ERRORS               (0x80000000u | 0x00020000u | 0x0100u | 0x80u | 0x40u)  /* amp short, temp, bst short/UVP/OVP */
#define CS_TEMP_WARN            0x8000u
#define CS_VOL_MUTE             0x4cfu
#define CS_VOL_MAX_BELOW        816u            /* 1/8 dB: -102 dB is the quietest code */
#define CS_PCM_GAIN_ANDROID     17u             /* mixer "AMP PCM Gain" 17 (17.5 dB, bottom + Halo + handset) */
#define CS_PCM_GAIN_TOP_BYPASS  5u              /* MED-06: 5.5 dB (-12 dB vs bottom) on 0x40 top Surface in ASP bypass */

static struct amp {
	uint8_t  addr;
	char     name[24];
	char     prefix[8];                     /* sound-name-prefix when cirrus,tuning-has-prefix */
	bool     is_left;
	unsigned slot;
	bool     has_rst;
	bool     rst_is_tlmm;
	unsigned rst_pin;                       /* TLMM GPIO pin when rst_is_tlmm */
	int      reset_gpio;                    /* index into pmic_gpios[] when !rst_is_tlmm */
	uint32_t boost_peak_ma;
	uint32_t boost_ind_nh;
	uint32_t boost_cap_uf;
	uint32_t asp_hiz;
	uint32_t ng_select;
	bool present, prepared, on, dsp_loaded, dsp_running;
	uint32_t revid, otpid, pwr2, fw_xm, cspl_xm;
	unsigned reprobes;                      /* 0958: lazy re-probes made (limit CS_REPROBE_MAX per boot) */
	uint64_t last_try_us;                   /* 0958: when the last one began (0: none yet) */
} amps[CS_MAX_AMPS];
static unsigned n_amps;
static int amp_dsp_wanted = 0;
static uint32_t top_gain = CS_PCM_GAIN_TOP_BYPASS;                  /* MED-06: boot-arg snddsp / kern.sweet_amp_dsp (0=bypass, 1=Halo DSP) */
static unsigned se9_waited_ms;                  /* 0958: how long sweet_amp_prepare() waited for I2C bus */
static LCK_MTX_DECLARE(reprobe_lock, &amp_lock_group);
#define CS_REPROBE_MAX          20u             /* per boot, per amplifier */
#define CS_REPROBE_GAP_US       10000000ull     /* at least 10 s between two tries of one amplifier */
#define CS_REPROBE_OTP_MS       30u             /* (boot probe: 100) so the ON path stays short */
static uint32_t below_now = CS_VOL_MAX_BELOW + 1;
static volatile uint32_t amp_mask = 3;          /* 1065: which amplifiers sweet_amp_start() may power (bit i = amps[i]) */
static bool gave_up, warned_temp;

static bool
cs_str_contains(const char *hay, const char *needle)
{
	if (!hay || !needle) {
		return false;
	}
	size_t nlen = strlen(needle);
	if (nlen == 0) {
		return true;
	}
	for (const char *p = hay; *p != '\0'; p++) {
		if (strncmp(p, needle, nlen) == 0) {
			return true;
		}
	}
	return false;
}

static bool
cs_probe_amp_reset(nami_fdt_node_t node, struct amp *a)
{
	/*
	 * 1. Check pinctrl-0 for an enabled PMIC GPIO reset pin node first (handles boards like Pixel 5
	 *    where reset-gpios points to a disabled pin while pinctrl-0 drives the active PMIC GPIO).
	 */
	uint32_t npin = nami_fdt_u32_count(node, "pinctrl-0");
	for (uint32_t i = 0; i < npin; i++) {
		uint32_t ph = 0;
		if (!nami_fdt_get_u32_index(node, "pinctrl-0", i, &ph)) {
			continue;
		}
		nami_fdt_node_t pn = nami_fdt_find_phandle(ph);
		if (pn == NAMI_FDT_NODE_INVALID || !nami_fdt_node_enabled(pn)) {
			continue;
		}
		const char *pname = nami_fdt_node_name(pn);
		if (!pname || !cs_str_contains(pname, "reset")) {
			continue;
		}
		nami_fdt_node_t ctrl = nami_fdt_parent(pn);
		if (ctrl == NAMI_FDT_NODE_INVALID || !nami_fdt_node_is_compatible(ctrl, "qcom,spmi-gpio")) {
			continue;
		}
		const char *pins = nami_fdt_get_string(pn, "pins");
		unsigned pin_num = 0, sid = 0;
		uint32_t ctrl_base = 0;
		if (!cs_parse_gpio_pin_name(pins, &pin_num) ||
		    !cs_fdt_pmic_sid(ctrl, &sid) ||
		    !nami_fdt_get_u32_index(ctrl, "reg", 0, &ctrl_base)) {
			continue;
		}
		uint32_t vin = 0;
		bool has_vin = nami_fdt_get_u32(pn, "power-source", &vin);
		unsigned periph = (ctrl_base >> 8) + (pin_num - 1u);
		int idx = cs_register_pmic_gpio(sid, periph, has_vin, (uint8_t)vin, a->name);
		if (idx >= 0) {
			a->has_rst = true;
			a->rst_is_tlmm = false;
			a->reset_gpio = idx;
			return true;
		}
	}
	/* 2. Standard reset-gpios fallback (either qcom,spmi-gpio or TLMM GPIO). */
	nami_fdt_node_t ctrl = NAMI_FDT_NODE_INVALID;
	uint32_t pin = 0, flags = 0;
	if (nami_fdt_get_gpio(node, "reset-gpios", 0, &ctrl, &pin, &flags) ||
	    nami_fdt_get_gpio(node, "reset-gpio", 0, &ctrl, &pin, &flags)) {
		if (ctrl != NAMI_FDT_NODE_INVALID && nami_fdt_node_is_compatible(ctrl, "qcom,spmi-gpio")) {
			unsigned sid = 0;
			uint32_t ctrl_base = 0;
			if (cs_fdt_pmic_sid(ctrl, &sid) &&
			    nami_fdt_get_u32_index(ctrl, "reg", 0, &ctrl_base) && pin >= 1u) {
				unsigned periph = (ctrl_base >> 8) + (pin - 1u);
				int idx = cs_register_pmic_gpio(sid, periph, false, 0, a->name);
				if (idx >= 0) {
					a->has_rst = true;
					a->rst_is_tlmm = false;
					a->reset_gpio = idx;
					return true;
				}
			}
		} else {
			a->has_rst = true;
			a->rst_is_tlmm = true;
			a->rst_pin = pin;
			return true;
		}
	}
	return false;
}

static void
cs_probe_fdt_once(void)
{
	if (cs_fdt_probed) {
		return;
	}
	cs_fdt_probed = true;
	n_amps = 0;
	amp_se_pa = 0;
	if (!nami_fdt_available()) {
		SAY("no live FDT, skipping\n");
		return;
	}
	/* Discover any audio_ldo* PMIC GPIO pinctrl nodes (e.g. mic LDO driven via sweet_audio_pmic_gpio). */
	nami_fdt_node_t gn = NAMI_FDT_NODE_INVALID;
	while ((gn = nami_fdt_next_node(gn, NULL)) != NAMI_FDT_NODE_INVALID) {
		if (!nami_fdt_node_enabled(gn) || !nami_fdt_node_is_compatible(gn, "qcom,spmi-gpio")) {
			continue;
		}
		unsigned sid = 0;
		uint32_t ctrl_base = 0;
		if (!cs_fdt_pmic_sid(gn, &sid) || !nami_fdt_get_u32_index(gn, "reg", 0, &ctrl_base)) {
			continue;
		}
		for (nami_fdt_node_t ch = nami_fdt_first_child(gn); ch != NAMI_FDT_NODE_INVALID;
		    ch = nami_fdt_next_sibling(ch)) {
			const char *cname = nami_fdt_node_name(ch);
			if (!nami_fdt_node_enabled(ch) || !cname || strncmp(cname, "audio_ldo", 9) != 0) {
				continue;
			}
			const char *pins = nami_fdt_get_string(ch, "pins");
			unsigned pin_num = 0;
			if (!cs_parse_gpio_pin_name(pins, &pin_num)) {
				continue;
			}
			uint32_t vin = 0;
			bool has_vin = nami_fdt_get_u32(ch, "power-source", &vin);
			(void)cs_register_pmic_gpio(sid, (ctrl_base >> 8) + (pin_num - 1u),
			    has_vin, (uint8_t)vin, cname);
		}
	}

	nami_fdt_node_t node = NAMI_FDT_NODE_INVALID;
	while ((node = nami_fdt_next_node(node, NULL)) != NAMI_FDT_NODE_INVALID &&
	    n_amps < CS_MAX_AMPS) {
		if (!nami_fdt_node_enabled(node) || !nami_fdt_node_is_compatible(node, "cirrus,cs35l41")) {
			continue;
		}
		nami_fdt_node_t parent = nami_fdt_parent(node);
		if (parent == NAMI_FDT_NODE_INVALID || !nami_fdt_node_enabled(parent)) {
			continue;
		}
		uint64_t se_pa = 0;
		uint32_t addr = 0;
		if (!nami_fdt_get_reg(parent, 0, &se_pa, NULL) || se_pa == 0 ||
		    !nami_fdt_get_u32_index(node, "reg", 0, &addr) || addr == 0 || addr > 0x7fu) {
			continue;
		}
		if (amp_se_pa == 0) {
			amp_se_pa = se_pa;
		}
		struct amp *a = &amps[n_amps];
		bzero(a, sizeof(*a));
		a->addr = (uint8_t)addr;
		a->reset_gpio = -1;
		bool is_left = nami_fdt_get_prop(node, "cirrus,left-channel-amp", NULL) != NULL;
		bool is_right = nami_fdt_get_prop(node, "cirrus,right-channel-amp", NULL) != NULL;
		a->is_left = is_left || (!is_right && n_amps == 0);
		a->slot = is_right ? 1u : (is_left ? 0u : n_amps);
		if (nami_fdt_get_prop(node, "cirrus,tuning-has-prefix", NULL) != NULL) {
			const char *pfx = nami_fdt_get_string(node, "sound-name-prefix");
			if (pfx && pfx[0] != '\0') {
				strlcpy(a->prefix, pfx, sizeof(a->prefix));
			}
		}
		snprintf(a->name, sizeof(a->name), "%#x (%s)", a->addr,
		    is_left ? "top" : is_right ? "bottom" : (n_amps == 0 ? "L" : "R"));
		a->boost_peak_ma = 3700u;
		a->boost_ind_nh  = 1000u;
		a->boost_cap_uf  = 15u;
		a->asp_hiz       = 3u;
		a->ng_select     = 0x3fu;
		(void)nami_fdt_get_u32(node, "cirrus,boost-peak-milliamp",  &a->boost_peak_ma);
		(void)nami_fdt_get_u32(node, "cirrus,boost-ind-nanohenry",  &a->boost_ind_nh);
		(void)nami_fdt_get_u32(node, "cirrus,boost-cap-microfarad", &a->boost_cap_uf);
		(void)nami_fdt_get_u32(node, "cirrus,asp-sdout-hiz",        &a->asp_hiz);
		(void)nami_fdt_get_u32(node, "cirrus,hw-noise-gate-select", &a->ng_select);
		(void)cs_probe_amp_reset(node, a);
		n_amps++;
	}
	if (n_amps == 0) {
		SAY("no cirrus,cs35l41 in FDT, skipping\n");
		return;
	}
	amp_mask = (1u << n_amps) - 1u;
	SAY("FDT bound %u amp(s) on I2C @%#llx\n", n_amps, (unsigned long long)amp_se_pa);
}

static void
cs_drive_reset(struct amp *a, int high)
{
	if (!a->has_rst) {
		return;
	}
	if (a->rst_is_tlmm) {
		if (nami_gpio_pin_ready(a->rst_pin)) {
			(void)nami_gpio_config(a->rst_pin,
			    NAMI_GPIO_DIR_OUT | (high ? NAMI_GPIO_OUT_HIGH : NAMI_GPIO_OUT_LOW),
			    NAMI_GPIO_PULL_NONE, 2u, 0u);
		}
		return;
	}
	if (a->reset_gpio >= 0 && (unsigned)a->reset_gpio < n_pmic_gpios) {
		(void)sweet_audio_pmic_gpio(pmic_gpios[a->reset_gpio].sid,
		    pmic_gpios[a->reset_gpio].peripheral, high);
	}
}

static int
cs_read(struct amp *a, uint32_t reg, uint32_t *val)
{
	nami_i2c_bus_t *bus = amp_i2c_bus();
	if (!bus) {
		return ENXIO;
	}
	uint8_t tx[4] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg }, rx[4] = { 0 };
	int err = nami_i2c_write_read(bus, a->addr, tx, 4, rx, 4);

	if (err == 0) {
		*val = (uint32_t)rx[0] << 24 | (uint32_t)rx[1] << 16 | (uint32_t)rx[2] << 8 | rx[3];
	}
	return err;
}

static int
cs_write(struct amp *a, uint32_t reg, uint32_t val)
{
	nami_i2c_bus_t *bus = amp_i2c_bus();
	if (!bus) {
		return ENXIO;
	}
	uint8_t tx[8] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg,
		          (uint8_t)(val >> 24), (uint8_t)(val >> 16), (uint8_t)(val >> 8), (uint8_t)val };
	int err = nami_i2c_write_read(bus, a->addr, tx, 8, NULL, 0);

	if (err) {
		SAY("%s: write %#x <- %#x FAILED (%d)\n", a->name, reg, val, err);
	}
	return err;
}

static int
cs_bits(struct amp *a, uint32_t reg, uint32_t mask, uint32_t val)
{
	uint32_t old = 0;
	int err = cs_read(a, reg, &old);

	return err ? err : cs_write(a, reg, (old & ~mask) | (val & mask));
}

/* Burst raw write to CS35L41 memory (up to 60 bytes payload per 64-byte I2C TX FIFO transfer). */
static int
cs_write_raw(struct amp *a, uint32_t reg, const uint8_t *buf, uint32_t len)
{
	uint8_t tx[64];

	while (len > 0) {
		uint32_t chunk = len > 60 ? 60 : len;
		int err;

		tx[0] = (uint8_t)(reg >> 24);
		tx[1] = (uint8_t)(reg >> 16);
		tx[2] = (uint8_t)(reg >> 8);
		tx[3] = (uint8_t)reg;
		memcpy(tx + 4, buf, chunk);
		nami_i2c_bus_t *bus = amp_i2c_bus();
		if (!bus) {
			return ENXIO;
		}
		err = nami_i2c_write_read(bus, a->addr, tx, 4 + chunk, NULL, 0);
		if (err != 0) {
			return err;
		}
		reg += chunk;
		buf += chunk;
		len -= chunk;
	}
	return 0;
}

static uint32_t
le32_at(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t
le16_at(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
halo_region_to_reg(uint32_t type, uint32_t off)
{
	switch (type) {
	case 0x05:      /* WMFW_ADSP2_XM */
		return CS_DSP1_XMEM_UNPACK24_0 + off * 4u;
	case 0x06:      /* WMFW_ADSP2_YM */
		return CS_DSP1_YMEM_UNPACK24_0 + off * 4u;
	case 0x10:      /* WMFW_HALO_PM_PACKED */
		return CS_DSP1_PMEM_0 + off * 5u;
	case 0x11:      /* WMFW_HALO_XM_PACKED */
		return (CS_DSP1_XMEM_PACK_0 + off * 3u) & ~3u;
	case 0x12:      /* WMFW_HALO_YM_PACKED */
		return (CS_DSP1_YMEM_PACK_0 + off * 3u) & ~3u;
	default:
		return 0;
	}
}

static int
halo_mbox_cmd(struct amp *a, uint32_t cmd, uint32_t expect_sts)
{
	uint32_t sts = 0xffffffffu;
	int err = cs_write(a, CS_DSP_VIRT1_MBOX_1, cmd);

	if (err != 0) {
		return err;
	}
	for (unsigned i = 0; i < 10; i++) {
		sleep_ms(2);
		if (cs_read(a, CS_DSP_MBOX_2, &sts) == 0 && sts == expect_sts) {
			return 0;
		}
	}
	SAY("%s: Halo mbox cmd %u -> sts %#x (want %u)\n", a->name, cmd, sts, expect_sts);
	return ETIMEDOUT;
}

static int
halo_configure_mpu(struct amp *a)
{
	static const uint32_t offs[20] = {
		0x00, 0x04, 0x08, 0x0c, 0x14,
		0x18, 0x1c, 0x20, 0x24, 0x2c,
		0x30, 0x34, 0x38, 0x3c, 0x44,
		0x48, 0x4c, 0x50, 0x54, 0x5c,
	};
	int err = cs_write(a, CS_DSP1_MPU_LOCK_CFG, 0x5555) || cs_write(a, CS_DSP1_MPU_LOCK_CFG, 0xaaaa);

	for (unsigned i = 0; i < 20 && !err; i++) {
		err = cs_write(a, CS_DSP1_MPU_REG_0 + offs[i], 0xffffffffu);
	}
	return err || cs_write(a, CS_DSP1_MPU_LOCK_CFG, 0);
}

static void
halo_stop_core(struct amp *a)
{
	(void)cs_bits(a, CS_DSP1_CCM_CORE_CTRL, CS_HALO_CORE_EN, 0);
	(void)cs_bits(a, CS_DSP1_CORE_SOFT_RST, 1, 1);
	a->dsp_running = false;
}

static bool
halo_load(struct amp *a)
{
	const char *wmfw_name = (a->revid == 0xb2) ? "cs35l41-revB2-dsp1-spk-prot.wmfw" : "cs35l41-revB0-dsp1-spk-prot.wmfw";
	char bin_name[64];
	const char *bin_base = (a->revid == 0xb2) ? "cs35l41-revB2-dsp1-spk-prot.bin" : "cs35l41-revB0-dsp1-spk-prot.bin";
	if (a->prefix[0] != '\0') {
		snprintf(bin_name, sizeof(bin_name), "%s-%s", a->prefix, bin_base);
	} else {
		strlcpy(bin_name, bin_base, sizeof(bin_name));
	}
	const uint8_t *wmfw = NULL, *bin = NULL;
	uint64_t wmfw_sz = 0, bin_sz = 0;
	struct { uint32_t id, xm_base, ym_base; } algs[16];
	unsigned n_algs = 0;
	int err = 0;

	wmfw = nami_fw_read_file(wmfw_name, &wmfw_sz);
	if (wmfw == NULL || wmfw_sz < 48 || memcmp(wmfw, "WMFW", 4) != 0) {
		SAY("%s: Halo fw %s missing or invalid (%llu B): staying in ASP bypass\n", a->name, wmfw_name, wmfw_sz);
		goto fail;
	}
	bin = nami_fw_read_file(bin_name, &bin_sz);
	if (bin == NULL || bin_sz < 36 || memcmp(bin, "WMDR", 4) != 0) {
		SAY("%s: Halo tuning %s missing or invalid (%llu B): staying in ASP bypass\n", a->name, bin_name, bin_sz);
		goto fail;
	}
	halo_stop_core(a);
	err = cs_write(a, CS_DSP1_CCM_CORE_CTRL, 0) || cs_bits(a, CS_DSP1_WDT_CTRL, 1, 0);
	if (err != 0) {
		goto fail;
	}
	/* 1. Upload WMFW memory regions */
	uint32_t pos = le32_at(wmfw + 4), blks = 0;
	while (pos + 8 <= wmfw_sz) {
		uint32_t type_off = le32_at(wmfw + pos), blen = le32_at(wmfw + pos + 4);
		uint32_t type = type_off >> 24, off = type_off & 0xffffffu;
		uint32_t reg = halo_region_to_reg(type, off);

		if (blen > wmfw_sz - pos - 8) {
			err = EINVAL;
			goto fail;
		}
		if (reg != 0 && blen > 0) {
			err = cs_write_raw(a, reg, wmfw + pos + 8, blen);
			if (err != 0) {
				SAY("%s: WMFW blk %u (type %#x reg %#x len %u) write failed (%d)\n", a->name, blks, type, reg, blen, err);
				goto fail;
			}
		}
		pos += 8 + blen;
		blks++;
	}
	/* 2. Read hardware-unpacked Halo ID + algorithm table from XMEM_UNPACK24 */
	uint32_t fw_id = 0, fw_ver = 0, fw_xm = 0, fw_ym = 0, alg_cnt = 0;
	err = cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + 3 * 4, &fw_id) ||
	    cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + 4 * 4, &fw_ver) ||
	    cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + 5 * 4, &fw_xm) ||
	    cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + 7 * 4, &fw_ym) ||
	    cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + 9 * 4, &alg_cnt);
	if (err != 0) {
		goto fail;
	}
	a->fw_xm = fw_xm;
	a->cspl_xm = 0;
	algs[n_algs].id = fw_id;
	algs[n_algs].xm_base = fw_xm;
	algs[n_algs].ym_base = fw_ym;
	n_algs++;
	if (alg_cnt > 15) {
		alg_cnt = 15;
	}
	for (unsigned i = 0; i < alg_cnt; i++) {
		uint32_t base = CS_DSP1_XMEM_UNPACK24_0 + (10u + i * 6u) * 4u;
		uint32_t aid = 0, axm = 0, aym = 0;

		err = cs_read(a, base + 0, &aid) || cs_read(a, base + 8, &axm) || cs_read(a, base + 16, &aym);
		if (err != 0) {
			goto fail;
		}
		if (aid == 0xcd) {
			a->cspl_xm = axm;
		}
		algs[n_algs].id = aid;
		algs[n_algs].xm_base = axm;
		algs[n_algs].ym_base = aym;
		n_algs++;
	}
	/* 3. Upload per-transducer WMDR tuning (.bin) */
	pos = le32_at(bin + 4);
	uint32_t cblks = 0;
	while (pos + 20 <= bin_sz) {
		uint32_t off = le16_at(bin + pos), type = le16_at(bin + pos + 2);
		uint32_t id = le32_at(bin + pos + 4), clen = le32_at(bin + pos + 16);

		if (clen > bin_sz - pos - 20) {
			err = EINVAL;
			goto fail;
		}
		if (type == 0xfe00) {
			char label[96];
			uint32_t n = clen < sizeof(label) - 1 ? clen : (uint32_t)(sizeof(label) - 1);

			memcpy(label, bin + pos + 20, n);
			label[n] = 0;
			SAY("%s: Halo tuning: %s\n", a->name, label);
		} else if (type == 0x05 || type == 0x06 || type == 0x10 || type == 0x11 || type == 0x12) {
			uint32_t base = 0;
			bool found = false;

			for (unsigned i = 0; i < n_algs; i++) {
				if (algs[i].id == id) {
					base = (type == 0x05 || type == 0x11) ? algs[i].xm_base : algs[i].ym_base;
					found = true;
					break;
				}
			}
			if (found && clen > 0) {
				uint32_t reg = halo_region_to_reg(type, base) + off;

				err = cs_write_raw(a, reg, bin + pos + 20, clen);
				if (err != 0) {
					SAY("%s: WMDR blk %u (id %#x type %#x reg %#x len %u) write failed (%d)\n", a->name, cblks, id, type, reg, clen, err);
					goto fail;
				}
				cblks++;
			}
		}
		pos += 20u + ((clen + 3u) & ~3u);
	}
	/* 3b. Inject per-unit factory calibration from /private/var/local/fw/cs35l41-audio.cal (2 x 24 B from persist) */
	if (a->cspl_xm != 0) {
		uint64_t cal_sz = 0;
		const uint8_t *cal = nami_fw_read_file("cs35l41-audio.cal", &cal_sz);

		if (cal != NULL && cal_sz >= 48) {
			const uint8_t *e = cal + (a->is_left ? 0 : 24);
			uint32_t cal_r = le32_at(e + 0), cal_st = le32_at(e + 4), cal_ck = le32_at(e + 8), cal_amb = le32_at(e + 12);

			if (cal_st == 1 && cal_ck == cal_r + cal_st) {
				(void)cs_write(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 7) * 4, cal_r);
				(void)cs_write(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 8) * 4, cal_amb);
				(void)cs_write(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 9) * 4, cal_st);
				(void)cs_write(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 10) * 4, cal_ck);
				SAY("%s: Halo cal staged (R=%#x amb=%u C ck=%#x)\n", a->name, cal_r, cal_amb, cal_ck);
			}
		}
		if (cal != NULL) {
			nami_fw_free_file(cal, cal_sz);
		}
	}
	/* 4. Apply CS35L41 FS errata (DSP1 RX/TX rates = 1), lock MPU, and route ASP + IV/VP/VBST/TEMP -> DSP1 -> DAC */
	for (unsigned r = 0; r < 8 && !err; r++) {
		err = cs_write(a, CS_DSP1_RX1_RATE + r * 8u, 1) || cs_write(a, CS_DSP1_TX1_RATE + r * 8u, 1);
	}
	err = err || halo_configure_mpu(a) ||
	    cs_write(a, CS_DSP1_RX1_SRC, 0x08) || cs_write(a, CS_DSP1_RX2_SRC, 0x08) ||
	    cs_write(a, CS_DSP1_RX3_SRC, 0x18) || cs_write(a, CS_DSP1_RX4_SRC, 0x19) ||
	    cs_write(a, CS_DSP1_RX5_SRC, 0x20) || cs_write(a, CS_DSP1_RX6_SRC, 0x21) ||
	    cs_write(a, CS_DSP1_RX7_SRC, 0x3a) || cs_write(a, CS_DSP1_RX8_SRC, 0x3b) ||
	    cs_bits(a, CS_DAC_PCM1_SRC, 0x7f, CS_PCM_SRC_DSP1TX1);
	if (err != 0) {
		goto fail;
	}
	a->dsp_loaded = true;
	a->dsp_running = false;
	SAY("%s: Halo DSP loaded (%s + %s: fw %#x v%u.%u.%u, %u algs, %u coeff blks, DAC<-DSP1TX1)\n", a->name, wmfw_name, bin_name,
	    fw_id, (fw_ver >> 16) & 0xff, (fw_ver >> 8) & 0xff, fw_ver & 0xff, alg_cnt, cblks);
	nami_fw_free_file(wmfw, wmfw_sz);
	nami_fw_free_file(bin, bin_sz);
	return true;
fail:
	if (wmfw != NULL) {
		nami_fw_free_file(wmfw, wmfw_sz);
	}
	if (bin != NULL) {
		nami_fw_free_file(bin, bin_sz);
	}
	a->dsp_loaded = false;
	a->dsp_running = false;
	(void)cs_write(a, CS_DSP1_CCM_CORE_CTRL, 0);
	(void)cs_bits(a, CS_DAC_PCM1_SRC, 0x7f, CS_PCM_SRC_ASP);
	return false;
}

static int
cs_unlock(struct amp *a, bool unlock)
{
	int err = cs_write(a, CS_TEST_KEY_CTL, unlock ? 0x55 : 0xcc);

	return err ? err : cs_write(a, CS_TEST_KEY_CTL, unlock ? 0xaa : 0x33);
}

/* cs35l41.c's errata patches: B0 and B2 are the same; A0 has three more */
static int
cs_errata(struct amp *a)
{
	static const uint32_t common[][2] = {
		{ 0x00004100, 0 }, { 0x00004310, 0 }, { 0x00004400, 0 }, { 0x0000381c, 0x51 }, { 0x02bc20e0, 0 }, { 0x02bc2020, 0 },
	};
	int err = cs_write(a, CS_TEST_KEY_CTL, 0x5555) || cs_write(a, CS_TEST_KEY_CTL, 0xaaaa);

	if (a->revid == 0xa0) {
		err = err || cs_write(a, 0x00003854, 0x05180240) || cs_write(a, 0x00007418, 0x9091a1c8) ||
		    cs_write(a, 0x00003014, 0x0200ee0e) || cs_write(a, 0x00000054, 0x00000004) || cs_write(a, 0x00010318, 0) ||
		    cs_write(a, 0x00010b18, 0);
	}
	for (unsigned i = 0; i < sizeof(common) / sizeof(common[0]) && !err; i++) {
		err = cs_write(a, common[i][0], common[i][1]);
	}
	return err || cs_write(a, CS_TEST_KEY_CTL, 0xcccc) || cs_write(a, CS_TEST_KEY_CTL, 0x3333);
}

/* cs35l41-tables.c otp_map_1 / otp_map_2 (they differ only in element 98: map 2 has VMON_POL 0x4000 bit 11) */
static const struct {
	uint32_t reg;
	uint8_t shift, size;
} otp_map[] = {
	{ 0x2030, 0, 4 }, { 0x2030, 7, 1 }, { 0x208c, 24, 6 }, { 0x2090, 14, 4 }, { 0x2090, 10, 4 }, { 0x300c, 11, 4 },
	{ 0x394c, 23, 2 }, { 0x3950, 0, 7 }, { 0x3950, 8, 7 }, { 0x3950, 16, 8 }, { 0x3950, 24, 8 }, { 0x3954, 0, 7 },
	{ 0x3954, 8, 7 }, { 0x3954, 16, 8 }, { 0x3954, 24, 8 }, { 0x3958, 0, 7 }, { 0x3958, 8, 7 }, { 0x3958, 16, 8 },
	{ 0x3958, 24, 8 }, { 0x395c, 0, 7 }, { 0x395c, 8, 7 }, { 0x395c, 16, 8 }, { 0x395c, 24, 8 }, { 0x416c, 0, 8 },
	{ 0x4160, 0, 7 }, { 0x416c, 8, 8 }, { 0x4160, 16, 10 }, { 0x416c, 16, 12 }, { 0x416c, 28, 1 }, { 0x4170, 0, 6 },
	{ 0x4170, 6, 1 }, { 0x4170, 8, 6 }, { 0x4170, 14, 1 }, { 0x4170, 16, 9 }, { 0x4360, 0, 5 }, { 0x4360, 6, 9 },
	{ 0x4448, 0, 8 }, { 0x4448, 8, 8 }, { 0x4448, 16, 8 }, { 0x4448, 24, 8 }, { 0x444c, 0, 3 }, { 0x6e30, 0, 5 },
	{ 0x6e30, 8, 5 }, { 0x6e30, 16, 5 }, { 0x6e30, 24, 5 }, { 0x6e34, 0, 5 }, { 0x6e34, 8, 5 }, { 0x6e34, 16, 5 },
	{ 0x6e34, 24, 5 }, { 0x6e38, 0, 5 }, { 0x6e38, 8, 5 }, { 0x6e38, 16, 5 }, { 0x6e38, 24, 5 }, { 0x6e3c, 0, 5 },
	{ 0x6e3c, 8, 5 }, { 0x6e3c, 16, 5 }, { 0x6e3c, 24, 5 }, { 0x6e40, 0, 5 }, { 0x6e40, 8, 5 }, { 0x6e40, 16, 5 },
	{ 0x6e40, 24, 5 }, { 0x6e44, 0, 5 }, { 0x6e48, 0, 10 }, { 0x6e48, 10, 10 }, { 0x6e48, 20, 10 }, { 0x6e4c, 0, 10 },
	{ 0x6e4c, 10, 10 }, { 0x6e4c, 20, 10 }, { 0x6e50, 0, 10 }, { 0x6e50, 10, 10 }, { 0x6e50, 20, 10 }, { 0x6e54, 0, 10 },
	{ 0x6e54, 10, 10 }, { 0x6e54, 20, 10 }, { 0x6e58, 0, 10 }, { 0x6e58, 10, 10 }, { 0x6e58, 20, 10 }, { 0x6e5c, 0, 10 },
	{ 0x6e5c, 10, 10 }, { 0x6e5c, 20, 10 }, { 0x6e60, 0, 10 }, { 0x6e60, 10, 10 }, { 0x6e60, 20, 10 }, { 0x6e64, 0, 10 },
	{ 0x7418, 7, 5 }, { 0x741c, 0, 5 }, { 0x741c, 11, 4 }, { 0x741c, 19, 4 }, { 0x7434, 17, 1 }, { 0x7434, 18, 7 },
	{ 0x7068, 0, 9 }, { 0x410c, 7, 1 }, { 0x400c, 0, 7 }, { 0x0000, 0, 1 }, { 0x17040, 0, 8 }, { 0x17040, 8, 8 },
	{ 0x17040, 16, 8 }, { 0x17040, 24, 8 }, { 0x17044, 0, 24 },
};
#define OTP_ELEMENT_98          98

static uint32_t
genmask(unsigned high, unsigned low)
{
	return (high >= 31 ? 0xffffffffu : ((1u << (high + 1)) - 1)) & ~((1u << low) - 1);
}

/* cs35l41_otp_unpack(): the trims from OTP into their registers */
static int
cs_otp(struct amp *a)
{
	uint32_t mem[32], id = 0;
	unsigned bit = 16, word = 2, written = 0;
	int err;

	if ((err = cs_read(a, CS_OTPID, &id)) != 0) {
		return err;
	}
	if (id != 1 && id != 2 && id != 6 && id != 8) {
		SAY("%s: OTP map %u unknown: no trims\n", a->name, id);
		return ENODEV;
	}
	a->otpid = id;
	for (unsigned i = 0; i < 32; i++) {
		if ((err = cs_read(a, CS_OTP_MEM0 + 4 * i, &mem[i])) != 0) {
			return err;
		}
	}
	if ((err = cs_unlock(a, true)) != 0) {
		return err;
	}
	for (unsigned i = 0; i < sizeof(otp_map) / sizeof(otp_map[0]) && !err; i++) {
		uint32_t reg = otp_map[i].reg, val, size = otp_map[i].size, shift = otp_map[i].shift;

		if (i == OTP_ELEMENT_98 && (id == 2 || id == 6)) {
			reg = 0x4000;
			shift = 11;
		}
		if (bit + size - 1 >= 32) {
			val = (mem[word] & genmask(31, bit)) >> bit;
			word++;
			val |= (mem[word] & genmask(bit + size - 33, 0)) << (32 - bit);
			bit += size - 32;
		} else {
			val = (mem[word] & genmask(bit + size - 1, bit)) >> bit;
			bit += size;
		}
		if (bit == 32) {
			bit = 0;
			word++;
		}
		if (reg != 0) {
			err = cs_bits(a, reg, genmask(shift + size - 1, shift), val << shift);
			written++;
		}
	}
	err = err || cs_unlock(a, false);
	SAY("%s: OTP map %u: %u trims written%s\n", a->name, id, written, err ? ", WITH ERRORS" : "");
	return err;
}

static bool
probe(struct amp *a, unsigned otp_ms, const char *tag)
{
	uint32_t devid = 0, st = 0;
	int err;
	unsigned ms;

	err = cs_read(a, CS_DEVID, &devid);
	if (err) {
		SAY("%s: %sNO ANSWER on SE9 (%d%s)\n", a->name, tag, err, err == ENXIO ? ": NACK, or the SE9 bus is not up (sweethaptic=1)" : "");
		return false;
	}
	(void)cs_read(a, CS_REVID, &a->revid);
	for (ms = 0; ms < otp_ms; ms++) {
		if (cs_read(a, CS_IRQ1_STATUS4, &st) == 0 && (st & CS_OTP_BOOT_DONE)) {
			break;
		}
		sleep_ms(1);
	}
	(void)cs_read(a, CS_IRQ1_STATUS3, &st);
	SAY("%s: %sDEVID %#x REVID %#x, OTP boot %s%s\n", a->name, tag, devid, a->revid, ms < otp_ms ? "done" : "NOT DONE",
	    (st & CS_OTP_BOOT_ERR) ? ", OTP BOOT ERROR" : "");
	if ((devid != CS_CHIP_ID && devid != CS_CHIP_ID_R) || ms >= otp_ms || (st & CS_OTP_BOOT_ERR)) {
		return false;
	}
	a->present = true;
	return true;
}

/* Everything but power: the amplifier configured, muted, its output stage off. */
static bool
configure(struct amp *a)
{
	uint32_t pwr2 = 0;
	int err;

	err = cs_write(a, CS_IRQ1_MASK1, CS_INT1_MASK_DEFAULT) || cs_errata(a) || cs_otp(a) ||
	    cs_write(a, CS_DSP1_CCM_CORE_CTRL, 0);
	/* boost: FDT inductance/capacitance/peak current (defaults 1.0 uH, 15 uF, 3700 mA) */
	uint32_t peak = a->boost_peak_ma < 1600u ? 1600u : (a->boost_peak_ma > 4500u ? 4500u : a->boost_peak_ma);
	uint32_t lbst = (a->boost_ind_nh >= 2200u) ? 2u : (a->boost_ind_nh >= 1200u ? 1u : 0u);
	uint32_t k1 = 0x24u, k2 = 0x24u, slope = 0x75u;
	if (lbst == 1u) {
		k1 = 0x24u; k2 = 0x24u; slope = 0x6bu;
	} else if (lbst == 2u) {
		k1 = 0x40u; k2 = 0x40u; slope = 0x4au;
	}
	err = err || cs_bits(a, CS_BSTCVRT_COEFF, 0xffff, k1 | (k2 << 8)) ||
	    cs_bits(a, CS_BSTCVRT_SLOPE_LBST, 0xff03, (slope << 8) | lbst) ||
	    cs_bits(a, CS_BSTCVRT_PEAK_CUR, 0x7f, (peak - 1600u) / 50u + 0x10u);
	err = err || cs_bits(a, CS_SP_HIZ_CTRL, 0x3, a->asp_hiz & 3u) ||
	    cs_bits(a, CS_NG_CFG, 0x3f00, (a->ng_select & 0x3fu) << 8);
	/* DAI: DSP_A (ASP_FMT 0), SCLK and LRCLK slave (MSTR 0), no inversion; RX width 32, word length 24; 48 kHz */
	err = err || cs_bits(a, CS_SP_FORMAT, 0x0700 | 0x10 | 0x01 | 0x40 | 0x04 | 0xff000000u, 32u << 24) ||
	    cs_bits(a, CS_SP_RX_WL, 0x3f, 24) || cs_bits(a, CS_GLOBAL_CLK_CTRL, 0x1f, 0x03);
	/* the slots (mixer: ASPRX1/ASPRX2 Slot Position 0 for L, 1 for R), PCM source ASP RX1 (bypass) */
	err = err || cs_bits(a, CS_SP_FRAME_RX_SLOT, 0x3f3f, a->slot | a->slot << 8) || cs_bits(a, CS_DAC_PCM1_SRC, 0x7f, 0x08);
	/* SCLK 6.144 MHz as the PLL reference (cs35l41_component_set_sysclk with cfg 0x28) */
	err = err || cs_bits(a, CS_SP_RATE_CTRL, 0x3f, 0x28) || cs_bits(a, CS_PLL_CLK_CTRL, 0x0800, 0x0800) ||
	    cs_bits(a, CS_PLL_CLK_CTRL, 0x07e0, 0x28 << 5) || cs_bits(a, CS_PLL_CLK_CTRL, 0x10, 0) ||
	    cs_bits(a, CS_PLL_CLK_CTRL, 0x07, 0) || cs_bits(a, CS_PLL_CLK_CTRL, 0x0800, 0) || cs_bits(a, CS_PLL_CLK_CTRL, 0x10, 0x10);
	/* the FS monitor for SCLK > 6 MHz (cs35l41_dai_set_sysclk): fs1 16, fs2 36 */
	err = err || cs_unlock(a, true) || cs_write(a, CS_TST_FS_MON0, 16 | 36u << 12) || cs_unlock(a, false);
	/* gain: bottom/mono 17 (17.5 dB as Android), top 5 (5.5 dB, -12 dB balance in stereo ASP bypass); muted, DRE on, ASP RX1 on */
	uint32_t init_gain = (n_amps > 1u && a->is_left && !amp_dsp_wanted) ? top_gain : CS_PCM_GAIN_ANDROID;
	err = err || cs_bits(a, CS_AMP_GAIN_CTRL, 0x1f << 5, init_gain << 5) ||
	    cs_bits(a, CS_AMP_DIG_VOL_CTRL, 0x7ff << 3, CS_VOL_MUTE << 3) || cs_bits(a, CS_AMP_OUT_MUTE, 0x10, 0x10) ||
	    cs_bits(a, CS_PWR_CTRL3, 1u << 20 | 1u << 4, 1u << 20 | 1u << 4) || cs_bits(a, CS_SP_ENABLES, 1u << 16, 1u << 16);
	(void)cs_read(a, CS_PWR_CTRL2, &pwr2);
	a->pwr2 = pwr2;
	SAY("%s: %s (PWR_CTRL2 %#x)\n", a->name, err ? "CONFIGURATION FAILED" : "configured: ASP bypass, DSP_A slot, 24/32, PLL from "
	    "SCLK 6.144 MHz, gain 17, muted", pwr2);
	a->prepared = !err;
	if (!err && amp_dsp_wanted) {
		(void)halo_load(a);
	}
	return !err;
}

/* 0958: what "the I2C bus is up" rests on: a DEVID read of each discovered amplifier. */
static void
se9_look(const char *why)
{
	for (unsigned i = 0; i < n_amps; i++) {
		uint32_t id = 0;
		int e = cs_read(&amps[i], CS_DEVID, &id);
		SAY("I2C state (%s): DEVID read of %s -> %d (waited %u ms at boot)\n",
		    why, amps[i].name, e, se9_waited_ms);
	}
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

/*
 * 0958: an amplifier that did not answer at boot is probed again: its own reset pulse (as sweet_amp_prepare(): low, 3 ms, high,
 * 3 ms, only with sndgpio=1; the other amplifier is left alone), the DEVID read, and if it answers the same configure() as at
 * boot, so it joins the next start. Lazy: from sweet_amp_start() (the watcher thread, never the audio feeder), at most once per
 * 10 s per amplifier, 20 times per boot; `force' (poke a probe) skips the 10 s. One log line per attempt. Cost of a failed try
 * ~7 ms; a successful one adds the OTP wait (<= 30 ms) and configure().
 */
static void
reprobe_one(struct amp *a, bool force)
{
	char tag[24];
	uint64_t now = now_us();

	if (a->prepared || a->on || (!force && (a->reprobes >= CS_REPROBE_MAX ||
	    (a->last_try_us != 0 && now - a->last_try_us < CS_REPROBE_GAP_US)))) {
		return;
	}
	a->last_try_us = now;
	a->reprobes++;
	snprintf(tag, sizeof(tag), "re-probe %u: ", a->reprobes);
	if (pmic_writes) {
		cs_drive_reset(a, 0);
		sleep_ms(3);
		cs_drive_reset(a, 1);
		sleep_ms(3);
	}
	a->present = false;
	if (probe(a, CS_REPROBE_OTP_MS, tag)) {
		(void)configure(a);
	}
}

void
sweet_amp_reprobe(void)
{
	/* (poke a probe) */
	if (n_amps == 0) {
		return;
	}
	if (!lck_mtx_try_lock(&reprobe_lock)) {
		SAY("re-probe: one is running already\n");
		return;
	}
	for (unsigned i = 0; i < n_amps; i++) {
		if (!amps[i].prepared) {
			reprobe_one(&amps[i], true);
		}
	}
	lck_mtx_unlock(&reprobe_lock);
}

bool
sweet_amp_ready(void)
{
	for (unsigned i = 0; i < n_amps; i++) {
		if (amps[i].prepared) {
			return true;
		}
	}
	return false;
}

/* Found, reset (sndgpio=1), configured: powered down and muted. Once. */
bool
sweet_amp_prepare(void)
{
	static bool tried;
	bool any = false;
	uint32_t dsp_arg = 0;

	if (PE_parse_boot_argn("snddsp", &dsp_arg, sizeof(dsp_arg))) {
		amp_dsp_wanted = dsp_arg != 0 ? 1 : 0;
	}

	if (tried) {
		return sweet_amp_ready();
	}
	tried = true;
	cs_probe_fdt_once();
	if (n_amps == 0) {
		return false;
	}
	PE_parse_boot_argn("sndgpio", &pmic_writes, sizeof(pmic_writes));
	if (pmic_writes) {
		/* the reset pulse cs35l41_probe() makes: low >= 2 ms, then high, 2 ms before the first access */
		for (unsigned i = 0; i < n_amps; i++) {
			cs_drive_reset(&amps[i], 0);
		}
		sleep_ms(3);
		for (unsigned i = 0; i < n_amps; i++) {
			cs_drive_reset(&amps[i], 1);
		}
		sleep_ms(3);
	}
	/*
	 * Wait up to 15 s until any discovered amplifier answers on I2C.
	 */
	{
		uint32_t id = 0;
		unsigned waited;

		for (waited = 0; waited < 15000; waited += 100) {
			bool hit = false;
			for (unsigned i = 0; i < n_amps; i++) {
				if (cs_read(&amps[i], CS_DEVID, &id) == 0) {
					hit = true;
					break;
				}
			}
			if (hit) {
				break;
			}
			sleep_ms(100);
		}
		se9_waited_ms = waited;
		SAY("I2C: %s after %u ms\n", waited < 15000 ? "an amplifier answers" : "NO AMPLIFIER ANSWERS (or the bus never came up)",
		    waited);
	}
	for (unsigned i = 0; i < n_amps; i++) {
		struct amp *a = &amps[i];

		if (!probe(a, 100, "")) {
			se9_look("boot probe failed");
			if (a->has_rst && !a->rst_is_tlmm && a->reset_gpio >= 0) {
				gpio_look((unsigned)a->reset_gpio);
			}
			if (!pmic_writes) {
				SAY("%s: if its reset line above is low or an input, sndgpio=1 lets this kernel drive it high\n", a->name);
			}
			continue;
		}
		any |= configure(a);
	}
	SAY("%s\n", any ? "AMPLIFIERS READY (powered down, muted)" : "NO AMPLIFIER READY");
	return any;
}

/* The digital volume: `below' eighths of a dB under Android's level (0 = Android's own); over 816: mute. */
bool
sweet_amp_volume(uint32_t below)
{
	uint32_t code = below > CS_VOL_MAX_BELOW ? CS_VOL_MUTE : ((0x800u - below) & 0x7ffu);
	int err = 0;

	for (unsigned i = 0; i < n_amps; i++) {
		if (amps[i].prepared) {
			err |= cs_bits(&amps[i], CS_AMP_DIG_VOL_CTRL, 0x7ff << 3, code << 3);
		}
	}
	below_now = below;
	return err == 0;
}

/* Powered up and unmuted at the current volume: only while the TDM clock runs (the PLL locks to SCLK). */
bool
sweet_amp_start(void)
{
	bool any = false;

	if (gave_up || n_amps == 0) {
		return false;
	}
	/* 0958: an amplifier missing since boot gets another try now (rate-limited inside; skipped if poke a probe is at it) */
	if (lck_mtx_try_lock(&reprobe_lock)) {
		for (unsigned i = 0; i < n_amps; i++) {
			reprobe_one(&amps[i], false);
		}
		lck_mtx_unlock(&reprobe_lock);
	}
	for (unsigned i = 0; i < n_amps; i++) {
		struct amp *a = &amps[i];
		uint32_t s1 = 0, pwr2 = 0;
		int err;

		if (!a->prepared || a->on || !(amp_mask & (1u << i))) {
			any |= a->on;
			continue;
		}
		/* "Main AMP" (PWR_CTRL2 AMP_EN), boost (BST_EN 2), plus VMON/IMON/VPMON/VBSTMON/TEMPMON when Halo DSP runs */
		uint32_t p2_mask = a->dsp_loaded ? 0x3731u : 0x31u;
		uint32_t p2_val = a->dsp_loaded ? 0x3721u : 0x21u;
		err = cs_bits(a, CS_PWR_CTRL2, p2_mask, p2_val) || cs_unlock(a, true) || cs_write(a, 0x2084, 0x002f1aa0) ||
		    cs_unlock(a, false) || cs_bits(a, CS_PWR_CTRL1, 1, 1);
		sleep_ms(2);
		if (!err && a->dsp_loaded) {
			if (!a->dsp_running) {
				uint32_t mbox2 = 0xffffffffu, sc1 = 0, sc2 = 0;

				err = cs_bits(a, CS_DSP1_CCM_CORE_CTRL, CS_HALO_CORE_RESET | CS_HALO_CORE_EN,
				    CS_HALO_CORE_RESET | CS_HALO_CORE_EN) ||
				    cs_bits(a, CS_DSP1_CCM_CORE_CTRL, CS_HALO_CORE_RESET, 0);
				for (unsigned ms = 0; !err && ms < 50; ms += 2) {
					sleep_ms(2);
					if (cs_read(a, CS_DSP_MBOX_2, &mbox2) == 0 &&
					    (mbox2 == CS_CSPL_STS_RUNNING || mbox2 == CS_CSPL_STS_PAUSED)) {
						break;
					}
				}
				(void)cs_read(a, CS_DSP1_SCRATCH1, &sc1);
				(void)cs_read(a, CS_DSP1_SCRATCH2, &sc2);
				SAY("%s: Halo core started (MBOX2 %#x, SCRATCH1 %#x SCRATCH2 %#x)\n", a->name, mbox2, sc1, sc2);
				if (!err && mbox2 == CS_CSPL_STS_PAUSED) {
					(void)halo_mbox_cmd(a, CS_CSPL_MBOX_RESUME, CS_CSPL_STS_RUNNING);
				}
				a->dsp_running = !err;
			} else {
				(void)halo_mbox_cmd(a, CS_CSPL_MBOX_RESUME, CS_CSPL_STS_RUNNING);
			}
		}
		err = err || cs_bits(a, CS_AMP_OUT_MUTE, 0x10, 0);
		(void)cs_read(a, CS_IRQ1_STATUS1, &s1);
		(void)cs_read(a, CS_PWR_CTRL2, &pwr2);
		SAY("%s: %s (IRQ1_STATUS1 %#x, PWR_CTRL2 %#x%s)\n", a->name, err ? "START FAILED" : "ON", s1, pwr2,
		    a->dsp_running ? ", Halo DSP" : "");
		a->on = !err;
		any |= a->on;
	}
	return any;
}

/* Muted, GLOBAL_EN off, PDN_DONE waited for, the pdn patch: powered down (cs35l41_main_amp_event POST_PMD). */
static void
amp_off(struct amp *a)
{
	{
		uint32_t s1 = 0;
		unsigned ms;

		if (!a->on) {
			return;
		}
		(void)cs_bits(a, CS_AMP_OUT_MUTE, 0x10, 0x10);
		if (a->dsp_running) {
			(void)halo_mbox_cmd(a, CS_CSPL_MBOX_PAUSE, CS_CSPL_STS_PAUSED);
		}
		(void)cs_bits(a, CS_PWR_CTRL1, 1, 0);
		for (ms = 0; ms < 100; ms++) {
			if (cs_read(a, CS_IRQ1_STATUS1, &s1) == 0 && (s1 & CS_PDN_DONE)) {
				break;
			}
			sleep_ms(1);
		}
		(void)cs_write(a, CS_IRQ1_STATUS1, CS_PDN_DONE);
		(void)(cs_unlock(a, true) || cs_write(a, 0x2084, 0x002f1aa3) || cs_unlock(a, false));
		(void)cs_bits(a, CS_PWR_CTRL2, 0x01, 0);
		a->on = false;
		SAY("%s: off (%s)\n", a->name, ms < 100 ? "PDN_DONE" : "PDN NOT SEEN");
	}
}

void
sweet_amp_stop(void)
{
	for (unsigned i = 0; i < n_amps; i++) {
		amp_off(&amps[i]);
	}
}

/*
 * 1065 (sweet_voice.c): only the amplifiers in `mask' may be powered (bit 0 = slot 0 top/earpiece: Android's
 * "handset" path; bit 1 = slot 1 bottom: "speaker-mono"); one that is on and not in it is powered down now.
 * 0 or all = all discovered amps (the default).
 */
void
sweet_amp_select(uint32_t mask)
{
	if (n_amps == 0) {
		return;
	}
	uint32_t full = (1u << n_amps) - 1u;
	mask &= full;
	mask = mask == 0 ? full : mask;
	if (mask != amp_mask) {
		SAY("amplifiers allowed: %s%s%s\n", (mask & 1) ? amps[0].name : "",
		    (n_amps > 1u && mask == 3) ? " and " : "",
		    (n_amps > 1u && (mask & 2)) ? amps[1].name : "");
	}
	amp_mask = mask;
	if (n_amps > 1u && amps[0].prepared && !amps[0].dsp_loaded) {
		uint32_t g0 = (mask == 1) ? CS_PCM_GAIN_ANDROID : top_gain;
		(void)cs_bits(&amps[0], CS_AMP_GAIN_CTRL, 0x1f << 5, g0 << 5);
	}
	for (unsigned i = 0; i < n_amps; i++) {
		if (!(mask & (1u << i))) {
			amp_off(&amps[i]);
		}
	}
}

/* No error reported: true. On an error all are powered down and not started again this boot. */
bool
sweet_amp_healthy(void)
{
	for (unsigned i = 0; i < n_amps; i++) {
		struct amp *a = &amps[i];
		uint32_t s1 = 0;

		if (!a->on) {
			continue;
		}
		if (cs_read(a, CS_IRQ1_STATUS1, &s1) != 0) {
			SAY("%s: status not readable: both powered down\n", a->name);
			goto bad;
		}
		if (s1 & CS_ERRORS) {
			SAY("%s: ERROR (IRQ1_STATUS1 %#x: %s%s%s%s%s): both powered down for this boot\n", a->name, s1,
			    (s1 & 0x80000000u) ? "amp short " : "", (s1 & 0x00020000u) ? "over-temperature " : "",
			    (s1 & 0x0100u) ? "boost short " : "", (s1 & 0x80u) ? "boost UVP " : "", (s1 & 0x40u) ? "boost OVP" : "");
			goto bad;
		}
		if ((s1 & CS_TEMP_WARN) && !warned_temp) {
			warned_temp = true;
			SAY("%s: temperature warning (IRQ1_STATUS1 %#x)\n", a->name, s1);
		}
	}
	return true;
bad:
	gave_up = true;
	sweet_amp_stop();
	return false;
}

void
sweet_amp_status(void)
{
	for (unsigned i = 0; i < n_amps; i++) {
		struct amp *a = &amps[i];
		uint32_t s1 = 0, p1 = 0, p2 = 0, vol = 0;

		if (!a->present) {
			SAY("%s: not present (re-probes %u of %u)\n", a->name, a->reprobes, CS_REPROBE_MAX);
			continue;
		}
		(void)cs_read(a, CS_IRQ1_STATUS1, &s1);
		(void)cs_read(a, CS_PWR_CTRL1, &p1);
		(void)cs_read(a, CS_PWR_CTRL2, &p2);
		(void)cs_read(a, CS_AMP_DIG_VOL_CTRL, &vol);
		SAY("%s: %s, REVID %#x OTP %u, IRQ1_STATUS1 %#x PWR_CTRL1 %#x PWR_CTRL2 %#x DIG_VOL %#x; level %u.%u dB under "
		    "Android's%s\n", a->name, a->on ? "ON" : "off", a->revid, a->otpid, s1, p1, p2, vol, below_now / 8,
		    below_now % 8 * 125 / 100, gave_up ? "; GIVEN UP after an error" : "");
		if (a->dsp_loaded && a->cspl_xm != 0) {
			uint32_t hst = 0, hhb = 0, cen = 0, cst = 0, cerr = 0, ctemp = 0, cgain = 0;
			uint32_t calst = 0, calsel = 0, calset = 0, cbal = 0, catten = 0, spow = 0, mbox2 = 0, ag = 0, rx1r = 0;

			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->fw_xm + 0) * 4, &hst);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->fw_xm + 1) * 4, &hhb);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0) * 4, &cen);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 2) * 4, &cst);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 3) * 4, &cerr);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 4) * 4, &ctemp);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 5) * 4, &cgain);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 9) * 4, &calst);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 11) * 4, &calsel);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 12) * 4, &calset);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0x49) * 4, &cbal);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0x4a) * 4, &catten);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0x4b) * 4, &spow);
			(void)cs_read(a, CS_DSP_MBOX_2, &mbox2);
			(void)cs_read(a, CS_AMP_GAIN_CTRL, &ag);
			(void)cs_read(a, CS_DSP1_RX1_RATE, &rx1r);
			uint32_t bmt = 0, bmx = 0, bot = 0, box = 0, bab = 0, rpw = 0, bv1 = 0, p3 = 0;

			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0x43) * 4, &bmt);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0x44) * 4, &bmx);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0x45) * 4, &bot);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0x46) * 4, &box);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0x47) * 4, &bab);
			(void)cs_read(a, CS_DSP1_XMEM_UNPACK24_0 + (a->cspl_xm + 0x48) * 4, &rpw);
			(void)cs_read(a, 0x00003800u, &bv1);
			(void)cs_read(a, CS_PWR_CTRL3, &p3);
			SAY("%s: Halo: xm %#x st %#x hb %u mbox2 %#x ag %#x rx1r %#x bv1 %#x p3 %#x | CSPL: en %#x st %#x err %#x T %#x g %#x cal %#x/%#x/%#x bal %#x att %#x pwr %#x\n",
			    a->name, a->cspl_xm, hst, hhb, mbox2, ag, rx1r, bv1, p3, cen, cst, cerr, ctemp, cgain, calst, calsel, calset, cbal, catten, spow);
			SAY("%s: BDLOG: maxT %#x maxX %#x overT %u overX %u abnMute %#x redPwr %#x\n",
			    a->name, bmt, bmx, bot, box, bab, rpw);
		}
	}
}
bool
sweet_amp_dsp_active(void)
{
	if (n_amps == 0) {
		return false;
	}
	for (unsigned i = 0; i < n_amps; i++) {
		if (!amps[i].dsp_loaded) {
			return false;
		}
	}
	return true;
}

int
sweet_amp_set_dsp(int on)
{
	amp_dsp_wanted = on != 0 ? 1 : 0;
	sweet_amp_stop();
	for (unsigned i = 0; i < n_amps; i++) {
		struct amp *a = &amps[i];

		if (!a->prepared) {
			continue;
		}
		if (amp_dsp_wanted) {
			(void)cs_bits(a, CS_AMP_GAIN_CTRL, 0x1f << 5, CS_PCM_GAIN_ANDROID << 5);
			(void)halo_load(a);
		} else {
			halo_stop_core(a);
			a->dsp_loaded = false;
			(void)cs_write(a, CS_DSP1_CCM_CORE_CTRL, 0);
			(void)cs_bits(a, CS_DAC_PCM1_SRC, 0x7f, CS_PCM_SRC_ASP);
			if (n_amps > 1u && a->is_left && amp_mask != 1) {
				(void)cs_bits(a, CS_AMP_GAIN_CTRL, 0x1f << 5, top_gain << 5);
			}
			SAY("%s: switched back to ASP bypass\n", a->name);
		}
	}
	return 0;
}

static int
sysctl_sweet_amp_dsp SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = amp_dsp_wanted;
	int err = sysctl_handle_int(oidp, &val, 0, req);

	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		err = sweet_amp_set_dsp(val);
	}
	return err;
}
SYSCTL_PROC(_nami_audio, OID_AUTO, amp_dsp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_sweet_amp_dsp, "I",
    "CS35L41 Halo DSP firmware (0=ASP bypass, 1=Halo spk-prot)");

static int
sysctl_sweet_amp_top_gain SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int val = (int)top_gain;
	int err = sysctl_handle_int(oidp, &val, 0, req);

	if (err == 0 && req->newptr != USER_ADDR_NULL) {
		if (val < 0) {
			val = 0;
		} else if (val > 20) {
			val = 20;
		}
		top_gain = (uint32_t)val;
		if (n_amps > 1u && amps[0].prepared && !amps[0].dsp_loaded && amp_mask != 1) {
			(void)cs_bits(&amps[0], CS_AMP_GAIN_CTRL, 0x1f << 5, top_gain << 5);
		}
		SAY("%s: ASP bypass analog gain set to %u (%u.5 dB)\n",
		    n_amps > 0 ? amps[0].name : "top", top_gain, top_gain);
	}
	return err;
}
SYSCTL_PROC(_nami_audio, OID_AUTO, amp_top_gain, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, sysctl_sweet_amp_top_gain, "I",
    "CS35L41 0x40 (top) ASP bypass analog PCM gain (0..20, 1 dB steps, default 5)");

static const struct nami_amp_ops cs35l41_amp_ops = {
	NAMI_OPS_INIT(NAMI_AMP_OPS_ABI_VERSION, struct nami_amp_ops),
	.prepare    = sweet_amp_prepare,
	.start      = sweet_amp_start,
	.stop       = sweet_amp_stop,
	.volume     = sweet_amp_volume,
	.healthy    = sweet_amp_healthy,
	.ready      = sweet_amp_ready,
	.status     = sweet_amp_status,
	.reprobe    = sweet_amp_reprobe,
	.select     = sweet_amp_select,
	.dsp_active = sweet_amp_dsp_active,
	.set_dsp    = sweet_amp_set_dsp,
	.pmic_gpio  = sweet_audio_pmic_gpio,
};

static void
cs35l41_register_early(void)
{
	nami_audio_register_amp(&cs35l41_amp_ops);
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, cs35l41_register_early);
#endif /* ARM64_BOARD_CONFIG_NAMI */
