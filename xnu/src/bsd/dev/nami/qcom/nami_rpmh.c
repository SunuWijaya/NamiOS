/*
 * SWEET PM6150L L11C bring-up; see report.md for DT and source evidence.
 * Sole XNU apps-DRV owner, called from thread context with deep idle disabled.
 * No sleep/wake programming, SPMI writes, GIC handler, or timeout recovery.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include "nami_stall.h"
#include <sys/errno.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"  /* 1131 */

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
int sweet_rpmh_vreg_enable(const char *res, unsigned mv);

/* Live FDT (qcom,rpmh-rsc, qcom,cmd-db) supplies DRV, TCS layout, offset, and cmd-db region. */
#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"
#define RH_TCS_OFF_DEF  0x0d00u
#define RH_TCS_SIZE_MIN 0x3000u
#define RH_DB_SIZE_DEF  0x20000u
#define RH_TCS_STRIDE_V2 0x2a0u
#define RH_SW_MAX       48u      /* up to 3 TCS * 16 commands max per sleep/wake set */

/* Linux dt-bindings/soc/qcom,rpmh-rsc.h TCS type IDs in qcom,tcs-config */
#define RH_TCS_TYPE_SLEEP   0u
#define RH_TCS_TYPE_WAKE    1u
#define RH_TCS_TYPE_ACTIVE  2u
#define RH_TCS_TYPE_CONTROL 3u

static unsigned rh_drv = 2u;
static uint32_t rh_tcs_off = RH_TCS_OFF_DEF;
static uint32_t rh_tcs_stride = RH_TCS_STRIDE_V2;
static unsigned rh_active_start = 0u;
static unsigned rh_active_n = 2u;
static unsigned rh_sleep_start = 2u;
static unsigned rh_sleep_n = 3u;
static unsigned rh_wake_start = 5u;
static unsigned rh_wake_n = 3u;
static unsigned rh_normal_n = 8u;
static uint64_t rh_fdt_rsc_pa;
static uint64_t rh_fdt_cmddb_pa;
static uint32_t rh_fdt_cmddb_sz;
static bool rh_fdt_probed;
static bool rh_fdt_rsc_ok;
static bool rh_mapped;
#define RH_KEEPALIVE_MAX 8u
static uint32_t rh_keepalive_addrs[RH_KEEPALIVE_MAX];
static unsigned rh_keepalive_n;

static void rh_sw_program_bank(unsigned t_start, unsigned t_count, bool is_sleep);
static void rh_sw_record_locked(uint32_t addr, uint32_t val);
static unsigned rh_sw_mode;
static unsigned rh_sw_cnt;
static uint32_t rh_sw_flushes;
static bool rh_sw_dirty;
#define RH_CMD_STRIDE   0x14u
#define RH_IRQ_EN       0x00u
#define RH_IRQ_STATUS   0x04u
#define RH_IRQ_CLEAR    0x08u
#define RH_WAIT         0x10u
#define RH_CONTROL      0x14u
#define RH_STATUS       0x18u
#define RH_ENABLE       0x1cu
#define RH_MSGID        0x30u
#define RH_ADDR         0x34u
#define RH_DATA         0x38u
#define RH_CMD_STATUS   0x3cu
#define RH_AMC_EN       (1u << 16)
#define RH_TRIGGER      (1u << 24)
#define RH_ISSUED       (1u << 8)
#define RH_COMPLETE     (1u << 16)
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))
#define RH_DB_MAGIC     0x0c0330dbu
#define RH_DB_HEADER    144u
#define RH_DB_ENTRY     24u
#define RH_DB_MAX       0x100000u /* policy bound, not a DT size */
#define RH_VRM          4u
#define RH_ARC          3u
#define RH_BCM          5u
#define RH_TIMEOUT_US   100000u

static vm_offset_t rh_rsc, rh_tcs, rh_dict, rh_db;
/*
 * 1131: the apps DRV's last completed ACTIVE value per RPMh address (resource + offset), for every vote this
 * driver sent since boot (PMEM_RPMH: wland cx/mss, venus BCMs and rails, adsp lcx/lmx, ...; touch rails).
 * Bookkeeping only: nothing about a vote changes. kern.sweet_rpmh_votes (RD string) = "ADDR=VAL ..." in hex,
 * oldest first. RPMh keeps one vote per DRV and resource (the last write wins), and the aggregated state cannot be
 * read from the apps side, so this is how venusctl (VENUSCTL_RAILS) learns the current apps vote of cx.lvl/mx.lvl
 * before it raises one and what to put back. Votes before XNU (ABL) are not in it.
 */
#define RH_LAST_N 32u
static struct {
	uint32_t addr, val;
} rh_last[RH_LAST_N];
static unsigned rh_last_n;
static unsigned rh_votes_seq;

static inline void
rh_seq_begin(unsigned *seq)
{
	__atomic_store_n(seq, *seq + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline void
rh_seq_end(unsigned *seq)
{
	__atomic_store_n(seq, *seq + 1u, __ATOMIC_RELEASE);
}

static void
rh_last_note(uint32_t addr, uint32_t val)      /* under rh_lock */
{
	rh_sw_record_locked(addr, val);
	if ((rh_sw_mode & 1u) && rh_sw_dirty && rh_sw_cnt > 0 && rh_sleep_n > 0 && rh_wake_n > 0) {
		rh_sw_program_bank(rh_sleep_start, rh_sleep_n, true);
		rh_sw_program_bank(rh_wake_start, rh_wake_n, false);
		rh_sw_flushes++;
		rh_sw_dirty = false;
	}
	rh_seq_begin(&rh_votes_seq);
	unsigned i;
	for (i = 0; i < rh_last_n && rh_last[i].addr != addr; i++) {
	}
	if (i == rh_last_n && rh_last_n < RH_LAST_N) {
		rh_last_n++;
	}
	if (i == RH_LAST_N) {
		i = RH_LAST_N - 1;     /* full: drop the oldest */
		memmove(&rh_last[0], &rh_last[1], sizeof(rh_last[0]) * (RH_LAST_N - 1));
	} else {
		memmove(&rh_last[i], &rh_last[i + 1], sizeof(rh_last[0]) * (rh_last_n - 1 - i));
		i = rh_last_n - 1;     /* newest last */
	}
	rh_last[i].addr = addr;
	rh_last[i].val = val;
	rh_seq_end(&rh_votes_seq);
}

static int
sysctl_sweet_rpmh_votes SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct {
		uint32_t addr, val;
	} snap[RH_LAST_N];
	unsigned n = 0;
	bool ok = false;
	for (unsigned tries = 0; tries < 64; tries++) {
		unsigned s = __atomic_load_n(&rh_votes_seq, __ATOMIC_ACQUIRE);
		if (s & 1u) {
			delay(1);
			continue;
		}
		n = rh_last_n;
		if (n > RH_LAST_N) {
			n = RH_LAST_N;
		}
		memcpy(snap, rh_last, n * sizeof(snap[0]));
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&rh_votes_seq, __ATOMIC_RELAXED) == s) {
			ok = true;
			break;
		}
	}
	if (!ok) {
		return EBUSY;
	}
	char buf[RH_LAST_N * 24 + 1];
	size_t o = 0;
	buf[0] = 0;
	for (unsigned i = 0; i < n && o < sizeof(buf); i++) {
		int w = snprintf(buf + o, sizeof(buf) - o, "%s%x=%x", i ? " " : "", snap[i].addr, snap[i].val);
		if (w < 0) {
			break;
		}
		o = (size_t)w < sizeof(buf) - o ? o + (size_t)w : sizeof(buf);
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_power, OID_AUTO, rpmh_votes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sweet_rpmh_votes, "A", "1131: last ACTIVE value per RPMh address sent by XNU (hex ADDR=VAL)");

int sweet_rpmh_last_vote(uint32_t addr, uint32_t *val_out);
int
sweet_rpmh_last_vote(uint32_t addr, uint32_t *val_out)
{
	if (!val_out) {
		return EINVAL;
	}
	for (unsigned tries = 0; tries < 64; tries++) {
		unsigned s = __atomic_load_n(&rh_votes_seq, __ATOMIC_ACQUIRE);
		if (s & 1u) {
			delay(1);
			continue;
		}
		unsigned n = rh_last_n;
		if (n > RH_LAST_N) {
			n = RH_LAST_N;
		}
		bool found = false;
		uint32_t val = 0;
		for (unsigned i = 0; i < n; i++) {
			if (rh_last[i].addr == addr) {
				val = rh_last[i].val;
				found = true;
				break;
			}
		}
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&rh_votes_seq, __ATOMIC_RELAXED) == s) {
			if (!found) {
				return ENOENT;
			}
			*val_out = val;
			return 0;
		}
	}
	return EBUSY;
}
static uint32_t rh_db_size;
static unsigned rh_ncpt;
static unsigned rh_lock;
static bool rh_poisoned;
/*
 * 1135: kern.sweet_rpmh_recover (default 0 = unchanged: after a timeout the TCS is quarantined and every later
 * vote fails EIO for the rest of the boot). Linux rpmh-rsc has no abort for an AMC in flight either: a request
 * whose completion never comes keeps its TCS in tcs_in_use (it is never rewritten or cleared); it is freed only by
 * the late tx-done IRQ, and other requests go on in the other ACTIVE TCS, a request for an address still in flight
 * gets -EBUSY (check_for_req_inflight). Same here, never touching an incomplete TCS:
 *   bit 0 (1): late completion. Before each vote/read entry, if the timed-out TCS now shows every command
 *              ISSUED|COMPLETE and the TCS idle (it was not complete at the timeout, so this is fresh), it is
 *              cleaned up exactly as a vote that completed in time (CONTROL, ENABLE, WAIT, own IRQ bit) and the
 *              quarantine is lifted; the vote is recorded (1131). Still in flight: stays quarantined.
 *   bit 1 (2): while exactly one TCS is quarantined after a clean timeout (all writes read back), later votes use
 *              the other ACTIVE TCS (the stuck one is never selected: ENABLE != 0; a vote for an address still
 *              enabled in it is refused EBUSY by the existing in-flight check). An uncertain write (EIO in the
 *              middle of programming) or a second timeout keeps everything refused, as before.
 */
static unsigned rh_recover = 3;
static int rh_q_tcs = -1;               /* the TCS quarantined by a clean timeout, -1 none */
static bool rh_q_hard;                  /* a state bit 1 must not bypass (uncertain write, second timeout) */
static unsigned rh_q_n;
static uint32_t rh_q_addr, rh_q_off[4], rh_q_val[4], rh_q_irqbit;
SYSCTL_UINT(_nami_power, OID_AUTO, rpmh_recover, CTLFLAG_RW | CTLFLAG_LOCKED, &rh_recover, 0,
    "1135: RPMh TCS timeout handling: 0 quarantine for the boot | 1 reclaim on late completion | 2 use the other ACTIVE TCS");

static uint32_t
rh_read(vm_offset_t base, uint32_t off)
{
	sweet_mmio_enter("rpmh_rd", (uint64_t)off);
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	sweet_mmio_exit();
	return v;
}

static void
rh_write(vm_offset_t base, uint32_t off, uint32_t value)
{
	sweet_mmio_enter("rpmh_wr", (uint64_t)off);
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb osh" ::: "memory");
	sweet_mmio_exit();
}

static bool
rh_sync(uint32_t off, uint32_t value)
{
	rh_write(rh_tcs, off, value);
	for (unsigned i = 0; i < 1000; ++i) {
		if (rh_read(rh_tcs, off) == value) {
			return true;
		}
		delay(1);
	}
	printf("SWEET RPMH: readback timeout off=%#x want=%#x got=%#x\n",
	    off, value, rh_read(rh_tcs, off));
	return false;
}

/* DB is little endian; avoid packed structs and unaligned Device loads. */
static uint16_t
rh_db16(uint32_t off)
{
	uint32_t v = rh_read(rh_db, off & ~3u);
	return (uint16_t)(v >> (8u * (off & 3u)));
}

static bool
rh_range(uint32_t off, uint32_t size)
{
	return off <= rh_db_size && size <= rh_db_size - off;
}

static int rh_ro_walk(const char *want, uint32_t address, uint32_t *found, char *out, unsigned len);

static void
rh_probe_fdt(uint64_t board_rsc_pa)
{
	if (rh_fdt_probed) {
		return;
	}
	rh_fdt_probed = true;
	if (!nami_fdt_available()) {
		return;
	}

	/* Locate apps_rsc: prefer label=="apps_rsc", else match board_rsc_pa. */
	nami_fdt_node_t rsc = NAMI_FDT_NODE_INVALID;
	nami_fdt_node_t fallback = NAMI_FDT_NODE_INVALID;
	nami_fdt_node_t cur = NAMI_FDT_NODE_INVALID;
	while ((cur = nami_fdt_find_compatible(cur, "qcom,rpmh-rsc")) != NAMI_FDT_NODE_INVALID) {
		if (!nami_fdt_node_enabled(cur)) {
			continue;
		}
		const char *lbl = nami_fdt_get_string(cur, "label");
		if (lbl && !strcmp(lbl, "apps_rsc")) {
			rsc = cur;
			break;
		}
		if (board_rsc_pa != 0 && fallback == NAMI_FDT_NODE_INVALID) {
			uint32_t drv_id = 0;
			uint64_t pa = 0;
			if (nami_fdt_get_u32(cur, "qcom,drv-id", &drv_id) &&
			    nami_fdt_get_reg(cur, drv_id, &pa, NULL) && pa == board_rsc_pa) {
				fallback = cur;
			}
		}
	}
	if (rsc == NAMI_FDT_NODE_INVALID) {
		rsc = fallback;
	}
	if (rsc != NAMI_FDT_NODE_INVALID) {
		uint32_t drv_id = 0, tcs_off = 0;
		if (nami_fdt_get_u32(rsc, "qcom,drv-id", &drv_id) && drv_id < 5u) {
			rh_drv = drv_id;
		}
		if (nami_fdt_get_u32(rsc, "qcom,tcs-offset", &tcs_off) && tcs_off > 0 && tcs_off < 0x10000u) {
			rh_tcs_off = tcs_off;
		}
		char drv_name[16];
		snprintf(drv_name, sizeof(drv_name), "drv-%u", rh_drv);
		uint64_t fdt_pa = 0;
		if (nami_fdt_get_reg_by_name(rsc, drv_name, &fdt_pa, NULL) ||
		    nami_fdt_get_reg(rsc, rh_drv, &fdt_pa, NULL)) {
			rh_fdt_rsc_pa = fdt_pa;
		}
		uint32_t ncells = nami_fdt_u32_count(rsc, "qcom,tcs-config");
		if (ncells >= 2 && (ncells & 1u) == 0) {
			unsigned pos = 0;
			unsigned act_s = 0, act_n = 0, slp_s = 0, slp_n = 0, wak_s = 0, wak_n = 0;
			for (uint32_t i = 0; i + 1 < ncells; i += 2) {
				uint32_t type = 0, cnt = 0;
				if (!nami_fdt_get_u32_index(rsc, "qcom,tcs-config", i, &type) ||
				    !nami_fdt_get_u32_index(rsc, "qcom,tcs-config", i + 1, &cnt)) {
					break;
				}
				if (type == RH_TCS_TYPE_ACTIVE) {
					act_s = pos;
					act_n = cnt;
					pos += cnt;
				} else if (type == RH_TCS_TYPE_SLEEP) {
					slp_s = pos;
					slp_n = cnt;
					pos += cnt;
				} else if (type == RH_TCS_TYPE_WAKE) {
					wak_s = pos;
					wak_n = cnt;
					pos += cnt;
				} else if (type == RH_TCS_TYPE_CONTROL) {
					/* Hidden control TCS is outside the normal bank on v1/v2. */
				}
			}
			if (act_n > 0 && pos > 0 && pos <= 32u) {
				rh_active_start = act_s;
				rh_active_n = act_n;
				rh_sleep_start = slp_s;
				rh_sleep_n = slp_n;
				rh_wake_start = wak_s;
				rh_wake_n = wak_n;
				rh_normal_n = pos;
				rh_fdt_rsc_ok = true;
			}
		}
	}

	/* Locate cmd-db reserved-memory region from FDT. */
	nami_fdt_node_t cdb = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "qcom,cmd-db");
	if (cdb != NAMI_FDT_NODE_INVALID) {
		uint64_t pa = 0, sz = 0;
		if (nami_fdt_get_reg(cdb, 0, &pa, &sz) && pa != 0 &&
		    sz >= RH_DB_HEADER && sz <= RH_DB_MAX) {
			rh_fdt_cmddb_pa = pa;
			rh_fdt_cmddb_sz = (uint32_t)sz;
		}
	}
}

static void
rh_load_keepalive_bcms(void)
{
	static const char *const names[] = { "MC0", "SH0", "CN0", "MM0", "SN0" };
	rh_keepalive_n = 0;
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && rh_keepalive_n < RH_KEEPALIVE_MAX; ++i) {
		uint32_t addr = 0;
		if (rh_ro_walk(names[i], 0, &addr, NULL, 0) == 0 && (addr >> 16) == RH_BCM) {
			rh_keepalive_addrs[rh_keepalive_n++] = addr;
		}
	}
}

static bool
rh_is_keepalive_bcm(uint32_t addr)
{
	for (unsigned i = 0; i < rh_keepalive_n; ++i) {
		if (rh_keepalive_addrs[i] == addr) {
			return true;
		}
	}
	return false;
}

static int
rh_map(void)
{
	if (rh_mapped) {
		return 0;
	}
	uint64_t rsc_pa = 0, dict_pa = 0, cmddb_pa = 0;
	bool have_board_rsc = nami_soc_pa(NAMI_PA_RPMH_RSC, &rsc_pa);
	rh_probe_fdt(have_board_rsc ? rsc_pa : 0);
	if (!have_board_rsc) {
		rsc_pa = rh_fdt_rsc_pa;
	}
	if (!rsc_pa) {
		printf("SWEET RPMH: missing rpmh_rsc address (board/FDT), skipping\n");
		return ENODEV;
	}
	uint64_t tcs_pa = rsc_pa + rh_tcs_off;
	uint32_t tcs_map_sz = ((rh_normal_n + 2u) * rh_tcs_stride + 0xfffu) & ~0xfffu;
	if (tcs_map_sz < RH_TCS_SIZE_MIN) {
		tcs_map_sz = RH_TCS_SIZE_MIN;
	}
	if (!rh_rsc) {
		rh_rsc = ml_io_map((vm_offset_t)rsc_pa, 0x100);
	}
	if (!rh_tcs) {
		rh_tcs = ml_io_map((vm_offset_t)tcs_pa, tcs_map_sz);
	}
	if (!rh_rsc || !rh_tcs) {
		printf("SWEET RPMH: RSC/TCS mapping failed\n");
		return ENOMEM;
	}
	uint32_t id = rh_read(rh_rsc, 0);
	uint32_t solver = rh_read(rh_rsc, 4);
	uint32_t config = rh_read(rh_rsc, 0x0c);
	unsigned major = (id >> 16) & 0xffu;
	unsigned count = (config >> (6u * rh_drv)) & 0x3fu;
	rh_ncpt = (config >> 27) & 0x1fu;
	printf("SWEET RPMH: rsc=%#llx tcs=%#llx DRV=%u id=%#x solver=%#x config=%#x TCS=%u ncpt=%u "
	    "cfg=%s(A:%u+%u S:%u+%u W:%u+%u)\n",
	    (unsigned long long)rsc_pa, (unsigned long long)tcs_pa, rh_drv, id, solver, config, count, rh_ncpt,
	    rh_fdt_rsc_ok ? "fdt" : "default",
	    rh_active_start, rh_active_n, rh_sleep_start, rh_sleep_n, rh_wake_start, rh_wake_n);
	/* This client implements the pre-v3 layout only; do not guess v3 offsets. */
	if ((major != 1 && major != 2) || config == 0xffffffffu ||
	    solver == 0xffffffffu || count < rh_normal_n ||
	    count > tcs_map_sz / rh_tcs_stride || rh_ncpt < 3 || rh_ncpt > 16) {
		printf("SWEET RPMH: unsupported RSC geometry/revision\n");
		return ENODEV;
	}
	if (!rh_db) {
		uint64_t pa = 0;
		uint32_t size = 0;
		const char *src = "none";
		if (rh_fdt_cmddb_pa != 0 && rh_fdt_cmddb_sz >= RH_DB_HEADER) {
			pa = rh_fdt_cmddb_pa;
			size = rh_fdt_cmddb_sz;
			src = "fdt";
		} else if (nami_soc_pa(NAMI_PA_RPMH_DICT, &dict_pa)) {
			if (!rh_dict) {
				rh_dict = ml_io_map((vm_offset_t)dict_pa, 8);
			}
			if (rh_dict) {
				uint32_t lpa = rh_read(rh_dict, 0);
				uint32_t lsz = rh_read(rh_dict, 4);
				printf("SWEET RPMH: cmd-db locator=%#llx pa=%#x size=%#x\n",
				    (unsigned long long)dict_pa, lpa, lsz);
				if (lpa >= 0x80000000u && !(lpa & 3u) && !(lsz & 3u) &&
				    lsz >= RH_DB_HEADER && lsz <= RH_DB_MAX &&
				    (uint64_t)lpa + lsz <= 0x100000000ULL) {
					pa = lpa;
					size = lsz;
					src = "locator";
				}
			}
		}
		if (!pa) {
			if (!nami_soc_pa(NAMI_PA_CMD_DB, &cmddb_pa)) {
				printf("SWEET RPMH: missing cmd-db region (FDT/locator/board)\n");
				return ENODEV;
			}
			pa = cmddb_pa;
			size = RH_DB_SIZE_DEF;
			src = "board";
		}
		rh_db = ml_io_map((vm_offset_t)pa, size);
		if (!rh_db) {
			return ENOMEM;
		}
		rh_db_size = size;
		printf("SWEET RPMH: cmd-db src=%s pa=%#llx size=%#x\n", src, (unsigned long long)pa, size);
	}
	uint32_t db_version = rh_read(rh_db, 0);
	uint32_t magic = rh_read(rh_db, 4);
	uint32_t flags = rh_read(rh_db, 140);
	printf("SWEET RPMH: cmd-db version=%#x magic=%#x checksum=%#x flags=%#x\n",
	    db_version, magic, rh_read(rh_db, 136), flags);
	/* Linux only checks magic; version 1 is an intentionally stricter policy. */
	if (magic != RH_DB_MAGIC || db_version != 1 || (flags & 1u)) {
		printf("SWEET RPMH: unsupported/standalone cmd-db\n");
		return EINVAL;
	}
	rh_load_keepalive_bcms();
	rh_mapped = true;
	return 0;
}

static int
rh_lookup(const char *res, uint32_t *address)
{
	uint32_t key[2] = {0, 0};
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	unsigned matches = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		uint32_t aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) ||
		    !rh_range(entries, count * RH_DB_ENTRY) || !rh_range(aux, 0)) {
			printf("SWEET RPMH: malformed cmd-db slave header %u\n", i);
			return EINVAL;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = rh_read(rh_db, e + 16);
			if ((slave != RH_VRM && slave != RH_ARC && slave != RH_BCM) || (addr >> 16) != slave || (addr & 3u) ||
			    !rh_range(aux + rh_db16(e + 22), rh_db16(e + 20))) {
				printf("SWEET RPMH: invalid VRM/ARC/BCM entry for %s\n", res);
				return EINVAL;
			}
			*address = addr;
			++matches;
			printf("SWEET RPMH: %s addr=%#x slave=%u aux-version=%#x priority=%#x:%#x\n",
			    res, addr, slave, rh_db16(h + 8),
			    rh_read(rh_db, e + 8), rh_read(rh_db, e + 12));
		}
	}
	if (matches != 1) {
		printf("SWEET RPMH: %s lookup matches=%u; refusing\n", res, matches);
		return ENODEV;
	}
	return 0;
}

/*
 * 1277: kern.sweet_rpmh_tcs (default 0 = unchanged). The "TCS0 in flight" timeouts of 2026-11-20 (venus MM3/MM2 at
 * power on / resume) end with the TCS idle and every CMD_STATUS ISSUED|COMPLETE, the same state every completed vote
 * leaves: the vote had completed. done=0 came from the completion test: this driver masks the TCS's IRQ, IRQ_STATUS
 * then never sets (77 of 77 completed votes that day read irq=0), so completion rests on seeing the TCS busy or a
 * CMD_STATUS not complete at least once ("progress"). If the thread is interrupted or preempted between the trigger
 * write and its first poll for longer than the vote takes (camera start, GPU busy), it only sees the end state, which
 * reads exactly like the stale state of the previous vote in that TCS: no progress, 100000 polls (~2.6 s), quarantine.
 *   bit 0 (1): the trigger write and the first polls (until progress, at most RH_FAST_US) with interrupts off, so the
 *              first poll follows the trigger within one register read.
 *   bit 1 (2): an ambiguous state (idle + every command complete, no progress seen) for RH_AMBIG_POLLS polls is
 *              re-triggered (same commands: ACTIVE writes of absolute values, idempotent) up to RH_RETRIG_N times,
 *              instead of waiting out the timeout.
 *   bit 2 (4): still ambiguous after those re-triggers: accepted as completed (klog line) instead of the quarantine.
 * kern.sweet_rpmh_tcs_test (RW, default 0, test only): busy-wait N us (max 5000) between the first trigger of a vote
 * and its first poll (BCM votes only, not with bit 0): the preemption window, made on purpose, to reproduce the false
 * timeout.
 * kern.sweet_rpmh_tcs_stats (RD): votes, fast-seen (bit 0 saw progress), ambiguous, re-triggers, accepted, timeouts,
 * gapmax (longest trigger -> first poll, us, without bit 0).
 */
#define RH_FAST_US      50u
#define RH_AMBIG_POLLS  40u      /* ~1 ms at the ~26 us that delay(1) takes here */
#define RH_RETRIG_N     3u
static unsigned rh_tcsmode = 3, rh_tcstest;
static unsigned rh_tcs_votes, rh_tcs_fastseen, rh_tcs_ambig, rh_tcs_retrig, rh_tcs_accept, rh_tcs_tmo, rh_tcs_gapmax;
static uint64_t rh_fast_abs;
SYSCTL_UINT(_nami_power, OID_AUTO, rpmh_tcs, CTLFLAG_RW | CTLFLAG_LOCKED, &rh_tcsmode, 0,
    "1277: AMC completion: 1 trigger+first polls with IRQs off | 2 re-trigger an ambiguous end state | 4 then accept it");
SYSCTL_UINT(_nami_power, OID_AUTO, rpmh_tcs_test, CTLFLAG_RW | CTLFLAG_LOCKED, &rh_tcstest, 0,
    "1277 test: busy-wait N us between the trigger and the first poll (not with kern.sweet_rpmh_tcs bit 0)");

static int
sysctl_sweet_rpmh_tcs_stats SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[192];
	snprintf(buf, sizeof(buf), "tcs=%u test=%u votes=%u fast-seen=%u ambiguous=%u retrig=%u accepted=%u timeouts=%u "
	    "gapmax_us=%u",
	    __atomic_load_n(&rh_tcsmode, __ATOMIC_RELAXED),
	    __atomic_load_n(&rh_tcstest, __ATOMIC_RELAXED),
	    __atomic_load_n(&rh_tcs_votes, __ATOMIC_RELAXED),
	    __atomic_load_n(&rh_tcs_fastseen, __ATOMIC_RELAXED),
	    __atomic_load_n(&rh_tcs_ambig, __ATOMIC_RELAXED),
	    __atomic_load_n(&rh_tcs_retrig, __ATOMIC_RELAXED),
	    __atomic_load_n(&rh_tcs_accept, __ATOMIC_RELAXED),
	    __atomic_load_n(&rh_tcs_tmo, __ATOMIC_RELAXED),
	    __atomic_load_n(&rh_tcs_gapmax, __ATOMIC_RELAXED));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_power, OID_AUTO, rpmh_tcs_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sweet_rpmh_tcs_stats, "A", "1277: AMC completion counters");

static unsigned
rh_abs_us(uint64_t abs)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(abs, &ns);
	return ns / 1000 > 0xffffffffull ? 0xffffffffu : (unsigned)(ns / 1000);
}

static bool
rh_free(unsigned t)
{
	uint32_t b = t * rh_tcs_stride;
	/* Idle alone is insufficient: a sleep/wake payload can be armed and idle. */
	return rh_read(rh_tcs, b + RH_STATUS) != 0 &&
	    rh_read(rh_tcs, b + RH_STATUS) != 0xffffffffu &&
	    rh_read(rh_tcs, b + RH_CONTROL) == 0 &&
	    rh_read(rh_tcs, b + RH_ENABLE) == 0 &&
	    rh_read(rh_tcs, b + RH_WAIT) == 0 &&
	    !(rh_read(rh_tcs, RH_IRQ_STATUS) & (1u << t));
}

static int
rh_send_cmds(uint32_t address, unsigned n, const uint32_t *offsets, const uint32_t *values)
{
	int chosen = -1;
	for (unsigned t = rh_active_start; t < rh_active_start + rh_active_n; ++t) {
		uint32_t b = t * rh_tcs_stride;
		uint32_t enabled = rh_read(rh_tcs, b + RH_ENABLE);
		printf("SWEET RPMH: ACTIVE TCS%u idle=%#x control=%#x enable=%#x wait=%#x\n",
		    t, rh_read(rh_tcs, b + RH_STATUS), rh_read(rh_tcs, b + RH_CONTROL),
		    enabled, rh_read(rh_tcs, b + RH_WAIT));
		if (enabled & ~((1u << rh_ncpt) - 1u)) {
			return EIO;
		}
		for (unsigned c = 0; c < rh_ncpt; ++c) {
			if ((enabled & (1u << c)) &&
			    (rh_read(rh_tcs, b + RH_ADDR + c * RH_CMD_STRIDE) & ~15u) == address) {
				printf("SWEET RPMH: conflicting inherited L11C request in TCS%u\n", t);
				return EBUSY;
			}
		}
		if (chosen < 0 && rh_free(t)) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		printf("SWEET RPMH: no empty idle ACTIVE TCS; leaving inherited state intact\n");
		return EBUSY;
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * rh_tcs_stride, bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	if (irq_en == 0xffffffffu || !rh_free(t)) {
		return EBUSY;
	}
	/* Only this TCS's source is masked. Other sources/CPU IRQs remain intact. */
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		return EIO;
	}
	if (!rh_free(t)) {
		/* No payload was touched. Do not acknowledge somebody else's IRQ. */
		if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
			rh_poisoned = true;
		}
		return EBUSY;
	}
	/* From here an uncertain write/timeout quarantines our slot for this boot. */
	rh_poisoned = true;
	bool prev_hard = rh_q_hard;             /* 1135: an exit below other than success/clean timeout stays hard */
	rh_q_hard = true;
	uint32_t mask = (1u << n) - 1u;
	printf("SWEET RPMH: TCS%u ACTIVE %u commands at %#x (first %#x=%u) irq-enable=%#x\n", t, n, address,
	    offsets[0], values[0], irq_en);
	for (unsigned c = 0; c < n; ++c) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (!rh_sync(cmd + RH_MSGID, RH_WRITE_ACK) ||
		    !rh_sync(cmd + RH_ADDR, address + offsets[c]) ||
		    !rh_sync(cmd + RH_DATA, values[c])) {
			return EIO;
		}
	}
	if (!rh_sync(b + RH_WAIT, mask) || !rh_sync(b + RH_ENABLE, mask) ||
	    !rh_sync(b + RH_CONTROL, 0) || !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		return EIO;
	}
	uint32_t irq = 0, idle = 0, status[4] = {0, 0, 0, 0};
	bool done = false, progress = false, ambiguous = false, retrig_sync_err = false;
	unsigned mode = rh_tcsmode, retrig = 0, gap_us = 0;     /* 1277 */
	if (!rh_fast_abs) {
		nanoseconds_to_absolutetime(RH_FAST_US * 1000ull, &rh_fast_abs);
	}
	rh_tcs_votes++;
trigger:
	progress = false;
	ambiguous = false;
	{
		uint64_t t0, t1 = 0;
		if (mode & 1u) {                        /* 1277 bit 0: no interrupt/preemption between trigger and poll */
			boolean_t was = ml_set_interrupts_enabled(FALSE);
			rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
			t0 = mach_absolute_time();
			for (;;) {
				uint32_t st = rh_read(rh_tcs, b + RH_STATUS);
				bool cpl = st != 0xffffffffu;
				for (unsigned c = 0; c < n && cpl; ++c) {
					uint32_t cs = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
					cpl = cs != 0xffffffffu && (cs & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
				}
				if (!t1) {
					t1 = mach_absolute_time();
				}
				if (st == 0 || !cpl) {
					progress = true;
					break;
				}
				if (mach_absolute_time() - t0 >= rh_fast_abs) {
					break;
				}
			}
			ml_set_interrupts_enabled(was);
			if (progress) {
				rh_tcs_fastseen++;
			}
		} else {
			rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
			t0 = mach_absolute_time();
			if (rh_tcstest && !retrig && (address >> 16) == RH_BCM) {  /* 1277 test: the window, BCMs only */
				delay(rh_tcstest > 5000u ? 5000u : rh_tcstest);
			}
		}
		unsigned still = 0;
		for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
			irq = rh_read(rh_tcs, RH_IRQ_STATUS);
			idle = rh_read(rh_tcs, b + RH_STATUS);
			bool complete = true;
			for (unsigned c = 0; c < n; ++c) {
				status[c] = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
				complete &= status[c] != 0xffffffffu &&
				    (status[c] & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
			}
			if (!t1) {
				t1 = mach_absolute_time();
				gap_us = rh_abs_us(t1 - t0);
				if (gap_us > rh_tcs_gapmax) {
					rh_tcs_gapmax = gap_us;
				}
			}
			/* A fresh IRQ or observed execution transition excludes stale CMD_STATUS. */
			progress |= idle == 0 || !complete;
			if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
			    ((irq & bit) || progress) && complete) {
				done = true;
				break;
			}
			/* 1277 bit 1: idle + complete and never a transition: the end state or a stale one, unknowable */
			if ((mode & 2u) && idle && idle != 0xffffffffu && complete && ++still >= RH_AMBIG_POLLS) {
				ambiguous = true;
				break;
			}
			delay(1);
		}
		if (mode & 1u) {
			gap_us = rh_abs_us(t1 - t0);
		}
	}
	if (!done && ambiguous) {                       /* 1277 */
		rh_tcs_ambig++;
		if (retrig < RH_RETRIG_N) {
			retrig++;
			rh_tcs_retrig++;
			printf("SWEET RPMH: 1277: TCS%u at %#x idle + complete with no transition seen (first poll %u us after "
			    "the trigger): re-trigger %u of %u\n", t, address, gap_us, retrig, RH_RETRIG_N);
			if (!rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, 0) ||
			    !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
				retrig_sync_err = true;
				printf("SWEET RPMH: 1277: TCS%u at %#x re-trigger control sync failed\n", t, address);
			} else {
				goto trigger;
			}
		}
		if (!retrig_sync_err && (mode & 4u)) {
			rh_tcs_accept++;
			printf("SWEET RPMH: 1277: TCS%u at %#x still idle + complete without a transition after %u re-triggers: "
			    "accepted as completed\n", t, address, retrig);
			done = true;
		}
	} else if (done && retrig) {
		printf("SWEET RPMH: 1277: TCS%u at %#x completed after re-trigger %u (first poll %u us after the trigger)\n",
		    t, address, retrig, gap_us);
	}
	printf("SWEET RPMH: TCS%u done=%d irq=%#x idle=%#x control=%#x cmd-status=%#x/%#x/%#x\n",
	    t, done, irq, idle, rh_read(rh_tcs, b + RH_CONTROL), status[0], status[1], status[2]);
	if (!done) {
		printf("SWEET RPMH: timeout; TCS quarantined, IRQ remains masked; no reset/retry\n");
		rh_tcs_tmo++;
		printf("SWEET RPMH: 1277: first poll %u us after the trigger, progress %d, re-triggers %u, "
		    "kern.sweet_rpmh_tcs=%u (1 IRQs off at the trigger, 2 re-trigger, 4 accept)\n", gap_us, progress, retrig, mode);
		if (rh_q_tcs < 0 && n <= 4 && !prev_hard) {   /* 1135: a clean timeout, the first one */
			rh_q_tcs = (int)t;
			rh_q_n = n;
			rh_q_addr = address;
			rh_q_irqbit = irq_en & bit;
			for (unsigned c = 0; c < n; ++c) {
				rh_q_off[c] = offsets[c];
				rh_q_val[c] = values[c];
			}
			rh_q_hard = false;
			printf("SWEET RPMH: 1135: TCS%u in flight at %#x; kern.sweet_rpmh_recover=%u (1 reclaim on late "
			    "completion, 2 use the other ACTIVE TCS)\n", t, address, rh_recover);
		}
		return retrig_sync_err ? EIO : ETIMEDOUT;
	}
	/* Proven completion: clear trigger before mode, then free only our commands. */
	if (!rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, 0) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return EIO;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit); /* W1C: never clear other TCS bits */
	if ((rh_read(rh_tcs, RH_IRQ_STATUS) & bit) ||
	    !rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
		return EIO;
	}
	rh_q_hard = prev_hard;                  /* 1135 */
	rh_poisoned = rh_q_hard || rh_q_tcs >= 0;
	for (unsigned c = 0; c < n; ++c) {
		rh_last_note(address + offsets[c], values[c]);   /* 1131 */
	}
	printf("SWEET RPMH: ACTIVE vote complete (rail voltage requires hardware verification)\n");
	return 0;
}

static int
rh_send(uint32_t address, unsigned mv)
{
	/* HPM (raw 7) is supported by this PMIC5 LDO; enable comes last. */
	const uint32_t offsets[3] = {0, 8, 4};
	const uint32_t values[3] = {mv, 7, 1};
	return rh_send_cmds(address, 3, offsets, values);
}

/* 1135: lift the quarantine of a timed-out TCS whose commands completed late (bit 0). Under rh_lock. */
static void
rh_reclaim(void)
{
	if (!(rh_recover & 1) || rh_q_tcs < 0 || !rh_tcs) {
		return;
	}
	unsigned t = (unsigned)rh_q_tcs;
	uint32_t b = t * rh_tcs_stride, bit = 1u << t;
	uint32_t idle = rh_read(rh_tcs, b + RH_STATUS), irq = rh_read(rh_tcs, RH_IRQ_STATUS);
	bool complete = idle != 0 && idle != 0xffffffffu && irq != 0xffffffffu;
	for (unsigned c = 0; c < rh_q_n && complete; ++c) {
		uint32_t st = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
		complete = st != 0xffffffffu && (st & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE) &&
		    (rh_read(rh_tcs, b + c * RH_CMD_STRIDE + RH_ADDR) & ~3u) == ((rh_q_addr + rh_q_off[c]) & ~3u);
	}
	if (!complete) {
		return;
	}
	if (!rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, 0) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		rh_q_hard = true;
		printf("SWEET RPMH: 1135: TCS%u late completion but cleanup did not read back; stays quarantined\n", t);
		return;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit);
	if ((rh_read(rh_tcs, RH_IRQ_STATUS) & bit) ||
	    !rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | rh_q_irqbit)) {
		rh_q_hard = true;
		printf("SWEET RPMH: 1135: TCS%u late completion but IRQ cleanup failed; stays quarantined\n", t);
		return;
	}
	for (unsigned c = 0; c < rh_q_n; ++c) {
		rh_last_note(rh_q_addr + rh_q_off[c], rh_q_val[c]);
	}
	rh_q_tcs = -1;
	rh_poisoned = rh_q_hard;
	printf("SWEET RPMH: 1135: TCS%u completed late (irq=%#x idle=%#x); cleaned up, quarantine lifted%s\n", t, irq,
	    idle, rh_poisoned ? " (an earlier uncertain write still blocks)" : "");
}

/* 1135: is every vote refused? (rh_poisoned, unless bit 1 and only one clean-timeout TCS is stuck). Under rh_lock. */
static bool
rh_blocked(void)
{
	rh_reclaim();
	return rh_poisoned && !((rh_recover & 2) && rh_q_tcs >= 0 && !rh_q_hard);
}

/*
 * 1269: per-client BCM votes (kern.sweet_rpmh_agg; default 0 = unchanged: the apps DRV holds one vote per BCM and the
 * last write of any XNU user wins). The driver keeps every client's own share of every BCM address it voted (always,
 * also at 0, so the sysctl can be flipped at any time): x (avg) and y (peak) in BCM units, 0/0 when the command is not
 * VALID. Clients: 0 kernel (sweet_rpmh_write: adsp, ufs, touch rails, ...), 1 GPU (gpu_bus_vote MC0/SH0), 2 /dev/pmem
 * PMEM_RPMH (wland IP0, old venusctl), 3..11 /dev/pmem PMEM_RPMH_CL ids 0..8 (venus = 1, see sweet_pmem.c).
 *   bit 0 (1): a BCM command is replaced by the aggregate of all clients' shares, as bcm-voter/msm_bus_arb_rpmh do
 *              (sum of x saturated at 14 bits, max of y; ACV: OR of the enable masks), commit bit from the request,
 *              VALID iff x or y != 0. MC0, SH0, CN0, MM0, SN0 are keepalive (mainline sm8250 bcm_*.keepalive): an
 *              aggregate of 0 is sent as x = y = 1, never 0. So a client's 0 drops only its own share; the GPU alone
 *              gives exactly its own command (0x6fffffff on MC0/SH0) as before.
 *   bit 1 (2): with bit 0, a request whose every command equals the value last completed at that address is not
 *              sent (no TCS, no RPMh round trip, answers 0): e.g. Venus's SH0/MC0 share under the GPU's top vote.
 * Active (AMC) set only, like every vote of this driver; no sleep/wake sets. VRM/ARC commands are never touched.
 * kern.sweet_rpmh_agg_state (RD string): per BCM "NAME@ADDR=SENT [flags] client:x/y ...".
 */
#define RH_CL_N         12u
#define RH_CL_GPU       1u
#define RH_CL_PMEM      2u
#define RH_CL_USER      3u
#define RH_AGG_N        24u
#define RH_AGG_KEEP     1u
#define RH_AGG_MASK     2u
static unsigned rh_agg = 3;
uint32_t sweet_rpmh_agg_get(void);
uint32_t
sweet_rpmh_agg_get(void)
{
	return rh_agg;
}
SYSCTL_UINT(_nami_power, OID_AUTO, rpmh_agg, CTLFLAG_RW | CTLFLAG_LOCKED, &rh_agg, 0,
    "1269: BCM votes: 0 last write wins | 1 per-client aggregate (sum x, max y) | 3 also skip unchanged sends");
static struct {
	uint32_t addr, sent;
	bool sent_ok;
	uint8_t flags;
	char name[9];
	uint16_t x[RH_CL_N], y[RH_CL_N];
} rh_bcm[RH_AGG_N];
static unsigned rh_bcm_n, rh_agg_skips, rh_agg_full, rh_agg_seq;

static int
rh_bcm_slot(uint32_t addr, const char *name)     /* under rh_lock; -1 when the table is full */
{
	for (unsigned i = 0; i < rh_bcm_n; i++) {
		if (rh_bcm[i].addr == addr) {
			return (int)i;
		}
	}
	if (rh_bcm_n == RH_AGG_N) {
		if (!rh_agg_full++) {
			printf("SWEET RPMH: 1269: BCM table full (%u): %#x stays last-write-wins\n", RH_AGG_N, addr);
		}
		return -1;
	}
	unsigned i = rh_bcm_n++;
	bzero(&rh_bcm[i], sizeof(rh_bcm[i]));
	rh_bcm[i].addr = addr;
	if (name) {
		snprintf(rh_bcm[i].name, sizeof(rh_bcm[i].name), "%s", name);
		static const char *const keep[] = { "MC0", "SH0", "CN0", "MM0", "SN0" };
		for (unsigned k = 0; k < sizeof(keep) / sizeof(keep[0]); k++) {
			if (!strcmp(name, keep[k])) {
				rh_bcm[i].flags |= RH_AGG_KEEP;
			}
		}
		if (!strcmp(name, "ACV")) {
			rh_bcm[i].flags |= RH_AGG_MASK;
		}
	}
	return (int)i;
}

static uint32_t
rh_bcm_aggregate(unsigned s, uint32_t commit)   /* under rh_lock */
{
	uint32_t x = 0, y = 0;
	for (unsigned c = 0; c < RH_CL_N; c++) {
		if (rh_bcm[s].flags & RH_AGG_MASK) {
			x |= rh_bcm[s].x[c];
			y |= rh_bcm[s].y[c];
		} else {
			x += rh_bcm[s].x[c];
			y = MAX(y, (uint32_t)rh_bcm[s].y[c]);
		}
	}
	x = MIN(x, 0x3fffu);
	if (!x && !y && (rh_bcm[s].flags & RH_AGG_KEEP)) {
		x = y = 1;
	}
	return commit | ((x || y) ? 1u << 29 : 0) | x << 14 | y;
}

static int
sysctl_sweet_rpmh_agg_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[2048];
	static const char *const cl[RH_CL_N] = { "k", "gpu", "pmem", "u0", "venus", "u2", "u3", "u4", "u5", "u6", "u7", "u8" };
	bool ok = false;
	for (unsigned tries = 0; tries < 64; tries++) {
		unsigned s = __atomic_load_n(&rh_agg_seq, __ATOMIC_ACQUIRE);
		if (s & 1u) {
			delay(1);
			continue;
		}
		int w = snprintf(buf, sizeof(buf), "agg=%u skips=%u",
		    __atomic_load_n(&rh_agg, __ATOMIC_RELAXED), rh_agg_skips);
		size_t o = w < 0 ? 0 : ((size_t)w < sizeof(buf) ? (size_t)w : sizeof(buf));
		unsigned n = rh_bcm_n;
		if (n > RH_AGG_N) {
			n = RH_AGG_N;
		}
		for (unsigned i = 0; i < n && o < sizeof(buf); i++) {
			char nm[9];
			memcpy(nm, rh_bcm[i].name, sizeof(nm));
			nm[sizeof(nm) - 1] = 0;
			w = snprintf(buf + o, sizeof(buf) - o, "\n%s@%x=%x%s%s%s", nm, rh_bcm[i].addr,
			    rh_bcm[i].sent, rh_bcm[i].sent_ok ? "" : "?", (rh_bcm[i].flags & RH_AGG_KEEP) ? " keep" : "",
			    (rh_bcm[i].flags & RH_AGG_MASK) ? " mask" : "");
			if (w < 0) {
				break;
			}
			o = (size_t)w < sizeof(buf) - o ? o + (size_t)w : sizeof(buf);
			for (unsigned c = 0; c < RH_CL_N && o < sizeof(buf); c++) {
				if (rh_bcm[i].x[c] || rh_bcm[i].y[c]) {
					w = snprintf(buf + o, sizeof(buf) - o, " %s:%x/%x", cl[c], rh_bcm[i].x[c], rh_bcm[i].y[c]);
					if (w < 0) {
						break;
					}
					o = (size_t)w < sizeof(buf) - o ? o + (size_t)w : sizeof(buf);
				}
			}
		}
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&rh_agg_seq, __ATOMIC_RELAXED) == s) {
			ok = true;
			break;
		}
	}
	if (!ok) {
		return EBUSY;
	}
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_power, OID_AUTO, rpmh_agg_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sweet_rpmh_agg_state, "A", "1269: per-client BCM shares and the last value sent per BCM");

/* rh_send_cmds with the 1269 bookkeeping/aggregation of BCM commands. Under rh_lock, after rh_lookup. */
static int
rh_vote_cmds(unsigned client, const char *res, uint32_t address, unsigned n, const uint32_t *offsets,
    const uint32_t *values)
{
	int slot[4];
	uint16_t ox[4], oy[4];
	uint32_t out[4];
	bool same = true;
	unsigned agg = __atomic_load_n(&rh_agg, __ATOMIC_RELAXED);
	rh_seq_begin(&rh_agg_seq);
	for (unsigned c = 0; c < n; c++) {
		uint32_t a = address + offsets[c], v = values[c];
		slot[c] = (a >> 16) == RH_BCM && client < RH_CL_N ? rh_bcm_slot(a, offsets[c] == 0 ? res : NULL) : -1;
		out[c] = v;
		if (slot[c] < 0) {
			same = false;
			continue;
		}
		unsigned s = (unsigned)slot[c];
		bool valid = (v >> 29) & 1u;
		ox[c] = rh_bcm[s].x[client];
		oy[c] = rh_bcm[s].y[client];
		rh_bcm[s].x[client] = valid ? (uint16_t)((v >> 14) & 0x3fffu) : 0;
		rh_bcm[s].y[client] = valid ? (uint16_t)(v & 0x3fffu) : 0;
		if (agg & 1u) {
			out[c] = rh_bcm_aggregate(s, v & (1u << 30));
		}
		same &= rh_bcm[s].sent_ok && rh_bcm[s].sent == out[c];
	}
	bool skipped = (agg & 3u) == 3u && same;
	if (skipped) {
		rh_agg_skips++;
	}
	rh_seq_end(&rh_agg_seq);
	if ((agg & 1u)) {
		for (unsigned c = 0; c < n; c++) {
			if (slot[c] >= 0 && out[c] != values[c]) {
				printf("SWEET RPMH: 1269: %s+%#x client %u %#x -> aggregate %#x\n", res, offsets[c], client, values[c], out[c]);
			}
		}
	}
	if (skipped) {
		printf("SWEET RPMH: 1269: %s client %u: aggregate unchanged (%#x), not sent\n", res, client, out[0]);
		return 0;
	}
	int error = rh_send_cmds(address, n, offsets, out);
	rh_seq_begin(&rh_agg_seq);
	for (unsigned c = 0; c < n; c++) {
		if (slot[c] < 0) {
			continue;
		}
		unsigned s = (unsigned)slot[c];
		if (error) {            /* the client's vote failed: its old share stands (a timed-out TCS stays unknown) */
			rh_bcm[s].x[client] = ox[c];
			rh_bcm[s].y[client] = oy[c];
			rh_bcm[s].sent_ok = false;
		} else {
			rh_bcm[s].sent = out[c];
			rh_bcm[s].sent_ok = true;
		}
	}
	rh_seq_end(&rh_agg_seq);
	return error;
}

/*
 * Any VRM, ARC or BCM resource, 1-4 commands (offset from the resource address,
 * value): for /dev/pmem's PMEM_RPMH (userland bring-up of the modem and
 * WLAN: ARC levels of cx/mss, WLAN rails). No policy: a debugging path.
 */
int sweet_rpmh_write(const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);
int sweet_rpmh_vote(unsigned client, const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);

int
sweet_rpmh_write(const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values)
{
	return sweet_rpmh_vote(0, res, n, offsets, values);
}

/* 1269: the same for one client (0 kernel, 1 GPU, 2 PMEM_RPMH, 3.. PMEM_RPMH_CL); see rh_vote_cmds */
int
sweet_rpmh_vote(unsigned client, const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values)
{
	if (!res || n == 0 || n > 4 || client >= RH_CL_N) {
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0;
	if (!rh_blocked()) {                    /* 1135 (was !rh_poisoned) */
		error = rh_map();
		if (!error) {
			error = rh_lookup(res, &address);
		}
		if (!error) {
			error = rh_vote_cmds(client, res, address, n, offsets, values);   /* 1269 */
		}
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

int
sweet_rpmh_vreg_enable(const char *res, unsigned mv)
{
	/*
	 * Validate voltage against FDT regulator bounds when live FDT is available;
	 * fall back to the legacy PMIC5 LDO allowlist only when FDT is absent or
	 * does not declare the rail.
	 */
	bool ok = false;
	if (res && mv > 0) {
		uint32_t min_uv = 0, max_uv = 0;
		uint64_t req_uv = (uint64_t)mv * 1000ULL;
		if (nami_fdt_available() && nami_fdt_find_regulator(res, &min_uv, &max_uv) &&
		    max_uv > 0 && req_uv >= (uint64_t)min_uv && req_uv <= (uint64_t)max_uv) {
			ok = true;
		} else {
			ok = (!strcmp(res, "ldoc11") && mv >= 2950 && mv <= 3400) ||
			    (!strcmp(res, "ldoa14") && mv >= 1800 && mv <= 1840) ||
			    (!strcmp(res, "ldoa17") && ((mv >= 2856 && mv <= 3008) || mv == 3304)) ||
			    (!strcmp(res, "ldoa2") && mv >= 3050 && mv <= 3304) ||
			    (!strcmp(res, "ldoa5") && mv >= 800 && mv <= 925) ||
			    (!strcmp(res, "ldoa9") && mv >= 1152 && mv <= 1320) ||
			    (!strcmp(res, "ldoa12") && mv >= 1704 && mv <= 1800);
		}
	}
	if (!ok) {
		printf("SWEET RPMH: %s %u mV is not an allowed rail\n", res ? res : "?", mv);
		return EINVAL;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = EIO;
	uint32_t address = 0;
	if (rh_blocked()) {                     /* 1135 (was rh_poisoned) */
		printf("SWEET RPMH: previous uncertain transaction; refusing further access\n");
		goto out;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup(res, &address);
	}
	if (!error) {
		error = rh_send(address, mv);
	}
out:
	if (error) {
		printf("SWEET RPMH: enable failed errno=%d\n", error);
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}
/*
 * redfin 1077: read-only views for the UFS diagnostics (sweet_ufs.c, kern.sweet_ufs_diag). Nothing here writes a TCS
 * register or sends a vote. The first call maps and checks the RSC and cmd-db as a vote would (rh_map, under the
 * lock, without waiting: EBUSY if a vote is in flight); after that the reads take no lock, so a vote is never refused
 * because of them. The TCS command registers hold what this DRV last programmed into each TCS (lito DT order: ACTIVE
 * 0-1, SLEEP 2-4, WAKE 5-7); the aggregated RPMh state of a resource cannot be read from the APPS side.
 */
static bool rh_ro_ok;

static int
rh_ro_ready(void)
{
	if (rh_ro_ok) {
		return 0;
	}
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int error = rh_blocked() ? EIO : rh_map();      /* 1135 */
	if (!error) {
		rh_ro_ok = true;
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	return error;
}

int sweet_rpmh_tcs_peek(unsigned t, uint32_t *enable, uint32_t *addr, uint32_t *data, unsigned max, unsigned *ncmd);
int
sweet_rpmh_tcs_peek(unsigned t, uint32_t *enable, uint32_t *addr, uint32_t *data, unsigned max, unsigned *ncmd)
{
	int error = rh_ro_ready();
	if (error) {
		return error;
	}
	if (t >= rh_normal_n) {
		return EINVAL;
	}
	uint32_t b = t * rh_tcs_stride;
	unsigned n = MIN(rh_ncpt, max);
	*enable = rh_read(rh_tcs, b + RH_ENABLE);
	for (unsigned i = 0; i < n; i++) {
		addr[i] = rh_read(rh_tcs, b + RH_ADDR + i * RH_CMD_STRIDE);
		data[i] = rh_read(rh_tcs, b + RH_DATA + i * RH_CMD_STRIDE);
	}
	*ncmd = n;
	return 0;
}

/* cmd-db walk: exact (name -> address) or nearest (address -> "name+offset", offset <= 0xc within the same slave) */
static int
rh_ro_walk(const char *want, uint32_t address, uint32_t *found, char *out, unsigned len)
{
	uint32_t best = 0, best_e = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		unsigned count = rh_db16(h + 6);
		if ((entries & 3u) || !rh_range(entries, count * RH_DB_ENTRY)) {
			return EINVAL;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			uint32_t a = rh_read(rh_db, e + 16);
			if (want) {
				char id[9];
				uint32_t k0 = rh_read(rh_db, e), k1 = rh_read(rh_db, e + 4);
				for (unsigned c = 0; c < 8; c++) {
					id[c] = (char)((c < 4 ? k0 : k1) >> (8u * (c % 4)));
				}
				id[8] = 0;
				if (!strncmp(id, want, 8)) {
					*found = a;
					return 0;
				}
			} else if (a <= address && address - a <= 0xcu && (a >> 16) == (address >> 16) && (!best_e || a > best)) {
				best = a;
				best_e = e;
			}
		}
	}
	if (want || !best_e) {
		return ENODEV;
	}
	char id[9];
	uint32_t k0 = rh_read(rh_db, best_e), k1 = rh_read(rh_db, best_e + 4);
	for (unsigned c = 0; c < 8; c++) {
		id[c] = (char)((c < 4 ? k0 : k1) >> (8u * (c % 4)));
	}
	id[8] = 0;
	if (address == best) {
		snprintf(out, len, "%s", id);
	} else {
		snprintf(out, len, "%s+%x", id, address - best);
	}
	return 0;
}

int sweet_rpmh_name(uint32_t address, char *out, unsigned len);
int
sweet_rpmh_name(uint32_t address, char *out, unsigned len)
{
	int error = rh_ro_ready();
	return error ? error : rh_ro_walk(NULL, address, NULL, out, len);
}

int sweet_rpmh_find(const char *res, uint32_t *address);
int
sweet_rpmh_find(const char *res, uint32_t *address)
{
	int error = rh_ro_ready();
	return error ? error : rh_ro_walk(res, 0, address, NULL, 0);
}

int sweet_rpmh_arc_top(const char *res, uint32_t *top_out);
int
sweet_rpmh_arc_top(const char *res, uint32_t *top_out)
{
	if (!res || !top_out) {
		return EINVAL;
	}
	int error = rh_ro_ready();
	if (error) {
		return error;
	}
	uint32_t key[2] = { 0, 0 };
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		uint32_t aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);
		if (slave != RH_ARC || (entries & 3u) ||
		    !rh_range(entries, count * RH_DB_ENTRY) || !rh_range(aux, 0)) {
			continue;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint16_t len = rh_db16(e + 20);
			uint16_t off = rh_db16(e + 22);
			if (len < 2 || !rh_range(aux + off, len)) {
				return EINVAL;
			}
			uint32_t top = 0;
			for (unsigned k = 0; k < (unsigned)len / 2u; ++k) {
				if (rh_db16(aux + off + 2u * k) != 0) {
					top = k;
				}
			}
			*top_out = top;
			return 0;
		}
	}
	return ENODEV;
}

/*
 * 1620 (PWR-02): Sleep/Wake TCS (TCS 2..4 = SLEEP, TCS 5..7 = WAKE) vote cache & programming.
 * kern.sweet_rpmh_sw (default 0):
 *   bit 0 (1): program SLEEP/WAKE TCS sets on vote updates and flush when display turns off.
 *   bit 1 (2): also drop GPU MC0/SH0 active votes to keepalive minimum (0x60004001) while
 *              sweet_display_off is active, restoring active vote on display wake.
 */
struct rh_sw_entry {
	uint32_t addr;
	uint32_t active_val;
	uint32_t sleep_val;
	uint32_t wake_val;
	bool valid;
};

static struct rh_sw_entry rh_sw_tab[RH_SW_MAX];
static uint32_t rh_sw_flush_errs, rh_sw_sleep_cmds, rh_sw_wake_cmds;
static int rh_sw_last_disp;

static void
rh_sw_program_bank(unsigned t_start, unsigned t_count, bool is_sleep)
{
	if (!rh_tcs || rh_ncpt == 0) {
		return;
	}
	uint32_t total_cmds = t_count * rh_ncpt;
	uint32_t idx = 0;
	for (unsigned t = t_start; t < t_start + t_count; ++t) {
		uint32_t b = t * rh_tcs_stride;
		rh_write(rh_tcs, b + RH_ENABLE, 0);
		rh_write(rh_tcs, b + RH_CONTROL, 0);
		rh_write(rh_tcs, b + RH_WAIT, 0);
	}
	for (unsigned i = 0; i < rh_sw_cnt && idx < total_cmds; ++i) {
		if (!rh_sw_tab[i].valid) {
			continue;
		}
		uint32_t val = is_sleep ? rh_sw_tab[i].sleep_val : rh_sw_tab[i].wake_val;
		if (val == 0 && !is_sleep) {
			continue;
		}
		unsigned t = t_start + (idx / rh_ncpt);
		unsigned c = idx % rh_ncpt;
		uint32_t b = t * rh_tcs_stride;
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		rh_write(rh_tcs, cmd + RH_MSGID, RH_WRITE_ACK);
		rh_write(rh_tcs, cmd + RH_ADDR, rh_sw_tab[i].addr);
		rh_write(rh_tcs, cmd + RH_DATA, val);
		idx++;
	}
	for (unsigned t = t_start; t < t_start + t_count; ++t) {
		uint32_t b = t * rh_tcs_stride;
		uint32_t first_c = (t - t_start) * rh_ncpt;
		uint32_t end_c = (t - t_start + 1u) * rh_ncpt;
		uint32_t en_mask = 0;
		if (first_c < idx) {
			uint32_t n_in_tcs = (idx < end_c) ? (idx - first_c) : rh_ncpt;
			en_mask = (1u << n_in_tcs) - 1u;
		}
		rh_write(rh_tcs, b + RH_ENABLE, en_mask);
	}
	if (is_sleep) {
		rh_sw_sleep_cmds = idx;
	} else {
		rh_sw_wake_cmds = idx;
	}
}

/* Caller holds rh_lock. */
static void
rh_sw_record_locked(uint32_t addr, uint32_t val)
{
	if (!addr) {
		return;
	}
	int slot = -1;
	for (unsigned i = 0; i < rh_sw_cnt; ++i) {
		if (rh_sw_tab[i].valid && rh_sw_tab[i].addr == addr) {
			slot = (int)i;
			break;
		}
		if (slot < 0 && !rh_sw_tab[i].valid) {
			slot = (int)i;
		}
	}
	if (slot < 0) {
		if (rh_sw_cnt >= RH_SW_MAX) {
			return;
		}
		slot = (int)rh_sw_cnt++;
	}
	struct rh_sw_entry *e = &rh_sw_tab[slot];
	e->addr = addr;
	e->active_val = val;
	e->wake_val = val;
	uint8_t slave = (uint8_t)((addr >> 16) & 0xffu);
	if (slave != RH_BCM) {
		e->sleep_val = val;
	} else if (rh_is_keepalive_bcm(addr)) {
		e->sleep_val = (val != 0) ? 0x60004001u : 0u;
	} else {
		e->sleep_val = 0u;
	}
	e->valid = true;
	rh_sw_dirty = true;
}

int sweet_rpmh_sw_flush(void);
void sweet_rpmh_sw_pre_collapse(void);
void
sweet_rpmh_sw_pre_collapse(void)
{
	if ((rh_sw_mode & 1u) && rh_sw_dirty && rh_sw_cnt > 0) {
		(void)sweet_rpmh_sw_flush();
	}
}

/* PWR-09: program SLEEP/WAKE TCS banks 2..7 on AP system sleep entry if dirty/unflushed. */
int sweet_rpmh_sw_syssleep_flush(void);
int
sweet_rpmh_sw_syssleep_flush(void)
{
	if (rh_sw_cnt == 0 || (!rh_sw_dirty && rh_sw_flushes > 0)) {
		return 0;
	}
	return sweet_rpmh_sw_flush();
}

int sweet_rpmh_sw_flush(void);
int
sweet_rpmh_sw_flush(void)
{
	if (__atomic_exchange_n(&rh_lock, 1, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	int err = 0;
	if (!rh_tcs) {
		err = rh_map();
	}
	if (!err && rh_sw_cnt > 0 && rh_sleep_n > 0 && rh_wake_n > 0) {
		rh_sw_program_bank(rh_sleep_start, rh_sleep_n, true);
		rh_sw_program_bank(rh_wake_start, rh_wake_n, false);
		rh_sw_flushes++;
		rh_sw_dirty = false;
	}
	__atomic_store_n(&rh_lock, 0, __ATOMIC_RELEASE);
	if (err) {
		rh_sw_flush_errs++;
	}
	return err;
}

extern volatile int sweet_display_off;
void sweet_rpmh_sw_tick(void);
void
sweet_rpmh_sw_tick(void)
{
	if ((rh_sw_mode & 1u) == 0) {
		return;
	}
	int disp = sweet_display_off ? 1 : 0;
	if (rh_sw_dirty || disp != rh_sw_last_disp || rh_sw_flushes == 0) {
		rh_sw_last_disp = disp;
		(void)sweet_rpmh_sw_flush();
	}
}

unsigned sweet_rpmh_sw_flags(void);
unsigned
sweet_rpmh_sw_flags(void)
{
	return rh_sw_mode;
}

static int
sysctl_sweet_rpmh_sw SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	unsigned val = rh_sw_mode;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || req->newptr == USER_ADDR_NULL) {
		return err;
	}
	rh_sw_mode = val;
	sweet_rpmh_sw_tick();
	return 0;
}
static int
sysctl_sweet_rpmh_sw_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[384];
	int n = snprintf(buf, sizeof(buf),
	    "mode=%u entries=%u/%u sleep_cmds=%u wake_cmds=%u flushes=%u errs=%u dirty=%d disp_off=%d",
	    rh_sw_mode, rh_sw_cnt, RH_SW_MAX, rh_sw_sleep_cmds, rh_sw_wake_cmds,
	    rh_sw_flushes, rh_sw_flush_errs, rh_sw_dirty ? 1 : 0, sweet_display_off ? 1 : 0);
	if (n < 0) {
		return EINVAL;
	}
	if (n >= (int)sizeof(buf)) {
		n = (int)sizeof(buf) - 1;
	}
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_nami_power, OID_AUTO, rpmh_sw, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sweet_rpmh_sw, "I", "1620 (PWR-02): RPMh sleep/wake TCS mode (0=off, 1=program SLEEP/WAKE TCS 2..7, +2=drop MC0/SH0 on screen-off)");
SYSCTL_PROC(_nami_power, OID_AUTO, rpmh_sw_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_sweet_rpmh_sw_state, "A", "1620 (PWR-02): RPMh sleep/wake TCS programming status");

#if CONFIG_NAMI_BRINGUP_DEBUG
#include "nami_pmem.h"
#endif
#include "nami_bus.h"
#include "nami_sleep.h"
#include "nami_startup.h"

static int
qcom_rpmh_vreg_bus_enable(const char *resource_name, uint32_t mv)
{
	return sweet_rpmh_vreg_enable(resource_name, (unsigned)mv);
}

static const struct nami_vreg_ops qcom_rpmh_vreg_ops = {
	NAMI_OPS_INIT(NAMI_VREG_OPS_ABI_VERSION, struct nami_vreg_ops),
	.name    = "qcom-rpmh",
	.enable  = qcom_rpmh_vreg_bus_enable,
	.disable = NULL,
};

static const struct nami_syssleep_ops sweet_rpmh_sleep_ops = {
	NAMI_OPS_INIT(NAMI_SYSSLEEP_OPS_ABI_VERSION, struct nami_syssleep_ops),
	.pre_collapse   = sweet_rpmh_sw_pre_collapse,
	.syssleep_flush = sweet_rpmh_sw_syssleep_flush,
};

static void
sweet_rpmh_startup(void)
{
	nami_sleep_register_driver(&sweet_rpmh_sleep_ops);
	(void)nami_vreg_register(&qcom_rpmh_vreg_ops);
#if CONFIG_NAMI_BRINGUP_DEBUG
	nami_pmem_register_rpmh(sweet_rpmh_vote);
#endif
}
NAMI_STARTUP_ENTRY(35, "rpmh_hooks", sweet_rpmh_startup);

#endif /* ARM64_BOARD_CONFIG_NAMI */
