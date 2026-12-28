/*
 * nami_qcom_scm.h — Qualcomm TrustZone SCM call wrapper built on generic
 * nami_kpi_smccc_call() (SYS-43).
 */
#ifndef _NAMI_QCOM_SCM_H_
#define _NAMI_QCOM_SCM_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Serialized Qualcomm SCM call: x0..x7 in, x0..x3 out.
 * Handles Qualcomm's QCOM_SCM_INTERRUPTED (1) + ARM_SMCCC_QUIRK_QCOM_A6 retry
 * loop under a single mutex (may sleep on the lock).
 */
void nami_qcom_scm_call(uint64_t x[8]);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_QCOM_SCM_H_ */
