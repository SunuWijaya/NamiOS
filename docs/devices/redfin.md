# Google Pixel 5 (iOS 27.3) (redfin): status

Made by `tools/docs-gen.py redfin` from [devices/redfin/device.conf](../../devices/redfin/device.conf); edit that file, not this page.

| | |
|---|---|
| title | Google Pixel 5 (iOS 27.3) |
| vendor | Google |
| soc | sm7250 (lito, Snapdragon 765G, Adreno 620) |
| ios | iOS 27.3 (24C69, iPhone 11 Pro iPhone12,3 / D421AP userland) |
| kernel | xnu-12377.121.6 (APSL-2.0, tagged xnu-12377.121.6-base) |
| boot | RAM-only fastboot boot (shim + XNU payload) |
| firmware | devices/redfin/pull-firmware.sh (output fw-redfin/, git-ignored) |
| soc-args | devices/redfin/pull-soc.sh + tools/soc-args.py --check |
| work | tasks/INDEX.md |

## Subsystems

17 works, 1 partial, 0 missing (of 18).

| Subsystem | State | Notes |
|---|---|---|
| pacstrip | works | offline arm64e->arm64 rewriter + Cortex-A76 LDAPR/LDAPUR->LDAR + fips26 HMAC verified on 24C69 81-subcache DSC |
| boot | works | xnu-12377.121.6 cross-build + SM7250 early boot + 8-core AMP (PSCI + PoC flush; Edge E=CPU0-5 A55, P=CPU6-7 A76, SweetCLPC placement, KRN-07) + USB Ethernet/netlog |
| storage | works | UFS (sda20 ios27) + 36 GiB native in-kernel R/W APFS rootfs (FS-01/FS-02, sweet_apfs) + 8 GiB shared region / Slide Info v5 |
| userland | works | PID 1 launchd + FIPSPOST + AppleKeyStore + Sandbox/AMFI + SpringBoard Lock/Home/NC/CC + 1st-party apps (Settings/Calendar/Photos/Clock/Notes/Safari) + Dropbear SSH (USR-03/USR-04) |
| display | works | SweetFramebuffer (iOS 27.3 SwapEnd 0x830 +0x88, tribuf=1, MDP direct scanout, UBWC, AppleARMBacklight 16.16 nits + TCS3701 Auto-Brightness & slider, DSP-19) + NamiSurface (v403) + SweetM2Scaler + SweetHID |
| gpu | works | Adreno 620 kernel stack (GMU/ZAP/SMMU/LLCC/DCVS) + NamiMetal (Mesa 25.0.7, AIR 2.9, iOS 27 Liquid Glass + 3D Celosia PosterBoard wallpaper, USR-04) |
| power | works | NamiBattery (PM7250B SPMI fuel gauge, real %/mV/mA/temp) + sweet_charger (SDP 900 mA ICL / 2000 mA FCC / BCL) + sweet_wakeprof + SM7250 PSCI CPU idle (nami.sched.idle=2, rail-PC 0x40000004) + AOSS system sleep (nami.sched.syssleep=3, PSCI 0x4100c244, GICv3 wake-SPIs, IOPMrootDomain idle sleep + sweet_display_off guard) + normal auto-lock (sb_idle_normal=1, PWR-01) |
| haptics | works | DRV2624 LRA over QUPv3 SE9 I2C + PM7250B GPIO1 (sweet_haptic, sweethaptic=2) + NamiHaptics.dylib injected into SpringBoard/Preferences (SYS-01); iOS 27 haptic server needs AHSFirmwareReadyNotifier (SweetAudio2, SYS-03 r27-73): CoreHaptics/UIFeedback reach the Actuator |
| sensors | works | SweetHID* + /dev/redwood-motion + kernel SEE worker on ADSP QRTR SNS 400 with /var/local/hexagon registry: 6/6 physical sensors live (accel, gyro, als, prox, compass, pressure) |
| audio | works | Hexagon ADSP + CS35L41 stereo speakers (0x40/0x41) + sound=4/mic=1 + SweetIOAudio2 (nami.audio.ioaudio2=1) + RedwoodAudio.driver HAL + audiomxd live playback verified (r27-62/63); mic records via VirtualAudio BuiltInMicSelection=1 (SYS-03 r27-73) |
| wifi | works | WCN3990 via MPSS WLFW QMI + sweet_wlan + redwood_apple80211 27.x + NamiWLAN: en0 attached, wifid scanning (64 BSS), WPA2 4-way handshake + DHCP + NTP verified live from Settings (r27-63) |
| bluetooth | works | WCN3998 in-kernel bring-up (3 Mbps, nami.net.bt_ready=1) + bluetool -R + BTBR + iOS 27.3 bluetoothd live and stable (0xfe3b/0xfe47 0xd4-byte EnhancedProfilingStats CC fix, 373+ HCI pkts, 0 crashes on r27-65); A2DP music human-verified on r27-sys07-2; HFP calls, ringtone routing and BLE pairing open (SYS-07) |
| video | works | SweetVenus IOService + sweet_venus (nami.cam.venus_kernel=1) + sweet_vmmu (/dev/vmmu, nami.cam.vmmu=1) + SweetVideoMMU + venus.mdt/b00..b04 staged and initialized live on r27-66 (SYS-01 Stage D); iOS decodes H.264 and HEVC 8/10-bit and encodes H.264 and HEVC on it through the VideoToolbox plug-ins ExampleIPB.videodecoder and .videoencoder (phone/video); owner confirmed video and HDR playback on r27-sys04-9 (SYS-04); HDR controls and PiP corners open (DSP-23) |
| nfc | works | ST54J probed over SE7 I2C (sweet_nfc + SweetNFC, NCI 0x20, fw 0x02037831, CORE_INIT ok, nami.input.nfc_id=4) (SYS-01 Stage E) |
| cellular | works | MPSS + autonomous IPA (dp stage 2) + RFC 549_38_0.mbn (DMS radio_ifs=6, dms_mode=0 online) + kernel UIM P1 physical SIM slot switch & mode-5 split release (sweet_qmux.c) + CommCenter single-SIM patches (7/10 NAS ports, 0 MsimBackoff) + kPostponementTicket dict: live SIM PIN unlock, fast registration (0 bbresets), voice calls, SMS (TEL-02), and pdp_ip0 mobile data (WDS StartNetworkInterface, nettest HTTP 200, Safari with Wi-Fi off) human-verified on r27-148 (TEL-03); VoLTE calls through the modem's own IMS (sweet_ims.c, carrier files in /var/local/fw/mbn) human-verified on r27-tel06-5 (TEL-06) |
| location | works | hardware GPS on by default (TEL-08: nami.net.locd_qmi 1, boot-arg sweetlocdqmi=0 turns it off; /var/local/loc.on from state/redfin.toml): in-kernel QMI_LOC/PDS bridge (nami_loc.c) + locationd CLEurekaController; cold boot r27-tel08-1 (driverless base + 17 kexts): Maps gets a 3D fix from 19 satellites (GPS/Galileo/GLONASS/BeiDou), 4 m, first good fix 74 s after the first request on a cold start without XTRA data, locationd 0.7 % CPU idle, IMS registration unchanged; owner outdoor Maps check open |
| touchid | works | rear FPC sensor through sweet_fpc + sweet_fpcd + sweet_qsee + SweetMesa + SweetACM, with one library of the iPhone14,6 24C69 cache, libBKDM1, relinked and redirected (FS-07; boot-args sweettouchid=1 sweetdsc=6, MKIMAGE_ADT_MESA=1, /private/var/local/dsc-alt/libBKDM1.dylib); owner on r27-fs07-1: no regression. Before that, with the whole second cache (sweetdsc=3): enrollment, unlock and wrong-finger lockout human-verified on r27-sys05-11, finger removal and passcode removal on r27-sys05-13 (SYS-05) |
| camera | partial | sweet_cam (/dev/redwood-camera, camcc PLL0 1200 MHz, titan top GDSC) + sweet_torch (PM8150L flash LED, 100 mA) + sweet_icp (Titan 175 ICP M1 probe_ok in 39 ms, fw 0x1000100, PING_ACK ok, 0 faults) live on r27-66; torch: Control Centre Flashlight works via SweetHaptics AVFlashlight hooks + ADT camera-flash (SYS-03 r27-73); preview, photos (HEIC) and 1080p video from all three cameras through NamiCamera.dylib in cameracaptured (phone/camera), pictures come as NV12 from the image hardware by default (nami_ife, nami.cam.ife=1): about 25 fps on the main camera and 27.5% CPU against 70.7% for the RAW10 path on the processor, which photos still use (nami.cam.ife_still=0); owner check of quality, smoothness and heat open (SYS-40) |
