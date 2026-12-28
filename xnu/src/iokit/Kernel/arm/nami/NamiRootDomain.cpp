/*
 * NamiRootDomain.cpp — NamiOS sleep/wake policy, AC-sleep assertion, demand
 * sleep timer, and wake-staging helpers for IOPMrootDomain (SYS-42).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <sys/errno.h>

#include "nami_sleep.h"
#include "NamiRootDomain.h"

extern "C" {
extern volatile int sweet_display_off;
int sweet_syssleep_mode_get(void);
void sweet_wake_stage(int stage);
extern volatile int sweet_sleep_on_ac;
extern volatile uint64_t sweet_sleep_on_ac_end;
uint64_t ml_get_hwclock(void);
}

static volatile uint64_t nami_syssleep_demand_dl;

extern "C" void
nami_pm_before_sleep(void)
{
	/* PWR-22: notify drivers (e.g. Wi-Fi) before sleep */
	nami_sleep_before_sleep();
}

extern "C" bool
nami_pm_after_wake_begin(void)
{
	nami_sleep_after_wake();
	nami_syssleep_demand_dl = 0;
	sweet_wake_stage(0);
	return nami_wake_keys_consume_rd_wake();
}

extern "C" void
nami_pm_after_wake_end(void)
{
	/* PWR-20: external power poll stood still while we slept */
	nami_power_external_refresh();
	sweet_pm_ac_eval();
}

extern "C" bool
nami_pm_sleep_disabled(void)
{
	return sweet_syssleep_mode_get() == 0;
}

extern "C" bool
nami_pm_prevent_idle_sleep(void)
{
	if (nami_power_external() < 0 && !sweet_sleep_on_ac) {
		/* PWR-20: not read yet: treat as if a cable were connected */
		return true;
	}
	/*
	 * PWR-14: never enter idle AP system sleep while the display is ON.
	 * Explicit demand sleep via nami.sched.syssleep_now=1 sets
	 * nami_syssleep_demand_dl.
	 */
	if (!sweet_display_off) {
		uint64_t ddl = nami_syssleep_demand_dl;
		if (ddl == 0 || mach_absolute_time() >= ddl) {
			return true;
		}
	}
	return false;
}

extern "C" bool
nami_pm_display_is_on(void)
{
	return !sweet_display_off;
}

extern "C" void
sweet_pm_notify_syssleep_changed(void)
{
	IOPMrootDomain *rd = IOService::getPMRootDomain();
	if (rd != NULL) {
		rd->receivePowerNotification(kIOPMAllowSleep);
	}
}

/*
 * PWR-14: Display driver notifies IOPMrootDomain on display power transitions
 * so turning the screen ON exits DesiredPowerState=2 cleanly and turning it
 * OFF allows idle sleep.
 */
extern "C" void
sweet_pm_notify_display_changed(bool off)
{
	IOPMrootDomain *rd = IOService::getPMRootDomain();
	if (rd == NULL) {
		return;
	}
	if (!off) {
		rd->requestUserActive(rd, "NamiFramebuffer display on");
	}
	if (sweet_syssleep_mode_get() != 0) {
		rd->receivePowerNotification(kIOPMAllowSleep);
	}
}

/*
 * PWR-20: no AP system sleep while a cable supplies power. The kernel driver
 * assertion any driver would take: its idle bit cancels a sleep under way and
 * keeps the idle timer from starting one, its CPU bit also stops the dark-wake
 * and demand paths. Low battery and thermal emergencies still win, as for
 * every assertion. nami.sched.sleep_on_ac=N drops it for N seconds, so sleep
 * can be tested on the cable; 1 drops it until reset.
 */
static LCK_GRP_DECLARE(nami_ac_grp, "nami_ac_awake");
static LCK_MTX_DECLARE(nami_ac_mtx, &nami_ac_grp);
static IOPMDriverAssertionID nami_ac_assertion;
static bool nami_ac_held;

static thread_call_t nami_ac_timer;

static void
nami_pm_ac_timer(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	sweet_pm_ac_eval();
}

extern "C" void
sweet_pm_ac_eval(void)
{
	IOPMrootDomain *rd = IOService::getPMRootDomain();
	if (rd == NULL) {
		return;
	}
	lck_mtx_lock(&nami_ac_mtx);
	uint64_t now = ml_get_hwclock(), end = sweet_sleep_on_ac_end;
	if (end != 0 && now >= end) {
		sweet_sleep_on_ac_end = 0;
		sweet_sleep_on_ac = 0;
	} else if (end != 0) {
		if (nami_ac_timer == NULL) {
			nami_ac_timer = thread_call_allocate_with_options(nami_pm_ac_timer, NULL,
			    THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
		}
		thread_call_enter_delayed(nami_ac_timer, mach_absolute_time() + (end - now));
	}
	int ext = nami_power_external();
	bool want = ext != 0 && !sweet_sleep_on_ac;
	const IOPMDriverAssertionType bits = kIOPMDriverAssertionCPUBit | kIOPMDriverAssertionPreventSystemIdleSleepBit;
	if (want && nami_ac_assertion == kIOPMUndefinedDriverAssertionID) {
		nami_ac_assertion = rd->createPMAssertion(bits, kIOPMDriverAssertionLevelOn, rd, "NAMI external power");
		nami_ac_held = nami_ac_assertion != kIOPMUndefinedDriverAssertionID;
	} else if (want != nami_ac_held && rd->setPMAssertionLevel(nami_ac_assertion,
	    want ? kIOPMDriverAssertionLevelOn : kIOPMDriverAssertionLevelOff) == kIOReturnSuccess) {
		nami_ac_held = want;
	}
	static int logged = -1;
	if (logged != nami_ac_held) {
		logged = nami_ac_held;
		IOLog("SWEET SYSSLEEP: external power %d, sleep_on_ac %d: system sleep %s\n", ext, sweet_sleep_on_ac,
		    nami_ac_held ? "held off" : "allowed");
	}
	lck_mtx_unlock(&nami_ac_mtx);
}

extern "C" void
sweet_pm_notify_external_changed(int external __unused)
{
	sweet_pm_ac_eval();
}

extern "C" int
sweet_pm_request_sleep(void)
{
	if (sweet_syssleep_mode_get() == 0) {
		return EPERM;
	}
	IOPMrootDomain *rd = IOService::getPMRootDomain();
	if (rd == NULL) {
		return ENXIO;
	}
	if (nami_ac_held) {
		IOLog("SWEET SYSSLEEP: demand sleep refused on external power (nami.sched.sleep_on_ac=1 allows it)\n");
		return EBUSY;
	}
	uint64_t grace = 0;
	nanoseconds_to_absolutetime(60ULL * NSEC_PER_SEC, &grace);
	nami_syssleep_demand_dl = mach_absolute_time() + grace;
	IOReturn ret = rd->sleepSystem();
	if (ret != kIOReturnSuccess) {
		nami_syssleep_demand_dl = 0;
	}
	IOLog("SWEET SYSSLEEP: demand sleepSystem() -> 0x%x\n", ret);
	return (ret == kIOReturnSuccess) ? 0 : EBUSY;
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
