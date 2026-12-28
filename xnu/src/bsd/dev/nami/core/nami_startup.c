/*
 * NamiOS ranked post-root startup runner (SYS-12 step 3).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/startup.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_startup.h"
#include "nami_kext.h"

extern const struct nami_startup_entry nami_startup_start[]
    __SECTION_START_SYM(NAMI_STARTUP_SEGMENT, NAMI_STARTUP_SECTION);
extern const struct nami_startup_entry nami_startup_end[]
    __SECTION_END_SYM(NAMI_STARTUP_SEGMENT, NAMI_STARTUP_SECTION);

extern const struct nami_rootdev_entry nami_rootdev_start[]
    __SECTION_START_SYM(NAMI_ROOTDEV_SEGMENT, NAMI_ROOTDEV_SECTION);
extern const struct nami_rootdev_entry nami_rootdev_end[]
    __SECTION_END_SYM(NAMI_ROOTDEV_SEGMENT, NAMI_ROOTDEV_SECTION);

extern const struct nami_iokit_pub_entry nami_iokit_pub_start[]
    __SECTION_START_SYM(NAMI_IOKIT_PUB_SEGMENT, NAMI_IOKIT_PUB_SECTION);
extern const struct nami_iokit_pub_entry nami_iokit_pub_end[]
    __SECTION_END_SYM(NAMI_IOKIT_PUB_SEGMENT, NAMI_IOKIT_PUB_SECTION);

static int _Atomic nami_iokit_pub_done;

void
nami_iokit_publish_run(void)
{
	if (os_atomic_xchg(&nami_iokit_pub_done, 1, acq_rel) != 0) {
		return;
	}
	uintptr_t bytes = (uintptr_t)nami_iokit_pub_end - (uintptr_t)nami_iokit_pub_start;
	size_t n = bytes / sizeof(struct nami_iokit_pub_entry);
	for (size_t i = 0; i < n; i++) {
		const struct nami_iokit_pub_entry *e = &nami_iokit_pub_start[i];
		if (e->publish != NULL) {
			e->publish();
		}
	}
	nami_kext_run_iokit_publish();
}

int
nami_rootdev_open(const char *rd_name, int *dev_out)
{
	if (rd_name == NULL || dev_out == NULL) {
		return EINVAL;
	}
	uintptr_t bytes = (uintptr_t)nami_rootdev_end - (uintptr_t)nami_rootdev_start;
	size_t n = bytes / sizeof(struct nami_rootdev_entry);
	for (size_t i = 0; i < n; i++) {
		const struct nami_rootdev_entry *e = &nami_rootdev_start[i];
		if (e->name != NULL && e->open != NULL && strcmp(rd_name, e->name) == 0) {
			return e->open(dev_out);
		}
	}
	return nami_kext_rootdev_open(rd_name, dev_out);
}

#define NAMI_STARTUP_MAX 192

static int _Atomic nami_startup_early_done;
static int _Atomic nami_startup_done;

static int
nami_startup_cmp(const struct nami_startup_entry *a, const struct nami_startup_entry *b)
{
	if (a->rank != b->rank) {
		return a->rank < b->rank ? -1 : 1;
	}
	const char *na = a->name ? a->name : "";
	const char *nb = b->name ? b->name : "";
	return strcmp(na, nb);
}

static size_t
nami_startup_collect_range(const struct nami_startup_entry **out_list, size_t max_entries,
    uint32_t min_rank, uint32_t max_rank, bool warn_misaligned)
{
	uintptr_t bytes = (uintptr_t)nami_startup_end - (uintptr_t)nami_startup_start;
	if (warn_misaligned && (bytes % sizeof(struct nami_startup_entry) != 0)) {
		printf("NAMI STARTUP: misaligned section size %lu (entry %zu)\n",
		    (unsigned long)bytes, sizeof(struct nami_startup_entry));
	}

	const struct nami_startup_entry *raw[NAMI_STARTUP_MAX];
	size_t raw_n = bytes / sizeof(struct nami_startup_entry);
	if (raw_n > NAMI_STARTUP_MAX) {
		printf("NAMI STARTUP: clamping %zu built-in entries to %u\n", raw_n, NAMI_STARTUP_MAX);
		raw_n = NAMI_STARTUP_MAX;
	}
	for (size_t i = 0; i < raw_n; i++) {
		raw[i] = &nami_startup_start[i];
	}
	if (raw_n < NAMI_STARTUP_MAX) {
		raw_n += nami_kext_collect_startup_entries(&raw[raw_n], NAMI_STARTUP_MAX - raw_n);
	}

	size_t n = 0;
	for (size_t i = 0; i < raw_n && n < max_entries; i++) {
		const struct nami_startup_entry *e = raw[i];
		if (e == NULL || e->fn == NULL) {
			continue;
		}
		if (e->rank < min_rank || e->rank > max_rank) {
			continue;
		}
		out_list[n++] = e;
	}

	/* Insertion sort by (rank, name). */
	for (size_t i = 1; i < n; i++) {
		const struct nami_startup_entry *cur = out_list[i];
		size_t j = i;
		while (j > 0 && nami_startup_cmp(cur, out_list[j - 1]) < 0) {
			out_list[j] = out_list[j - 1];
			j--;
		}
		out_list[j] = cur;
	}
	return n;
}

void
nami_startup_run_early(void)
{
	if (os_atomic_xchg(&nami_startup_early_done, 1, acq_rel) != 0) {
		return;
	}

	const struct nami_startup_entry *list[NAMI_STARTUP_MAX];
	size_t n = nami_startup_collect_range(list, NAMI_STARTUP_MAX,
	    0u, NAMI_STARTUP_RANK_PROFILE_MAX, true);
	if (n == 0) {
		return;
	}
	printf("NAMI STARTUP: running %zu early profile entries\n", n);
	for (size_t i = 0; i < n; i++) {
		const struct nami_startup_entry *e = list[i];
		printf("NAMI STARTUP: [%u] %s\n", e->rank, e->name ? e->name : "?");
		e->fn();
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND, nami_startup_run_early);

void
nami_startup_run(void)
{
	if (os_atomic_xchg(&nami_startup_done, 1, acq_rel) != 0) {
		return;
	}

	/* Defensive fallback: ensure early profile entries ran even if called out of order. */
	nami_startup_run_early();

	const struct nami_startup_entry *list[NAMI_STARTUP_MAX];
	size_t n = nami_startup_collect_range(list, NAMI_STARTUP_MAX,
	    NAMI_STARTUP_RANK_PROFILE_MAX + 1u, 0xffffffffu, false);
	if (n == 0) {
		printf("NAMI STARTUP: 0 entries\n");
		return;
	}

	printf("NAMI STARTUP: running %zu entries\n", n);
	for (size_t i = 0; i < n; i++) {
		const struct nami_startup_entry *e = list[i];
		printf("NAMI STARTUP: [%u] %s\n", e->rank, e->name ? e->name : "?");
		e->fn();
	}
	printf("NAMI STARTUP: done (%zu entries)\n", n);
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
