/*
 * nami_camera.c — Vendor-neutral NamiOS camera core interconnect (SYS-25).
 *
 * Owns:
 *   - Camera backend registration (nami_camera_register_ops) and optional
 *     ISP post-processor registration (nami_camera_register_isp)
 *   - /dev/redwood-camera char device, wire-frame serialization (RWFRAME1),
 *     wire-command validation/dispatch, and D-cache invalidation on frame copy
 *   - Core read-only status sysctls (nami.cam.driver, nami.cam.sensors)
 *   - Bring-up poke 'c' dispatch (when CONFIG_NAMI_BRINGUP_DEBUG is enabled)
 *   - Fail-closed ENODEV + log-once behavior when no camera driver is present
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Zero vendor hardware, register, or sensor assumptions live in this file.
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/sysctl.h>
#include <miscfs/devfs/devfs.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include "nami_sysctl.h"
#include "nami_startup.h"
#if CONFIG_NAMI_BRINGUP_DEBUG
#include "nami_poke.h"
#endif
#define NAMI_CAM_LOG(fmt, ...) printf(fmt, ##__VA_ARGS__)
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#define NAMI_CAM_LOG(fmt, ...) ((void)0)
#endif

#include "nami_camera.h"

/* --------------------------------------------------------------------------
 * Atomic backend slot storage (lock-free acquire reads for hot paths)
 * -------------------------------------------------------------------------- */

#define NAMI_CAM_REG_SLOTS 4u

struct nami_camera_binding {
	const struct nami_camera_ops *ops;
	void *ctx;
};

struct nami_camera_isp_binding {
	const struct nami_camera_isp_ops *ops;
	void *ctx;
};

static struct nami_camera_binding     cam_slots[NAMI_CAM_REG_SLOTS];
static uint32_t                       cam_slot_next;
static struct nami_camera_binding    *cam_cur;

static struct nami_camera_isp_binding isp_slots[NAMI_CAM_REG_SLOTS];
static uint32_t                       isp_slot_next;
static struct nami_camera_isp_binding *isp_cur;
static const struct nami_torch_ops   *torch_cur;

static uint32_t cam_nodrv_logged;
static uint32_t cam_nodrv_log_total;
static uint32_t cam_dev_created;

#ifdef KERNEL
static LCK_GRP_DECLARE(nami_cam_grp, "nami_camera");
static LCK_MTX_DECLARE(nami_cam_reg_lock, &nami_cam_grp);
static void nami_camera_dev_create_locked(void);
#endif

static inline const struct nami_camera_binding *
cam_load_binding(void)
{
	return __atomic_load_n(&cam_cur, __ATOMIC_ACQUIRE);
}

static inline const struct nami_camera_isp_binding *
isp_load_binding(void)
{
	return __atomic_load_n(&isp_cur, __ATOMIC_ACQUIRE);
}

static void
cam_log_nodrv_once(void)
{
	if (__atomic_exchange_n(&cam_nodrv_logged, 1u, __ATOMIC_ACQ_REL) == 0u) {
		__atomic_add_fetch(&cam_nodrv_log_total, 1u, __ATOMIC_RELAXED);
		NAMI_CAM_LOG("NAMI CAM: no camera driver registered\n");
	}
}

/* --------------------------------------------------------------------------
 * Registration API
 * -------------------------------------------------------------------------- */

int
nami_camera_register_ops(const struct nami_camera_ops *ops, void *ctx)
{
	if (!NAMI_ABI_CHECK("nami_camera_ops", ops, NAMI_CAMERA_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->name == NULL || ops->name[0] == '\0') {
		return EINVAL;
	}
#ifdef KERNEL
	lck_mtx_lock(&nami_cam_reg_lock);
#endif
	uint32_t idx = cam_slot_next % NAMI_CAM_REG_SLOTS;
	cam_slot_next++;
	cam_slots[idx].ops = ops;
	cam_slots[idx].ctx = ctx;
	__atomic_store_n(&cam_cur, &cam_slots[idx], __ATOMIC_RELEASE);
	__atomic_store_n(&cam_nodrv_logged, 0u, __ATOMIC_RELEASE);
#ifdef KERNEL
	if ((ops->flags & NAMI_CAM_OPS_F_NO_DEV) == 0u) {
		nami_camera_dev_create_locked();
	}
	lck_mtx_unlock(&nami_cam_reg_lock);
#endif
	return 0;
}

void
nami_camera_unregister_ops(const struct nami_camera_ops *ops)
{
#ifdef KERNEL
	lck_mtx_lock(&nami_cam_reg_lock);
#endif
	struct nami_camera_binding *cur = __atomic_load_n(&cam_cur, __ATOMIC_ACQUIRE);
	if (cur != NULL && (ops == NULL || cur->ops == ops)) {
		__atomic_store_n(&cam_cur, (struct nami_camera_binding *)NULL, __ATOMIC_RELEASE);
	}
#ifdef KERNEL
	lck_mtx_unlock(&nami_cam_reg_lock);
#endif
}

bool
nami_camera_is_registered(void)
{
	return cam_load_binding() != NULL;
}

const char *
nami_camera_driver_name(void)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL || b->ops->name == NULL || b->ops->name[0] == '\0') {
		return "none";
	}
	return b->ops->name;
}

int
nami_camera_register_isp(const struct nami_camera_isp_ops *ops, void *ctx)
{
	if (!NAMI_ABI_CHECK("nami_camera_isp_ops", ops, NAMI_CAMERA_ISP_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	if (ops->name == NULL || ops->name[0] == '\0') {
		return EINVAL;
	}
#ifdef KERNEL
	lck_mtx_lock(&nami_cam_reg_lock);
#endif
	uint32_t idx = isp_slot_next % NAMI_CAM_REG_SLOTS;
	isp_slot_next++;
	isp_slots[idx].ops = ops;
	isp_slots[idx].ctx = ctx;
	__atomic_store_n(&isp_cur, &isp_slots[idx], __ATOMIC_RELEASE);
#ifdef KERNEL
	lck_mtx_unlock(&nami_cam_reg_lock);
#endif
	return 0;
}

void
nami_camera_unregister_isp(const struct nami_camera_isp_ops *ops)
{
#ifdef KERNEL
	lck_mtx_lock(&nami_cam_reg_lock);
#endif
	struct nami_camera_isp_binding *cur = __atomic_load_n(&isp_cur, __ATOMIC_ACQUIRE);
	if (cur != NULL && (ops == NULL || cur->ops == ops)) {
		__atomic_store_n(&isp_cur, (struct nami_camera_isp_binding *)NULL, __ATOMIC_RELEASE);
	}
#ifdef KERNEL
	lck_mtx_unlock(&nami_cam_reg_lock);
#endif
}

const char *
nami_camera_isp_name(void)
{
	const struct nami_camera_isp_binding *b = isp_load_binding();
	if (b == NULL || b->ops == NULL || b->ops->name == NULL || b->ops->name[0] == '\0') {
		return "none";
	}
	return b->ops->name;
}

int
nami_torch_register(const struct nami_torch_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_torch_ops", ops, NAMI_TORCH_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	__atomic_store_n(&torch_cur, ops, __ATOMIC_RELEASE);
	return 0;
}

int
nami_torch_flash(unsigned ma, unsigned *ms, bool pre)
{
	const struct nami_torch_ops *ops = __atomic_load_n(&torch_cur, __ATOMIC_ACQUIRE);
	if (ops == NULL || ops->flash == NULL) {
		if (ms != NULL) {
			*ms = 0;
		}
		return ENODEV;
	}
	return ops->flash(ma, ms, pre);
}

void
nami_torch_flash_off(void)
{
	const struct nami_torch_ops *ops = __atomic_load_n(&torch_cur, __ATOMIC_ACQUIRE);
	if (ops != NULL && ops->flash_off != NULL) {
		ops->flash_off();
	}
}

/* --------------------------------------------------------------------------
 * Camera backend dispatch (fail-closed ENODEV when unattached)
 * -------------------------------------------------------------------------- */

int
nami_camera_enumerate(struct nami_camera_sensor_info *out, uint32_t max_count, uint32_t *count_out)
{
	if (count_out != NULL) {
		*count_out = 0;
	}
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (b->ops->enumerate == NULL) {
		return ENOTSUP;
	}
	return b->ops->enumerate(b->ctx, out, max_count, count_out);
}

int
nami_camera_open(void)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (b->ops->open == NULL) {
		return 0;
	}
	return b->ops->open(b->ctx);
}

int
nami_camera_close(void)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (b->ops->close == NULL) {
		return 0;
	}
	return b->ops->close(b->ctx);
}

int
nami_camera_start_stream(const struct nami_camera_stream_cfg *cfg)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (b->ops->start_stream == NULL) {
		return ENOTSUP;
	}
	return b->ops->start_stream(b->ctx, cfg);
}

int
nami_camera_stop_stream(void)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (b->ops->stop_stream == NULL) {
		return ENOTSUP;
	}
	return b->ops->stop_stream(b->ctx);
}

int
nami_camera_enqueue_surface(const struct nami_camera_surface *surf)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (surf == NULL) {
		return EINVAL;
	}
	if (b->ops->enqueue_surface == NULL) {
		return ENOTSUP;
	}
	return b->ops->enqueue_surface(b->ctx, surf);
}

int
nami_camera_dequeue_frame(struct nami_camera_frame *frame_out, uint32_t timeout_ms)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (frame_out == NULL) {
		return EINVAL;
	}
	if (b->ops->dequeue_frame == NULL) {
		return ENOTSUP;
	}
	return b->ops->dequeue_frame(b->ctx, frame_out, timeout_ms);
}

void
nami_camera_release_frame(uint64_t cookie)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL || b->ops->release_frame == NULL) {
		return;
	}
	b->ops->release_frame(b->ctx, cookie);
}

int
nami_camera_set_control(const struct nami_camera_control *ctrl)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (ctrl == NULL) {
		return EINVAL;
	}
	if (b->ops->set_control == NULL) {
		return ENOTSUP;
	}
	return b->ops->set_control(b->ctx, ctrl);
}

int
nami_camera_flash_strobe(uint32_t ma, uint32_t frames, bool pre)
{
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (b->ops->flash_strobe == NULL) {
		return ENOTSUP;
	}
	return b->ops->flash_strobe(b->ctx, ma, frames, pre);
}

int
nami_camera_debug_cmd(uint32_t what, uint64_t a, uint64_t b, uint64_t c)
{
	const struct nami_camera_binding *bind = cam_load_binding();
	if (bind == NULL || bind->ops == NULL) {
		cam_log_nodrv_once();
		return ENODEV;
	}
	if (bind->ops->debug_cmd == NULL) {
		return ENOTSUP;
	}
	return bind->ops->debug_cmd(bind->ctx, what, a, b, c);
}

/* --------------------------------------------------------------------------
 * ISP post-processor dispatch (fail-closed when unattached)
 * -------------------------------------------------------------------------- */

int
nami_camera_isp_pipe_enabled(void)
{
	const struct nami_camera_isp_binding *b = isp_load_binding();
	if (b == NULL || b->ops == NULL || b->ops->pipe_enabled == NULL) {
		return 0;
	}
	return b->ops->pipe_enabled(b->ctx);
}

int
nami_camera_isp_pipe_process(uint64_t in_pa, uint32_t width, uint32_t height,
    uint32_t stride, uint32_t uv_off, uint32_t gain_q8,
    uint8_t **out_kva, uint32_t *out_bytes)
{
	const struct nami_camera_isp_binding *b = isp_load_binding();
	if (b == NULL || b->ops == NULL) {
		return ENODEV;
	}
	if (b->ops->pipe_process == NULL) {
		return ENOTSUP;
	}
	return b->ops->pipe_process(b->ctx, in_pa, width, height, stride, uv_off, gain_q8,
	    out_kva, out_bytes);
}

void
nami_camera_isp_pipe_release(void)
{
	const struct nami_camera_isp_binding *b = isp_load_binding();
	if (b != NULL && b->ops != NULL && b->ops->pipe_release != NULL) {
		b->ops->pipe_release(b->ctx);
	}
}

void
nami_camera_isp_pipe_stop(void)
{
	const struct nami_camera_isp_binding *b = isp_load_binding();
	if (b != NULL && b->ops != NULL && b->ops->pipe_stop != NULL) {
		b->ops->pipe_stop(b->ctx);
	}
}

int
nami_camera_isp_status(char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return EINVAL;
	}
	const struct nami_camera_isp_binding *b = isp_load_binding();
	if (b == NULL || b->ops == NULL) {
		snprintf(buf, len, "none");
		return ENODEV;
	}
	if (b->ops->get_status == NULL) {
		snprintf(buf, len, "driver=%s", b->ops->name);
		return 0;
	}
	return b->ops->get_status(b->ctx, buf, len);
}

/* --------------------------------------------------------------------------
 * Wire-protocol packing & command dispatch (shared by kernel cdev & tests)
 * -------------------------------------------------------------------------- */

void
nami_camera_pack_wire_frame(const struct nami_camera_frame_meta *m,
    struct nami_camera_wire_frame *f)
{
	if (m == NULL || f == NULL) {
		return;
	}
	memset(f, 0, sizeof(*f));
	memcpy(f->magic, NAMI_CAM_FRAME_MAGIC, 8);
	f->header_bytes = (uint32_t)sizeof(*f) +
	    (m->format == NAMI_CAM_FMT_NV12 ? (uint32_t)sizeof(struct nami_camera_wire_nv12) : 0u);
	f->width = m->width;
	f->height = m->height;
	f->stride = m->stride;
	f->format = m->format;
	f->bayer = m->bayer;
	f->black = m->black;
	f->sequence = m->sequence;
	f->time = m->timestamp;
	f->exposure_lines = m->exposure_lines;
	f->line_ns = m->line_ns;
	f->gain = m->gain;
	f->gain_unity = m->gain_unity;
	f->gain_max = m->gain_max;
	f->frame_lines = m->frame_lines;
	f->frame_lines_min = m->frame_lines_min;
	f->frame_lines_max = m->frame_lines_max;
	f->margin = m->margin;
	f->sensor = m->sensor_id;
	f->focus = m->focus;
	f->reserved[0] = m->flags & ~NAMI_CAM_FLAG_SHADED;
	f->reserved[1] = (uint32_t)m->sof_timestamp;
	f->reserved[2] = (uint32_t)(m->sof_timestamp >> 32);
	f->reserved[3] = m->dgain_max ? ((m->dgain_max << 16) | m->dgain_unity) : 0u;
	f->reserved[4] = m->fps_milli;
}

/* The part of the header that follows it for NV12 frames; false (nothing to send) for every other format. */
bool
nami_camera_pack_wire_nv12(const struct nami_camera_frame_meta *m, struct nami_camera_wire_nv12 *n)
{
	if (m == NULL || n == NULL || m->format != NAMI_CAM_FMT_NV12) {
		return false;
	}
	memset(n, 0, sizeof(*n));
	n->plane1_offset = m->uv_offset;
	n->plane1_stride = m->uv_stride;
	n->wb_r = m->wb_r;
	n->wb_g = m->wb_g;
	n->wb_b = m->wb_b;
	n->isp = 1u | ((m->flags & NAMI_CAM_FLAG_SHADED) ? 2u : 0u);
	return true;
}

/* COLOUR: the sizes are checked here, so a backend gets whole tables only */
static int
cam_dispatch_colour(const struct nami_camera_wire_cmd *c, const void *data, uint32_t bytes)
{
	struct nami_camera_control ctrl;
	uint32_t want;

	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.id = NAMI_CAM_CTRL_COLOUR;
	ctrl.u.colour.table = c->a;
	switch (c->a) {
	case NAMI_CAM_COLOUR_MATRIX:
		want = 9u * (uint32_t)sizeof(int32_t);
		break;
	case NAMI_CAM_COLOUR_GAMMA:
		want = NAMI_CAM_GAMMA_KNOTS * (uint32_t)sizeof(uint16_t);
		break;
	case NAMI_CAM_COLOUR_SHADING:
		want = 4u * (uint32_t)sizeof(uint16_t) + NAMI_CAM_SHADING_BYTES;
		break;
	default:
		return EINVAL;
	}
	if (c->bytes != 0u) {
		if (c->bytes != want || bytes < want || data == NULL) {
			return EINVAL;
		}
		ctrl.u.colour.values = data;
		if (c->a == NAMI_CAM_COLOUR_SHADING) {
			const uint16_t *head = (const uint16_t *)data;
			if (head[0] != NAMI_CAM_SHADING_W || head[1] != NAMI_CAM_SHADING_H || head[2] != 4u || head[3] != 12u) {
				return EINVAL;
			}
			ctrl.u.colour.values = head + 4;
		}
	}
	return nami_camera_set_control(&ctrl);
}

int
nami_camera_dispatch_wire_cmd(const struct nami_camera_wire_cmd *c)
{
	return nami_camera_dispatch_wire_cmd_data(c, NULL, 0u);
}

/* `data`: the `bytes` that came after the command (4-byte aligned), at most what c->bytes says */
int
nami_camera_dispatch_wire_cmd_data(const struct nami_camera_wire_cmd *c, const void *data, uint32_t bytes)
{
	if (c == NULL) {
		return EINVAL;
	}
	if (!nami_camera_is_registered()) {
		cam_log_nodrv_once();
		return ENODEV;
	}

	struct nami_camera_control ctrl;
	memset(&ctrl, 0, sizeof(ctrl));

	switch (c->command) {
	case NAMI_CAM_CMD_EXPOSURE:
		if (data != NULL && c->bytes >= 12u && bytes >= 12u) {
			const uint32_t *wb = (const uint32_t *)data;
			ctrl.id = NAMI_CAM_CTRL_WHITE_BALANCE;
			ctrl.u.white_balance.r = wb[0];
			ctrl.u.white_balance.g = wb[1];
			ctrl.u.white_balance.b = wb[2];
			int err = nami_camera_set_control(&ctrl);
			if (c->a == 0u) {
				return err;     /* the white balance alone */
			}
			memset(&ctrl, 0, sizeof(ctrl)); /* a backend without a pixel path still takes the exposure */
		}
		ctrl.id = NAMI_CAM_CTRL_EXPOSURE;
		ctrl.u.exposure.lines = c->a;
		ctrl.u.exposure.gain = c->b;
		ctrl.u.exposure.frame_lines = c->c;
		ctrl.u.exposure.dgain = c->d;
		return nami_camera_set_control(&ctrl);

	case NAMI_CAM_CMD_FOCUS:
		if (c->b > NAMI_CAM_FOCUS_PARK) {
			return EINVAL;
		}
		ctrl.id = NAMI_CAM_CTRL_FOCUS;
		ctrl.u.focus.pos = c->a;
		ctrl.u.focus.mode = c->b;
		return nami_camera_set_control(&ctrl);

	case NAMI_CAM_CMD_SENSOR:
		if (c->c > NAMI_CAM_CLASS_VIDEO60) {
			return EINVAL;
		}
		ctrl.id = NAMI_CAM_CTRL_SENSOR_MODE;
		ctrl.u.sensor_mode.sensor_id = c->a;
		ctrl.u.sensor_mode.mode = c->b;
		ctrl.u.sensor_mode.mode_class = c->c;
		return nami_camera_set_control(&ctrl);

	case NAMI_CAM_CMD_FLASH: {
		if (c->c > 1u) {
			return EINVAL;
		}
		uint32_t frames = c->b == 0u ? 1u :
		    (c->b > NAMI_CAM_FLASH_FRAMES_MAX ? NAMI_CAM_FLASH_FRAMES_MAX : c->b);
		return nami_camera_flash_strobe(c->a, frames, c->c == 1u);
	}

	case NAMI_CAM_CMD_FORMAT:
		if (c->a != NAMI_CAM_FMT_RAW10 && c->a != NAMI_CAM_FMT_NV12) {
			return EINVAL;
		}
		ctrl.id = NAMI_CAM_CTRL_FORMAT;
		ctrl.u.format.format = c->a;
		ctrl.u.format.modes = c->b != 0u ? c->b : 0xffffffffu;
		return nami_camera_set_control(&ctrl);

	case NAMI_CAM_CMD_COLOUR:
		return cam_dispatch_colour(c, data, bytes);

	case NAMI_CAM_CMD_KEEP:
		return ENOTSUP;

	default:
		return EINVAL;
	}
}

/* --------------------------------------------------------------------------
 * Diagnostic formatting (used by core sysctls and host unit tests)
 * -------------------------------------------------------------------------- */

static const char *
cam_facing_str(uint32_t facing)
{
	switch (facing) {
	case NAMI_CAM_FACING_BACK:  return "back";
	case NAMI_CAM_FACING_FRONT: return "front";
	case NAMI_CAM_FACING_EXT:   return "ext";
	default:                    return "unknown";
	}
}

void
nami_camera_format_driver(char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	uint32_t nsensors = 0;
	const struct nami_camera_binding *b = cam_load_binding();
	if (b != NULL && b->ops != NULL && b->ops->enumerate != NULL) {
		struct nami_camera_sensor_info tmp[NAMI_CAM_MAX_SENSORS];
		if (b->ops->enumerate(b->ctx, tmp, NAMI_CAM_MAX_SENSORS, &nsensors) != 0) {
			nsensors = 0;
		}
	}
	snprintf(buf, len, "driver=%s isp=%s dev=%u sensors=%u",
	    nami_camera_driver_name(), nami_camera_isp_name(),
	    __atomic_load_n(&cam_dev_created, __ATOMIC_ACQUIRE), nsensors);
}

void
nami_camera_format_sensors(char *buf, size_t len)
{
	if (buf == NULL || len == 0) {
		return;
	}
	const struct nami_camera_binding *b = cam_load_binding();
	if (b == NULL || b->ops == NULL || b->ops->enumerate == NULL) {
		snprintf(buf, len, "none");
		return;
	}
	struct nami_camera_sensor_info list[NAMI_CAM_MAX_SENSORS];
	uint32_t count = 0;
	if (b->ops->enumerate(b->ctx, list, NAMI_CAM_MAX_SENSORS, &count) != 0 || count == 0) {
		snprintf(buf, len, "none");
		return;
	}
	if (count > NAMI_CAM_MAX_SENSORS) {
		count = NAMI_CAM_MAX_SENSORS;
	}
	size_t off = 0;
	buf[0] = '\0';
	for (uint32_t i = 0; i < count && off + 1 < len; i++) {
		int n = snprintf(buf + off, len - off, "%s%u:%s:%s %ux%u@%u",
		    i > 0 ? "; " : "",
		    list[i].id, cam_facing_str(list[i].facing),
		    list[i].name[0] ? list[i].name : "sensor",
		    list[i].max_width, list[i].max_height,
		    list[i].max_fps_milli / 1000u);
		if (n < 0) {
			break;
		}
		if ((size_t)n >= len - off) {
			off = len - 1;
			break;
		}
		off += (size_t)n;
	}
}

/* --------------------------------------------------------------------------
 * Kernel /dev/redwood-camera char device, sysctls, and poke 'c' hook
 * -------------------------------------------------------------------------- */

#ifdef KERNEL

static int
nami_camdev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return nami_camera_open();
}

static int
nami_camdev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	int err = nami_camera_close();
	/* Ignore ENODEV on close if a driver detached while open. */
	return err == ENODEV ? 0 : err;
}

static int
nami_camdev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct nami_camera_frame frame;
	memset(&frame, 0, sizeof(frame));
	int error = nami_camera_dequeue_frame(&frame, NAMI_CAM_READ_WAIT_MS_DEFAULT);
	if (error != 0) {
		return error;
	}

	struct nami_camera_wire_frame wire;
	nami_camera_pack_wire_frame(&frame.meta, &wire);

	struct nami_camera_wire_nv12 nv12;
	bool has_nv12 = nami_camera_pack_wire_nv12(&frame.meta, &nv12);

	error = uiomove((caddr_t)&wire, (int)MIN(sizeof(wire), (size_t)uio_resid(uio)), uio);
	if (error == 0 && has_nv12 && uio_resid(uio) > 0) {
		error = uiomove((caddr_t)&nv12, (int)MIN(sizeof(nv12), (size_t)uio_resid(uio)), uio);
	}
	if (error == 0 && uio_resid(uio) > 0 && frame.data != NULL && frame.data_bytes > 0) {
		uint32_t n = (uint32_t)MIN((uint64_t)frame.data_bytes, (uint64_t)uio_resid(uio));
		vm_offset_t at = (vm_offset_t)(uintptr_t)frame.data;
		uint64_t t0 = mach_absolute_time(), t1 = t0, t2, ns1 = 0, ns2 = 0;

		if (frame.needs_cache_inv) {
			for (vm_offset_t line = at & ~63ul; line < at + n; line += 64) {
				__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
			}
			__asm__ volatile ("dsb sy" ::: "memory");
			t1 = mach_absolute_time();
		}
		error = uiomove((caddr_t)at, (int)n, uio);
		t2 = mach_absolute_time();
		if (wire.sequence <= 3 || wire.sequence % 300 == 0) {
			absolutetime_to_nanoseconds(t1 - t0, &ns1);
			absolutetime_to_nanoseconds(t2 - t1, &ns2);
			printf("SWEET CAM: /dev/redwood-camera: frame %llu read: %u bytes, caches %llu us, copy %llu us\n",
			    (unsigned long long)wire.sequence, n,
			    (unsigned long long)(ns1 / 1000), (unsigned long long)(ns2 / 1000));
		}
	}

	nami_camera_release_frame(frame.cookie);
	return error;
}

static int
nami_camdev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct nami_camera_wire_cmd c;
	uint32_t data[(NAMI_CAM_CMD_DATA_MAX + 3u) / 4u];       /* 1776 bytes: the shading table */
	uint32_t bytes = 0;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(c) ||
	    (error = uiomove((caddr_t)&c, (int)sizeof(c), uio)) != 0) {
		return EINVAL;
	}
	if (c.bytes != 0u && uio_resid(uio) > 0) {
		bytes = MIN(c.bytes, (uint32_t)MIN((user_ssize_t)sizeof(data), uio_resid(uio)));
		if (uiomove((caddr_t)data, (int)bytes, uio) != 0) {
			return EINVAL;
		}
	}
	return nami_camera_dispatch_wire_cmd_data(&c, bytes != 0u ? data : NULL, bytes);
}

static const struct cdevsw nami_camdev_cdevsw = {
	.d_open       = nami_camdev_open,
	.d_close      = nami_camdev_close,
	.d_read       = nami_camdev_read,
	.d_write      = nami_camdev_write,
	.d_ioctl      = eno_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = 0
};

static void
nami_camera_dev_create_locked(void)
{
	if (__atomic_load_n(&cam_dev_created, __ATOMIC_ACQUIRE) != 0u) {
		return;
	}
	int major = cdevsw_add(-1, &nami_camdev_cdevsw);
	if (major < 0 ||
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "redwood-camera") == NULL) {
		printf("NAMI CAM: /dev/redwood-camera cannot be made (%d)\n", major);
		return;
	}
	__atomic_store_n(&cam_dev_created, 1u, __ATOMIC_RELEASE);
	printf("SWEET CAM: /dev/redwood-camera made\n");
}

static int
sysctl_nami_cam_driver SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[160];
	nami_camera_format_driver(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_cam, OID_AUTO, driver, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_nami_cam_driver, "A", "SYS-25: active vendor-neutral camera and ISP driver");

static int
sysctl_nami_cam_sensors SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[384];
	nami_camera_format_sensors(buf, sizeof(buf));
	return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}
SYSCTL_PROC(_nami_cam, OID_AUTO, sensors, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_nami_cam_sensors, "A", "SYS-25: enumerated camera sensors");

#if CONFIG_NAMI_BRINGUP_DEBUG
static void
nami_camera_poke_c(const char *s, const char *end)
{
	uint64_t a = 0, b = 0, c = 0, d = 0;
	(void)nami_poke_num(&s, end, &a);
	(void)nami_poke_num(&s, end, &b);
	(void)nami_poke_num(&s, end, &c);
	(void)nami_poke_num(&s, end, &d);
	printf("POKE: c %llu -> %d\n", (unsigned long long)a,
	    nami_camera_debug_cmd((uint32_t)a, b, c, d));
}

static void
nami_camera_startup(void)
{
	nami_poke_register_op('c', false, nami_camera_poke_c);
}
NAMI_STARTUP_ENTRY(235, "camera_core", nami_camera_startup);
#endif /* CONFIG_NAMI_BRINGUP_DEBUG */

#else /* !KERNEL */

void
nami_camera_reset_for_test(void)
{
	__atomic_store_n(&cam_cur, (struct nami_camera_binding *)NULL, __ATOMIC_RELEASE);
	__atomic_store_n(&isp_cur, (struct nami_camera_isp_binding *)NULL, __ATOMIC_RELEASE);
	__atomic_store_n(&torch_cur, (const struct nami_torch_ops *)NULL, __ATOMIC_RELEASE);
	__atomic_store_n(&cam_nodrv_logged, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&cam_nodrv_log_total, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&cam_dev_created, 0u, __ATOMIC_RELEASE);
	cam_slot_next = 0;
	isp_slot_next = 0;
	memset(cam_slots, 0, sizeof(cam_slots));
	memset(isp_slots, 0, sizeof(isp_slots));
}

uint32_t
nami_camera_nodrv_log_count(void)
{
	return __atomic_load_n(&cam_nodrv_log_total, __ATOMIC_ACQUIRE);
}

#endif /* KERNEL */

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
