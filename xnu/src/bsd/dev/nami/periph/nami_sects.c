/*
 * redfin (Pixel 5) touch: Samsung sec_ts (S6SY79x) on GENI SPI QUPv3 wrapper 0 SE0.
 * Call once after the scheduler is running; all work runs on one thread.
 *
 * Sources: lito-redfin-touch.dtsi (spi@880000/touchscreen@0), lito-qupv3.dtsi,
 * pinctrl-lito.c, gcc-lito.c, and Google's driver drivers/input/touchscreen/
 * sec_touch/sec_ts.c in the redbull kernel. Structure and the GENI FIFO code
 * follow flame's sweet_fts.c.
 *
 * The IC keeps its firmware in flash. Commands sent: SW_RESET (only if no
 * boot-complete event arrives), CLEAR_EVENT_STACK, SET_TOUCHFUNCTION, SENSE_ON.
 * Nothing is written to the IC's flash. Reads: events, ID, panel info, status.
 *
 * Bus framing (SPI, sec_ts_write / sec_ts_read_internal):
 *   write: AA, (n+1)>>8, (n+1), 00, 00, reg, data[n], sum    -> padded to 4 bytes
 *   read:  AA, 00, 01, n>>8, n, reg, sum (TX only, CS released), wait,
 *          then RX only: AA .. reg(5) .. [7 header bytes] data[n] sum
 * Each half is its own GENI command (TX_ONLY / RX_ONLY), so CS drops between
 * them as with Linux's two spi_sync calls. Events are read one at a time
 * (READ_ONE_EVENT), which keeps every transfer inside one FIFO fill.
 *
 * Boot-args: sectouch=1 on (default off until it has run on a phone),
 * sectouchdelay=N start after N s, sectouchlog=1 log every event,
 * sectouchirq=0 poll instead of taking the attention interrupt.
 *
 * 0945: one statistics line every 5 s while touching (always on, no change
 * to what is sent), and sectouchx=BITS (default 0 = the path as before):
 *   0x1 HID timestamp = the attention interrupt's time (Linux: sec_ts_isr
 *       ktime_get, one input frame per IRQ), not the time of dispatch; a
 *       finger's moves read in one drain go out once, at the newest position
 *   0x2 queued events in one READ_ALL_EVENT (0x61) transfer when the first
 *       event says >= 3 more wait (left_event, as sec_ts_read_event)
 *   0x4 read-only probe at start: log SET_TOUCHFUNCTION (0x30) and
 *       SET_REPORT_RATE (0x34) as the IC returns them
 *   0x8 touch thread at priority 92 instead of the kernel default 81
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_bus.h"
#include "nami_fdt.h"
#include "nami_kpi.h"

extern kern_return_t thread_terminate(thread_t);
extern void sweet_hid_touch(int finger, int down, int x, int y);
extern void sweet_hid_touch_at(int finger, int down, int x, int y, uint64_t stamp);
void sweet_sects_init(void);

#define ST_MAX          10u             /* MAX_SUPPORT_TOUCH_COUNT */
#define ST_PIN_NONE     0xffffffffu

/* sec_ts.h */
#define SEC_SYNC                0xaau
#define SEC_RD_HDR              7u
#define SEC_CMD_SENSE_ON        0x10u
#define SEC_CMD_SW_RESET        0x12u
#define SEC_READ_PANEL_INFO     0x23u
#define SEC_CMD_SET_TOUCHFUNC   0x30u
#define SEC_READ_ID             0x52u
#define SEC_READ_BOOT_STATUS    0x55u
#define SEC_READ_ONE_EVENT      0x60u
#define SEC_READ_ALL_EVENT      0x61u
#define SEC_CMD_SET_REPORT_RATE 0x34u
#define SEC_CMD_CLEAR_EVENTS    0x62u
#define SEC_READ_TS_STATUS      0xafu
#define SEC_STATUS_APP_MODE     0x20u
#define SEC_ACK_BOOT_COMPLETE   0x00u
#define SEC_EVT_COORD           0u
#define SEC_EVT_STATUS          1u
#define SEC_STYPE_INFO          2u
#define SEC_STYPE_VENDOR_INFO   7u
#define SEC_ACT_PRESS           1u
#define SEC_ACT_MOVE            2u
#define SEC_ACT_RELEASE         3u
#define SEC_TTYPE_PALM          5u
#define SEC_TTYPE_GRIP          10u
/* SEC_TS_DEFAULT_ENABLE_BIT_SETFUNC: touch | palm | wet */
#define SEC_SETFUNC_DEFAULT     ((1u << 0) | (1u << 5) | (1u << 6))

static struct {
	nami_spi_bus_t *bus;
	uint64_t se_pa;
	unsigned spi_cs;
	bool     spi_cpol, spi_cpha;
	unsigned pin_irq;
	unsigned pin_reset;
	unsigned pin_switch;
	const char *avdd_res;
	unsigned avdd_mv;
	int      panel_w, panel_h;
	bool started, dead;
	int log;
	unsigned fifo_words;
	uint32_t active;
	int max_x, max_y;
	int x[ST_MAX], y[ST_MAX];
} st;
static int st_sleep_chan;

static bool
st_probe_fdt(void)
{
	if (!nami_fdt_available()) {
		printf("SWEET SECTS: no live FDT, skipping\n");
		return false;
	}
	nami_fdt_node_t node = NAMI_FDT_NODE_INVALID;
	nami_fdt_node_t parent = NAMI_FDT_NODE_INVALID;
	while ((node = nami_fdt_next_node(node, NULL)) != NAMI_FDT_NODE_INVALID) {
		if (!nami_fdt_node_enabled(node) || !nami_fdt_node_is_compatible(node, "sec,sec_ts")) {
			continue;
		}
		parent = nami_fdt_parent(node);
		if (parent != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(parent)) {
			break;
		}
	}
	if (node == NAMI_FDT_NODE_INVALID) {
		printf("SWEET SECTS: no sec,sec_ts in FDT, skipping\n");
		return false;
	}
	uint64_t se_pa = 0;
	uint32_t cs = 0;
	if (!nami_fdt_get_reg(parent, 0, &se_pa, NULL) || se_pa == 0) {
		printf("SWEET SECTS: sec,sec_ts missing parent SPI SE reg in FDT, skipping\n");
		return false;
	}
	(void)nami_fdt_get_u32_index(node, "reg", 0, &cs);

	uint32_t irq_pin = 0, rst_pin = 0, sw_pin = 0;
	if (!nami_fdt_get_gpio(node, "sec,irq_gpio", 0, NULL, &irq_pin, NULL) &&
	    !nami_fdt_get_gpio(node, "irq-gpios", 0, NULL, &irq_pin, NULL)) {
		printf("SWEET SECTS: sec,sec_ts missing irq gpio in FDT, skipping\n");
		return false;
	}
	st.se_pa = se_pa;
	st.spi_cs = cs;
	st.spi_cpol = (nami_fdt_get_prop(node, "spi-cpol", NULL) != NULL);
	st.spi_cpha = (nami_fdt_get_prop(node, "spi-cpha", NULL) != NULL);
	st.pin_irq = irq_pin;
	st.pin_reset = (nami_fdt_get_gpio(node, "sec,reset_gpio", 0, NULL, &rst_pin, NULL) ||
	    nami_fdt_get_gpio(node, "reset-gpios", 0, NULL, &rst_pin, NULL)) ? rst_pin : ST_PIN_NONE;
	st.pin_switch = nami_fdt_get_gpio(node, "sec,switch_gpio", 0, NULL, &sw_pin, NULL) ?
	    sw_pin : ST_PIN_NONE;

	/* Optional AVDD RPMh regulator from avdd-supply phandle (kernel L13). */
	st.avdd_res = NULL;
	st.avdd_mv = 0;
	uint32_t avdd_ph = 0;
	if (nami_fdt_get_u32(node, "avdd-supply", &avdd_ph)) {
		nami_fdt_node_t regn = nami_fdt_find_phandle(avdd_ph);
		if (regn != NAMI_FDT_NODE_INVALID) {
			const char *rname = nami_fdt_get_string(regn, "qcom,resource-name");
			if (!rname) {
				nami_fdt_node_t rpar = nami_fdt_parent(regn);
				if (rpar != NAMI_FDT_NODE_INVALID) {
					rname = nami_fdt_get_string(rpar, "qcom,resource-name");
				}
			}
			if (!rname) {
				rname = nami_fdt_get_string(regn, "regulator-name");
			}
			uint32_t uv = 0;
			if (!nami_fdt_get_u32(regn, "regulator-max-microvolt", &uv)) {
				(void)nami_fdt_get_u32(regn, "regulator-min-microvolt", &uv);
			}
			if (rname && uv >= 1000000u) {
				st.avdd_res = rname;
				st.avdd_mv = uv / 1000u;
			}
		}
	}

	/* Panel dimensions: live boot_args.Video first, then FDT sec,max_coords. */
	st.panel_w = 0;
	st.panel_h = 0;
	struct PE_Video vid;
	bzero(&vid, sizeof(vid));
	(void)nami_kpi_pe_current_console(&vid);
	if (vid.v_width > 0 && vid.v_height > 0) {
		st.panel_w = (int)vid.v_width;
		st.panel_h = (int)vid.v_height;
	} else {
		uint32_t fw = 0, fh = 0;
		if (nami_fdt_get_u32_index(node, "sec,max_coords", 0, &fw) &&
		    nami_fdt_get_u32_index(node, "sec,max_coords", 1, &fh) && fw > 0 && fh > 0) {
			st.panel_w = (int)fw;
			st.panel_h = (int)fh;
		}
	}
	printf("SWEET SECTS: FDT bound se=%#llx cs=%u cpol=%d cpha=%d irq=gpio%u rst=%d sw=%d avdd=%s(%umV) panel=%dx%d\n",
	    (unsigned long long)st.se_pa, st.spi_cs, st.spi_cpol, st.spi_cpha, st.pin_irq,
	    st.pin_reset == ST_PIN_NONE ? -1 : (int)st.pin_reset,
	    st.pin_switch == ST_PIN_NONE ? -1 : (int)st.pin_switch,
	    st.avdd_res ? st.avdd_res : "none", st.avdd_mv, st.panel_w, st.panel_h);
	return true;
}

static void
st_wait(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&st_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static bool
st_irq_asserted(void)
{
	return nami_gpio_read(st.pin_irq) == 0;
}

/*
 * 0911: the attention line as an interrupt via vendor-neutral core/nami_bus.h GPIO IRQ.
 * The FDT-bound attention GPIO (level low) triggers our callback, which masks
 * the pin and wakes the thread to drain events before unmasking.
 */
static volatile bool st_irq_on;
static volatile uint32_t st_irqs;
static volatile uint64_t st_irq_t;      /* 0945: mach time of the last attention interrupt */

static void
st_irq(__unused void *arg)
{
	if (!st_irq_on) {
		return;
	}
	(void)nami_gpio_irq_set_mask(st.pin_irq, true); /* masked until the thread has read */
	st_irq_t = mach_absolute_time();
	st_irqs++;
	thread_wakeup(&st_sleep_chan);
}

/* Unmask the attention interrupt and sleep until it fires or ms pass. */
static void
st_irq_wait(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&st_sleep_chan, THREAD_UNINT, deadline);
	(void)nami_gpio_irq_set_mask(st.pin_irq, false); /* after assert_wait: no lost wakeup */
	thread_block(THREAD_CONTINUE_NULL);
}

static int
st_xfer(bool is_tx, uint8_t *buf, unsigned len)
{
	if (st.dead || !st.bus) {
		return EIO;
	}
	int err = nami_spi_xfer(st.bus, is_tx ? buf : NULL, is_tx ? NULL : buf, len, 0u);
	if (err && !nami_spi_ready(st.bus)) {
		st.dead = true;
	}
	return err;
}

static uint8_t
st_sum(const uint8_t *p, unsigned n)
{
	uint8_t s = 0;
	while (n--) {
		s += *p++;
	}
	return s;
}

/* sec_ts_write over SPI: header, register, data, checksum, zero-padded to 4. */
static int
st_write(uint8_t reg, const uint8_t *data, unsigned n)
{
	uint8_t buf[32] = {0};
	if (6u + n + 1u + 3u > sizeof(buf)) {
		return EINVAL;
	}
	buf[0] = SEC_SYNC;
	buf[1] = (uint8_t)((n + 1u) >> 8);
	buf[2] = (uint8_t)(n + 1u);
	buf[5] = reg;
	for (unsigned i = 0; i < n; ++i) {
		buf[6 + i] = data[i];
	}
	unsigned len = 6u + n;
	buf[len] = st_sum(buf, len);
	len = (len + 1u + 3u) & ~3u;
	int err = st_xfer(true, buf, len);
	delay(100);
	return err;
}

/* sec_ts_read_internal over SPI (len <= io_burstmax path), with its checks. */
static int
st_read(uint8_t reg, uint8_t *out, unsigned n)
{
	uint8_t hdr[8] = {SEC_SYNC, 0x00, 0x01, (uint8_t)(n >> 8), (uint8_t)n, reg, 0, 0};
	uint8_t rx[64];
	unsigned rlen = (SEC_RD_HDR + n + 1u + 3u) & ~3u;
	if (rlen > sizeof(rx)) {
		return EINVAL;
	}
	hdr[6] = st_sum(hdr, 6);
	for (unsigned attempt = 0; attempt < 3; ++attempt) {
		int err = st_xfer(true, hdr, sizeof(hdr));
		if (err) {
			return err;
		}
		delay(reg == SEC_READ_ALL_EVENT ? 500 : 100);     /* sec_ts_spi_delay */
		memset(rx, 0, sizeof(rx));
		err = st_xfer(false, rx, rlen);
		if (err) {
			return err;
		}
		if (rx[0] == SEC_SYNC && rx[5] == reg &&
		    st_sum(rx, SEC_RD_HDR + n) == rx[SEC_RD_HDR + n]) {
			memcpy(out, rx + SEC_RD_HDR, n);
			return 0;
		}
		if (st.log || attempt == 2) {
			printf("SWEET SECTS: read %#x bad frame %02x %02x %02x %02x %02x %02x %02x\n",
			    reg, rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6]);
		}
		delay(1000);
	}
	return EIO;
}

static void
st_log_event(const char *what, const uint8_t ev[8])
{
	printf("SWEET SECTS: %s %02x %02x %02x %02x %02x %02x %02x %02x\n", what,
	    ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7]);
}

/* sec_ts_wait_for_ready: an INFO or VENDOR_INFO status event carrying ack. */
static int
st_wait_ready(uint8_t ack, unsigned tries)
{
	uint8_t ev[8];
	for (unsigned i = 0; i < tries && !st.dead; ++i) {
		if (!st_read(SEC_READ_ONE_EVENT, ev, sizeof(ev)) && ev[0]) {
			st_log_event("boot", ev);
			unsigned stype = (ev[0] >> 2) & 0xfu;
			if ((stype == SEC_STYPE_INFO || stype == SEC_STYPE_VENDOR_INFO) && ev[1] == ack) {
				return 0;
			}
		}
		st_wait(20);
	}
	return ETIMEDOUT;
}

/*
 * 0945 part A: measurement (always on). Sample time = the attention
 * interrupt that started the drain (the drain start when polled). Per 5 s
 * window: events read, coordinate moves, moves of a finger beyond its first
 * in one drain (batched), dt between a finger's samples in consecutive
 * drains, dt > 20 ms where the finger moved >= 8 px (stalls), interrupt ->
 * sweet_hid_touch latency, interrupt -> thread running (wake), events and
 * time per drain.
 */
#define STX_IRQ_STAMP   0x1u
#define STX_READ_ALL    0x2u
#define STX_PROBE       0x4u
#define STX_PRIO        0x8u
#define ST_STAT_N       1024u
#define ST_GAP_US       20000u
#define ST_GAP_PX       8
static uint32_t st_x;
static struct {
	uint64_t t;             /* this drain's sample time */
	bool irq;               /* started by an interrupt */
	uint32_t seen;          /* fingers with a sample in this drain */
	uint32_t pend;          /* sectouchx & 1: moves held to the end of the drain */
	int px[ST_MAX], py[ST_MAX];
} std_;
static struct {
	uint64_t start;
	uint32_t events, moves, batched, gaps, drains, drain_ev_max, drain_us_max;
	uint64_t drain_ev_sum, dt_sum;
	uint32_t n_dt, n_lat, n_wake, n_rate;
	uint32_t dt[ST_STAT_N], lat[ST_STAT_N], wake[ST_STAT_N];
	uint64_t last_t[ST_MAX];
	int last_x[ST_MAX], last_y[ST_MAX];
} sts;

static uint32_t
st_us(uint64_t abs)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(abs, &ns);
	return ns / 1000u > 0xffffffffull ? 0xffffffffu : (uint32_t)(ns / 1000u);
}

static void
st_put(uint32_t *a, uint32_t *n, uint32_t v)
{
	if (*n < ST_STAT_N) {
		a[(*n)++] = v;
	}
}

static uint32_t
st_pct(uint32_t *a, uint32_t n, unsigned pct)
{
	if (n == 0) {
		return 0;
	}
	for (uint32_t i = 1; i < n; ++i) {      /* insertion sort, n <= 1024, once per 5 s */
		uint32_t v = a[i], j = i;
		while (j > 0 && a[j - 1] > v) {
			a[j] = a[j - 1];
			--j;
		}
		a[j] = v;
	}
	return a[(n - 1u) * pct / 100u];
}

#define ST_MS(v) (v) / 1000u, ((v) % 1000u) / 100u

static void
st_stat_report(uint64_t now)
{
	uint64_t win;
	if (!sts.start) {
		return;
	}
	nanoseconds_to_absolutetime(5ull * NSEC_PER_SEC, &win);
	if (now - sts.start < win) {
		return;
	}
	uint32_t d50 = st_pct(sts.dt, sts.n_dt, 50), d95 = st_pct(sts.dt, sts.n_dt, 95);
	uint32_t dmax = sts.n_dt ? sts.dt[sts.n_dt - 1] : 0;
	uint32_t l50 = st_pct(sts.lat, sts.n_lat, 50), l95 = st_pct(sts.lat, sts.n_lat, 95);
	uint32_t w50 = st_pct(sts.wake, sts.n_wake, 50), w95 = st_pct(sts.wake, sts.n_wake, 95);
	uint32_t rate = sts.dt_sum ? (uint32_t)((uint64_t)sts.n_rate * 1000000u / sts.dt_sum) : 0;
	uint32_t avg10 = sts.drains ? (uint32_t)(sts.drain_ev_sum * 10u / sts.drains) : 0;
	printf("SWEET SECTS: 5s: events %u (moves %u, batched %u) rate %u/s | dt p50/p95/max %u.%u/%u.%u/%u.%u ms"
	    " | gaps>20ms %u | irq->dispatch p50/p95 %u/%u us | wake p50/p95 %u/%u us"
	    " | per drain avg %u.%u max %u (%u us max) | x %#x\n",
	    sts.events, sts.moves, sts.batched, rate, ST_MS(d50), ST_MS(d95), ST_MS(dmax),
	    sts.gaps, l50, l95, w50, w95, avg10 / 10u, avg10 % 10u, sts.drain_ev_max,
	    sts.drain_us_max, st_x);
	sts.start = 0;
	sts.events = sts.moves = sts.batched = sts.gaps = sts.drains = 0;
	sts.drain_ev_max = sts.drain_us_max = 0;
	sts.drain_ev_sum = sts.dt_sum = 0;
	sts.n_dt = sts.n_lat = sts.n_wake = sts.n_rate = 0;
}

/* A coordinate sample of finger id (press or move) at panel x, y. */
static void
st_stat_move(unsigned id, int x, int y, bool press)
{
	uint32_t bit = 1u << id;
	sts.moves++;
	if (std_.seen & bit) {
		sts.batched++;          /* more than one sample of this finger in one drain */
	} else {
		std_.seen |= bit;
		if (!press && sts.last_t[id]) {
			uint32_t dt = st_us(std_.t - sts.last_t[id]);
			int d = (x > sts.last_x[id] ? x - sts.last_x[id] : sts.last_x[id] - x) +
			    (y > sts.last_y[id] ? y - sts.last_y[id] : sts.last_y[id] - y);
			st_put(sts.dt, &sts.n_dt, dt);
			if (dt < 100000u) {
				sts.dt_sum += dt;
				sts.n_rate++;
			}
			if (dt > ST_GAP_US && d >= ST_GAP_PX) {
				sts.gaps++;
			}
		}
		sts.last_t[id] = std_.t;
	}
	sts.last_x[id] = x;
	sts.last_y[id] = y;
}

/* To SweetHID; sectouchx & 1 stamps it with the sample (interrupt) time. */
static void
st_emit(unsigned id, int down, int x, int y)
{
	if (down && std_.irq) {
		st_put(sts.lat, &sts.n_lat, st_us(mach_absolute_time() - std_.t));
	}
	if (st_x & STX_IRQ_STAMP) {
		sweet_hid_touch_at((int)id, down, x, y, std_.t);
	} else {
		sweet_hid_touch((int)id, down, x, y);
	}
}

/* sectouchx & 1: the held moves, one per finger, at the end of a drain. */
static void
st_flush(void)
{
	for (unsigned id = 0; std_.pend && id < ST_MAX; ++id) {
		if (std_.pend & (1u << id)) {
			std_.pend &= ~(1u << id);
			st_emit(id, 1, std_.px[id], std_.py[id]);
		}
	}
}

static void
st_handle(const uint8_t ev[8])
{
	unsigned eid = ev[0] & 3u;
	if (st.log) {
		st_log_event("event", ev);
	}
	if (eid != SEC_EVT_COORD) {
		if (eid == SEC_EVT_STATUS && ((ev[0] >> 2) & 0xfu) && !st.log) {
			st_log_event("status", ev);
		}
		return;
	}
	/* struct sec_ts_event_coordinate (little-endian bitfields) */
	unsigned tid = (ev[0] >> 2) & 0xfu, action = ev[0] >> 6;
	int x = (ev[1] << 4) | (ev[3] >> 4);
	int y = (ev[2] << 4) | (ev[3] & 0x0f);
	unsigned ttype = ((ev[6] >> 6) << 2) | (ev[7] >> 6);
	if (tid == 0 || tid > ST_MAX) {
		return;
	}
	unsigned id = tid - 1u;
	/* IC coordinates -> panel pixels (panel_w/panel_h from boot_args.Video / FDT). */
	x = (st.max_x > 0 && st.panel_w > 0) ? x * st.panel_w / (st.max_x + 1) : x;
	y = (st.max_y > 0 && st.panel_h > 0) ? y * st.panel_h / (st.max_y + 1) : y;
	bool palm = ttype == SEC_TTYPE_PALM || ttype == SEC_TTYPE_GRIP;
	if ((action == SEC_ACT_PRESS || action == SEC_ACT_MOVE) && !palm) {
		bool press = !(st.active & (1u << id));
		st.active |= 1u << id;
		st.x[id] = x;
		st.y[id] = y;
		st_stat_move(id, x, y, press);
		if ((st_x & STX_IRQ_STAMP) && !press) {
			std_.pend |= 1u << id;  /* newest position wins; sent at the end of the drain */
			std_.px[id] = x;
			std_.py[id] = y;
		} else {
			st_emit(id, 1, x, y);
		}
	} else if (action == SEC_ACT_RELEASE || palm) {
		if (st.active & (1u << id)) {
			st.active &= ~(1u << id);
			if (std_.pend & (1u << id)) {
				std_.pend &= ~(1u << id);
				st_emit(id, 1, std_.px[id], std_.py[id]);
			}
			st_emit(id, 0, st.x[id], st.y[id]);
		}
		sts.last_t[id] = 0;
	}
}

static void
st_release_all(void)
{
	st_flush();
	for (unsigned id = 0; id < ST_MAX; ++id) {
		if (st.active & (1u << id)) {
			sweet_hid_touch((int)id, 0, st.x[id], st.y[id]);
		}
	}
	st.active = 0;
}

static void
st_thread(void *arg, wait_result_t result)
{
	unsigned delay_s = 20;
	(void)arg;
	(void)result;
	(void)PE_parse_boot_argn("sectouchdelay", &delay_s, sizeof(delay_s));
	printf("SWEET SECTS: starting in %u s\n", delay_s);
	st_wait(delay_s * 1000u);
	if (!st_probe_fdt()) {
		goto out;
	}
	if (!nami_gpio_pin_ready(st.pin_irq) ||
	    (st.pin_reset != ST_PIN_NONE && !nami_gpio_pin_ready(st.pin_reset)) ||
	    (st.pin_switch != ST_PIN_NONE && !nami_gpio_pin_ready(st.pin_switch))) {
		printf("SWEET SECTS: GPIO pins unavailable, skipping\n");
		goto out;
	}
	/* DT pinctrl default: reset out high, irq in, bus switch out low (AP). */
	if (st.pin_reset != ST_PIN_NONE) {
		(void)nami_gpio_config(st.pin_reset, NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_HIGH,
		    NAMI_GPIO_PULL_NONE, 2u, 0u);
	}
	(void)nami_gpio_config(st.pin_irq, NAMI_GPIO_DIR_IN, NAMI_GPIO_PULL_NONE, 2u, 0u);
	if (st.pin_switch != ST_PIN_NONE) {
		(void)nami_gpio_config(st.pin_switch, NAMI_GPIO_DIR_OUT | NAMI_GPIO_OUT_LOW,
		    NAMI_GPIO_PULL_NONE, 2u, 0u);
	}
	int err = 0;
	if (st.avdd_res && st.avdd_mv > 0) {
		err = nami_vreg_enable(st.avdd_res, st.avdd_mv);
		if (err) {
			printf("SWEET SECTS: %s (%umV) vote failed %d (continuing: ABL may have left it on)\n",
			    st.avdd_res, st.avdd_mv, err);
		}
	}
	st_wait(70);
	uint32_t spi_mode = (st.spi_cpol ? NAMI_SPI_CPOL : 0u) | (st.spi_cpha ? NAMI_SPI_CPHA : 0u);
	st.bus = nami_spi_open_by_fdt_pa(st.se_pa, st.spi_cs, 0u, spi_mode);
	if (!st.bus) {
		printf("SWEET SECTS: SPI open @%#llx failed\n", (unsigned long long)st.se_pa);
		goto out;
	}
	size_t max_bytes = nami_spi_max_xfer_bytes(st.bus);
	st.fifo_words = max_bytes >= 4u ? (unsigned)(max_bytes / 4u) : 16u;
	st_wait(10);
	/* sec_ts_probe: wait for BOOT_COMPLETE; if ABL already took it, soft reset. */
	err = st_wait_ready(SEC_ACK_BOOT_COMPLETE, 15);
	if (err && !st.dead) {
		err = st_write(SEC_CMD_SW_RESET, NULL, 0);
		printf("SWEET SECTS: no boot event; SW_RESET err=%d\n", err);
		st_wait(30);
		err = st_wait_ready(SEC_ACK_BOOT_COMPLETE, 100);
	}
	printf("SWEET SECTS: ready err=%d irq-pin=%d\n", err, nami_gpio_read(st.pin_irq));
	uint8_t id[3] = {0}, info[11] = {0}, boot = 0, status[4] = {0};
	int ierr = st_read(SEC_READ_ID, id, sizeof(id));
	printf("SWEET SECTS: id err=%d %02x %02x %02x\n", ierr, id[0], id[1], id[2]);
	if (ierr || st.dead) {
		goto out;
	}
	if (!st_read(SEC_READ_PANEL_INFO, info, sizeof(info))) {
		st.max_x = ((info[0] << 8) | info[1]) - 1;
		st.max_y = ((info[2] << 8) | info[3]) - 1;
		if (st.panel_w <= 0 || st.panel_h <= 0) {
			st.panel_w = st.max_x + 1;
			st.panel_h = st.max_y + 1;
		}
	}
	(void)st_read(SEC_READ_BOOT_STATUS, &boot, 1);
	(void)st_read(SEC_READ_TS_STATUS, status, sizeof(status));
	printf("SWEET SECTS: res %dx%d tx %u rx %u boot %#x status %02x %02x %02x %02x\n",
	    st.max_x + 1, st.max_y + 1, info[8], info[9], boot, status[0], status[1],
	    status[2], status[3]);
	if (boot != SEC_STATUS_APP_MODE) {
		printf("SWEET SECTS: IC not in app mode (firmware needs Linux's updater); stopping\n");
		goto out;
	}
	(void)st_write(SEC_CMD_CLEAR_EVENTS, NULL, 0);
	const uint8_t func[2] = {SEC_SETFUNC_DEFAULT & 0xffu, SEC_SETFUNC_DEFAULT >> 8};
	err = st_write(SEC_CMD_SET_TOUCHFUNC, func, sizeof(func));
	if (!err) {
		err = st_write(SEC_CMD_SENSE_ON, NULL, 0);
	}
	if (err) {
		printf("SWEET SECTS: sense on err=%d\n", err);
		goto out;
	}
	if (st_x & STX_PROBE) {
		uint8_t fn[2] = {0}, rr[1] = {0};
		int e1 = st_read(SEC_CMD_SET_TOUCHFUNC, fn, sizeof(fn));
		int e2 = st_read(SEC_CMD_SET_REPORT_RATE, rr, sizeof(rr));
		printf("SWEET SECTS: probe touchfunction err=%d %02x %02x report-rate err=%d %02x\n",
		    e1, fn[0], fn[1], e2, rr[0]);
	}
	unsigned all_max = (st.fifo_words * 4u - SEC_RD_HDR - 1u) / 8u;
	if (all_max > 7u) {
		all_max = 7u;           /* st_read's 64-byte frame */
	}
	int irq = 1;
	(void)PE_parse_boot_argn("sectouchirq", &irq, sizeof(irq));
	if (irq) {
		if (nami_gpio_irq_attach(st.pin_irq,
		    NAMI_GPIO_IRQ_LEVEL_LOW | NAMI_GPIO_IRQ_START_MASKED, st_irq, NULL) == 0) {
			st_irq_on = true;
		} else {
			printf("SWEET SECTS: GPIO IRQ unavailable, polling every 8 ms\n");
		}
	}
	if (st_irq_on) {
		printf("SWEET SECTS: sense on; interrupt (gpio%u)\n", st.pin_irq);
	} else {
		printf("SWEET SECTS: sense on; polling every 8 ms\n");
	}
	unsigned errors = 0, events = 0, ticks = 0, missed = 0;
	uint32_t seen = 0;
	while (!st.dead) {
		uint8_t ev[8];
		/* The IRQ line (level low) says events are queued; when polling also
		 * read every ~100 ms in case the line does not work as assumed. */
		bool poll = st_irq_on || (++ticks % 12u) == 0;
		uint64_t t0 = mach_absolute_time(), irq_t = st_irq_t;
		std_.irq = st_irq_on && st_irqs != seen && irq_t && irq_t <= t0;
		std_.t = std_.irq ? irq_t : t0;
		std_.seen = 0;
		unsigned drained = 0;
		for (unsigned n = 0; n < 32 && (poll || st_irq_asserted()) && !st.dead; ++n) {
			poll = false;
			if (st_read(SEC_READ_ONE_EVENT, ev, sizeof(ev))) {
				if ((errors++ % 100u) == 0) {
					printf("SWEET SECTS: read error (%u)\n", errors);
				}
				break;
			}
			if (ev[0] == 0) {
				break;  /* event buffer empty */
			}
			if (events++ < 32 && !st.log) {
				st_log_event("first", ev);
			}
			if (!sts.start) {
				sts.start = t0;
			}
			if (drained++ == 0 && std_.irq) {
				st_put(sts.wake, &sts.n_wake, st_us(t0 - irq_t));
			}
			sts.events++;
			st_handle(ev);
			/* sectouchx & 2: the rest of the queue in one transfer (sec_ts_read_event). */
			unsigned left = ev[7] & 0x3fu;
			if ((st_x & STX_READ_ALL) && left >= 3u && all_max >= 3u) {
				uint8_t all[7 * 8];
				unsigned k = left < all_max ? left : all_max;
				if (st_read(SEC_READ_ALL_EVENT, all, k * 8u) == 0) {
					for (unsigned i = 0; i < k && all[i * 8u]; ++i) {
						sts.events++;
						drained++;
						st_handle(&all[i * 8u]);
					}
				}
			}
		}
		st_flush();
		if (drained) {
			uint32_t us = st_us(mach_absolute_time() - t0);
			sts.drains++;
			sts.drain_ev_sum += drained;
			sts.drain_ev_max = drained > sts.drain_ev_max ? drained : sts.drain_ev_max;
			sts.drain_us_max = us > sts.drain_us_max ? us : sts.drain_us_max;
		}
		st_stat_report(mach_absolute_time());
		if (!st_irq_on) {
			st_wait(8);
			continue;
		}
		seen = st_irqs;
		st_irq_wait(500);
		/* Timed out with the line low and no interrupt: it is not reaching us. */
		if (st_irq_on && st_irqs == seen && st_irq_asserted() && ++missed >= 3) {
			(void)nami_gpio_irq_set_mask(st.pin_irq, true);
			st_irq_on = false;
			printf("SWEET SECTS: attention low but no interrupt (%u taken): polling every 8 ms\n", st_irqs);
		}
		if (st_irqs != seen) {
			missed = 0;
		}
	}
	if (st_irq_on) {
		(void)nami_gpio_irq_set_mask(st.pin_irq, true);
		(void)nami_gpio_irq_detach(st.pin_irq);
	}
	st_release_all();
out:
	printf("SWEET SECTS: thread exits\n");
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
sweet_sects_init(void)
{
	int enabled = 0;
	thread_t thread;
	if (st.started) {
		return;
	}
	st.started = true;
	(void)PE_parse_boot_argn("sectouch", &enabled, sizeof(enabled));
	(void)PE_parse_boot_argn("sectouchlog", &st.log, sizeof(st.log));
	(void)PE_parse_boot_argn("sectouchx", &st_x, sizeof(st_x));
	if (!enabled) {
		printf("SWEET SECTS: disabled (sectouch=1 enables the redfin sec_ts driver)\n");
		return;
	}
	printf("SWEET SECTS: sectouchx %#x\n", st_x);
	kern_return_t kr = (st_x & STX_PRIO) ?
	    nami_kpi_kernel_thread_start_priority(st_thread, NULL, 92, &thread) :
	    kernel_thread_start(st_thread, NULL, &thread);
	if (kr == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("SWEET SECTS: kernel_thread_start failed %d\n", kr);
	}
}

#include "nami_startup.h"
NAMI_STARTUP_ENTRY(60, "sects", sweet_sects_init);
#endif /* ARM64_BOARD_CONFIG_NAMI */
