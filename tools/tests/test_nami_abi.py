#!/usr/bin/env python3
"""
tools/tests/test_nami_abi.py — Host positive + negative ABI test suite (SYS-23).

Verifies:
  1. Static coverage audit (`tools/check-nami-abi.py --check`).
  2. Real C11 execution of core/ registration functions (`nami_blkdev`,
     `nami_camera` + ISP, `nami_display` + `nami_dpu` + `nami_panel` +
     `nami_display_caps`, `nami_video`, `nami_fdt` SoC resolver) with:
       - valid ABI headers accepted,
       - NULL pointers rejected (EINVAL / false) without clobbering active ops,
       - mismatched `abi_version` (0, ver+1, UINT32_MAX) rejected with diagnostic
         log line on stderr (`-DNAMI_ABI_HOST_LOG`) and active ops untouched,
       - mismatched `struct_size` (0, below the header, mid-member, longer) rejected with diagnostic
         log line on stderr and active ops untouched,
       - `offsetof(abi_version) == 0` and `offsetof(struct_size) == 4` verified.
  2b. Growing tables (SYS-62): shorter tables are zero-extended into a copy the
      core keeps, full-size ones are used in place, unregister works with the
      caller's own pointer.
  3. C++20 (`-std=gnu++20`) compilation of `nami_abi.h` and C++-safe core ops
     headers using `NAMI_OPS_INIT(...)` and `NAMI_ABI_SET(...)`.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CORE_DIR = os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "core")
PEXPERT_ROOT = os.path.join(REPO_ROOT, "xnu", "src", "pexpert")
PEXPERT_INC = os.path.join(PEXPERT_ROOT, "pexpert", "arm64")

C_TEST_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define NAMI_FDT_WITH_BOARD_SCHEMA 1

#include "nami_abi.h"
#include "nami_blkdev.h"
#include "nami_camera.h"
#include "nami_display.h"
#include "nami_fdt.h"
#include "nami_panel.h"
#include "nami_video.h"

/* Verify NAMI_ABI_HEADER layout at offset 0/4 across ops structs. */
_Static_assert(offsetof(struct nami_blkdev_ops, abi_version) == 0, "blkdev abi_version off");
_Static_assert(offsetof(struct nami_blkdev_ops, struct_size) == 4, "blkdev struct_size off");
_Static_assert(offsetof(struct nami_camera_ops, abi_version) == 0, "camera abi_version off");
_Static_assert(offsetof(struct nami_camera_ops, struct_size) == 4, "camera struct_size off");
_Static_assert(offsetof(struct nami_camera_isp_ops, abi_version) == 0, "isp abi_version off");
_Static_assert(offsetof(struct nami_camera_isp_ops, struct_size) == 4, "isp struct_size off");
_Static_assert(offsetof(struct nami_torch_ops, abi_version) == 0, "torch abi_version off");
_Static_assert(offsetof(struct nami_torch_ops, struct_size) == 4, "torch struct_size off");
_Static_assert(offsetof(struct nami_display_ops, abi_version) == 0, "display abi_version off");
_Static_assert(offsetof(struct nami_display_ops, struct_size) == 4, "display struct_size off");
_Static_assert(offsetof(struct nami_dpu_ops, abi_version) == 0, "dpu abi_version off");
_Static_assert(offsetof(struct nami_dpu_ops, struct_size) == 4, "dpu struct_size off");
_Static_assert(offsetof(struct nami_display_caps, abi_version) == 0, "dcaps abi_version off");
_Static_assert(offsetof(struct nami_display_caps, struct_size) == 4, "dcaps struct_size off");
_Static_assert(offsetof(struct nami_panel_ops, abi_version) == 0, "panel abi_version off");
_Static_assert(offsetof(struct nami_panel_ops, struct_size) == 4, "panel struct_size off");
_Static_assert(offsetof(struct nami_video_ops, abi_version) == 0, "video abi_version off");
_Static_assert(offsetof(struct nami_video_ops, struct_size) == 4, "video struct_size off");
_Static_assert(offsetof(struct nami_fdt_soc_resolver, abi_version) == 0, "fdt abi_version off");
_Static_assert(offsetof(struct nami_fdt_soc_resolver, struct_size) == 4, "fdt struct_size off");

/* --- Stubs for valid registrations --- */
static int stub_blk_read(void *c, uint64_t l, uint32_t n, void *b) { (void)c;(void)l;(void)n;(void)b; return 0; }
static int stub_blk_write(void *c, uint64_t l, uint32_t n, const void *b) { (void)c;(void)l;(void)n;(void)b; return 0; }
static int stub_vid_caps(void *c, struct nami_video_caps *o) { (void)c; memset(o, 0, sizeof(*o)); return 0; }
static int stub_vid_open(void *c, int *s) { (void)c; *s = 1; return 0; }
static void stub_vid_close(void *c, int s) { (void)c; (void)s; }
static int stub_vid_cfg(void *c, int s, const struct nami_video_config *cfg, uint32_t t) { (void)c;(void)s;(void)cfg;(void)t; return 0; }
static int stub_vid_sub(void *c, int s, const struct nami_video_packet *p, uint32_t t) { (void)c;(void)s;(void)p;(void)t; return 0; }
static int stub_vid_wait(void *c, int s, struct nami_video_packet *p, uint32_t t, uint32_t *n) { (void)c;(void)s;(void)p;(void)t;(void)n; return 0; }
static int stub_vid_flush(void *c, int s, uint32_t f, uint32_t t) { (void)c;(void)s;(void)f;(void)t; return 0; }
static int stub_vid_rate(void *c, int s, const struct nami_video_rate *r, uint32_t t) { (void)c;(void)s;(void)r;(void)t; return 0; }
static void stub_disp_size(uint32_t *w, uint32_t *h) { if (w) *w = 1080; if (h) *h = 2340; }

static void
test_blkdev_abi(void)
{
	nami_blkdev_reset_for_test();
	struct nami_blkdev_info info = { .block_size = 4096, .max_xfer_bytes = 65536 };
	struct nami_blkdev_ops good = {
		NAMI_OPS_INIT(NAMI_BLKDEV_OPS_ABI_VERSION, struct nami_blkdev_ops),
		.name = "good-blk",
		.read_blocks = stub_blk_read,
		.write_blocks = stub_blk_write,
	};

	/* NULL rejected */
	assert(nami_blkdev_register(NULL, NULL, &info) == EINVAL);
	assert(nami_blkdev_registered_count() == 0);

	/* Wrong abi_version rejected */
	struct nami_blkdev_ops bad_ver = good;
	bad_ver.abi_version = 0;
	assert(nami_blkdev_register(&bad_ver, NULL, &info) == EINVAL);
	bad_ver.abi_version = NAMI_BLKDEV_OPS_ABI_VERSION + 1u;
	assert(nami_blkdev_register(&bad_ver, NULL, &info) == EINVAL);
	assert(nami_blkdev_registered_count() == 0);

	/* Wrong struct_size rejected */
	struct nami_blkdev_ops bad_sz = good;
	bad_sz.struct_size = (uint32_t)sizeof(good) - 4u;
	assert(nami_blkdev_register(&bad_sz, NULL, &info) == EINVAL);
	bad_sz.struct_size = (uint32_t)sizeof(good) + 8u;
	assert(nami_blkdev_register(&bad_sz, NULL, &info) == EINVAL);
	assert(nami_blkdev_registered_count() == 0);

	/* Valid accepted */
	assert(nami_blkdev_register(&good, NULL, &info) == 0);
	assert(nami_blkdev_registered_count() == 1);
}

static void
test_camera_and_isp_abi(void)
{
	nami_camera_reset_for_test();
	struct nami_camera_ops good = {
		NAMI_OPS_INIT(NAMI_CAMERA_OPS_ABI_VERSION, struct nami_camera_ops),
		.name = "good-cam",
	};
	struct nami_camera_ops bad = good;

	assert(nami_camera_register_ops(NULL, NULL) == EINVAL);
	bad.abi_version = 99u;
	assert(nami_camera_register_ops(&bad, NULL) == EINVAL);
	bad = good;
	bad.struct_size = 0u;
	assert(nami_camera_register_ops(&bad, NULL) == EINVAL);
	assert(!nami_camera_is_registered());

	/* Install valid, then verify mismatched registration does not clobber it */
	assert(nami_camera_register_ops(&good, NULL) == 0);
	assert(strcmp(nami_camera_driver_name(), "good-cam") == 0);
	bad = good;
	bad.name = "corrupt-cam";
	bad.struct_size += 16u;
	assert(nami_camera_register_ops(&bad, NULL) == EINVAL);
	assert(strcmp(nami_camera_driver_name(), "good-cam") == 0);

	/* ISP ops */
	struct nami_camera_isp_ops good_isp = {
		NAMI_OPS_INIT(NAMI_CAMERA_ISP_OPS_ABI_VERSION, struct nami_camera_isp_ops),
		.name = "good-isp",
	};
	struct nami_camera_isp_ops bad_isp = good_isp;
	bad_isp.abi_version = 0u;
	assert(nami_camera_register_isp(&bad_isp, NULL) == EINVAL);
	bad_isp = good_isp;
	bad_isp.struct_size -= 4u;
	assert(nami_camera_register_isp(&bad_isp, NULL) == EINVAL);
	assert(strcmp(nami_camera_isp_name(), "none") == 0);
	assert(nami_camera_register_isp(&good_isp, NULL) == 0);
	assert(strcmp(nami_camera_isp_name(), "good-isp") == 0);

	/* Torch ops (SYS-34) */
	unsigned ms = 50u;
	assert(nami_torch_flash(100u, &ms, false) == ENODEV);
	assert(ms == 0u);
	struct nami_torch_ops good_torch = {
		NAMI_OPS_INIT(NAMI_TORCH_OPS_ABI_VERSION, struct nami_torch_ops),
		.flash = NULL,
		.flash_off = NULL,
	};
	struct nami_torch_ops bad_torch = good_torch;
	assert(nami_torch_register(NULL) == EINVAL);
	bad_torch.abi_version = 0u;
	assert(nami_torch_register(&bad_torch) == EINVAL);
	bad_torch = good_torch;
	bad_torch.struct_size -= 4u;
	assert(nami_torch_register(&bad_torch) == EINVAL);
	assert(nami_torch_register(&good_torch) == 0);
}

static void
test_display_panel_dpu_abi(void)
{
	nami_display_reset_for_test();
	nami_panel_reset_for_test();

	/* nami_display_ops */
	struct nami_display_ops good_disp = {
		NAMI_OPS_INIT(NAMI_DISPLAY_OPS_ABI_VERSION, struct nami_display_ops),
		.logical_size = stub_disp_size,
	};
	struct nami_display_ops bad_disp = good_disp;
	assert(nami_display_register(NULL) == EINVAL);
	bad_disp.abi_version = 2u;
	assert(nami_display_register(&bad_disp) == EINVAL);
	bad_disp = good_disp;
	bad_disp.struct_size = 4u;
	assert(nami_display_register(&bad_disp) == EINVAL);
	assert(nami_display_register(&good_disp) == 0);
	uint32_t w = 0, h = 0;
	nami_display_logical_size(&w, &h);
	assert(w == 1080 && h == 2340);

	/* nami_dpu_ops */
	struct nami_dpu_ops good_dpu = {
		NAMI_OPS_INIT(NAMI_DPU_OPS_ABI_VERSION, struct nami_dpu_ops),
		.name = "good-dpu",
	};
	struct nami_dpu_ops bad_dpu = good_dpu;
	assert(nami_dpu_register(NULL, NULL) == EINVAL);
	bad_dpu.abi_version = 0u;
	assert(nami_dpu_register(&bad_dpu, NULL) == EINVAL);
	bad_dpu = good_dpu;
	bad_dpu.struct_size += 4u;
	assert(nami_dpu_register(&bad_dpu, NULL) == EINVAL);
	assert(nami_dpu_is_fallback());
	assert(nami_dpu_register(&good_dpu, NULL) == 0);
	assert(!nami_dpu_is_fallback());
	assert(strcmp(nami_dpu_driver_name(), "good-dpu") == 0);

	/* nami_display_caps */
	struct nami_display_caps dcaps;
	memset(&dcaps, 0, sizeof(dcaps));
	assert(nami_display_caps_register(&dcaps) == EINVAL);
	NAMI_ABI_SET(&dcaps, NAMI_DISPLAY_CAPS_ABI_VERSION);
	strcpy(dcaps.driver_name, "good-caps");
	dcaps.panel_width = 1080;
	dcaps.panel_height = 2340;
	assert(nami_display_caps_register(&dcaps) == 0);

	/* nami_panel_ops */
	struct nami_panel_ops good_panel = {
		NAMI_OPS_INIT(NAMI_PANEL_OPS_ABI_VERSION, struct nami_panel_ops),
		.name = "good-panel",
	};
	struct nami_panel_ops bad_panel = good_panel;
	assert(nami_panel_register_ops(NULL) == EINVAL);
	bad_panel.abi_version = 0xffffffffu;
	assert(nami_panel_register_ops(&bad_panel) == EINVAL);
	bad_panel = good_panel;
	bad_panel.struct_size -= 4u;
	assert(nami_panel_register_ops(&bad_panel) == EINVAL);
	assert(nami_panel_registered_count() == 0);
	assert(nami_panel_register_ops(&good_panel) == 0);
	assert(nami_panel_registered_count() == 1);
}

static void
test_video_abi(void)
{
	nami_video_unregister_ops();
	struct nami_video_ops good = {
		NAMI_OPS_INIT(NAMI_VIDEO_OPS_ABI_VERSION, struct nami_video_ops),
		.name = "good-video",
		.query_caps = stub_vid_caps,
		.session_open = stub_vid_open,
		.session_close = stub_vid_close,
		.configure = stub_vid_cfg,
		.submit_bitstream = stub_vid_sub,
		.wait_output = stub_vid_wait,
		.flush = stub_vid_flush,
		.set_rate = stub_vid_rate,
	};
	struct nami_video_ops bad = good;

	assert(nami_video_register_ops(NULL, NULL) == EINVAL);
	bad.abi_version = 0u;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);
	bad = good;
	bad.struct_size += 8u;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);
	assert(!nami_video_is_registered());

	assert(nami_video_register_ops(&good, NULL) == 0);
	assert(nami_video_is_registered());
	assert(strcmp(nami_video_driver_name(), "good-video") == 0);

	/* Mismatched re-registration fails closed and keeps active backend */
	bad = good;
	bad.name = "bad-video";
	bad.abi_version = 42u;
	assert(nami_video_register_ops(&bad, NULL) == EINVAL);
	assert(strcmp(nami_video_driver_name(), "good-video") == 0);
	nami_video_unregister_ops();
}

static void
test_fdt_resolver_abi(void)
{
	nami_fdt_clear_resolvers();
	struct nami_fdt_soc_resolver good = {
		NAMI_OPS_INIT(NAMI_FDT_SOC_RESOLVER_ABI_VERSION, struct nami_fdt_soc_resolver),
		.name = "good-soc",
	};
	struct nami_fdt_soc_resolver bad = good;

	assert(!nami_fdt_register_soc_resolver(NULL));
	bad.abi_version = 0u;
	assert(!nami_fdt_register_soc_resolver(&bad));
	bad = good;
	bad.struct_size = 4u;
	assert(!nami_fdt_register_soc_resolver(&bad));
	assert(nami_fdt_register_soc_resolver(&good));
}

static int short_reads;
static bool stub_short_start(void) { short_reads++; return true; }

/* A driver built before the table had its later members (SYS-62). */
static void
test_growing_tables(void)
{
	struct nami_demo_ops {
		NAMI_ABI_HEADER;
		bool (*start)(void);
		bool (*pet)(void);
		uint64_t late_value;
		void (*late_fn)(void);
	};
	const uint32_t older = (uint32_t)offsetof(struct nami_demo_ops, pet);
	struct nami_demo_ops full = {
		NAMI_OPS_INIT(1, struct nami_demo_ops),
		.start = stub_short_start,
		.late_value = 7,
	};
	struct nami_demo_ops t = full;
	const struct nami_demo_ops *in = &full, *got;

	got = NAMI_ABI_ADOPT("demo", in, 1u);
	assert(got == &full);                             /* equal: used in place */

	/* Shorter: copied, later members read as zero although the caller's storage is not. */
	t.struct_size = older;
	t.late_value = 0x55;
	in = &t;
	for (int i = 0; i < 20; i++) {                    /* one call site, one slot per content */
		got = NAMI_ABI_ADOPT("demo", in, 1u);
		assert(got != NULL && got != &t);
		assert(got->struct_size == older && got->start == stub_short_start);
		assert(got->pet == NULL && got->late_value == 0 && got->late_fn == NULL);
	}

	/* Header only: everything absent. */
	t.struct_size = 8u;
	got = NAMI_ABI_ADOPT("demo", in, 1u);
	assert(got != NULL && got->start == NULL);

	t.struct_size = 0u;
	assert(NAMI_ABI_ADOPT("demo", in, 1u) == NULL);
	t.struct_size = 4u;                               /* shorter than the header */
	assert(NAMI_ABI_ADOPT("demo", in, 1u) == NULL);
	t.struct_size = older + 4u;                       /* cuts a member in half */
	assert(NAMI_ABI_ADOPT("demo", in, 1u) == NULL);
	t.struct_size = (uint32_t)sizeof(t) + 8u;         /* longer */
	assert(NAMI_ABI_ADOPT("demo", in, 1u) == NULL);
	t.struct_size = older;
	t.abi_version = 2u;                               /* other version, even if shorter */
	assert(NAMI_ABI_ADOPT("demo", in, 1u) == NULL);
	in = NULL;
	assert(NAMI_ABI_ADOPT("demo", in, 1u) == NULL);
}

static void
test_growing_registrations(void)
{
	/* A shorter table still registers, and unregisters with the driver's own pointer. */
	nami_camera_reset_for_test();
	static struct nami_camera_ops cam = {
		NAMI_OPS_INIT(NAMI_CAMERA_OPS_ABI_VERSION, struct nami_camera_ops),
		.name = "old-cam",
		.flags = NAMI_CAM_OPS_F_NO_DEV,
	};
	cam.struct_size = (uint32_t)offsetof(struct nami_camera_ops, debug_cmd);
	assert(nami_camera_register_ops(&cam, NULL) == 0);
	assert(strcmp(nami_camera_driver_name(), "old-cam") == 0);
	nami_camera_unregister_ops(&cam);
	assert(!nami_camera_is_registered());

	/* Too short to carry flags: zero would mean "make a device node". */
	struct nami_camera_ops noflags = cam;
	noflags.struct_size = (uint32_t)offsetof(struct nami_camera_ops, flags);
	assert(nami_camera_register_ops(&noflags, NULL) == EINVAL);

	static struct nami_camera_isp_ops isp = {
		NAMI_OPS_INIT(NAMI_CAMERA_ISP_OPS_ABI_VERSION, struct nami_camera_isp_ops),
		.name = "old-isp",
	};
	isp.struct_size = (uint32_t)offsetof(struct nami_camera_isp_ops, get_status);
	assert(nami_camera_register_isp(&isp, NULL) == 0);
	assert(strcmp(nami_camera_isp_name(), "old-isp") == 0);
	nami_camera_unregister_isp(&isp);
	assert(strcmp(nami_camera_isp_name(), "none") == 0);

	/* Required members are still required from a shorter table. */
	nami_blkdev_reset_for_test();
	struct nami_blkdev_info info = { .block_size = 4096, .max_xfer_bytes = 65536 };
	struct nami_blkdev_ops blk = {
		NAMI_OPS_INIT(NAMI_BLKDEV_OPS_ABI_VERSION, struct nami_blkdev_ops),
		.name = "old-blk",
		.read_blocks = stub_blk_read,
		.write_blocks = stub_blk_write,
	};
	blk.struct_size = (uint32_t)offsetof(struct nami_blkdev_ops, write_blocks);
	assert(nami_blkdev_register(&blk, NULL, &info) == EINVAL);
	blk.struct_size = (uint32_t)offsetof(struct nami_blkdev_ops, flush);
	assert(nami_blkdev_register(&blk, NULL, &info) == 0);
	(void)stub_short_start;
}

int
main(void)
{
	test_growing_tables();
	test_growing_registrations();
	test_blkdev_abi();
	test_camera_and_isp_abi();
	test_display_panel_dpu_abi();
	test_video_abi();
	test_fdt_resolver_abi();
	printf("ALL NAMI ABI NEGATIVE+POSITIVE TESTS PASSED\n");
	return 0;
}
"""

CPP_TEST_HARNESS = r"""
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "nami_abi.h"
#include "nami_audio.h"
#include "nami_baseband.h"
#include "nami_battery.h"
#include "nami_blkdev.h"
#include "nami_bt.h"
#include "nami_camera.h"
#include "nami_cpufreq.h"
#include "nami_display.h"
#include "nami_fdt.h"
#include "nami_fw.h"
#include "nami_gpu.h"
#include "nami_haptic.h"
#include "nami_log.h"
#include "nami_nfc.h"
#include "nami_panel.h"
#include "nami_pmic.h"
#include "nami_sensors.h"
#include "nami_sleep.h"
#include "nami_touchid.h"
#include "nami_video.h"
#include "nami_wlan.h"

static const struct nami_dpu_ops cpp_dpu_ops = {
	NAMI_OPS_INIT(NAMI_DPU_OPS_ABI_VERSION, struct nami_dpu_ops),
	.name = "cpp-dpu",
	.present_surface = nullptr,
	.wait_vsync = nullptr,
	.set_power = nullptr,
	.send_dsi_cmd = nullptr,
	.get_caps = nullptr,
};

static const struct nami_display_ops cpp_disp_ops = {
	NAMI_OPS_INIT(NAMI_DISPLAY_OPS_ABI_VERSION, struct nami_display_ops),
	.logical_size = nullptr,
	.pace_trace_touch = nullptr,
	.touch_trace_event = nullptr,
};

static const struct nami_panel_ops cpp_panel_ops = {
	NAMI_OPS_INIT(NAMI_PANEL_OPS_ABI_VERSION, struct nami_panel_ops),
	.name = "cpp-panel",
	.compatible = nullptr,
	.probe = nullptr,
	.set_brightness = nullptr,
	.set_refresh_hz = nullptr,
	.blank = nullptr,
	.unblank = nullptr,
	.set_te2 = nullptr,
	.get_modes = nullptr,
	.get_backlight_caps = nullptr,
};

int
main()
{
	static_assert(offsetof(struct nami_dpu_ops, abi_version) == 0);
	static_assert(offsetof(struct nami_dpu_ops, struct_size) == 4);
	static_assert(offsetof(struct nami_amp_ops, abi_version) == 0);
	static_assert(offsetof(struct nami_amp_ops, struct_size) == 4);
	static_assert(offsetof(struct nami_fpc_irq_ops, abi_version) == 0);
	static_assert(offsetof(struct nami_fpc_irq_ops, struct_size) == 4);
	static_assert(offsetof(struct nami_torch_ops, abi_version) == 0);
	static_assert(offsetof(struct nami_torch_ops, struct_size) == 4);
	static_assert(offsetof(struct nami_gpu_pm_ops, abi_version) == 0);
	static_assert(offsetof(struct nami_gpu_pm_ops, struct_size) == 4);
	static_assert(offsetof(struct nami_gpu_surface_mem_ops, abi_version) == 0);
	static_assert(offsetof(struct nami_gpu_surface_mem_ops, struct_size) == 4);
	static_assert(offsetof(struct nami_sensor_ops, abi_version) == 0);
	static_assert(offsetof(struct nami_sensor_ops, struct_size) == 4);
	assert(cpp_dpu_ops.abi_version == NAMI_DPU_OPS_ABI_VERSION);
	assert(cpp_dpu_ops.struct_size == sizeof(struct nami_dpu_ops));
	assert(cpp_disp_ops.abi_version == NAMI_DISPLAY_OPS_ABI_VERSION);
	assert(cpp_disp_ops.struct_size == sizeof(struct nami_display_ops));
	assert(cpp_panel_ops.abi_version == NAMI_PANEL_OPS_ABI_VERSION);
	assert(cpp_panel_ops.struct_size == sizeof(struct nami_panel_ops));

	struct nami_display_caps dcaps{};
	NAMI_ABI_SET(&dcaps, NAMI_DISPLAY_CAPS_ABI_VERSION);
	assert(nami_abi_valid(&dcaps, dcaps.abi_version, dcaps.struct_size,
	    NAMI_DISPLAY_CAPS_ABI_VERSION, sizeof(dcaps), alignof(struct nami_display_caps)));
	std::printf("CPP20 NAMI ABI TEST PASSED\n");
	return 0;
}
"""


class TestNamiAbi(unittest.TestCase):
    def test_static_audit_tool(self) -> None:
        r = subprocess.run(
            ["python3", os.path.join(REPO_ROOT, "tools", "check-nami-abi.py"), "--check", "--verbose"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(r.returncode, 0, f"check-nami-abi.py failed:\n{r.stdout}\n{r.stderr}")
        self.assertIn("NAMI ABI AUDIT PASS", r.stdout)

    def test_host_c_negative_and_positive(self) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "no C compiler found")
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "test_abi.c")
            exe = os.path.join(td, "test_abi")
            with open(src, "w", encoding="utf-8") as f:
                f.write(C_TEST_HARNESS)
            cmd = [
                cc,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-DNAMI_ABI_HOST_LOG=1",
                "-DNAMI_FDT_WITH_BOARD_SCHEMA=1",
                f"-I{CORE_DIR}",
                f"-I{PEXPERT_ROOT}",
                f"-I{PEXPERT_INC}",
                src,
                os.path.join(CORE_DIR, "nami_blkdev.c"),
                os.path.join(CORE_DIR, "nami_camera.c"),
                os.path.join(CORE_DIR, "nami_display.c"),
                os.path.join(CORE_DIR, "nami_fdt.c"),
                os.path.join(CORE_DIR, "nami_video.c"),
                "-o",
                exe,
            ]
            c = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(c.returncode, 0, f"compile failed:\n{c.stderr}")

            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"test failed:\n{r.stdout}\n{r.stderr}")
            self.assertIn("ALL NAMI ABI NEGATIVE+POSITIVE TESTS PASSED", r.stdout)
            # Confirm diagnostic rejection lines were actually emitted on stderr!
            for tag in (
                "nami_blkdev_ops",
                "nami_camera_ops",
                "nami_camera_isp_ops",
                "nami_torch_ops",
                "nami_display_ops",
                "nami_dpu_ops",
                "nami_display_caps",
                "nami_panel_ops",
                "nami_video_ops",
                "nami_fdt_soc_resolver",
            ):
                self.assertIn(f"NAMI ABI: {tag} registration rejected:", r.stderr)

    def test_host_cpp20_headers(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        self.assertIsNotNone(cxx, "no C++ compiler found")
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "test_abi.cpp")
            exe = os.path.join(td, "test_abi_cpp")
            with open(src, "w", encoding="utf-8") as f:
                f.write(CPP_TEST_HARNESS)
            cmd = [
                cxx,
                "-std=gnu++20",
                "-Wall",
                "-Wextra",
                "-Werror",
                f"-I{CORE_DIR}",
                src,
                "-o",
                exe,
            ]
            c = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(c.returncode, 0, f"C++ compile failed:\n{c.stderr}")
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C++ test failed:\n{r.stdout}\n{r.stderr}")
            self.assertIn("CPP20 NAMI ABI TEST PASSED", r.stdout)


if __name__ == "__main__":
    unittest.main()
