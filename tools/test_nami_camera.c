/*
 * test_nami_camera.c — Standalone host unit test suite for core/nami_camera.{c,h} (SYS-25).
 *
 * Tests:
 *   1. Unattached fail-closed ENODEV behavior + log-once invariant across all ops.
 *   2. Registration validation, backend swap, and safe unregister / re-fail-closed.
 *   3. Full mock backend dispatch (enumerate, open/close, start/stop stream,
 *      enqueue_surface, dequeue_frame/release_frame, set_control, flash_strobe,
 *      debug_cmd) and minimal backend ENOTSUP distinction.
 *   4. /dev/redwood-camera wire ABI layout (120 B frame, 24 B command, exact
 *      field offsets), wire-frame packing, and wire-command validation/dispatch.
 *   5. Optional ISP post-processor registration, dispatch, and fail-closed.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_camera.h"

/* --------------------------------------------------------------------------
 * Mock camera backend
 * -------------------------------------------------------------------------- */

struct mock_cam {
	uint32_t open_calls;
	uint32_t close_calls;
	uint32_t start_calls;
	uint32_t stop_calls;
	uint32_t enqueue_calls;
	uint32_t dequeue_calls;
	uint32_t release_calls;
	uint32_t ctrl_calls;
	uint32_t flash_calls;
	uint32_t debug_calls;

	bool     opened;
	bool     streaming;
	struct nami_camera_stream_cfg last_cfg;
	struct nami_camera_surface    queued_surf;
	bool                          has_queued_surf;
	uint64_t                      last_released_cookie;

	struct nami_camera_control    last_ctrl;
	uint32_t                      last_flash_ma;
	uint32_t                      last_flash_frames;
	bool                          last_flash_pre;
	uint32_t                      last_dbg_what;
	uint64_t                      last_dbg_a, last_dbg_b, last_dbg_c;

	uint8_t                       frame_buf[64];
};

static int
mock_enumerate(void *ctx, struct nami_camera_sensor_info *out, uint32_t max_count, uint32_t *count_out)
{
	(void)ctx;
	static const struct nami_camera_sensor_info sensors[2] = {
		{
			.id = 1, .facing = NAMI_CAM_FACING_BACK,
			.max_width = 4032, .max_height = 3024, .max_fps_milli = 30000,
			.caps = NAMI_CAM_CAP_AF | NAMI_CAM_CAP_FLASH,
			.name = "mock-wide"
		},
		{
			.id = 2, .facing = NAMI_CAM_FACING_FRONT,
			.max_width = 3280, .max_height = 2464, .max_fps_milli = 30000,
			.caps = NAMI_CAM_CAP_DGAIN,
			.name = "mock-front"
		},
	};
	if (count_out != NULL) {
		*count_out = 2;
	}
	uint32_t n = out != NULL ? (max_count < 2 ? max_count : 2) : 0;
	for (uint32_t i = 0; i < n; i++) {
		out[i] = sensors[i];
	}
	return 0;
}

static int
mock_open(void *ctx)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	m->open_calls++;
	m->opened = true;
	return 0;
}

static int
mock_close(void *ctx)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	m->close_calls++;
	m->opened = false;
	return 0;
}

static int
mock_start_stream(void *ctx, const struct nami_camera_stream_cfg *cfg)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	m->start_calls++;
	m->streaming = true;
	if (cfg != NULL) {
		m->last_cfg = *cfg;
	}
	return 0;
}

static int
mock_stop_stream(void *ctx)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	m->stop_calls++;
	m->streaming = false;
	return 0;
}

static int
mock_enqueue_surface(void *ctx, const struct nami_camera_surface *surf)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	m->enqueue_calls++;
	m->queued_surf = *surf;
	m->has_queued_surf = true;
	return 0;
}

static int
mock_dequeue_frame(void *ctx, struct nami_camera_frame *frame_out, uint32_t timeout_ms)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	(void)timeout_ms;
	m->dequeue_calls++;
	memset(frame_out, 0, sizeof(*frame_out));
	frame_out->meta.width = 1920;
	frame_out->meta.height = 1080;
	frame_out->meta.stride = 2400;
	frame_out->meta.format = NAMI_CAM_FMT_RAW10;
	frame_out->meta.bayer = 3;
	frame_out->meta.black = 64;
	frame_out->meta.sequence = m->dequeue_calls;
	frame_out->meta.timestamp = 0x1122334455667788ULL;
	frame_out->meta.sof_timestamp = 0xAABBCCDDEEFF0011ULL;
	frame_out->meta.exposure_lines = 1200;
	frame_out->meta.line_ns = 10500;
	frame_out->meta.gain = 512;
	frame_out->meta.gain_unity = 256;
	frame_out->meta.gain_max = 2048;
	frame_out->meta.dgain_unity = 256;
	frame_out->meta.dgain_max = 4095;
	frame_out->meta.frame_lines = 3100;
	frame_out->meta.frame_lines_min = 3060;
	frame_out->meta.frame_lines_max = 0xfff0u;
	frame_out->meta.margin = 16;
	frame_out->meta.sensor_id = 1;
	frame_out->meta.focus = 420;
	frame_out->meta.flags = NAMI_CAM_FLAG_FLASH_LIT | NAMI_CAM_FLAG_MODE_CHANGED;
	frame_out->meta.fps_milli = 30000;
	frame_out->data = m->frame_buf;
	frame_out->data_bytes = sizeof(m->frame_buf);
	frame_out->needs_cache_inv = false;
	frame_out->cookie = 0xCAFE0000ULL + m->dequeue_calls;
	return 0;
}

static void
mock_release_frame(void *ctx, uint64_t cookie)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	m->release_calls++;
	m->last_released_cookie = cookie;
}

static int
mock_set_control(void *ctx, const struct nami_camera_control *ctrl)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	m->ctrl_calls++;
	m->last_ctrl = *ctrl;
	return 0;
}

static int
mock_flash_strobe(void *ctx, uint32_t ma, uint32_t frames, bool pre)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	m->flash_calls++;
	m->last_flash_ma = ma;
	m->last_flash_frames = frames;
	m->last_flash_pre = pre;
	return 0;
}

static int
mock_debug_cmd(void *ctx, uint32_t what, uint64_t a, uint64_t b, uint64_t c)
{
	struct mock_cam *m = (struct mock_cam *)ctx;
	m->debug_calls++;
	m->last_dbg_what = what;
	m->last_dbg_a = a;
	m->last_dbg_b = b;
	m->last_dbg_c = c;
	return 0;
}

static const struct nami_camera_ops mock_ops = {
	NAMI_OPS_INIT(NAMI_CAMERA_OPS_ABI_VERSION, struct nami_camera_ops),
	.name            = "mock-isp",
	.flags           = 0,
	.enumerate       = mock_enumerate,
	.open            = mock_open,
	.close           = mock_close,
	.start_stream    = mock_start_stream,
	.stop_stream     = mock_stop_stream,
	.enqueue_surface = mock_enqueue_surface,
	.dequeue_frame   = mock_dequeue_frame,
	.release_frame   = mock_release_frame,
	.set_control     = mock_set_control,
	.flash_strobe    = mock_flash_strobe,
	.debug_cmd       = mock_debug_cmd,
};

static const struct nami_camera_ops minimal_ops = {
	NAMI_OPS_INIT(NAMI_CAMERA_OPS_ABI_VERSION, struct nami_camera_ops),
	.name = "minimal-cam",
};

/* --------------------------------------------------------------------------
 * Mock ISP post-processor backend
 * -------------------------------------------------------------------------- */

struct mock_isp {
	int      enabled;
	uint32_t process_calls;
	uint32_t release_calls;
	uint32_t stop_calls;
	uint8_t  out_buf[32];
};

static int
mock_isp_enabled(void *ctx)
{
	return ((struct mock_isp *)ctx)->enabled;
}

static int
mock_isp_process(void *ctx, uint64_t in_pa, uint32_t w, uint32_t h,
    uint32_t stride, uint32_t uv_off, uint32_t gain_q8,
    uint8_t **out_kva, uint32_t *out_bytes)
{
	struct mock_isp *isp = (struct mock_isp *)ctx;
	(void)in_pa; (void)w; (void)h; (void)stride; (void)uv_off; (void)gain_q8;
	isp->process_calls++;
	if (out_kva != NULL) {
		*out_kva = isp->out_buf;
	}
	if (out_bytes != NULL) {
		*out_bytes = sizeof(isp->out_buf);
	}
	return 0;
}

static void
mock_isp_release(void *ctx)
{
	((struct mock_isp *)ctx)->release_calls++;
}

static void
mock_isp_stop(void *ctx)
{
	((struct mock_isp *)ctx)->stop_calls++;
}

static int
mock_isp_status(void *ctx, char *buf, size_t len)
{
	struct mock_isp *isp = (struct mock_isp *)ctx;
	snprintf(buf, len, "state=ok calls=%u", isp->process_calls);
	return 0;
}

static const struct nami_camera_isp_ops mock_isp_ops = {
	NAMI_OPS_INIT(NAMI_CAMERA_ISP_OPS_ABI_VERSION, struct nami_camera_isp_ops),
	.name         = "mock-isp-pipe",
	.pipe_enabled = mock_isp_enabled,
	.pipe_process = mock_isp_process,
	.pipe_release = mock_isp_release,
	.pipe_stop    = mock_isp_stop,
	.get_status   = mock_isp_status,
};

/* --------------------------------------------------------------------------
 * Test cases
 * -------------------------------------------------------------------------- */

static void
test_unattached_fail_closed(void)
{
	nami_camera_reset_for_test();
	assert(!nami_camera_is_registered());
	assert(strcmp(nami_camera_driver_name(), "none") == 0);
	assert(strcmp(nami_camera_isp_name(), "none") == 0);
	assert(nami_camera_nodrv_log_count() == 0);

	struct nami_camera_sensor_info sensors[2];
	uint32_t count = 99;
	struct nami_camera_stream_cfg cfg = { .sensor_id = 1, .mode = ~0u };
	struct nami_camera_surface surf = { .handle = 1, .bytes = 4096 };
	struct nami_camera_frame frame;
	struct nami_camera_control ctrl = { .id = NAMI_CAM_CTRL_EXPOSURE };
	struct nami_camera_wire_cmd wcmd = { .command = NAMI_CAM_CMD_EXPOSURE };

	assert(nami_camera_enumerate(sensors, 2, &count) == ENODEV);
	assert(count == 0);
	assert(nami_camera_open() == ENODEV);
	assert(nami_camera_close() == ENODEV);
	assert(nami_camera_start_stream(&cfg) == ENODEV);
	assert(nami_camera_stop_stream() == ENODEV);
	assert(nami_camera_enqueue_surface(&surf) == ENODEV);
	assert(nami_camera_dequeue_frame(&frame, 100) == ENODEV);
	assert(nami_camera_set_control(&ctrl) == ENODEV);
	assert(nami_camera_flash_strobe(100, 1, false) == ENODEV);
	assert(nami_camera_debug_cmd(0, 0, 0, 0) == ENODEV);
	assert(nami_camera_dispatch_wire_cmd(&wcmd) == ENODEV);
	nami_camera_release_frame(0); /* safe no-op */

	/* Log-once invariant: 11 unattached calls logged exactly once */
	assert(nami_camera_nodrv_log_count() == 1);

	/* Formatting and ISP fail-closed */
	char buf[160];
	nami_camera_format_driver(buf, sizeof(buf));
	assert(strcmp(buf, "driver=none isp=none dev=0 sensors=0") == 0);
	nami_camera_format_sensors(buf, sizeof(buf));
	assert(strcmp(buf, "none") == 0);

	uint8_t *kva = NULL;
	uint32_t nbytes = 0;
	assert(nami_camera_isp_pipe_enabled() == 0);
	assert(nami_camera_isp_pipe_process(0x1000, 640, 480, 640, 0, 256, &kva, &nbytes) == ENODEV);
	assert(nami_camera_isp_status(buf, sizeof(buf)) == ENODEV);
	assert(strcmp(buf, "none") == 0);
	nami_camera_isp_pipe_release();
	nami_camera_isp_pipe_stop();

	printf("  [PASS] unattached ENODEV fail-closed & log-once\n");
}

static void
test_registration_and_minimal_ops(void)
{
	nami_camera_reset_for_test();

	/* Invalid registrations rejected */
	assert(nami_camera_register_ops(NULL, NULL) == EINVAL);
	struct nami_camera_ops bad = { .name = NULL };
	assert(nami_camera_register_ops(&bad, NULL) == EINVAL);
	bad.name = "";
	assert(nami_camera_register_ops(&bad, NULL) == EINVAL);

	assert(nami_camera_register_isp(NULL, NULL) == EINVAL);
	struct nami_camera_isp_ops bad_isp = { .name = "" };
	assert(nami_camera_register_isp(&bad_isp, NULL) == EINVAL);

	/* Minimal backend: open/close default to 0, optional ops return ENOTSUP (not ENODEV) */
	assert(nami_camera_register_ops(&minimal_ops, NULL) == 0);
	assert(nami_camera_is_registered());
	assert(strcmp(nami_camera_driver_name(), "minimal-cam") == 0);
	assert(nami_camera_open() == 0);
	assert(nami_camera_close() == 0);
	struct nami_camera_surface surf = { .handle = 1 };
	struct nami_camera_frame frame;
	struct nami_camera_control ctrl = { .id = NAMI_CAM_CTRL_EXPOSURE };
	assert(nami_camera_enumerate(NULL, 0, NULL) == ENOTSUP);
	assert(nami_camera_start_stream(NULL) == ENOTSUP);
	assert(nami_camera_stop_stream() == ENOTSUP);
	assert(nami_camera_enqueue_surface(&surf) == ENOTSUP);
	assert(nami_camera_dequeue_frame(&frame, 10) == ENOTSUP);
	assert(nami_camera_set_control(&ctrl) == ENOTSUP);
	assert(nami_camera_flash_strobe(100, 1, false) == ENOTSUP);
	assert(nami_camera_debug_cmd(0, 0, 0, 0) == ENOTSUP);

	/* Unregistering with wrong ops pointer does nothing */
	nami_camera_unregister_ops(&mock_ops);
	assert(nami_camera_is_registered());

	/* Unregistering matching ops restores ENODEV fail-closed */
	nami_camera_unregister_ops(&minimal_ops);
	assert(!nami_camera_is_registered());
	assert(nami_camera_open() == ENODEV);

	printf("  [PASS] registration validation, minimal ops ENOTSUP, and unregister\n");
}

static void
test_mock_backend_dispatch(void)
{
	nami_camera_reset_for_test();
	struct mock_cam mc;
	memset(&mc, 0, sizeof(mc));
	assert(nami_camera_register_ops(&mock_ops, &mc) == 0);

	/* Enumerate full and truncated */
	struct nami_camera_sensor_info list[2];
	uint32_t total = 0;
	assert(nami_camera_enumerate(list, 1, &total) == 0);
	assert(total == 2);
	assert(list[0].id == 1 && strcmp(list[0].name, "mock-wide") == 0);
	assert(nami_camera_enumerate(list, 2, &total) == 0);
	assert(list[1].id == 2 && list[1].facing == NAMI_CAM_FACING_FRONT);

	/* Formatting with active driver */
	char buf[256];
	nami_camera_format_driver(buf, sizeof(buf));
	assert(strcmp(buf, "driver=mock-isp isp=none dev=0 sensors=2") == 0);
	nami_camera_format_sensors(buf, sizeof(buf));
	assert(strcmp(buf, "1:back:mock-wide 4032x3024@30; 2:front:mock-front 3280x2464@30") == 0);

	/* Open / start / enqueue / dequeue / release / stop / close */
	assert(nami_camera_open() == 0 && mc.opened && mc.open_calls == 1);

	struct nami_camera_stream_cfg cfg = {
		.sensor_id = 1, .mode = 0, .mode_class = NAMI_CAM_CLASS_PHOTO,
		.width = 4032, .height = 3024, .fps_milli = 30000, .format = NAMI_CAM_FMT_RAW10
	};
	assert(nami_camera_start_stream(&cfg) == 0 && mc.streaming && mc.last_cfg.sensor_id == 1);

	struct nami_camera_surface surf = {
		.handle = 0x42, .phys_addr = 0x80000000ULL, .virt_addr = mc.frame_buf,
		.bytes = sizeof(mc.frame_buf), .stride = 64, .width = 16, .height = 4,
		.format = NAMI_CAM_FMT_RAW10
	};
	assert(nami_camera_enqueue_surface(&surf) == 0 && mc.has_queued_surf && mc.queued_surf.handle == 0x42);
	assert(nami_camera_enqueue_surface(NULL) == EINVAL);

	struct nami_camera_frame frame;
	assert(nami_camera_dequeue_frame(&frame, 500) == 0);
	assert(frame.meta.sequence == 1 && frame.data == mc.frame_buf && frame.data_bytes == sizeof(mc.frame_buf));
	assert(frame.cookie == 0xCAFE0001ULL);
	nami_camera_release_frame(frame.cookie);
	assert(mc.release_calls == 1 && mc.last_released_cookie == 0xCAFE0001ULL);
	assert(nami_camera_dequeue_frame(NULL, 500) == EINVAL);

	/* Controls */
	struct nami_camera_control ctrl;
	memset(&ctrl, 0, sizeof(ctrl));
	ctrl.id = NAMI_CAM_CTRL_FPS;
	ctrl.u.fps.fps_milli = 60000;
	assert(nami_camera_set_control(&ctrl) == 0 && mc.last_ctrl.u.fps.fps_milli == 60000);

	ctrl.id = NAMI_CAM_CTRL_RESOLUTION;
	ctrl.u.resolution.width = 1920;
	ctrl.u.resolution.height = 1080;
	assert(nami_camera_set_control(&ctrl) == 0 && mc.last_ctrl.u.resolution.width == 1920);

	ctrl.id = NAMI_CAM_CTRL_GAIN;
	ctrl.u.gain.gain = 1024;
	ctrl.u.gain.dgain = 512;
	assert(nami_camera_set_control(&ctrl) == 0 && mc.last_ctrl.u.gain.gain == 1024);
	assert(nami_camera_set_control(NULL) == EINVAL);

	/* Flash strobe & debug cmd */
	assert(nami_camera_flash_strobe(250, 2, true) == 0);
	assert(mc.flash_calls == 1 && mc.last_flash_ma == 250 && mc.last_flash_frames == 2 && mc.last_flash_pre);

	assert(nami_camera_debug_cmd(21, 0, 1, 2) == 0);
	assert(mc.debug_calls == 1 && mc.last_dbg_what == 21 && mc.last_dbg_a == 0 && mc.last_dbg_b == 1 && mc.last_dbg_c == 2);

	assert(nami_camera_stop_stream() == 0 && !mc.streaming);
	assert(nami_camera_close() == 0 && !mc.opened);

	printf("  [PASS] mock backend full dispatch\n");
}

static void
test_wire_abi_and_commands(void)
{
	/* Verify exact frozen ABI offsets for /dev/redwood-camera */
	assert(sizeof(struct nami_camera_wire_frame) == 120);
	assert(sizeof(struct nami_camera_wire_cmd) == 24);
	assert(offsetof(struct nami_camera_wire_frame, magic) == 0);
	assert(offsetof(struct nami_camera_wire_frame, header_bytes) == 8);
	assert(offsetof(struct nami_camera_wire_frame, black) == 32);
	assert(offsetof(struct nami_camera_wire_frame, sequence) == 40);
	assert(offsetof(struct nami_camera_wire_frame, time) == 48);
	assert(offsetof(struct nami_camera_wire_frame, exposure_lines) == 56);
	assert(offsetof(struct nami_camera_wire_frame, sensor) == 92);
	assert(offsetof(struct nami_camera_wire_frame, focus) == 96);
	assert(offsetof(struct nami_camera_wire_frame, reserved) == 100);

	nami_camera_reset_for_test();
	struct mock_cam mc;
	memset(&mc, 0, sizeof(mc));
	assert(nami_camera_register_ops(&mock_ops, &mc) == 0);

	/* Pack dequeued frame metadata into RWFRAME1 wire header */
	struct nami_camera_frame frame;
	assert(nami_camera_dequeue_frame(&frame, 100) == 0);
	struct nami_camera_wire_frame wire;
	nami_camera_pack_wire_frame(&frame.meta, &wire);
	assert(memcmp(wire.magic, "RWFRAME1", 8) == 0);
	assert(wire.header_bytes == 120);
	assert(wire.width == 1920 && wire.height == 1080 && wire.stride == 2400);
	assert(wire.format == NAMI_CAM_FMT_RAW10 && wire.bayer == 3 && wire.black == 64);
	assert(wire.sequence == 1 && wire.time == 0x1122334455667788ULL);
	assert(wire.exposure_lines == 1200 && wire.line_ns == 10500);
	assert(wire.gain == 512 && wire.gain_unity == 256 && wire.gain_max == 2048);
	assert(wire.frame_lines == 3100 && wire.frame_lines_min == 3060 && wire.frame_lines_max == 0xfff0u);
	assert(wire.margin == 16 && wire.sensor == 1 && wire.focus == 420);
	assert(wire.reserved[0] == (NAMI_CAM_FLAG_FLASH_LIT | NAMI_CAM_FLAG_MODE_CHANGED));
	assert(wire.reserved[1] == 0xEEFF0011u);
	assert(wire.reserved[2] == 0xAABBCCDDu);
	assert(wire.reserved[3] == ((4095u << 16) | 256u));
	assert(wire.reserved[4] == 30000u);

	/* dgain_max == 0 clears reserved[3] */
	frame.meta.dgain_max = 0;
	nami_camera_pack_wire_frame(&frame.meta, &wire);
	assert(wire.reserved[3] == 0u);

	/* Wire command dispatch: EXPOSURE */
	struct nami_camera_wire_cmd c = { .command = NAMI_CAM_CMD_EXPOSURE, .a = 800, .b = 512, .c = 3200, .d = 300 };
	assert(nami_camera_dispatch_wire_cmd(&c) == 0);
	assert(mc.last_ctrl.id == NAMI_CAM_CTRL_EXPOSURE);
	assert(mc.last_ctrl.u.exposure.lines == 800 && mc.last_ctrl.u.exposure.gain == 512 &&
	       mc.last_ctrl.u.exposure.frame_lines == 3200 && mc.last_ctrl.u.exposure.dgain == 300);

	/* Wire command dispatch: FOCUS valid & invalid */
	c = (struct nami_camera_wire_cmd){ .command = NAMI_CAM_CMD_FOCUS, .a = 500, .b = NAMI_CAM_FOCUS_PARK };
	assert(nami_camera_dispatch_wire_cmd(&c) == 0);
	assert(mc.last_ctrl.id == NAMI_CAM_CTRL_FOCUS && mc.last_ctrl.u.focus.pos == 500 &&
	       mc.last_ctrl.u.focus.mode == NAMI_CAM_FOCUS_PARK);
	c.b = 2;
	assert(nami_camera_dispatch_wire_cmd(&c) == EINVAL);

	/* Wire command dispatch: SENSOR valid & invalid class */
	c = (struct nami_camera_wire_cmd){ .command = NAMI_CAM_CMD_SENSOR, .a = 3, .b = ~0u, .c = NAMI_CAM_CLASS_VIDEO };
	assert(nami_camera_dispatch_wire_cmd(&c) == 0);
	assert(mc.last_ctrl.id == NAMI_CAM_CTRL_SENSOR_MODE && mc.last_ctrl.u.sensor_mode.sensor_id == 3 &&
	       mc.last_ctrl.u.sensor_mode.mode == ~0u && mc.last_ctrl.u.sensor_mode.mode_class == NAMI_CAM_CLASS_VIDEO);
	c.c = 99;
	assert(nami_camera_dispatch_wire_cmd(&c) == EINVAL);

	/* Wire command dispatch: FLASH clamping & validation */
	c = (struct nami_camera_wire_cmd){ .command = NAMI_CAM_CMD_FLASH, .a = 300, .b = 0, .c = 0 };
	assert(nami_camera_dispatch_wire_cmd(&c) == 0);
	assert(mc.last_flash_ma == 300 && mc.last_flash_frames == 1 && !mc.last_flash_pre);
	c = (struct nami_camera_wire_cmd){ .command = NAMI_CAM_CMD_FLASH, .a = 100, .b = 99, .c = 1 };
	assert(nami_camera_dispatch_wire_cmd(&c) == 0);
	assert(mc.last_flash_ma == 100 && mc.last_flash_frames == NAMI_CAM_FLASH_FRAMES_MAX && mc.last_flash_pre);
	c.c = 2;
	assert(nami_camera_dispatch_wire_cmd(&c) == EINVAL);

	/* Wire command dispatch: KEEP -> ENOTSUP, unknown -> EINVAL, NULL -> EINVAL */
	c = (struct nami_camera_wire_cmd){ .command = NAMI_CAM_CMD_KEEP };
	assert(nami_camera_dispatch_wire_cmd(&c) == ENOTSUP);
	c = (struct nami_camera_wire_cmd){ .command = 99 };
	assert(nami_camera_dispatch_wire_cmd(&c) == EINVAL);
	assert(nami_camera_dispatch_wire_cmd(NULL) == EINVAL);

	printf("  [PASS] /dev/redwood-camera wire ABI & command dispatch\n");
}

/* SYS-04: NV12 frames and the commands that carry values (FORMAT, EXPOSURE + white balance, COLOUR) */
static void
test_wire_nv12_and_colour(void)
{
	assert(sizeof(struct nami_camera_wire_nv12) == 32);
	nami_camera_reset_for_test();
	struct mock_cam mc;
	memset(&mc, 0, sizeof(mc));
	assert(nami_camera_register_ops(&mock_ops, &mc) == 0);

	/* An NV12 frame's header says 120 + 32 bytes; RAW10 has no second part */
	struct nami_camera_frame_meta meta;
	struct nami_camera_wire_frame wire;
	struct nami_camera_wire_nv12 nv;
	memset(&meta, 0, sizeof(meta));
	meta.format = NAMI_CAM_FMT_NV12;
	meta.stride = 2016;
	meta.uv_offset = 2016 * 1512;
	meta.uv_stride = 2016;
	meta.wb_r = 500; meta.wb_g = 256; meta.wb_b = 400;
	nami_camera_pack_wire_frame(&meta, &wire);
	assert(wire.header_bytes == 152 && wire.format == NAMI_CAM_FMT_NV12);
	assert(nami_camera_pack_wire_nv12(&meta, &nv));
	assert(nv.plane1_offset == 2016 * 1512 && nv.plane1_stride == 2016 && nv.isp == 1);
	assert(nv.wb_r == 500 && nv.wb_g == 256 && nv.wb_b == 400);
	meta.format = NAMI_CAM_FMT_RAW10;
	assert(!nami_camera_pack_wire_nv12(&meta, &nv));

	/* FORMAT: 0 modes = all; other formats refused */
	struct nami_camera_wire_cmd c = { .command = NAMI_CAM_CMD_FORMAT, .a = NAMI_CAM_FMT_NV12 };
	assert(nami_camera_dispatch_wire_cmd(&c) == 0);
	assert(mc.last_ctrl.id == NAMI_CAM_CTRL_FORMAT && mc.last_ctrl.u.format.format == NAMI_CAM_FMT_NV12 &&
	       mc.last_ctrl.u.format.modes == 0xffffffffu);
	c.b = 0xfffffffeu;
	assert(nami_camera_dispatch_wire_cmd(&c) == 0 && mc.last_ctrl.u.format.modes == 0xfffffffeu);
	c.a = 3;
	assert(nami_camera_dispatch_wire_cmd(&c) == EINVAL);

	/* EXPOSURE with 12 bytes behind it: the white balance, then the exposure; a = 0: the white balance alone */
	uint32_t wb[3] = { 500, 256, 0 };
	c = (struct nami_camera_wire_cmd){ .command = NAMI_CAM_CMD_EXPOSURE, .bytes = sizeof(wb), .a = 800, .b = 512 };
	uint32_t calls = mc.ctrl_calls;
	assert(nami_camera_dispatch_wire_cmd_data(&c, wb, sizeof(wb)) == 0);
	assert(mc.ctrl_calls == calls + 2 && mc.last_ctrl.id == NAMI_CAM_CTRL_EXPOSURE && mc.last_ctrl.u.exposure.lines == 800);
	c.a = 0;
	assert(nami_camera_dispatch_wire_cmd_data(&c, wb, sizeof(wb)) == 0);
	assert(mc.ctrl_calls == calls + 3 && mc.last_ctrl.id == NAMI_CAM_CTRL_WHITE_BALANCE);
	assert(mc.last_ctrl.u.white_balance.r == 500 && mc.last_ctrl.u.white_balance.b == 0);
	assert(nami_camera_dispatch_wire_cmd_data(&c, wb, 8) == 0);     /* short: an exposure as before */
	assert(mc.last_ctrl.id == NAMI_CAM_CTRL_EXPOSURE);

	/* COLOUR: whole tables or none */
	uint32_t data[(NAMI_CAM_CMD_DATA_MAX + 3) / 4];
	memset(data, 0, sizeof(data));
	static const struct { uint32_t table, bytes; } tables[] = {
		{ NAMI_CAM_COLOUR_MATRIX, 36 }, { NAMI_CAM_COLOUR_GAMMA, 130 }, { NAMI_CAM_COLOUR_SHADING, 8 + 1768 },
	};
	uint16_t *head = (uint16_t *)data;
	for (unsigned i = 0; i < 3; i++) {
		bool shading = tables[i].table == NAMI_CAM_COLOUR_SHADING;
		c = (struct nami_camera_wire_cmd){ .command = NAMI_CAM_CMD_COLOUR, .a = tables[i].table, .bytes = tables[i].bytes };
		if (shading) {
			assert(nami_camera_dispatch_wire_cmd_data(&c, data, c.bytes) == EINVAL);        /* no 17 x 13 x 4 */
			head[0] = 17; head[1] = 13; head[2] = 4; head[3] = 12;
		}
		assert(nami_camera_dispatch_wire_cmd_data(&c, data, c.bytes) == 0);
		assert(mc.last_ctrl.id == NAMI_CAM_CTRL_COLOUR && mc.last_ctrl.u.colour.table == tables[i].table);
		assert(mc.last_ctrl.u.colour.values == (shading ? (const void *)(head + 4) : (const void *)data));
		calls = mc.ctrl_calls;
		assert(nami_camera_dispatch_wire_cmd_data(&c, data, c.bytes - 4) == EINVAL);    /* less came than said */
		c.bytes -= 4;
		assert(nami_camera_dispatch_wire_cmd_data(&c, data, c.bytes) == EINVAL);        /* not the table's size */
		assert(mc.ctrl_calls == calls);
		c.bytes = 0;
		assert(nami_camera_dispatch_wire_cmd(&c) == 0 && mc.last_ctrl.u.colour.values == NULL);
	}
	c = (struct nami_camera_wire_cmd){ .command = NAMI_CAM_CMD_COLOUR, .a = 4 };
	assert(nami_camera_dispatch_wire_cmd(&c) == EINVAL);

	printf("  [PASS] NV12 frame header, FORMAT, white balance and COLOUR commands\n");
}

static void
test_isp_postproc(void)
{
	nami_camera_reset_for_test();
	struct mock_isp isp = { .enabled = 1 };
	assert(nami_camera_register_isp(&mock_isp_ops, &isp) == 0);
	assert(strcmp(nami_camera_isp_name(), "mock-isp-pipe") == 0);
	assert(nami_camera_isp_pipe_enabled() == 1);

	uint8_t *out_kva = NULL;
	uint32_t out_bytes = 0;
	assert(nami_camera_isp_pipe_process(0x90000000ULL, 1920, 1080, 1920, 1920 * 1080, 256, &out_kva, &out_bytes) == 0);
	assert(out_kva == isp.out_buf && out_bytes == sizeof(isp.out_buf) && isp.process_calls == 1);
	nami_camera_isp_pipe_release();
	assert(isp.release_calls == 1);
	nami_camera_isp_pipe_stop();
	assert(isp.stop_calls == 1);

	char buf[128];
	assert(nami_camera_isp_status(buf, sizeof(buf)) == 0);
	assert(strcmp(buf, "state=ok calls=1") == 0);

	nami_camera_unregister_isp(&mock_isp_ops);
	assert(nami_camera_isp_pipe_enabled() == 0);
	assert(nami_camera_isp_pipe_process(0, 0, 0, 0, 0, 0, &out_kva, &out_bytes) == ENODEV);

	printf("  [PASS] ISP post-processor registration & dispatch\n");
}

int
main(void)
{
	printf("test_nami_camera:\n");
	test_unattached_fail_closed();
	test_registration_and_minimal_ops();
	test_mock_backend_dispatch();
	test_wire_abi_and_commands();
	test_wire_nv12_and_colour();
	test_isp_postproc();
	printf("ALL PASSED\n");
	return 0;
}
