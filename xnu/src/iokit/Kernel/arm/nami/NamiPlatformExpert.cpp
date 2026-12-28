/*
 * Minimal device-tree platform expert for Redmi Note 10 Pro (sweet).
 * Uses XNU's normal platform, power-domain and nub initialization. Hardware
 * interrupt and power-management services are supplied by separate drivers.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <kern/clock.h>

extern "C" void sweet_syssleep_set_alarm_rel(uint32_t secs);
extern "C" void sweet_syssleep_set_alarm_delta(uint32_t delta_s);
extern "C" void sweet_syssleep_clear_alarm(void);

class NamiPlatformExpert : public IODTPlatformExpert {
	OSDeclareDefaultStructors(NamiPlatformExpert);
	OSObject *pmSettingHandle = NULL;

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
	const char *deleteList(void) APPLE_KEXT_OVERRIDE;
	const char *excludeList(void) APPLE_KEXT_OVERRIDE;
	long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
	IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
	    void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;
	static IOReturn handlePMSetting(OSObject *target, const OSSymbol *type,
	    OSObject *val, uintptr_t refcon);
};

OSDefineMetaClassAndStructors(NamiPlatformExpert, IODTPlatformExpert);

#include <pexpert/arm64/nami_board.h>
#include "nami_pmic.h"
#include "nami_reboot.h"
#include "nami_rtc.h"
#include "nami_wdt.h"

long
NamiPlatformExpert::getGMTTimeOfDay(void)
{
	return nami_rtc_get_gmt_time();
}

void
NamiPlatformExpert::setGMTTimeOfDay(long secs)
{
	nami_rtc_set_gmt_time(secs);
}

extern "C" void sweet_log_mirror_start(void);
extern "C" void sweet_poke_start(void);
extern "C" void sweet_stall_start(void);
extern "C" void sweet_psci_system_off(void);
extern "C" void sweet_psci_system_reset(void);

static int
sweet_halt_restart(unsigned int type)
{
	if (type == kPEHaltCPU || type == kPEUPSDelayHaltCPU) {
		nami_reboot_prepare(NAMI_REBOOT_REASON_SHUTDOWN);
		IOLog("SWEET POWER: kPEHaltCPU -> %s + PSCI SYSTEM_OFF\n", nami_reboot_driver_name());
		__asm__ volatile ("dsb sy" ::: "memory");
		sweet_psci_system_off();
		nami_reboot_fallback_hw(true);
		for (;;) {
			__asm__ volatile ("wfe");
		}
	}
	if (type == kPERestartCPU || type == kPEPanicRestartCPU || type == kPEPanicRestartCPUNoCallouts) {
		bool to_fb = (type != kPERestartCPU) || (sweet_reboot_fastboot != 0);
		nami_reboot_prepare(to_fb ? NAMI_REBOOT_REASON_BOOTLOADER : NAMI_REBOOT_REASON_NORMAL);
		IOLog("SWEET POWER: %s -> PSCI SYSTEM_RESET (%s, driver=%s)\n",
		    type == kPERestartCPU ? "kPERestartCPU" : "kPEPanicRestartCPU",
		    to_fb ? "fastboot" : "normal", nami_reboot_driver_name());
		if (type != kPERestartCPU) {
			/* Hold panic screen visible for ~12s before resetting to fastboot */
			uint64_t freq = 0, start = 0, now = 0;
			__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(freq));
			__asm__ volatile ("mrs %0, cntvct_el0" : "=r"(start));
			if (freq == 0) {
				freq = 19200000ULL;
			}
			uint64_t end = start + freq * 12ULL;
			do {
				__asm__ volatile ("mrs %0, cntvct_el0" : "=r"(now));
			} while (now < end);
		}
		__asm__ volatile ("dsb sy" ::: "memory");
		sweet_psci_system_reset();
		nami_reboot_fallback_hw(false);
		for (;;) {
			__asm__ volatile ("wfe");
		}
	}
	return 0;
}

bool
NamiPlatformExpert::start(IOService *provider)
{
	sweet_log_mirror_start();       /* crash rescue: bsd/dev/sweet_ufs.c */
	sweet_stall_start();            /* kernel stall detector: osfmk/arm64/sweet_stall.c */
	IOLog("SWEET: starting device-tree platform expert (board=%s source=%s)\n",
	    nami_board_codename(), nami_board_source());
	if (nami_board_missing()[0] != '\0') {
		IOLog("NAMI BOARD: keys missing from /chosen/nami-board (fell back to builtin): %s\n",
		    nami_board_missing());
	}
	/* USR-13: iBoot normally fills syscfg identity properties on IODeviceTree:/
	 * and hardware identity keys on /chosen. Without serial-number / IOPlatformSerialNumber,
	 * MGCopyAnswer("SerialNumber") returns NULL (blocking absd/Absinthe init). */
	if (provider != NULL) {
		static const char kSweetSerial[] = "F2L0000SWEET";
		if (provider->getProperty("serial-number") == NULL) {
			OSData *d = OSData::withBytes(kSweetSerial, sizeof(kSweetSerial));
			if (d) {
				provider->setProperty("serial-number", d);
				d->release();
			}
		}
		if (provider->getProperty("IOPlatformSerialNumber") == NULL) {
			OSString *s = OSString::withCString(kSweetSerial);
			if (s) {
				provider->setProperty("IOPlatformSerialNumber", s);
				s->release();
			}
		}
		static const char kSweetMlb[] = "F2L00000000SWEET0";
		if (provider->getProperty("mlb-serial-number") == NULL) {
			OSData *d = OSData::withBytes(kSweetMlb, sizeof(kSweetMlb));
			if (d) {
				provider->setProperty("mlb-serial-number", d);
				d->release();
			}
		}
		static const char kSweetMod[] = "MWC22";
		if (provider->getProperty("model-number") == NULL) {
			OSData *d = OSData::withBytes(kSweetMod, sizeof(kSweetMod));
			if (d) {
				provider->setProperty("model-number", d);
				d->release();
			}
		}
		static const char kSweetReg[] = "LL/A";
		if (provider->getProperty("region-info") == NULL) {
			OSData *d = OSData::withBytes(kSweetReg, sizeof(kSweetReg));
			if (d) {
				provider->setProperty("region-info", d);
				d->release();
			}
		}
		IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
		if (chosen != NULL) {
			if (chosen->getProperty("board-id") == NULL) {
				uint32_t v = 0x06; /* D421AP default fallback */
				IORegistryEntry *mp = IORegistryEntry::fromPath("/chosen/manifest-properties", gIODTPlane);
				if (mp != NULL) {
					OSData *bord = OSDynamicCast(OSData, mp->getProperty("BORD"));
					if (bord != NULL && bord->getLength() >= sizeof(uint32_t)) {
						memcpy(&v, bord->getBytesNoCopy(), sizeof(v));
					}
					mp->release();
				}
				OSData *d = OSData::withBytes(&v, sizeof(v));
				if (d) { chosen->setProperty("board-id", d); d->release(); }
			}
			if (chosen->getProperty("die-id") == NULL) {
				uint64_t v = 0x5357454554000001ULL;
				OSData *d = OSData::withBytes(&v, sizeof(v));
				if (d) { chosen->setProperty("die-id", d); d->release(); }
			}
			if (chosen->getProperty("unique-device-id") == NULL) {
				static const uint8_t udid[16] = {
					0x00, 0x00, 0x80, 0x30, 0x53, 0x57, 0x45, 0x45,
					0x54, 0x00, 0x00, 0x01, 0x44, 0x34, 0x32, 0x31
				};
				OSData *d = OSData::withBytes(udid, sizeof(udid));
				if (d) { chosen->setProperty("unique-device-id", d); d->release(); }
			}
			if (chosen->getProperty("gid-aes-key") == NULL) {
				uint32_t v = 1;
				OSData *d = OSData::withBytes(&v, sizeof(v));
				if (d) { chosen->setProperty("gid-aes-key", d); d->release(); }
			}
			if (chosen->getProperty("uid-aes-key") == NULL) {
				uint32_t v = 1;
				OSData *d = OSData::withBytes(&v, sizeof(v));
				if (d) { chosen->setProperty("uid-aes-key", d); d->release(); }
			}
			chosen->release();
		}
	}
	if (!IODTPlatformExpert::start(provider)) {
		return false;
	}
	(void)nami_wdt_start();
	PE_parse_boot_argn("sweetrebootfb", &sweet_reboot_fastboot, sizeof(sweet_reboot_fastboot));
	PE_halt_restart = sweet_halt_restart;
#if CONFIG_NAMI_BRINGUP_DEBUG
	sweet_poke_start();             /* register scripts: bsd/dev/sweet_poke.c */
#endif
	uint64_t rtc = 0;
	if (nami_rtc_read_seconds(&rtc) == 0) {
		IOLog("SWEET RTC: %s %llu s (%s), time of day %ld\n",
		    nami_rtc_driver_name(), (unsigned long long)rtc,
		    nami_rtc_is_readonly() ? "ro" : "rw", getGMTTimeOfDay());
	} else {
		IOLog("SWEET RTC: no RTC driver readable (%s); no time of day\n", nami_rtc_driver_name());
	}
	/* Always publish IORTC (getGMTTimeOfDay() returns 0 when absent) so IOKitInitializeTime does not stall 30 s. */
	publishResource("IORTC", this);
	IOPMrootDomain *rd = IOService::getPMRootDomain();
	if (rd != NULL) {
		const OSSymbol *settings[] = {
			OSSymbol::withCString(kIOPMSettingAutoWakeSecondsKey),
			OSSymbol::withCString(kIOPMSettingAutoWakeCalendarKey),
			OSSymbol::withCString(kIOPMSettingDebugWakeRelativeKey),
			OSSymbol::withCString(kIOPMSettingMaintenanceWakeCalendarKey),
			OSSymbol::withCString(kIOPMSettingSleepServiceWakeCalendarKey),
			NULL
		};
		IOReturn sret = rd->registerPMSettingController(settings,
		    &NamiPlatformExpert::handlePMSetting, this, 0, &pmSettingHandle);
		IOLog("SWEET POWER: registered PMSettingController for wake alarms rc=0x%x\n", sret);
		for (unsigned i = 0; settings[i] != NULL; i++) {
			settings[i]->release();
		}
	}
	registerService();
	IOLog("SWEET: platform expert registered\n");
	return true;
}

static uint64_t
sweet_cal_to_utc_secs(const IOPMCalendarStruct *cs)
{
	/* Civil date (year, month 1..12, day 1..31, hour, min, sec) -> Unix UTC seconds. */
	if (cs == NULL || cs->year < 1970 || cs->month < 1 || cs->month > 12 || cs->day < 1 || cs->day > 31) {
		return 0;
	}
	int64_t y = (int64_t)cs->year - (cs->month <= 2 ? 1 : 0);
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	uint64_t yoe = (uint64_t)(y - era * 400);
	uint64_t m = cs->month;
	uint64_t doy = (153 * (m + (m > 2 ? (uint64_t)-3 : 9)) + 2) / 5 + cs->day - 1;
	uint64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	int64_t days = era * 146097 + (int64_t)doe - 719468;
	if (days < 0) {
		return 0;
	}
	return (uint64_t)days * 86400ULL + (uint64_t)cs->hour * 3600ULL +
	    (uint64_t)cs->minute * 60ULL + (uint64_t)cs->second;
}

IOReturn
NamiPlatformExpert::handlePMSetting(OSObject *target __unused, const OSSymbol *type,
    OSObject *val, uintptr_t refcon __unused)
{
	if (type == NULL || val == NULL) {
		return kIOReturnSuccess;
	}
	const char *name = type->getCStringNoCopy();
	if (type->isEqualTo(kIOPMSettingDebugWakeRelativeKey) ||
	    type->isEqualTo(kIOPMSettingAutoWakeSecondsKey)) {
		OSNumber *n = OSDynamicCast(OSNumber, val);
		if (n != NULL) {
			uint32_t secs = n->unsigned32BitValue();
			if (secs == 0) {
				sweet_syssleep_clear_alarm();
			} else if (type->isEqualTo(kIOPMSettingDebugWakeRelativeKey)) {
				sweet_syssleep_set_alarm_rel(secs);
			} else {
				sweet_syssleep_set_alarm_delta(secs);
			}
			IOLog("SWEET POWER: PMSetting %s = %u s\n", name ? name : "?", secs);
		}
		return kIOReturnSuccess;
	}
	OSData *data = OSDynamicCast(OSData, val);
	if (data != NULL && data->getLength() == sizeof(IOPMCalendarStruct)) {
		const IOPMCalendarStruct *cs = (const IOPMCalendarStruct *)data->getBytesNoCopy();
		if (cs->year == 0) {
			sweet_syssleep_clear_alarm();
			IOLog("SWEET POWER: PMSetting %s cleared\n", name ? name : "?");
		} else {
			uint64_t target_utc = sweet_cal_to_utc_secs(cs);
			clock_sec_t now_s = 0;
			clock_nsec_t now_ns = 0;
			clock_get_calendar_nanotime(&now_s, &now_ns);
			uint32_t delta = (target_utc > (uint64_t)now_s) ? (uint32_t)(target_utc - (uint64_t)now_s) : 1u;
			sweet_syssleep_set_alarm_delta(delta);
			IOLog("SWEET POWER: PMSetting %s %04u-%02u-%02u %02u:%02u:%02u UTC (in %u s)\n",
			    name ? name : "?", cs->year, cs->month, cs->day, cs->hour, cs->minute, cs->second, delta);
		}
	}
	return kIOReturnSuccess;
}

IOReturn
NamiPlatformExpert::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
    void *param1, void *param2, void *param3, void *param4)
{
	if (functionName != NULL && functionName->isEqualTo("IOPMSetSleepSupported")) {
		return kIOReturnSuccess;
	}
	return IODTPlatformExpert::callPlatformFunction(functionName, waitForFunction,
	    param1, param2, param3, param4);
}

const char *
NamiPlatformExpert::deleteList(void)
{
	return "()";
}

const char *
NamiPlatformExpert::excludeList(void)
{
	return "('chosen', 'defaults', 'cpus', 'options', 'baseband')";
}

void
NamiPlatformExpert::processTopLevel(IORegistryEntry *root)
{
	/*
	 * The stock implementation requires an Apple NVRAM /options node.
	 * SWEET has no NVRAM controller; publish real CPU/device nodes without
	 * inventing one. createNubs adds the topology's logical CPU/cluster IDs.
	 */
	IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
	if (cpus != NULL) {
		createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, NULL));
		cpus->release();
	}
	createNubs(this, IODTFindMatchingEntries(root, kIODTExclusive, excludeList()));

	/*
	 * No AppleARMIO driver publishes the /arm-io children: do it here so
	 * built-in drivers (the display, AppleCLCD) can match them. The GIC is
	 * driven by the platform code and gets no nub. The nubs hang off this
	 * platform expert: IOPlatformDevice::compareName asks its provider.
	 */
	IORegistryEntry *armio = root->childFromPath("arm-io", gIODTPlane);
	if (armio != NULL) {
		createNubs(this, IODTFindMatchingEntries(armio, kIODTExclusive, "('gic')"));
		armio->release();
	}
}

/*
 * hw.target / hw.product come from IODTPlatformExpert: the first root
 * "compatible" string and "model" (D22AP / iPhone10,3 in the ADT), which
 * is what the iPhone userland (MobileGestalt) expects.
 */
#endif /* SWEET */
