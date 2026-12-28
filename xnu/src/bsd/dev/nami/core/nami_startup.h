/*
 * NamiOS ranked post-root startup list (SYS-12 step 3).
 *
 * Drivers and core subsystems register themselves into a read-only Mach-O
 * linker section (__DATA_CONST,__nami_init) with an explicit numeric rank.
 * General code runs nami_startup_run() once after the root device is up,
 * sorted by (rank, name), so storage drivers no longer call every other
 * subsystem by name and absent hardware drivers simply are not linked in.
 */
#ifndef _NAMI_STARTUP_H_
#define _NAMI_STARTUP_H_

#include <stdint.h>
#include <libkern/section_keywords.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_STARTUP_SEGMENT "__DATA_CONST"
#define NAMI_STARTUP_SECTION "__nami_init"

/*
 * Padded and aligned to 32 bytes so every .o file contributes an exact
 * multiple of 32 bytes with zero inter-object padding in the section.
 */
struct nami_startup_entry {
	uint32_t    rank;
	uint32_t    reserved;
	const char *name;
	void      (*fn)(void);
	uint64_t    pad;
} __attribute__((aligned(32)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_startup_entry) == 32, "nami_startup_entry must be 32 bytes");
#else
_Static_assert(sizeof(struct nami_startup_entry) == 32, "nami_startup_entry must be 32 bytes");
#endif

#define NAMI_STARTUP_ENTRY(rank_v, name_v, fn_v) \
	static const struct nami_startup_entry \
	__PLACE_IN_SECTION(NAMI_STARTUP_SEGMENT "," NAMI_STARTUP_SECTION) \
	__attribute__((aligned(32))) \
	__nami_startup_entry_ ## fn_v = { \
		.rank     = (rank_v), \
		.reserved = 0, \
		.name     = (name_v), \
		.fn       = (fn_v), \
		.pad      = 0, \
	}

/*
 * Early data-profile registration rank band (SYS-53).
 * Entries with rank <= NAMI_STARTUP_RANK_PROFILE_MAX run deterministically
 * during STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND) — after post-VM FDT rebase
 * and before InitIOKit() or any post-root driver startup — in both monolithic
 * kernels and NAMI_NO_DRIVERS=1 prelinked kext boots.
 */
#define NAMI_STARTUP_RANK_PROFILE      1u
#define NAMI_STARTUP_RANK_PROFILE_MAX  3u

void nami_startup_run_early(void);
void nami_startup_run(void);

#define NAMI_ROOTDEV_SEGMENT "__DATA_CONST"
#define NAMI_ROOTDEV_SECTION "__nami_rootdev"

struct nami_rootdev_entry {
	const char *name;
	int       (*open)(int *dev_out);
	uint64_t    pad[2];
} __attribute__((aligned(32)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_rootdev_entry) == 32, "nami_rootdev_entry must be 32 bytes");
#else
_Static_assert(sizeof(struct nami_rootdev_entry) == 32, "nami_rootdev_entry must be 32 bytes");
#endif

#define NAMI_ROOTDEV_ENTRY(name_v, fn_v) \
	static const struct nami_rootdev_entry \
	__PLACE_IN_SECTION(NAMI_ROOTDEV_SEGMENT "," NAMI_ROOTDEV_SECTION) \
	__attribute__((aligned(32))) \
	__nami_rootdev_entry_ ## fn_v = { \
		.name = (name_v), \
		.open = (fn_v), \
		.pad  = { 0, 0 }, \
	}

/* Returns 0 on success, ENOENT if no registered rootdev matches rd_name, or driver errno. */
int nami_rootdev_open(const char *rd_name, int *dev_out);

#define NAMI_IOKIT_PUB_SEGMENT "__DATA_CONST"
#define NAMI_IOKIT_PUB_SECTION "__nami_iokit_pub"

struct nami_iokit_pub_entry {
	const char *name;
	void      (*publish)(void);
	uint64_t    pad[2];
} __attribute__((aligned(32)));

#if defined(__cplusplus)
static_assert(sizeof(struct nami_iokit_pub_entry) == 32, "nami_iokit_pub_entry must be 32 bytes");
#else
_Static_assert(sizeof(struct nami_iokit_pub_entry) == 32, "nami_iokit_pub_entry must be 32 bytes");
#endif

#define NAMI_IOKIT_PUBLISH_ENTRY(name_v, fn_v) \
	static const struct nami_iokit_pub_entry \
	__PLACE_IN_SECTION(NAMI_IOKIT_PUB_SEGMENT "," NAMI_IOKIT_PUB_SECTION) \
	__attribute__((aligned(32))) \
	__nami_iokit_pub_entry_ ## fn_v = { \
		.name    = (name_v), \
		.publish = (fn_v), \
		.pad     = { 0, 0 }, \
	}

void nami_iokit_publish_run(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_STARTUP_H_ */
