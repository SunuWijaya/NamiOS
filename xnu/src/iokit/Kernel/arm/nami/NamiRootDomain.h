/*
 * NamiRootDomain.h — NamiOS IOPMrootDomain sleep/wake hooks extracted out of
 * iokit/Kernel/IOPMrootDomain.cpp (SYS-42).
 */
#ifndef _NAMI_ROOT_DOMAIN_H_
#define _NAMI_ROOT_DOMAIN_H_

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void nami_pm_before_sleep(void);
bool nami_pm_after_wake_begin(void);
void nami_pm_after_wake_end(void);
bool nami_pm_sleep_disabled(void);
bool nami_pm_prevent_idle_sleep(void);
bool nami_pm_display_is_on(void);

/* Exported/external ABI entry points (NAMI_KPI_ABI_VERSION = 1) */
void sweet_pm_notify_syssleep_changed(void);
void sweet_pm_notify_display_changed(bool off);
void sweet_pm_ac_eval(void);
void sweet_pm_notify_external_changed(int external);
int  sweet_pm_request_sleep(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_ROOT_DOMAIN_H_ */
