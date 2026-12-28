/*
 * NamiOS console log ring and crash-rescue mirrors (moved from qcom/sweet_ufs.c
 * in SYS-12 step 4 so early console logging and panic/stall paths do not call
 * into the UFS driver).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <os/atomic_private.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_sysctl.h"
#include "nami_log.h"

/*
 * Keep _sweet_log_total immediately followed by _sweet_log_ring (+8 bytes) in
 * __DATA,__bss:
 *  - tools/mkpayload.py looks up both _sweet_log_ring and _sweet_log_total
 *    for the shim's ramlog rescue;
 *  - tools/agent/klog.py reads the 4 MiB ring at PA(_sweet_log_total) + 8.
 */
struct nami_log_storage {
	uint64_t _Atomic total;
	char             ring[SWEET_LOG_SIZE];
};
_Static_assert(offsetof(struct nami_log_storage, total) == 0, "total must be at +0");
_Static_assert(offsetof(struct nami_log_storage, ring) == 8, "ring must be at +8 for klog.py");

struct nami_log_storage nami_log_buf __attribute__((used, aligned(8)));
__asm__(
	".globl _sweet_log_total\n"
	".set _sweet_log_total, _nami_log_buf\n"
	".globl _sweet_log_ring\n"
	".set _sweet_log_ring, _nami_log_buf + 8\n"
);

static const struct nami_log_sink_ops *_Atomic nami_log_sink;
static const struct nami_netlog_ops *_Atomic nami_netlog_cur;

int
nami_log_register_sink(const struct nami_log_sink_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_log_sink_ops", ops, NAMI_LOG_SINK_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_log_sink, ops, release);
	return 0;
}

int
nami_log_register_netlog(const struct nami_netlog_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_netlog_ops", ops, NAMI_NETLOG_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_netlog_cur, ops, release);
	return 0;
}

void
nami_log_kick(void)
{
	sweet_log_kick();
}

void
sweet_log_kick(void)
{
	const struct nami_log_sink_ops *sink = os_atomic_load(&nami_log_sink, acquire);
	if (sink != NULL && sink->kick != NULL) {
		sink->kick();
	}
}

void
nami_log_crash_flush(const char *reason)
{
	const struct nami_log_sink_ops *sink = os_atomic_load(&nami_log_sink, acquire);
	if (sink != NULL && sink->crash_flush != NULL) {
		sink->crash_flush(reason);
	}
}

void
nami_log_netlog_panic_flush(void)
{
	const struct nami_netlog_ops *nl = os_atomic_load(&nami_netlog_cur, acquire);
	if (nl != NULL && nl->panic_flush != NULL) {
		nl->panic_flush();
	}
}

void
nami_log_netlog_polled(void)
{
	const struct nami_netlog_ops *nl = os_atomic_load(&nami_netlog_cur, acquire);
	if (nl != NULL && nl->polled != NULL) {
		nl->polled();
	}
}

/*
 * Uncached mirror of the ring for crash rescue (shim/ramlog.c): DRAM keeps
 * its contents across the warm reset into fastboot, but the cached ring
 * itself loses whatever was still dirty in the CPU caches. From
 * sweet_log_mirror_start() on (once ml_io_map works), every byte also goes
 * to a write-combining mirror at NAMI_PA_KLOG_MIRROR:
 *   +0      "SWEETMIR" | u64 total | u32 ring size
 *   +0x1000 ring bytes (offset of byte n = n % ring size)
 */
struct sweet_mirror_header {
	char     magic[8];
	uint64_t total;
	uint32_t size;
};
static volatile struct sweet_mirror_header *sweet_mirror_hdr;
static volatile char *sweet_mirror_ring;

/*
 * 1311 (stall-det, LASTLOG): a reset-surviving copy of the klog in the board's
 * alt_ramoops carve-out (NAMI_PA_KLOG_LL). Two 2 MiB slots, each a 4 KiB header
 * + ring.
 */
#define SWEET_LL_SLOT   (2u << 20)
#define SWEET_LL_HDR    0x1000u
#define SWEET_LL_DATA   (SWEET_LL_SLOT - SWEET_LL_HDR)

struct sweet_ll_header {
	char     magic[8];
	uint32_t version;
	uint32_t slot;
	uint64_t boot;
	char     uuid[40];
	uint64_t wpos;
	uint64_t last_abs;
	uint32_t size;
	uint32_t pad;
};
static volatile struct sweet_ll_header *sweet_ll_hdr;
static volatile char *sweet_ll_ring;
static uint64_t sweet_ll_pos;
static char sweet_ll_prev[256] = "no previous boot in the lastlog region";
SYSCTL_STRING(_nami_ufs, OID_AUTO, lastlog, CTLFLAG_RD | CTLFLAG_LOCKED, sweet_ll_prev, sizeof(sweet_ll_prev),
    "1311: previous boot's klog copy in alt_ramoops (pa, len, wrapped, boot, uuid, end uptime)");

void
nami_log_set_lastlog(const char *summary)
{
	if (summary != NULL) {
		strlcpy(sweet_ll_prev, summary, sizeof(sweet_ll_prev));
	}
}

static void
sweet_ll_put(const char *c, int size)
{
	volatile char *r = sweet_ll_ring;
	volatile struct sweet_ll_header *h = sweet_ll_hdr;
	if (r == NULL || h == NULL) {
		return;
	}
	uint64_t at = os_atomic_add_orig(&sweet_ll_pos, (uint64_t)size, relaxed);
	for (int i = 0; i < size; i++) {
		r[(at + (uint64_t)i) % SWEET_LL_DATA] = c[i];
	}
	uint64_t end = at + (uint64_t)size;
	if (end > h->wpos) {
		h->wpos = end;
	}
	h->last_abs = mach_absolute_time();
}

static void
sweet_log_put(const char *c, int size)
{
	uint64_t at = os_atomic_add_orig(&nami_log_buf.total, (uint64_t)size, relaxed);
	for (int i = 0; i < size; i++) {
		nami_log_buf.ring[(at + (uint64_t)i) % SWEET_LOG_SIZE] = c[i];
	}
	sweet_ll_put(c, size);  /* 1311 */
	if (sweet_mirror_ring) {
		for (int i = 0; i < size; i++) {
			sweet_mirror_ring[(at + (uint64_t)i) % SWEET_LOG_SIZE] = c[i];
		}
		uint64_t end = at + (uint64_t)size;
		if (end > sweet_mirror_hdr->total) {
			sweet_mirror_hdr->total = end;
		}
	}
}

/*
 * 1313: retention canaries ("SWEETCAN" | u64 boot | u64 mach time | u64 ~boot).
 */
static char sweet_canary_line[300] = "SWEET CANARY: not run";
SYSCTL_STRING(_nami_ufs, OID_AUTO, canary, CTLFLAG_RD | CTLFLAG_LOCKED, sweet_canary_line, sizeof(sweet_canary_line),
    "1313: which boot-time canaries of the previous boot survived the reset");

extern int sweet_tb24;

uint64_t
nami_log_abs_to_ms(uint64_t abs)
{
	return abs / (sweet_tb24 ? 24000ULL : 19200ULL);
}

static int
sweet_canary(volatile uint64_t *c, const char *name, uint64_t pa, char *out, size_t len)
{
	uint64_t mg = 0, b = c[1], nb = c[3];
	const char *m8 = "SWEETCAN";
	memcpy(&mg, m8, 8);
	bool ok = c[0] == mg && nb == ~b;
	int n;
	if (ok) {
		n = snprintf(out, len, " | %s 0x%llx survived (boot %llu, written at %llu ms)",
		    name, pa, b, nami_log_abs_to_ms(c[2]));
	} else {
		n = snprintf(out, len, " | %s 0x%llx lost (%016llx %016llx)", name, pa, c[0], c[1]);
	}
	uint64_t boot = ok ? b + 1 : 1;
	c[0] = 0;
	__asm__ volatile ("dsb sy" ::: "memory");
	c[1] = boot;
	c[2] = mach_absolute_time();
	c[3] = ~boot;
	c[0] = mg;
	__asm__ volatile ("dsb sy" ::: "memory");
	return n;
}

static void
sweet_lastlog_start(void)
{
	extern char kernel_uuid_string[];
	extern vm_offset_t ml_io_map_wcomb(vm_offset_t, vm_size_t);
	uint64_t ll_pa = 0;
	if (!nami_soc_pa(NAMI_PA_KLOG_LL, &ll_pa)) {
		printf("SWEET LASTLOG: missing klog_ll board address, skipping\n");
		return;
	}
	vm_offset_t m = ml_io_map_wcomb((vm_offset_t)ll_pa, 2 * SWEET_LL_SLOT);
	if (!m) {
		printf("SWEET LASTLOG: map of 0x%llx failed\n", ll_pa);
		return;
	}
	{
		int cl = snprintf(sweet_canary_line, sizeof(sweet_canary_line), "SWEET CANARY: previous boot's");
		sweet_canary((volatile uint64_t *)(m + 0x800), "alt_ramoops", ll_pa + 0x800, sweet_canary_line + cl,
		    sizeof(sweet_canary_line) - (size_t)cl);
	}
	volatile struct sweet_ll_header *hs[2];
	bool ok[2];
	for (int k = 0; k < 2; k++) {
		hs[k] = (volatile struct sweet_ll_header *)(m + (vm_offset_t)k * SWEET_LL_SLOT);
		const char *mg = "SWEETLL1";
		ok[k] = hs[k]->version == 1 && hs[k]->size == SWEET_LL_DATA && hs[k]->slot == (uint32_t)k;
		for (int i = 0; i < 8; i++) {
			ok[k] = ok[k] && hs[k]->magic[i] == mg[i];
		}
	}
	int prev = -1;
	if (ok[0] && (!ok[1] || hs[0]->boot >= hs[1]->boot)) {
		prev = 0;
	} else if (ok[1]) {
		prev = 1;
	}
	int cur = prev == 0 ? 1 : 0;
	uint64_t boot = prev >= 0 ? hs[prev]->boot + 1 : 1;
	if (prev >= 0) {
		volatile struct sweet_ll_header *p = hs[prev];
		char uuid[41];
		for (int i = 0; i < 40; i++) {
			uuid[i] = p->uuid[i];
		}
		uuid[40] = 0;
		uint64_t wpos = p->wpos, ms = nami_log_abs_to_ms(p->last_abs);
		uint64_t len = wpos > SWEET_LL_DATA ? SWEET_LL_DATA : wpos;
		snprintf(sweet_ll_prev, sizeof(sweet_ll_prev),
		    "boot %llu slot %d pa 0x%llx len %llu wpos %llu size %u%s uuid %s "
		    "ended at uptime %llu.%03llu s | this boot %llu slot %d",
		    p->boot, prev,
		    ll_pa + (uint64_t)prev * SWEET_LL_SLOT + SWEET_LL_HDR, len, wpos, SWEET_LL_DATA,
		    wpos > SWEET_LL_DATA ? " wrapped" : "", uuid, ms / 1000, ms % 1000, boot, cur);
	}
	volatile struct sweet_ll_header *h = hs[cur];
	for (int i = 0; i < 8; i++) {
		h->magic[i] = 0;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	h->version = 1;
	h->slot = (uint32_t)cur;
	h->boot = boot;
	for (int i = 0; i < 40; i++) {
		h->uuid[i] = i < 36 ? kernel_uuid_string[i] : 0;
	}
	h->wpos = 0;
	h->last_abs = mach_absolute_time();
	h->size = SWEET_LL_DATA;
	const char *mg = "SWEETLL1";
	for (int i = 0; i < 8; i++) {
		h->magic[i] = mg[i];
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	volatile char *r = (volatile char *)(m + (vm_offset_t)cur * SWEET_LL_SLOT + SWEET_LL_HDR);
	uint64_t total = os_atomic_load(&nami_log_buf.total, relaxed);
	uint64_t from = total > SWEET_LL_DATA ? total - SWEET_LL_DATA : 0;
	for (uint64_t i = from; i < total; i++) {
		r[(i - from) % SWEET_LL_DATA] = nami_log_buf.ring[i % SWEET_LOG_SIZE];
	}
	sweet_ll_pos = total - from;
	h->wpos = sweet_ll_pos;
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_ll_ring = r;
	sweet_ll_hdr = h;
	if (prev >= 0) {
		printf("SWEET LASTLOG: previous boot %llu, %llu bytes, ended at uptime %llu.%03llu s (kern.sweet_lastlog: %s)\n",
		    hs[prev]->boot, hs[prev]->wpos > SWEET_LL_DATA ? (uint64_t)SWEET_LL_DATA : hs[prev]->wpos,
		    nami_log_abs_to_ms(hs[prev]->last_abs) / 1000, nami_log_abs_to_ms(hs[prev]->last_abs) % 1000,
		    sweet_ll_prev);
	} else {
		printf("SWEET LASTLOG: previous boot none (no valid slot at 0x%llx)\n", ll_pa);
	}
	printf("SWEET LASTLOG: this boot %llu -> slot %d at 0x%llx (2 MB ring, alt_ramoops)\n", boot, cur,
	    ll_pa + (uint64_t)cur * SWEET_LL_SLOT);
}

void
sweet_log_mirror_start(void)
{
	sweet_lastlog_start();  /* 1311 */
	extern vm_offset_t ml_io_map_wcomb(vm_offset_t, vm_size_t);
	uint64_t mir_pa = 0;
	if (!nami_soc_pa(NAMI_PA_KLOG_MIRROR, &mir_pa)) {
		printf("SWEET LOG: missing klog_mirror board address, skipping\n");
		return;
	}
	vm_offset_t m = ml_io_map_wcomb((vm_offset_t)mir_pa, 0x1000 + SWEET_LOG_SIZE);
	if (!m) {
		return;
	}
	volatile struct sweet_mirror_header *h = (volatile struct sweet_mirror_header *)m;
	volatile char *r = (volatile char *)(m + 0x1000);
	{
		size_t cl = strlen(sweet_canary_line);
		const char *mm = "SWEETMIR";
		const char *nm = "NAMIMIR\0";
		bool mir_s = true, mir_n = true;
		for (int i = 0; i < 8; i++) {
			mir_s = mir_s && h->magic[i] == mm[i];
			mir_n = mir_n && h->magic[i] == nm[i];
		}
		bool mir = mir_s || mir_n;
		cl += (size_t)snprintf(sweet_canary_line + cl, sizeof(sweet_canary_line) - cl,
		    " | mirror header %s (total %llu)", mir ? "survived" : "lost", mir ? h->total : 0);
		(void)sweet_canary((volatile uint64_t *)(m + 0x800), "high", mir_pa + 0x800,
		    sweet_canary_line + cl, sizeof(sweet_canary_line) - cl);
	}
	uint64_t total = os_atomic_load(&nami_log_buf.total, relaxed);
	for (uint64_t i = total > SWEET_LOG_SIZE ? total - SWEET_LOG_SIZE : 0; i < total; i++) {
		r[i % SWEET_LOG_SIZE] = nami_log_buf.ring[i % SWEET_LOG_SIZE];
	}
	h->total = total;
	h->size = SWEET_LOG_SIZE;
	const char *magic = "SWEETMIR";
	for (int i = 0; i < 8; i++) {
		h->magic[i] = magic[i];
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_mirror_hdr = h;
	sweet_mirror_ring = r;
	printf("SWEET LOG: uncached mirror at 0x%llx for crash rescue\n", mir_pa);
	printf("%s\n", sweet_canary_line);    /* 1313 */
}

/*
 * Called for all console output, any context: never blocks.
 */
static int _Atomic sweet_log_sol = 1;

void
sweet_log_append(const char *c, int size)
{
	if (size <= 0) {
		return;
	}
	int start = 0;
	for (int i = 0; i < size; i++) {
		if (os_atomic_load(&sweet_log_sol, relaxed) && os_atomic_xchg(&sweet_log_sol, 0, acq_rel)) {
			if (i > start) {
				sweet_log_put(c + start, i - start);
			}
			char ts[24];
			uint64_t ms = nami_log_abs_to_ms(mach_absolute_time());
			int n = snprintf(ts, sizeof(ts), "[%4llu.%03llu] ", ms / 1000, ms % 1000);
			sweet_log_put(ts, n);
			start = i;
		}
		if (c[i] == '\n') {
			os_atomic_store(&sweet_log_sol, 1, release);
		}
	}
	if (size > start) {
		sweet_log_put(c + start, size - start);
	}
}

uint32_t
sweet_log_copy(uint64_t *pos, char *out, uint32_t max)
{
	uint64_t total = os_atomic_load(&nami_log_buf.total, relaxed);
	if (total - *pos > SWEET_LOG_SIZE) {
		*pos = total - SWEET_LOG_SIZE;
	}
	uint32_t n = (uint32_t)MIN((uint64_t)max, total - *pos);
	for (uint32_t i = 0; i < n; i++) {
		out[i] = nami_log_buf.ring[(*pos + i) % SWEET_LOG_SIZE];
	}
	*pos += n;
	return n;
}

void
nami_log_read_ring(uint64_t from, void *dst, uint32_t len)
{
	char *out = (char *)dst;
	for (uint32_t i = 0; i < len; i++) {
		out[i] = nami_log_buf.ring[(from + i) % SWEET_LOG_SIZE];
	}
}

uint64_t
sweet_log_position(void)
{
	return os_atomic_load(&nami_log_buf.total, relaxed);
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
