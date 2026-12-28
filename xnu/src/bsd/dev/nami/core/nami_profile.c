/*
 * nami_profile.c — Generic vendor-neutral hardware data-profile registry (SYS-53).
 *
 * Dual-compiles in XNU (KERNEL) and host C unit tests (!KERNEL).
 * Uses a lightweight atomic spinlock so data-profile kexts can safely register
 * during early boot (before or after STARTUP(LOCKS)) and logic drivers or
 * sysctl readers can query concurrently from any context without sleeping.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <kern/startup.h>
#include <libkern/libkern.h>
#include "nami_sysctl.h"
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

#include "nami_profile.h"

struct nami_profile_slot {
	char        domain[NAMI_PROFILE_DOMAIN_MAX];
	char        key[NAMI_PROFILE_KEY_MAX];
	char        owner[NAMI_PROFILE_OWNER_MAX];
	uint32_t    priority;
	uint32_t    flags;
	uint32_t    data_abi_version;
	uint32_t    seq;
	const void *data;
	size_t      data_size;
	size_t      key_len;
	bool        is_catchall;
	bool        is_prefix_wild;
};

static struct nami_profile_slot g_profiles[NAMI_PROFILE_MAX_ENTRIES];
static size_t                   g_profile_count;
static uint32_t                 g_profile_seq;
static uint32_t                 g_profile_lock;

static inline void
profile_lock(void)
{
	while (__atomic_exchange_n(&g_profile_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__) || defined(__arm64__)
		__asm__ volatile ("yield" ::: "memory");
#endif
	}
}

static inline void
profile_unlock(void)
{
	__atomic_store_n(&g_profile_lock, 0u, __ATOMIC_RELEASE);
}

static bool
valid_bounded_cstr(const char *s, size_t max_buf, size_t *out_len)
{
	if (s == NULL || s[0] == '\0') {
		return false;
	}
	size_t n = 0;
	while (n < max_buf && s[n] != '\0') {
		n++;
	}
	if (n == 0 || n >= max_buf) {
		return false;
	}
	if (out_len != NULL) {
		*out_len = n;
	}
	return true;
}

static void
copy_cstr(char *dst, size_t cap, const char *src)
{
	if (cap == 0) {
		return;
	}
	if (src == NULL || src[0] == '\0') {
		dst[0] = '\0';
		return;
	}
	size_t n = strlen(src);
	if (n >= cap) {
		n = cap - 1u;
	}
	memcpy(dst, src, n);
	dst[n] = '\0';
}

int
nami_profile_register(const struct nami_profile_desc *desc)
{
	if (!NAMI_ABI_CHECK("nami_profile_desc", desc, NAMI_PROFILE_DESC_ABI_VERSION)) {
		return EINVAL;
	}

	size_t dom_len = 0;
	size_t key_len = 0;
	if (!valid_bounded_cstr(desc->domain, NAMI_PROFILE_DOMAIN_MAX, &dom_len) ||
	    !valid_bounded_cstr(desc->key, NAMI_PROFILE_KEY_MAX, &key_len)) {
		return EINVAL;
	}
	if (desc->data == NULL || desc->data_size == 0 ||
	    desc->data_abi_version == 0 || desc->reserved != 0) {
		return EINVAL;
	}
	if ((desc->flags & ~NAMI_PROFILE_FLAG_WILDCARD) != 0u) {
		return EINVAL;
	}

	const char *owner = (desc->owner != NULL && desc->owner[0] != '\0') ? desc->owner : "unknown";
	size_t owner_len = 0;
	if (!valid_bounded_cstr(owner, NAMI_PROFILE_OWNER_MAX, &owner_len)) {
		return EINVAL;
	}

	bool is_catchall = (key_len == 1u && desc->key[0] == '*');
	bool is_prefix_wild = (!is_catchall && key_len >= 2u && desc->key[key_len - 1u] == '*');
	uint32_t norm_flags = desc->flags;
	if (is_catchall || is_prefix_wild) {
		norm_flags |= NAMI_PROFILE_FLAG_WILDCARD;
	}

	profile_lock();

	/* Idempotent re-registration of the exact same entry succeeds cleanly. */
	for (size_t i = 0; i < g_profile_count; i++) {
		const struct nami_profile_slot *s = &g_profiles[i];
		if (strcmp(s->domain, desc->domain) == 0 &&
		    strcmp(s->key, desc->key) == 0 &&
		    strcmp(s->owner, owner) == 0 &&
		    s->data_abi_version == desc->data_abi_version &&
		    s->priority == desc->priority &&
		    s->data == desc->data &&
		    s->data_size == desc->data_size) {
			profile_unlock();
			return 0;
		}
	}

	if (g_profile_count >= NAMI_PROFILE_MAX_ENTRIES) {
		profile_unlock();
#ifdef KERNEL
		printf("NAMI PROFILE: registry full (%u); cannot register %s/%s (%s)\n",
		    (unsigned)NAMI_PROFILE_MAX_ENTRIES, desc->domain, desc->key, owner);
#endif
		return ENOSPC;
	}

	struct nami_profile_slot *slot = &g_profiles[g_profile_count++];
	copy_cstr(slot->domain, sizeof(slot->domain), desc->domain);
	copy_cstr(slot->key, sizeof(slot->key), desc->key);
	copy_cstr(slot->owner, sizeof(slot->owner), owner);
	slot->priority         = desc->priority;
	slot->flags            = norm_flags;
	slot->data_abi_version = desc->data_abi_version;
	slot->seq              = ++g_profile_seq;
	slot->data             = desc->data;
	slot->data_size        = desc->data_size;
	slot->key_len          = key_len;
	slot->is_catchall      = is_catchall;
	slot->is_prefix_wild   = is_prefix_wild;

	profile_unlock();
	return 0;
}

/*
 * Match classification:
 *   3 = exact match
 *   2 = prefix wildcard ("prefix*")
 *   1 = catch-all wildcard ("*")
 *   0 = no match
 */
static unsigned
profile_match_slot(const struct nami_profile_slot *s, const char *key, size_t *prefix_len_out)
{
	*prefix_len_out = 0;
	if (key != NULL && key[0] != '\0') {
		if (!s->is_catchall && !s->is_prefix_wild) {
			return strcmp(s->key, key) == 0 ? 3u : 0u;
		}
		if (s->is_prefix_wild) {
			size_t plen = s->key_len - 1u;
			if (strncmp(key, s->key, plen) == 0) {
				*prefix_len_out = plen;
				return 2u;
			}
			return 0u;
		}
	}
	if (s->is_catchall) {
		return 1u;
	}
	return 0u;
}

const void *
nami_profile_find_ex(const char *domain, const char *key,
    uint32_t expected_abi, size_t min_size,
    struct nami_profile_info *info_out)
{
	if (domain == NULL || domain[0] == '\0' || expected_abi == 0) {
		return NULL;
	}

	profile_lock();

	const struct nami_profile_slot *best = NULL;
	unsigned best_cls = 0;
	size_t best_plen = 0;

	for (size_t i = 0; i < g_profile_count; i++) {
		const struct nami_profile_slot *s = &g_profiles[i];
		if (strcmp(s->domain, domain) != 0) {
			continue;
		}
		if (s->data_abi_version != expected_abi || s->data_size < min_size) {
			continue;
		}
		size_t plen = 0;
		unsigned cls = profile_match_slot(s, key, &plen);
		if (cls == 0) {
			continue;
		}
		bool better = false;
		if (best == NULL) {
			better = true;
		} else if (cls != best_cls) {
			better = cls > best_cls;
		} else if (plen != best_plen) {
			better = plen > best_plen;
		} else if (s->priority != best->priority) {
			better = s->priority > best->priority;
		} else {
			better = s->seq > best->seq;
		}
		if (better) {
			best = s;
			best_cls = cls;
			best_plen = plen;
		}
	}

	const void *result = NULL;
	if (best != NULL) {
		result = best->data;
		if (info_out != NULL) {
			info_out->domain           = best->domain;
			info_out->key              = best->key;
			info_out->owner            = best->owner;
			info_out->priority         = best->priority;
			info_out->flags            = best->flags;
			info_out->data_abi_version = best->data_abi_version;
			info_out->data_size        = best->data_size;
		}
	}

	profile_unlock();
	return result;
}

const void *
nami_profile_find(const char *domain, const char *key,
    uint32_t expected_abi, size_t min_size)
{
	return nami_profile_find_ex(domain, key, expected_abi, min_size, NULL);
}

size_t
nami_profile_list(const char *domain, struct nami_profile_info *out,
    size_t max_entries)
{
	profile_lock();
	size_t total = 0;
	for (size_t i = 0; i < g_profile_count; i++) {
		const struct nami_profile_slot *s = &g_profiles[i];
		if (domain != NULL && domain[0] != '\0' && strcmp(s->domain, domain) != 0) {
			continue;
		}
		if (out != NULL && total < max_entries) {
			out[total].domain           = s->domain;
			out[total].key              = s->key;
			out[total].owner            = s->owner;
			out[total].priority         = s->priority;
			out[total].flags            = s->flags;
			out[total].data_abi_version = s->data_abi_version;
			out[total].data_size        = s->data_size;
		}
		total++;
	}
	profile_unlock();
	return total;
}

size_t
nami_profile_format_summary(char *buf, size_t cap)
{
	if (buf == NULL || cap == 0) {
		return 0;
	}
	buf[0] = '\0';

	profile_lock();
	size_t pos = 0;
	for (size_t i = 0; i < g_profile_count; i++) {
		const struct nami_profile_slot *s = &g_profiles[i];
		int n = snprintf(buf + pos, cap - pos, "%s%s/%s@v%u:%s",
		    i > 0 ? "," : "", s->domain, s->key,
		    (unsigned)s->data_abi_version, s->owner);
		if (n <= 0) {
			break;
		}
		if ((size_t)n >= cap - pos) {
			pos = cap - 1u;
			break;
		}
		pos += (size_t)n;
	}
	profile_unlock();
	return pos;
}

#ifdef KERNEL
static int
sysctl_nami_board_profiles SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[2048];
	size_t len = nami_profile_format_summary(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, len + 1u);
}

SYSCTL_PROC(_nami_board, OID_AUTO, profiles, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_board_profiles, "A",
    "Registered NamiOS hardware data profiles (domain/key@vABI:owner)");

static void
nami_profile_announce(void)
{
	char buf[512];
	size_t count = nami_profile_list(NULL, NULL, 0);
	size_t len = nami_profile_format_summary(buf, sizeof(buf));
	if (count == 0) {
		printf("NAMI PROFILE: 0 registered\n");
		return;
	}
	if (len <= 160u) {
		printf("NAMI PROFILE: %zu registered [%s]\n", count, buf);
		return;
	}
	printf("NAMI PROFILE: %zu registered (%zu bytes)\n", count, len);
	for (size_t off = 0; off < len; ) {
		size_t chunk = len - off;
		if (chunk > 160u) {
			chunk = 160u;
			for (size_t k = chunk; k > 40u; k--) {
				if (buf[off + k - 1u] == ',') {
					chunk = k;
					break;
				}
			}
		}
		printf("NAMI PROFILE: + %.*s\n", (int)chunk, buf + off);
		off += chunk;
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_THIRD, nami_profile_announce);
#else
void
nami_profile_reset_for_test(void)
{
	profile_lock();
	memset(g_profiles, 0, sizeof(g_profiles));
	g_profile_count = 0;
	g_profile_seq = 0;
	profile_unlock();
}
#endif /* KERNEL */

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
