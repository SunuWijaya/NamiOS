/*
 * nami_profile.h — Vendor-neutral hardware data-profile kext registry (SYS-53).
 *
 * Separates chip-generation and IC-family register/sequence tables (e.g. Adreno
 * A6xx GMU/RSC/HWCG/CP_PROTECT tables, Qualcomm PMIC SPMI SID maps, camera
 * sensor/PLL tables, display panel init tables) from logic driver kexts so new
 * SoCs and companion ICs can ship as small pure-data kexts without editing or
 * rebuilding shared logic drivers.
 *
 * Dual-compiles in XNU (KERNEL), standalone !in_tree SDK kexts (KERNEL), and
 * host C/C++ unit tests (!KERNEL). Additive under NAMI_KPI_ABI_VERSION = 1u.
 */
#ifndef _NAMI_PROFILE_H_
#define _NAMI_PROFILE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef KERNEL
#include "nami_startup.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_PROFILE_DESC_ABI_VERSION  1u

#define NAMI_PROFILE_MAX_ENTRIES       64u
#define NAMI_PROFILE_DOMAIN_MAX        32u
#define NAMI_PROFILE_KEY_MAX           64u
#define NAMI_PROFILE_OWNER_MAX         48u

/* Conventional priority bands (higher wins on equal match specificity). */
#define NAMI_PROFILE_PRIO_FALLBACK     10u
#define NAMI_PROFILE_PRIO_SOC          50u
#define NAMI_PROFILE_PRIO_BOARD        100u
#define NAMI_PROFILE_PRIO_OVERRIDE     200u

/* Optional descriptor flags. */
#define NAMI_PROFILE_FLAG_NONE         0u
#define NAMI_PROFILE_FLAG_WILDCARD     (1u << 0) /* key is "*" or ends with "*" prefix wildcard */

/*
 * Versioned registration descriptor passed to nami_profile_register().
 *
 * - `NAMI_ABI_HEADER` (`abi_version`, `struct_size`) versions this descriptor.
 * - `data_abi_version` and `data_size` version the opaque payload at `data`.
 * - Storage pointed to by `domain`, `key`, `owner`, and `data` must remain
 *   valid for the lifetime of the kernel (typically `static const` in a kext).
 */
struct nami_profile_desc {
	NAMI_ABI_HEADER;
	const char *domain;           /* e.g. "gpu.a6xx", "pmic.qcom", "cam.sensor", "panel.dsi" */
	const char *key;              /* exact key, "prefix*", or "*" catch-all */
	const char *owner;            /* owning kext/module name (for diagnostics/sysctl) */
	uint32_t    priority;         /* higher value wins among equal-specificity matches */
	uint32_t    flags;            /* NAMI_PROFILE_FLAG_* */
	uint32_t    data_abi_version; /* schema ABI version of `*data` (must be >= 1) */
	uint32_t    reserved;         /* must be 0 */
	const void *data;             /* immutable hardware profile payload */
	size_t      data_size;        /* byte size of `*data` (must be > 0) */
};

/*
 * Metadata snapshot returned by nami_profile_find_ex() and nami_profile_list().
 */
struct nami_profile_info {
	const char *domain;
	const char *key;
	const char *owner;
	uint32_t    priority;
	uint32_t    flags;
	uint32_t    data_abi_version;
	size_t      data_size;
};

/*
 * Register a versioned hardware data profile.
 *
 * Thread-safe and safe to call at early boot before STARTUP(LOCKS) or at any
 * later point. Validates `NAMI_ABI_HEADER` via NAMI_ABI_CHECK(), rejects NULL
 * or invalid fields, and fails closed without panicking.
 *
 * Returns:
 *   0       on success (or idempotent duplicate of the exact same entry)
 *   EINVAL  on ABI/size mismatch or invalid arguments
 *   ENOSPC  when the registry has reached NAMI_PROFILE_MAX_ENTRIES
 */
int nami_profile_register(const struct nami_profile_desc *desc);

/*
 * Look up the best-matching profile in `domain` for `key` whose
 * `data_abi_version == expected_abi` and `data_size >= min_size`.
 *
 * Match precedence:
 *   1. Exact key match (`strcmp(entry->key, key) == 0`)
 *   2. Longest prefix wildcard (`entry->key` ending in '*', e.g. "0x060200*")
 *   3. Catch-all wildcard (`entry->key` == "*")
 * Within the same specificity class (and prefix length), higher `priority`
 * wins; ties are broken in favor of the latest registration.
 *
 * If `key == NULL`, only catch-all `"*"` entries match.
 * Returns `entry->data` on match, or `NULL` cleanly if no compatible profile
 * is registered. Never panics.
 */
const void *nami_profile_find(const char *domain, const char *key,
                uint32_t expected_abi, size_t min_size);

/*
 * Same as nami_profile_find(), additionally populating `*info_out` when non-NULL.
 */
const void *nami_profile_find_ex(const char *domain, const char *key,
                uint32_t expected_abi, size_t min_size,
                struct nami_profile_info *info_out);

/*
 * Enumerate registered profiles (filtered to `domain` if non-NULL, else all).
 * Copies up to `max_entries` metadata records into `out` (if non-NULL) and
 * returns the total number of matching profiles.
 */
size_t nami_profile_list(const char *domain, struct nami_profile_info *out,
           size_t max_entries);

/*
 * Format all registered profiles into `buf` as a compact comma-separated list
 * (`domain/key@v<abi>:<owner>`) for `sysctl nami.board.profiles` and boot logs.
 * Returns the number of characters written (excluding the NUL terminator).
 */
size_t nami_profile_format_summary(char *buf, size_t cap);

#ifdef KERNEL
/*
 * Self-registering early initializer for pure-data profile kexts (SYS-53).
 * Executes in the early startup rank band (before InitIOKit and before any
 * logic driver probes) in both monolithic and NAMI_NO_DRIVERS=1 kext boots.
 */
#define NAMI_PROFILE_INIT_ENTRY(name_v, fn_v) \
	NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, (name_v), fn_v)
#else
/* Host unit-test helper to clear registry state between test cases. */
void nami_profile_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_PROFILE_H_ */
