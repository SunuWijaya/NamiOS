/*
 * nami_qcom_pmic_profile.h — Versioned Qualcomm SPMI PMIC layout profile (SYS-53).
 *
 * Registered into `core/nami_profile` under domain "pmic.qcom" by pure-data
 * SoC/board profile kexts (e.g. QcomSM7250Profile, QcomSM7150Profile,
 * QcomSM8150Profile) and consumed by `QcomSoC` (`nami_spmi.c`,
 * `nami_qcom_platform.c`) and `NamiPMICQcom` (`nami_charger.c`, `nami_keys.c`,
 * `nami_torch.c`).
 *
 * Dual-compiles in XNU (KERNEL), standalone !in_tree data kexts, and host tests.
 */
#ifndef _NAMI_QCOM_PMIC_PROFILE_H_
#define _NAMI_QCOM_PMIC_PROFILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../core/nami_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_QCOM_PMIC_PROFILE_DOMAIN       "pmic.qcom"
#define NAMI_QCOM_PMIC_PROFILE_ABI_VERSION  1u

#define NAMI_QCOM_PMIC_SID_NONE             0xffu

/*
 * Versioned SPMI Slave ID (SID) and peripheral register-page map for a
 * Qualcomm PMIC companion chipset (e.g. Pixel 5 SM7250: PM8150 on SID 0 +
 * PM7250B on SID 2 + PM8150L on SID 4/5).
 */
struct nami_qcom_pmic_profile {
	const char *name;              /* e.g. "PM8150+PM7250B+PM8150L" */
	const char *soc;               /* e.g. "sm7250" */
	bool        silicon_verified;  /* true only on verified silicon */
	uint8_t     spmi_ee;           /* default APPS Execution Environment (0) */
	uint8_t     arb_gen;           /* SPMI PMIC arbiter generation (5 or 7) */
	uint8_t     reserved0;

	/* Primary PMIC (e.g. PM8150 SID 0): PON & RTC */
	uint8_t     pon_sid;           /* NAMI_QCOM_PMIC_SID_NONE if absent */
	uint8_t     pon_kpdpwr_bit;    /* PON RT_STS bitmask for power key (default 1<<0) */
	uint8_t     pon_resin_bit;     /* PON RT_STS bitmask for vol-down (default 1<<1) */
	uint8_t     pon_gen;           /* 2 (gen2) or 3 (PMIC5 PON_PBS gen3 at +0xc0) */
	uint16_t    pon_base;          /* e.g. 0x0800 */
	uint16_t    pon_ps_hold_ctl;   /* offset within PON block (e.g. 0x5a) */
	uint16_t    pon_ps_hold_ctl2;  /* offset within PON block (e.g. 0x5b) */
	uint16_t    pon_soft_rb_spare; /* offset within PON block (e.g. 0x8f) */
	uint16_t    pon_gen3_reason;   /* offset within PON block (e.g. 0xc0; 0 if none) */
	uint16_t    reserved1;

	uint8_t     rtc_sid;           /* NAMI_QCOM_PMIC_SID_NONE if absent */
	uint8_t     rtc_alarm_bit;     /* RTC_ALARM RT_STS bitmask (default 1<<1) */
	uint16_t    rtc_rw_base;       /* e.g. 0x6000 */
	uint16_t    rtc_alarm_base;    /* e.g. 0x6100 */
	uint16_t    rtc_rdata0_off;    /* offset within rtc_rw_base (e.g. 0x48) */

	/* Charger / Fuel Gauge / BCL / ADC5 PMIC (e.g. PM7250B SID 2) */
	uint8_t     charger_sid;       /* NAMI_QCOM_PMIC_SID_NONE if absent */
	uint8_t     bcl_sid;           /* NAMI_QCOM_PMIC_SID_NONE if absent */
	uint8_t     adc_sid;           /* NAMI_QCOM_PMIC_SID_NONE if absent */
	uint8_t     qg_sid;            /* NAMI_QCOM_PMIC_SID_NONE if absent */
	uint16_t    chgr_base;         /* SMB5 CHGR (e.g. 0x1000) */
	uint16_t    dcdc_base;         /* SMB5 DCDC (e.g. 0x1100) */
	uint16_t    batif_base;        /* SMB5 BATIF (e.g. 0x1200) */
	uint16_t    usb_base;          /* SMB5 USB (e.g. 0x1300) */
	uint16_t    dc_base;           /* SMB5 DC (e.g. 0x1400) */
	uint16_t    typec_base;        /* SMB5 TYPEC (e.g. 0x1500) */
	uint16_t    misc_base;         /* SMB5 MISC (e.g. 0x1600) */
	uint16_t    pdphy_base;        /* USB PD PHY (e.g. 0x1700; 0 if absent) */
	uint16_t    bcl_base;          /* BCL v5 (e.g. 0x1d00; 0 if absent) */
	uint16_t    adc_base;          /* SPMI ADC5 (e.g. 0x3100; 0 if absent) */
	uint16_t    qg_base;           /* QPNP QG fuel gauge (e.g. 0x4800; 0 if absent) */
	uint16_t    qg_sdam_base;      /* QG SDAM (e.g. 0xb100; 0 if absent) */
	uint8_t     adc_therm_ch;      /* batt-therm channel (e.g. 0x4a; 0xff if none) */
	uint8_t     adc_vbat_ch;       /* vbat_sns channel (e.g. 0x84; 0xff if none) */
	uint8_t     adc_vusb_ch;       /* usb_in_v_div_16 channel (e.g. 0x08; 0xff if none) */
	uint8_t     reserved2;

	/* Companion PMIC (e.g. PM8150L SID 4/5): Flash LED, Temp Alarm, VolUp GPIO */
	uint8_t     flash_sid;         /* NAMI_QCOM_PMIC_SID_NONE if absent */
	uint8_t     flash_ch_mask;     /* default active torch channel mask (e.g. 0x3) */
	uint8_t     temp_alarm_sid;    /* NAMI_QCOM_PMIC_SID_NONE if absent */
	uint8_t     volup_sid;         /* NAMI_QCOM_PMIC_SID_NONE if absent */
	uint16_t    flash_base;        /* e.g. 0xd300 */
	uint16_t    temp_alarm_base;   /* e.g. 0x2400 */
	uint16_t    volup_base;        /* e.g. 0xc400 (PM8150L GPIO5) */
	uint16_t    pdc_pmic_pin;      /* default PDC wake pin (e.g. 1) */
};

/*
 * Helper to look up the active Qualcomm PMIC profile: prefers an exact board
 * codename override (e.g. "redfin"), then SoC key (e.g. "sm7250"), then "*".
 */
static inline const struct nami_qcom_pmic_profile *
nami_qcom_pmic_profile_lookup(const char *board_codename, const char *soc_name,
    struct nami_profile_info *info_out)
{
	const void *p = NULL;
	if (board_codename != NULL && board_codename[0] != '\0') {
		p = nami_profile_find_ex(NAMI_QCOM_PMIC_PROFILE_DOMAIN, board_codename,
		    NAMI_QCOM_PMIC_PROFILE_ABI_VERSION, sizeof(struct nami_qcom_pmic_profile),
		    info_out);
		if (p != NULL) {
			return (const struct nami_qcom_pmic_profile *)p;
		}
	}
	if (soc_name != NULL && soc_name[0] != '\0') {
		p = nami_profile_find_ex(NAMI_QCOM_PMIC_PROFILE_DOMAIN, soc_name,
		    NAMI_QCOM_PMIC_PROFILE_ABI_VERSION, sizeof(struct nami_qcom_pmic_profile),
		    info_out);
		if (p != NULL) {
			return (const struct nami_qcom_pmic_profile *)p;
		}
	}
	p = nami_profile_find_ex(NAMI_QCOM_PMIC_PROFILE_DOMAIN, NULL,
	    NAMI_QCOM_PMIC_PROFILE_ABI_VERSION, sizeof(struct nami_qcom_pmic_profile),
	    info_out);
	return (const struct nami_qcom_pmic_profile *)p;
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_QCOM_PMIC_PROFILE_H_ */
