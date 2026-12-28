#!/usr/bin/env python3
"""The SM7250 (lito) addresses the redfin port hard-codes, read back from a phone's own flattened device tree,
so that they can be cross-checked (the HakiOS vayu port's soc.args convention). Pure Python, no dependencies.

  python3 -I tools/soc-args.py DTB             KEY=VALUE lines (soc.args), each with the DT node it came from
  python3 -I tools/soc-args.py DTB --emit-toml [soc.addrs] TOML block ready to paste into devices/<name>/device.toml
  python3 -I tools/soc-args.py DTB --check     compare with the values the code uses (CODE below):
                                               exit 0 when all agree, 1 on a difference or a node not found
  python3 -I tools/soc-args.py --table         the values the code uses, and where

DTB: /sys/firmware/fdt as devices/redfin/pull-soc.sh pulls it (the live tree ABL hands over). Not Apple's ADT.
Addresses are CPU physical: a node's reg is translated through its parents' `ranges` (empty = identity).

Every CODE row: the key, the value the code uses, where (patch or file), and how the node is found in the DT.
When the code changes an address, change its row here in the same commit.
"""
import re
import struct
import sys

# --- the values the code uses ------------------------------------------------------------------------------
# finders: ('compat', REGEX, REG_INDEX)          nodes whose compatible matches
#          ('name', REGEX, REG_INDEX)            nodes whose name (with unit address) matches
#          ('regname', COMPAT_REGEX, REG_NAME)   the reg entry named REG_NAME (reg-names) of a compatible node
#          ('mem', NAME_OR_COMPAT_REGEX, PROP)   the node a phandle property (memory-region, qcom,wlan-msa-...)
#                                                of the matching node points at, its first reg
#          ('parent', COMPAT_REGEX)              the parent of a compatible node (a bus controller)
#          ('hwlock', COMPAT_REGEX)              the TCSR mutex block of a node's `hwlocks`: (base, lock index)
CODE = [
    ('smem', 0x80900000, 'xnu 0915 SMEM_PHYS; phone/wifi/smem.h SMEM_BASE', ('mem', r'^qcom,smem$', 'memory-region')),
    ('smem_size', 0x200000, 'xnu 0915 SMEM_SIZE', ('mem-size', r'^qcom,smem$', 'memory-region')),
    ('tcsr_mutex', 0x1f40000, 'phone/wifi/smem.c TCSR_MUTEX(n)', ('hwlock', r'^qcom,smem$')),
    ('smem_lock', 0x1f43000, 'xnu 0915 smem_lock (TCSR mutex + 0x1000 x hwlocks index)', ('hwlock-pa', r'^qcom,smem$')),
    ('apps_smmu', 0x15000000, 'xnu 0921/0948/0950/0952 SMMU_PA; phone/wifi/radio.c SMMU_PA', ('name', r'^apps-smmu@', 0)),
    ('aoss_qmp', 0xc300000, 'xnu 0915 aoss; phone/wifi/wland.c QMP_RAM', ('compat', r'^qcom,qmp-mbox$', 0)),
    ('ipcc', 0x408000, 'xnu 0915 ipcc; phone/wifi/ipcc.h IPCC_BASE', ('compat', r'^qcom,ipcc$', 0)),
    ('tsens0_tm', 0xc263000, 'xnu 0960 tsens0 TM', ('compat', r'^qcom,tsens', 1)),
    ('tsens1_tm', 0xc265000, 'xnu 0960 tsens1 TM', ('compat', r'^qcom,tsens', 1)),
    ('gpu', 0x3d00000, 'xnu 0904 A6_GPU_BASE', ('compat', r'^qcom,kgsl-3d0$', 0)),
    ('gpu_rscc', 0x3de0000, 'xnu 0904 RSCC', ('regname', r'^qcom,kgsl-3d0$', 'rscc')),
    ('gpucc', 0x3d90000, 'xnu 0904 A6_GPUCC', ('compat', r'gpucc', 0)),
    ('gpu_smmu', 0x3da0000, 'xnu 0904 A6_SMMU', ('name', r'^kgsl-smmu@', 0)),
    ('gpu_zap', 0x8bc15400, 'xnu 0904 (pil_gpu_region, a620_zap)', ('name', r'^pil_gpu_region', 0)),
    ('kregistry', 0xc8000000, 'xnu 0904 (GPU pool avoids it)', ('name', r'^kregistry_mem', 0)),
    ('adsp_mem', 0x89200000, 'xnu 0915 ADSP_MEMORY', ('mem', r'^qcom,lpass@', 'memory-region')),
    ('adsp_mem_size', 0x2800000, 'xnu 0915 ADSP_MEMORY_SIZE', ('mem-size', r'^qcom,lpass@', 'memory-region')),
    ('mpss_mem', 0x8c000000, 'phone/wifi/wland.c MPSS_PA', ('mem', r'^qcom,mss@', 'memory-region')),
    ('mpss_mem_size', 0x11800000, 'phone/wifi/wland.c MPSS_SIZE', ('mem-size', r'^qcom,mss@', 'memory-region')),
    ('wlan_msa', 0x8ba00000, 'phone/wifi/wlfw.c MSA_PA', ('mem', r'^qcom,icnss$', 'qcom,wlan-msa-fixed-region')),
    ('wlan_wcss', 0x18800000, 'phone/wifi/radio.c WLAN_PA, ath.c WCSS', ('compat', r'^qcom,icnss$', 0)),
    ('qup0_wrapper', 0x8c0000, 'xnu 0981 GU_WRAP_PA; phone/bt/geni.c WRAP0', ('compat', r'^qcom,qupv3-geni-se$', 0)),
    ('bt_uart_se', 0x894000, 'xnu 0981 GU_SE_PA; phone/bt/geni.c SE', ('compat', r'^qcom,msm-geni-serial-hs$', 0)),
    ('haptics_se', 0x98c000, 'xnu 0907 HAP_SE_PA (DRV2624/CS40L25A bus)', ('parent', r'^(?:ti,drv2624|cirrus,cs40l25a)$')),
    ('gcc', 0x100000, 'xnu 0907 HAP_GCC_PA; phone/bt/geni.c GCC', ('compat', r'^qcom,gcc-', 0)),
    ('camcc', 0xad00000, 'xnu 0921 CAMCC_PA', ('compat', r'camcc', 0)),
    ('spmi_core', 0xc440000, 'xnu sweet_spmi SP_CORE_PA', ('regname', r'^qcom,spmi-pmic-arb$', 'core')),
    ('spmi_chnls', 0xc600000, 'xnu sweet_spmi SP_CHNL_PA', ('regname', r'^qcom,spmi-pmic-arb$', 'chnls')),
    ('spmi_obs', 0xe600000, 'xnu sweet_spmi SP_OBS_PA', ('regname', r'^qcom,spmi-pmic-arb$', 'obsrvr')),
    ('spmi_intr', 0xe700000, 'xnu sweet_keys KEYS_INTR_PA', ('regname', r'^qcom,spmi-pmic-arb$', 'intr')),
    ('spmi_cnfg', 0xc40a000, 'xnu sweet_spmi SP_CFG_PA', ('regname', r'^qcom,spmi-pmic-arb$', 'cnfg')),
    ('tlmm', 0xf000000, 'xnu sweet_nfc TLMM_PA', ('compat', r'^qcom,(?!.*(lpi|cdc)-).*pinctrl$', 0)),
    ('cmd_db', 0x80860000, 'xnu sweet_rpmh/sweet_adsp/sweet_venus CMD_DB', ('any', ('compat', r'^qcom,cmd-db$', 0), ('name', r'^cmd_db', 0))),
    ('rpmh_rsc', 0x18220000, 'xnu sweet_rpmh RH_RSC_PA', ('any', ('regname', r'^qcom,rpmh-rsc$', 'drv-2'), ('compat', r'^qcom,rpmh-rsc$', 0))),
    ('pdc', 0xb220000, 'xnu sweet_keys KEYS_PDC_PA', ('compat', r'^qcom,.*pdc$', 0)),
    ('ufs_phy', 0x1d87000, 'xnu sweet_ufs UDX_PA_PHY', ('name', r'^ufsphy_mem@', 0)),
    ('klog_ll', 0xb8241000, 'xnu sweet_ufs SWEET_LL_PA', ('name', r'^alt_ramoops_region', 0)),
    ('ipa_fw_mem', 0x8bc00000, 'xnu sweet_mpss IPA_FW_PA', ('name', r'^pil_ipa_fw_', 0)),
    ('llcc', 0x9200000, 'xnu sweet_llcc LLCC_BASE', ('compat', r'^qcom,llcc-(?!pmu|edac)', 0)),
    ('llcc_bcast', 0x9600000, 'xnu sweet_llcc LLCC_BCAST', ('compat', r'^qcom,llcc-(?!pmu|edac)', 1)),
    ('apss_wdt', 0x17c10000, 'xnu NamiPlatformExpert FLAME_WDT_PA', ('any', ('compat', r'^qcom,msm-watchdog$', 0), ('compat', r'^qcom,kpss-wdt', 0))),
    ('ps_hold', 0xc264000, 'xnu NamiPlatformExpert SWEET_PS_HOLD_PA', ('compat', r'^qcom,pshold$', 0)),
    ('imem_reason', 0x146ab65c, 'xnu NamiPlatformExpert IMEM_RESTART_REASON', ('compat', r'^qcom,msm-imem-restart_reason$', 0)),
    ('bc_timer_ctl', 0x17c20000, 'xnu sweet_power SWEET_BC_CTL_PA', ('compat', r'^arm,armv7-timer-mem$', 0)),
    ('splash_fb', 0xa0000000, 'xnu SweetFramebuffer/sweet_a6xx SPLASH_PA', ('name', r'^cont_splash_region', 0)),
    ('mdss', 0xae00000, 'xnu sweet_gpu MDP', ('any', ('compat', r'^qcom,sde-kms$', 0), ('compat', r'^qcom,mdss$', 0))),
    ('dsi0', 0xae94000, 'xnu SweetFramebuffer SWEET_BL_DSI0_PA', ('any', ('compat', r'^qcom,mdss-dsi-ctrl$', 0), ('compat', r'^qcom,dsi-ctrl-hw', 0))),
    ('usb_dwc3', 0xa600000, 'xnu sweet_usb DWC3_PA', ('any', ('compat', r'^snps,dwc3$', 0), ('compat', r'^qcom,dwc-usb3-msm$', 0))),
    ('usb_qusb2', 0x88e2000, 'xnu sweet_usb QUSB2_PA', ('any', ('name', r'^qusb@', 0), ('regname', r'^qcom,usb-hsphy-snps-femto$', 'eud_enable_reg'), ('regname', r'^qcom,msm-eud$', 'eud_mode_mgr2'))),
    ('usb_hsphy', 0x88e3000, 'xnu sweet_usb HSPHY_PA', ('name', r'^hsphy@', 0)),
    ('usb_qmp', 0x88e8000, 'xnu sweet_usb QMP_PA', ('name', r'^ssphy@', 0)),
    ('ipa_reg', 0x1e40000, 'xnu sweet_ipa IPA_PA', ('ipa-reg', r'^qcom,ipa')),
    ('ipa_gsi', 0x1e04000, 'xnu sweet_ipa GSI_PA', ('any', ('regname', r'^qcom,ipa', 'gsi-base'), ('regname', r'^qcom,ipa', 'gsi'))),
    ('lpi_tlmm', 0x33c0000, 'xnu sweet_sound LPI_TLMM', ('lpi-reg', r'lpi-pinctrl')),
    ('mic_se', 0x984000, 'xnu sweet_mic/sweet_nfc I2C SE', ('any', ('parent-bus', r'^realtek,rt5514$', r'^qcom,i2c-geni$'), ('parent-bus', r'^st,st21nfc$', r'^qcom,i2c-geni$'))),
    ('touch_se', 0x880000, 'xnu sweet_sects ST_SE_PA (SecTS/FTM5 bus)', ('parent', r'^(?:sec,sec_ts|st,fts)$')),
    ('cpufreq_silver', 0x18323000, 'xnu sweet_cpufreq silver', ('compat', r'^qcom,cpufreq-hw$', 0)),
    ('cpufreq_gold', 0x18325800, 'xnu sweet_cpufreq gold', ('compat', r'^qcom,cpufreq-hw$', 1)),
    ('cpufreq_prime', 0x18327800, 'xnu sweet_cpufreq prime', ('compat', r'^qcom,cpufreq-hw$', 2)),
    ('lmh_silver', 0x18358800, 'xnu sweet_cpufreq lmh silver', ('cdev', r'^lmh_cpu0_cdev$', r'^qcom,lmh-cpu-vdd$', 0)),
    ('lmh_gold', 0x18350800, 'xnu sweet_cpufreq lmh gold', ('cdev', r'^lmh_cpu6_cdev$', r'^qcom,lmh-cpu-vdd$', 1)),
    ('cam_ife_lite', 0xacc4000, 'xnu sweet_cam IFE_LITE_PA', ('any', ('compat', r'^qcom,vfe-lite', 0), ('name', r'^qcom,ife-lite@', 0))),
    ('cam_csid_lite', 0xacc8000, 'xnu sweet_cam CSID_LITE_PA', ('any', ('compat', r'^qcom,csid-lite', 0), ('name', r'^qcom,csid-lite@', 0))),
    ('cam_ife0', 0xacaf000, 'xnu nami_ife IFE0', ('compat', r'^qcom,vfe175_130$', 0)),
    ('cam_csid0', 0xacb3000, 'xnu nami_ife CSID0', ('compat', r'^qcom,csid175_200$', 0)),
    ('cam_csiphy0', 0xace0000, 'xnu sweet_cam CSIPHY_PA(0)', ('any', ('compat', r'^qcom,csiphy$', 0), ('name', r'^qcom,csiphy@', 0))),
    ('cam_refgen', 0xff1000, 'xnu sweet_cam REFGEN_PA', ('any', ('compat', r'refgen', 0), ('name', r'^qcom,refgen@', 0))),
    ('cam_icp_sierra', 0xac10000, 'xnu sweet_icp ICP_A5_SIERRA_PA', ('any', ('regname', r'^qcom,cam-a5$', 'a5_sierra'), ('name', r'^qcom,a5@', 0))),
    ('cam_icp_cpas', 0xac40000, 'xnu sweet_icp ICP_CPAS_TOP_PA', ('any', ('compat', r'^qcom,cam-cpas$', 0), ('name', r'^qcom,cam-cpas@', 0))),
    ('venus_core', 0xaa00000, 'xnu sweet_venus SV_CORE_PA', ('compat', r'^qcom,msm-vidc$', 0)),
    ('venus_vcc', 0xab00000, 'xnu sweet_venus SV_VCC_PA', ('compat', r'videocc', 0)),
    ('venus_tbu', 0x15182000, 'xnu sweet_venus SV_TBU_PA', ('name', r'^apps-smmu@', 1)),
    ('venus_fw_mem', 0x86a00000, 'xnu sweet_venus SV_FW_PA', ('name', r'^pil_video_region', 0)),
    ('efuse', 0x786000, 'xnu sweet_venus SV_EFUSE_PA', ('efuse', r'^qcom,qfprom$|^qfprom@')),
]

# GIC INTIDs (SPI + 32) checked against `interrupts` / `interrupts-extended` (GIC SPI and PDC qcom,pdc-ranges).
IRQS = [
    ('apss_wdt', 32, 'xnu sweet_stall SS_WDT_INTID', ('any', ('irq', r'^qcom,msm-watchdog$', 0), ('irq', r'^qcom,kpss-wdt', 0))),
    ('bc_timer', 40, 'xnu sweet_power SWEET_BC_INTID', ('irq-or-child', r'^arm,armv7-timer-mem$', 0)),
    ('mdss', 115, 'xnu SweetFramebuffer SWEET_MDSS_INTID', ('any', ('irq', r'^qcom,sde-kms$', 0), ('irq', r'^qcom,mdss$', 0))),
    ('touch', 240, 'xnu sweet_sects ST_IRQ_INTID', ('irq', r'^qcom,(?!.*(lpi|cdc)-).*pinctrl$', 0)),
    ('ipcc', 261, 'xnu sweet_bb IPCC_INTID', ('irq', r'^qcom,ipcc$', 0)),
    ('usb_dwc3', 272, 'xnu sweet_usb DWC3_IRQ_INTID', ('irq', r'^snps,dwc3$', 0)),
    ('ufs', 297, 'xnu sweet_ufs ufs_irq_intid', ('irq', r'^ufshc@|^qcom,ufshc$', 0)),
    ('gpu', 332, 'xnu sweet_gpu gpu_irq_intid', ('irq', r'^qcom,kgsl-3d0$', 0)),
    ('ipa_gsi', 464, 'xnu sweet_ipa GSI_INTID', ('any', ('irqname', r'^qcom,ipa', 'gsi-irq'), ('irqname', r'^qcom,ipa', 'gsi'))),
    ('cam_icp', 495, 'xnu sweet_icp ICP_GIC_INTID', ('any', ('irq', r'^qcom,cam-a5$', 0), ('irq', r'^qcom,a5@', 0))),
    ('pmic', 513, 'xnu sweet_keys/sweet_power PMIC INTID', ('irq', r'^qcom,spmi-pmic-arb$', 0)),
    ('bt_uart', 638, 'xnu sweet_geniuart GU_INTID', ('irq', r'^qcom,msm-geni-serial-hs$', 0)),
    ('wlan_ce0', 164, 'xnu sweet_wlan ce_intid[0]', ('irq', r'^qcom,icnss$', 0)),
    ('wlan_ce1', 113, 'xnu sweet_wlan ce_intid[1]', ('irq', r'^qcom,icnss$', 1)),
    ('wlan_ce2', 447, 'xnu sweet_wlan ce_intid[2]', ('irq', r'^qcom,icnss$', 2)),
    ('wlan_ce3', 448, 'xnu sweet_wlan ce_intid[3]', ('irq', r'^qcom,icnss$', 3)),
    ('wlan_ce4', 449, 'xnu sweet_wlan ce_intid[4]', ('irq', r'^qcom,icnss$', 4)),
    ('wlan_ce5', 118, 'xnu sweet_wlan ce_intid[5]', ('irq', r'^qcom,icnss$', 5)),
    ('wlan_ce6', 126, 'xnu sweet_wlan ce_intid[6]', ('irq', r'^qcom,icnss$', 6)),
    ('wlan_ce7', 128, 'xnu sweet_wlan ce_intid[7]', ('irq', r'^qcom,icnss$', 7)),
    ('wlan_ce8', 114, 'xnu sweet_wlan ce_intid[8]', ('irq', r'^qcom,icnss$', 8)),
    ('wlan_ce9', 151, 'xnu sweet_wlan ce_intid[9]', ('irq', r'^qcom,icnss$', 9)),
    ('wlan_ce10', 152, 'xnu sweet_wlan ce_intid[10]', ('irq', r'^qcom,icnss$', 10)),
    ('wlan_ce11', 119, 'xnu sweet_wlan ce_intid[11]', ('irq', r'^qcom,icnss$', 11)),
]

# SMMU stream IDs (sid, mask) checked against `iommus = <&smmu sid mask>` (sync'd with core/nami_fdt.c).
STREAMS = [
    ('ipa_ap', (0x520, 0x0), 'xnu sweet_mpss IPA_SID_AP', ('any', ('iommu', r'^qcom,ipa-smmu-ap-cb$', 0), ('iommu', r'^qcom,ipa', 0))),
    ('ipa_uc', (0x522, 0x0), 'xnu sweet_mpss IPA_SID_UC', ('any', ('iommu', r'^qcom,ipa-smmu-uc-cb$', 0), ('iommu', r'^qcom,ipa', 1))),
    ('wlan', (0xc0, 0x1), 'xnu sweet_wlan WLAN_SID', ('iommu', r'^qcom,icnss$', 0)),
    ('usb_dwc3', (0xe0, 0x0), 'xnu sweet_usb USB_SID', ('any', ('iommu', r'^qcom,dwc-usb3-msm$', 0), ('iommu', r'^snps,dwc3$', 0))),
    ('audio', (0x1401, 0x0), 'xnu sweet_sound AUDIO_SID', ('iommu', r'^qcom,msm-audio-ion$', 0)),
    ('fastrpc_cb0', (0x1403, 0x0), 'xnu sweet_adsp FASTRPC cb10', ('iommu', r'^qcom,msm_fastrpc_compute_cb10', 0)),
    ('fastrpc_cb1', (0x1404, 0x0), 'xnu sweet_adsp FASTRPC cb11', ('iommu', r'^qcom,msm_fastrpc_compute_cb11', 0)),
    ('fastrpc_cb2', (0x1405, 0x0), 'xnu sweet_adsp FASTRPC cb12', ('iommu', r'^qcom,msm_fastrpc_compute_cb12', 0)),
    ('cam_ife', (0x800, 0x5e0), 'xnu sweet_cam IFE_STREAM', ('any', ('label-iommu', r'^qcom,msm-cam-smmu-cb$', 'ife', 0, 'canon'), ('iommu', r'^qcom,ife-lite@', 0))),
    ('cam_icp0', (0x1042, 0x0), 'xnu sweet_icp icp_sids[0]', ('any', ('label-iommu', r'^qcom,msm-cam-smmu-cb$', 'icp', 0, 'dedup'), ('iommu', r'^qcom,a5@', 0))),
    ('cam_icp1', (0x11a0, 0x0), 'xnu sweet_icp icp_sids[1]', ('any', ('label-iommu', r'^qcom,msm-cam-smmu-cb$', 'icp', 1, 'dedup'), ('iommu', r'^qcom,a5@', 1))),
    ('cam_icp2', (0x1220, 0x0), 'xnu sweet_icp icp_sids[2]', ('any', ('label-iommu', r'^qcom,msm-cam-smmu-cb$', 'icp', 2, 'dedup'), ('iommu', r'^qcom,a5@', 2))),
    ('cam_icp3', (0x1300, 0x20), 'xnu sweet_icp icp_sids[3]', ('any', ('label-iommu', r'^qcom,msm-cam-smmu-cb$', 'icp', 3, 'dedup'), ('iommu', r'^qcom,a5@', 3))),
    ('cam_icp4', (0x1180, 0x0), 'xnu sweet_icp icp_sids[4]', ('any', ('label-iommu', r'^qcom,msm-cam-smmu-cb$', 'icp', 4, 'dedup'), ('iommu', r'^qcom,a5@', 4))),
    ('cam_icp5', (0x1200, 0x0), 'xnu sweet_icp icp_sids[5]', ('any', ('label-iommu', r'^qcom,msm-cam-smmu-cb$', 'icp', 5, 'dedup'), ('iommu', r'^qcom,a5@', 5))),
    ('cam_icp6', (0x11e0, 0x0), 'xnu sweet_icp icp_sids[6]', ('any', ('label-iommu', r'^qcom,msm-cam-smmu-cb$', 'icp', 6, 'dedup'), ('iommu', r'^qcom,a5@', 6))),
    ('cam_icp7', (0x1260, 0x0), 'xnu sweet_icp icp_sids[7]', ('any', ('label-iommu', r'^qcom,msm-cam-smmu-cb$', 'icp', 7, 'dedup'), ('iommu', r'^qcom,a5@', 7))),
    ('venus0', (0x1380, 0x0), 'xnu sweet_venus sv_venus_sids[0]', ('any', ('label-iommu', r'^qcom,msm-vidc,context-bank$', 'venus_ns', 0, 'expand'), ('iommu', r'^qcom,msm-vidc$', 0))),
    ('venus1', (0x13a0, 0x0), 'xnu sweet_venus sv_venus_sids[1]', ('any', ('label-iommu', r'^qcom,msm-vidc,context-bank$', 'venus_ns', 1, 'expand'), ('iommu', r'^qcom,msm-vidc$', 1))),
    ('venus2', (0x13c0, 0x0), 'xnu sweet_venus sv_venus_sids[2]', ('any', ('label-iommu', r'^qcom,msm-vidc,context-bank$', 'venus_ns', 2, 'expand'), ('iommu', r'^qcom,msm-vidc$', 2))),
    ('venus3', (0x13e0, 0x0), 'xnu sweet_venus sv_venus_sids[3]', ('any', ('label-iommu', r'^qcom,msm-vidc,context-bank$', 'venus_ns', 3, 'expand'), ('iommu', r'^qcom,msm-vidc$', 3))),
    ('venus4', (0x1360, 0x0), 'xnu sweet_venus sv_venus_sids[4]', ('any', ('label-iommu', r'^qcom,msm-vidc,context-bank$', 'venus_ns', 4, 'expand'), ('iommu', r'^qcom,msm-vidc$', 4))),
    ('venus_np', (0x1304, 0xe0), 'xnu sweet_venus CVP non-pixel', ('any', ('label-iommu', r'^qcom,msm-vidc,context-bank$', 'venus_sec_non_pixel', 0, 'raw'), ('iommu', r'^qcom,msm-vidc$', 5))),
    ('gpu_user', (0x0, 0x401), 'xnu sweet_a6xx GPU_SID', ('any', ('label-iommu', r'^qcom,smmu-kgsl-cb$', 'gfx3d_user', 0, 'raw'), ('iommu', r'^qcom,kgsl-3d0$', 0))),
    ('gmu_kernel', (0x5, 0x400), 'xnu sweet_a6xx GMU_SID', ('any', ('iommu', r'^qcom,smmu-gmu-kernel-cb$', 0), ('iommu', r'^qcom,kgsl-3d0$', 1))),
    ('gmu_aux', (0x4, 0x400), 'xnu sweet_a6xx gmu smr4', ('any', ('iommu', r'^qcom,smmu-gmu-user-cb$', 0), ('iommu', r'^qcom,kgsl-3d0$', 2))),
]
# a selector that finds several nodes keeps them all (--check agrees when the code's value is one of them),
# except these: the n-th hit by address (two TSENS controllers; QUP wrapper 0 of two; CSIPHY0)
NTH = {'tsens0_tm': 0, 'tsens1_tm': 1, 'qup0_wrapper': 0, 'cam_csiphy0': 0}


# --- FDT ---------------------------------------------------------------------------------------------------
class Node:
    def __init__(self, name, parent):
        self.name, self.parent, self.props, self.children = name, parent, {}, []

    @property
    def path(self):
        if self.parent is None:
            return '/'
        p = self.parent.path
        return (p if p != '/' else '') + '/' + self.name

    def walk(self):
        yield self
        for c in self.children:
            yield from c.walk()

    def cells(self, prop):
        v = self.props.get(prop)
        return None if v is None else list(struct.unpack('>%dI' % (len(v) // 4), v[:len(v) // 4 * 4]))

    def strs(self, prop):
        v = self.props.get(prop)
        return [] if not v else [s.decode(errors='replace') for s in v.rstrip(b'\0').split(b'\0')]

    def ncells(self, prop, default):
        c = self.cells(prop)
        return c[0] if c else default


def parse(blob):
    if len(blob) < 40:
        raise ValueError('too short for an FDT')
    magic, total, off_struct, off_strings = struct.unpack_from('>4I', blob, 0)
    if magic != 0xd00dfeed:
        raise ValueError('not an FDT (magic %#x)' % magic)
    p, root, cur = off_struct, None, None
    while True:
        tok, = struct.unpack_from('>I', blob, p)
        p += 4
        if tok == 1:                                    # FDT_BEGIN_NODE
            end = blob.index(b'\0', p)
            n = Node(blob[p:end].decode() or '/', cur)
            p = (end + 4) & ~3
            if cur is None:
                root = n
            else:
                cur.children.append(n)
            cur = n
        elif tok == 2:                                  # FDT_END_NODE
            cur = cur.parent
        elif tok == 3:                                  # FDT_PROP
            ln, nameoff = struct.unpack_from('>II', blob, p)
            p += 8
            s = off_strings + nameoff
            cur.props[blob[s:blob.index(b'\0', s)].decode()] = bytes(blob[p:p + ln])
            p = (p + ln + 3) & ~3
        elif tok == 4:                                  # FDT_NOP
            continue
        elif tok == 9:                                  # FDT_END
            return root
        else:
            raise ValueError(f'bad token {tok:#x} at {p - 4:#x}')


def num(cells):
    v = 0
    for c in cells:
        v = v << 32 | c
    return v


def translate(node, addr):
    """A child address of node's bus up to a CPU address, through each ancestor's ranges."""
    bus = node.parent
    while bus is not None and bus.parent is not None:
        r = bus.props.get('ranges')
        if r is None:
            return None                                  # no ranges: not memory-mapped
        if r:
            ca = bus.ncells('#address-cells', 2)
            pa = bus.parent.ncells('#address-cells', 2)
            sc = bus.ncells('#size-cells', 1)
            c, step, hit = bus.cells('ranges'), ca + pa + sc, None
            for i in range(0, len(c) - step + 1, step):
                child, parent, size = num(c[i:i + ca]), num(c[i + ca:i + ca + pa]), num(c[i + ca + pa:i + step])
                if child <= addr < child + size:
                    hit = addr - child + parent
                    break
            if hit is None:
                return None
            addr = hit
        bus = bus.parent
    return addr


def regs(node):
    """reg as [(cpu address, size)], with the parent's #address-cells/#size-cells."""
    c = node.cells('reg')
    if not c or node.parent is None:
        return []
    ac, sc = node.parent.ncells('#address-cells', 2), node.parent.ncells('#size-cells', 1)
    out = []
    for i in range(0, len(c) - ac - sc + 1, ac + sc):
        a = translate(node, num(c[i:i + ac]))
        if a is not None:
            out.append((a, num(c[i + ac:i + ac + sc])))
    return out


def phandles(root):
    return {n.cells(k)[0]: n for n in root.walk() for k in ('phandle', 'linux,phandle') if n.cells(k)}


# --- finding ------------------------------------------------------------------------------------------------
def enabled(node):
    st = node.strs('status')
    return not st or st[0] in ('ok', 'okay')


def select(root, rx):
    """Enabled nodes whose name or any compatible matches rx."""
    r = re.compile(rx)
    return [n for n in root.walk()
            if enabled(n) and (r.search(n.name) or any(r.search(c) for c in n.strs('compatible')))]


def _pdc_intid(ic, pin):
    r = ic.cells('qcom,pdc-ranges') if ic is not None else None
    if not r:
        return None
    for i in range(0, len(r) - 2, 3):
        pbase, sbase, cnt = r[i], r[i + 1], r[i + 2]
        if pbase <= pin < pbase + cnt:
            return 32 + sbase + (pin - pbase)
    return None


def _irq_parent(node, ph):
    cur = node
    while cur is not None:
        c = cur.cells('interrupt-parent')
        if c:
            return ph.get(c[0])
        cur = cur.parent
    return None


def _decode_irqs(node, ph):
    """Return list of GIC INTIDs (or None for non-GIC/unknown) from interrupts-extended or interrupts."""
    ext = node.cells('interrupts-extended')
    if ext:
        pos, out = 0, []
        while pos < len(ext):
            ic = ph.get(ext[pos])
            nc = ic.ncells('#interrupt-cells', 3) if ic is not None else 3
            if pos + 1 + nc > len(ext):
                break
            spec = ext[pos + 1 : pos + 1 + nc]
            if nc == 3 and spec[0] == 0:
                out.append(32 + spec[1])
            elif nc == 2:
                out.append(_pdc_intid(ic, spec[0]))
            else:
                out.append(None)
            pos += 1 + nc
        return out
    c = node.cells('interrupts')
    if not c:
        return []
    ic = _irq_parent(node, ph)
    nc = ic.ncells('#interrupt-cells', 3) if ic is not None else 3
    out = []
    for i in range(0, len(c) - nc + 1, nc):
        spec = c[i : i + nc]
        if nc == 3 and spec[0] == 0:
            out.append(32 + spec[1])
        elif nc == 2:
            out.append(_pdc_intid(ic, spec[0]))
        else:
            out.append(None)
    return out


def _iommu_entries(node, ph):
    c = node.cells('iommus')
    if not c:
        return []
    pos, entries = 0, []
    while pos < len(c):
        smmu = ph.get(c[pos])
        nc = smmu.ncells('#iommu-cells', 2) if smmu is not None else 2
        if pos + 1 + nc > len(c):
            break
        sid = c[pos + 1] if nc >= 1 else 0
        mask = c[pos + 2] if nc >= 2 else 0
        entries.append((sid, mask))
        pos += 1 + nc
    return entries


def find(root, ph, how):
    """[(value, where)] for one finder."""
    kind, out = how[0], []
    if kind == 'any':
        for sub in how[1:]:
            hits = find(root, ph, sub)
            if hits:
                return hits
        return []
    if kind in ('compat', 'name'):
        r = re.compile(how[1])
        for n in root.walk():
            if not enabled(n):
                continue
            if (kind == 'name' and r.search(n.name)) or (kind == 'compat' and any(r.search(c) for c in n.strs('compatible'))):
                rg = regs(n)
                if len(rg) > how[2]:
                    out.append((rg[how[2]][0], f'{n.path} reg[{how[2]}] size {rg[how[2]][1]:#x}'))
    elif kind == 'regname':
        for n in select(root, how[1]):
            names, rg = n.strs('reg-names'), regs(n)
            if how[2] in names and names.index(how[2]) < len(rg):
                a, s = rg[names.index(how[2])]
                out.append((a, f'{n.path} reg "{how[2]}" size {s:#x}'))
    elif kind == 'ipa-reg':
        for n in select(root, how[1]):
            names, rg = n.strs('reg-names'), regs(n)
            if 'ipa-shared' in names and names.index('ipa-shared') < len(rg):
                a, s = rg[names.index('ipa-shared')]
                out.append((a, f'{n.path} reg "ipa-shared" size {s:#x}'))
            elif 'ipa-base' in names and names.index('ipa-base') < len(rg):
                a, s = rg[names.index('ipa-base')]
                out.append((a + 0x40000 if s >= 0x50000 else a, f'{n.path} reg "ipa-base"+0x40000'))
    elif kind == 'lpi-reg':
        for n in select(root, how[1]):
            rg = regs(n)
            if rg:
                out.append((rg[0][0], f'{n.path} reg[0]'))
            else:
                c = n.cells('reg')
                if c and c[0]:
                    out.append((c[0], f'{n.path} raw reg[0]'))
    elif kind == 'efuse':
        for n in select(root, how[1]):
            rg = regs(n)
            if not rg:
                continue
            base, sz = rg[0]
            iris = next((ch for ch in n.children if ch.name.startswith('iris@') and ch.cells('reg')), None)
            if iris is not None:
                out.append((base + (iris.cells('reg')[0] & ~0xfff), f'{n.path}/{iris.name}'))
            elif sz >= 0x7000:
                out.append((base + 0x6000, f'{n.path} +0x6000'))
            else:
                out.append((base, f'{n.path} reg[0]'))
    elif kind == 'cdev':
        cdev_rx, fb_rx, fb_idx = how[1], how[2], how[3]
        for n in select(root, cdev_rx):
            cd = n.cells('cooling-device')
            t = ph.get(cd[0]) if cd else None
            rg = regs(t) if t is not None else []
            if rg:
                out.append((rg[0][0], f'{n.path} -> {t.path}'))
        if not out:
            nodes = select(root, fb_rx)
            if fb_idx < len(nodes):
                rg = regs(nodes[fb_idx])
                if rg:
                    out.append((rg[0][0], f'{nodes[fb_idx].path} reg[0]'))
    elif kind in ('mem', 'mem-size'):
        for n in select(root, how[1]):
            c = n.cells(how[2])
            t = ph.get(c[0]) if c else None
            rg = regs(t) if t is not None else []
            if rg:
                out.append((rg[0][0] if kind == 'mem' else rg[0][1], f'{n.path} {how[2]} -> {t.path}'))
    elif kind == 'parent':
        for n in select(root, how[1]):
            if n.parent is not None and enabled(n.parent):
                rg = regs(n.parent)
                if rg:
                    out.append((rg[0][0], f'{n.parent.path} (bus of {n.name})'))
    elif kind == 'parent-bus':
        prx = re.compile(how[2])
        for n in select(root, how[1]):
            if n.parent is not None and enabled(n.parent) and any(prx.search(c) for c in n.parent.strs('compatible')):
                rg = regs(n.parent)
                if rg:
                    out.append((rg[0][0], f'{n.parent.path} (bus of {n.name})'))
    elif kind in ('hwlock', 'hwlock-pa'):
        for n in select(root, how[1]):
            c = n.cells('hwlocks')
            t = ph.get(c[0]) if c else None
            if t is None:
                continue
            idx = c[1] if len(c) > 1 else 0
            block = t
            sc = t.cells('syscon')                       # qcom,tcsr-mutex: syscon = <&tcsr_mutex_regs base stride>
            if sc and sc[0] in ph:
                block = ph[sc[0]]
            rg = regs(block)
            if not rg:
                continue
            base = rg[0][0] + (sc[1] if sc and len(sc) > 1 else 0)
            stride = sc[2] if sc and len(sc) > 2 else 0x1000
            if kind == 'hwlock':
                out.append((base, f'{block.path} (hwlocks of {n.path}, stride {stride:#x})'))
            else:
                out.append((base + stride * idx, f'{block.path} + {stride:#x} x lock {idx} (hwlocks of {n.path})'))
    elif kind in ('irq', 'irqname', 'irq-or-child'):
        for n in select(root, how[1]):
            irqs = _decode_irqs(n, ph)
            if kind == 'irqname':
                names = n.strs('interrupt-names')
                if how[2] not in names:
                    continue
                idx = names.index(how[2])
            else:
                idx = how[2]
            if idx < len(irqs) and irqs[idx] is not None:
                out.append((irqs[idx], f'{n.path} irq[{idx}] INTID {irqs[idx]}'))
            elif kind == 'irq-or-child':
                for ch in n.children:
                    if not enabled(ch):
                        continue
                    cirqs = _decode_irqs(ch, ph)
                    if idx < len(cirqs) and cirqs[idx] is not None:
                        out.append((cirqs[idx], f'{ch.path} irq[{idx}] INTID {cirqs[idx]}'))
                        break
    elif kind == 'iommu':
        for n in select(root, how[1]):
            entries = _iommu_entries(n, ph)
            if how[2] < len(entries):
                sid, mask = entries[how[2]]
                out.append(((sid, mask), f'{n.path} iommus[{how[2]}]'))
    elif kind == 'label-iommu':
        compat_rx, want_label, idx, mode = how[1], how[2], how[3], how[4]
        for n in select(root, compat_rx):
            if want_label not in n.strs('label'):
                continue
            entries = _iommu_entries(n, ph)
            if mode == 'canon':
                entries = [(s & ~m, m) for s, m in entries]
            elif mode == 'dedup':
                uniq, seen = [], set()
                for s, m in entries:
                    key = (s & ~m, m)
                    if key not in seen:
                        seen.add(key)
                        uniq.append(key)
                entries = uniq
            elif mode == 'expand':
                exp = []
                for s, m in entries:
                    bits = [1 << b for b in range(32) if m & (1 << b)]
                    if 0 < len(bits) <= 3:
                        base = s & ~m
                        for c in range(1 << len(bits)):
                            v = base
                            for bi, bit in enumerate(bits):
                                if c & (1 << bi):
                                    v |= bit
                            exp.append((v, 0))
                    else:
                        exp.append((s, m))
                entries = exp
            if idx < len(entries):
                out.append((entries[idx], f'{n.path} ({want_label}) iommus[{idx}]'))
    else:
        raise ValueError(kind)
    out = sorted(set(out))
    return out


def resolve_table(root, table):
    ph = phandles(root)
    rows = []
    for key, val, src, how in table:
        hits = find(root, ph, how)
        if key in NTH:
            hits = [hits[NTH[key]]] if len(hits) > NTH[key] else []
        rows.append((key, val, src, hits))
    return rows


def resolve(root):
    return resolve_table(root, CODE)


def resolve_irqs(root):
    return resolve_table(root, IRQS)


def resolve_streams(root):
    return resolve_table(root, STREAMS)


def _node_enabled(n):
    st = n.strs('status')
    return not st or st[0] in ('okay', 'ok')


def recommend_device_hints(root):
    """Inspect a Linux DTB and recommend declarative [display], [ios], and [features] hints (SYS-18).

    Detects fingerprint sensors (fpc,fpc1020), camera flash (qcom,qpnp-flash-led-v2), haptics
    (ti,drv2624 / qcom,qpnp-haptics), cameras, and primary DSI panel resolution/refresh/dimensions.
    """
    by_phandle = {}
    touchid = False
    flash = False
    haptics = False
    cameras = 0
    primary_disp = None
    for n in root.walk():
        ph = n.cells('phandle') or n.cells('linux,phandle')
        if ph:
            by_phandle[ph[0]] = n
        if not _node_enabled(n):
            continue
        compats = n.strs('compatible')
        if any(re.search(r'^(fpc,fpc1020|goodix,fingerprint|qcom,qfs)', c) for c in compats):
            touchid = True
        if any(re.search(r'^(qcom,qpnp-flash-led|qcom,camera-flash)', c) for c in compats):
            flash = True
        if any(re.search(r'^(ti,drv2624|qcom,qpnp-haptics|awinic,aw86)', c) for c in compats):
            haptics = True
        if any(re.search(r'^(qcom,cam-sensor|qcom,camera|qcom,vfe-lite)', c) for c in compats):
            cameras += 1
        if 'qcom,dsi-display' in compats:
            lbl = n.strs('label')
            if primary_disp is None or (lbl and lbl[0] == 'primary') or 'primary' in n.name:
                primary_disp = n

    panel_name = ''
    width = 0
    height = 0
    refresh_hz = 0
    phys_w_mm = 0
    phys_h_mm = 0
    is_oled = False
    panel_node = None
    if primary_disp is not None:
        for prop in ('qcom,dsi-default-panel', 'qcom,dsi-panel'):
            ph = primary_disp.cells(prop)
            if ph and ph[0] in by_phandle:
                panel_node = by_phandle[ph[0]]
                break
    if panel_node is not None:
        pn = panel_node.strs('qcom,mdss-dsi-panel-name')
        if pn:
            panel_name = pn[0].split()[0]
        pt = panel_node.strs('qcom,mdss-dsi-panel-physical-type')
        is_oled = bool(pt and 'oled' in pt[0].lower())
        pw = panel_node.cells('qcom,mdss-pan-physical-width-dimension')
        ph_mm = panel_node.cells('qcom,mdss-pan-physical-height-dimension')
        if pw:
            phys_w_mm = pw[0]
        if ph_mm:
            phys_h_mm = ph_mm[0]
        for sub in panel_node.walk():
            w = sub.cells('qcom,mdss-dsi-panel-width')
            h = sub.cells('qcom,mdss-dsi-panel-height')
            fps = sub.cells('qcom,mdss-dsi-panel-framerate')
            if w and h and width == 0:
                width, height = w[0], h[0]
            if fps and fps[0] > refresh_hz:
                refresh_hz = fps[0]

    gamut = 'P3' if is_oled else 'sRGB'
    ios_hint = {
        'profile': 'd421ap',
        'version': '27.3',
        'build': '24C69',
        'product_main': 'iPhone12,3',
        'device_class_main': 'd421ap',
        'target_type': 'D421',
        'soc_generation': 'H12',
        'baseband_chipset': 'mav17',
        'exclaves': False,
    }
    if touchid:
        ios_hint['product_touchid'] = 'iPhone14,6'
        ios_hint['device_class_touchid'] = 'd49ap'

    return {
        'display': {
            'panel': panel_name,
            'width': width,
            'height': height,
            'stride': width * 4 if width else 0,
            'refresh_hz': refresh_hz or 60,
            'max_nits': 500,
            'gamut': gamut,
            'phys_w_mm': phys_w_mm,
            'phys_h_mm': phys_h_mm,
        },
        'ios': ios_hint,
        'features': {
            'camera_rear': cameras > 0,
            'camera_front': cameras > 1,
            'flash': flash,
            'haptics': haptics,
            'touchid': touchid,
            'mesa_type': 2 if touchid else 0,
            'backlight_node': panel_node is not None,
        },
    }


def main(argv):
    if argv == ['--table']:
        for key, val, src, how in CODE:
            print(f'{key:14} {val:#12x}  {src}')
        for key, val, src, how in IRQS:
            print(f'irq.{key:10} {val:12d}  {src}')
        for key, val, src, how in STREAMS:
            print(f'sid.{key:10} {val[0]:#6x}/{val[1]:#x}  {src}')
        return 0
    args = [a for a in argv if not a.startswith('--')]
    if len(args) != 1 or any(a not in ('--check', '--emit-toml') for a in argv if a.startswith('--')):
        print(__doc__.strip(), file=sys.stderr)
        return 2
    try:
        root = parse(open(args[0], 'rb').read())
    except (OSError, ValueError, struct.error) as e:
        print(f'soc-args: {args[0]}: {e}', file=sys.stderr)
        return 2
    rows = resolve(root)
    irq_rows = resolve_irqs(root)
    sid_rows = resolve_streams(root)
    if '--emit-toml' in argv:
        hints = recommend_device_hints(root)
        disp = hints['display']
        ios = hints['ios']
        feat = hints['features']
        b = lambda v: 'true' if v else 'false'
        print(f'# Generated by tools/soc-args.py --emit-toml from {root.strs("model")[:1] or ["(no model)"]} '
              f'{root.strs("compatible")[:2]}')
        print('\n[display]')
        if disp['panel']:
            print(f'panel = "{disp["panel"]}"')
        if disp['width'] and disp['height']:
            print(f'width = {disp["width"]}')
            print(f'height = {disp["height"]}')
            print(f'stride = {disp["stride"]}')
        print(f'refresh_hz = {disp["refresh_hz"]}')
        print(f'max_nits = {disp["max_nits"]}  # verify panel peak brightness')
        print(f'gamut = "{disp["gamut"]}"')
        if disp['phys_w_mm'] and disp['phys_h_mm']:
            print(f'# active display physical size from DTB: {disp["phys_w_mm"]}x{disp["phys_h_mm"]} mm')
        print('\n[ios]')
        print(f'profile = "{ios["profile"]}"  # curated 24C69 persona')
        print(f'version = "{ios["version"]}"')
        print(f'build = "{ios["build"]}"')
        print(f'product_main = "{ios["product_main"]}"')
        print(f'device_class_main = "{ios["device_class_main"]}"')
        print(f'target_type = "{ios["target_type"]}"')
        print(f'soc_generation = "{ios["soc_generation"]}"')
        print(f'baseband_chipset = "{ios["baseband_chipset"]}"')
        print(f'exclaves = {b(ios["exclaves"])}')
        if 'product_touchid' in ios:
            print(f'product_touchid = "{ios["product_touchid"]}"')
            print(f'device_class_touchid = "{ios["device_class_touchid"]}"')
        print('\n[features]')
        print(f'camera_rear = {b(feat["camera_rear"])}')
        print(f'camera_front = {b(feat["camera_front"])}')
        print(f'flash = {b(feat["flash"])}')
        print(f'haptics = {b(feat["haptics"])}')
        print(f'touchid = {b(feat["touchid"])}')
        if feat['touchid']:
            print(f'mesa_type = {feat["mesa_type"]}')
        print(f'backlight_node = {b(feat["backlight_node"])}')
        print('\n[soc.addrs]')
        for key, val, src, hits in rows:
            if not hits:
                print(f'# {key} = 0x0  # not found in DTB')
            else:
                v, where = hits[0]
                print(f'{key} = {v:#x}  # {where}')
        # Auto-derive dsi_pkt_mem (top 4 KiB page of cont_splash_region) when present in /reserved-memory
        for n in root.walk():
            if n.name.startswith('cont_splash_region') or (n.strs('label')[:1] == ['cont_splash_region']):
                rs = regs(n)
                if rs and rs[0][0] and rs[0][1] >= 0x2000:
                    dsi_pkt = (rs[0][0] + rs[0][1] - 0x1000) & ~0xfff
                    print(f'dsi_pkt_mem = {dsi_pkt:#x}  # auto-derived: {n.path} end - 0x1000')
                break
        print('\n[soc.irqs]')
        for key, val, src, hits in irq_rows:
            if not hits:
                print(f'# {key} = 0  # not found in DTB')
            else:
                v, where = hits[0]
                print(f'{key} = {v}  # {where}')
        print('\n[soc.streams]')
        for key, val, src, hits in sid_rows:
            if not hits:
                print(f'# {key} = [0x0, 0x0]  # not found in DTB')
            else:
                (sid, mask), where = hits[0]
                print(f'{key} = [{sid:#x}, {mask:#x}]  # {where}')
        return 0
    if '--check' not in argv:
        print(f'# soc-args.py: SoC addresses from {root.strs("model")[:1] or ["(no model)"]} '
              f'{root.strs("compatible")[:2]}; KEY=VALUE  # DT node')
        for key, val, src, hits in rows:
            if not hits:
                print(f'# soc_{key}: not found')
            for i, (v, where) in enumerate(hits):
                print(f'soc_{key}{"" if len(hits) == 1 else "." + str(i)}={v:#x}  # {where}')
        return 0
    bad = 0
    total = len(rows) + len(irq_rows) + len(sid_rows)
    for key, val, src, hits in rows:
        if not hits:
            state, got = 'MISSING', 'no DT node'
        elif any(v == val for v, _ in hits):
            state, got = 'ok', next(w for v, w in hits if v == val)
        else:
            state, got = 'DIFF', ', '.join(f'{v:#x} {w}' for v, w in hits)
        bad += state != 'ok'
        print(f'{state:7} {key:14} code {val:#11x}  {src}\n        {"":14} dt   {got}')
    for key, val, src, hits in irq_rows:
        if not hits:
            state, got = 'MISSING', 'no DT IRQ'
        elif any(v == val for v, _ in hits):
            state, got = 'ok', next(w for v, w in hits if v == val)
        else:
            state, got = 'DIFF', ', '.join(f'{v} {w}' for v, w in hits)
        bad += state != 'ok'
        print(f'{state:7} irq.{key:10} code {val:11d}  {src}\n        {"":14} dt   {got}')
    for key, val, src, hits in sid_rows:
        if not hits:
            state, got = 'MISSING', 'no DT iommus'
        elif any(v == val for v, _ in hits):
            state, got = 'ok', next(w for v, w in hits if v == val)
        else:
            state, got = 'DIFF', ', '.join(f'{v[0]:#x}/{v[1]:#x} {w}' for v, w in hits)
        bad += state != 'ok'
        print(f'{state:7} sid.{key:10} code {val[0]:#5x}/{val[1]:#5x}  {src}\n        {"":14} dt   {got}')
    print(f'soc-args: {total - bad} of {total} agree' + ('' if not bad else f'; {bad} to look at'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
