/*
 * NamiOS RPMh & vendor SCM hooks for core/nami_pmem.c and v1 compat (SYS-12 step 5, SYS-43).
 */
#ifndef _NAMI_PMEM_H_
#define _NAMI_PMEM_H_

#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int (*nami_rpmh_vote_fn)(unsigned client, const char *res, unsigned n,
    const uint32_t *offsets, const uint32_t *values);

void nami_pmem_register_rpmh(nami_rpmh_vote_fn fn);

/*
 * Vendor SCM/TEE call hook (SYS-43): Qualcomm's SCM retry/mutex wrapper
 * (qcom/nami_qcom_scm.c) registers here so /dev/pmem PMEM_SMC and legacy v1
 * _sweet_smc callers serialize through the same mutex without leaking QCOM
 * retry semantics into generic core/. When no vendor backend is registered,
 * nami_scm_dispatch() falls back to a raw nami_kpi_smccc_call(AUTO).
 */
#define NAMI_SCM_OPS_ABI_VERSION 1u

struct nami_scm_ops {
	NAMI_ABI_HEADER;
	void (*call)(uint64_t x[8]);
};

int  nami_scm_register(const struct nami_scm_ops *ops);
void nami_scm_dispatch(uint64_t x[8]);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_PMEM_H_ */
