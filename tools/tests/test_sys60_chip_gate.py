#!/usr/bin/env python3
"""SYS-60: the SM7250-only camera, video and display blocks start on an SM7250 and on nothing else.

Compiles the real decision (qcom/nami_qcom_chip.h, on core/nami_fdt.c) and the real init and register
functions, cut out of the driver sources, against stubs that count hardware maps, registrations, threads and
register accesses. Blocks too tied to IOKit or to their register code to compile here are checked in the
source: the chip is asked before the first thing that reaches hardware.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SRC = REPO / "xnu" / "src"
CORE = SRC / "bsd" / "dev" / "nami" / "core"
QCOM = SRC / "bsd" / "dev" / "nami" / "qcom"
IOKIT_NAMI = SRC / "iokit" / "Kernel" / "arm" / "nami"
IOQCOM = IOKIT_NAMI / "qcom"

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_sys46_qcom_datadriven import build_dtb, cstr_list  # noqa: E402


def function(path: Path, name: str) -> str:
    """The definition of `name`, from its return type to the closing brace in column 0."""
    text = path.read_text()
    m = re.search(rf"^{re.escape(name)}\([^;]*?\)\n\{{\n.*?^\}}\n", text, re.M | re.S)
    assert m, f"{name} not found in {path.name}"
    head = text[:m.start()].rstrip("\n").rsplit("\n", 1)[-1]
    return head.replace('extern "C" ', "") + "\n" + m.group(0)


HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <stdbool.h>
#include "nami_qcom_chip.h"
#include "nami_mdss_profile.h"
#include "nami_venus_profile.h"

extern void nami_qcom_sm7250_profile_init(void);

static const char *board_soc = "";
const char *nami_board_soc(void) { return board_soc; }
const char *nami_board_codename(void) { return ""; }
bool nami_soc_pa(nami_pa_id_t id, uint64_t *pa) { (void)id; *pa = 0x1000; return true; }

static int logs, registered, threads, reads, writes, published;
#define SAY(...) (logs++)
#define ICP_SAY SAY
#define SV_SAY SAY
#define IOLog SAY
#define a6_log SAY
#define printf_gate SAY
#define strlcpy(d, s, n) snprintf(d, n, "%s", s)
typedef int kern_return_t; typedef void *thread_t;
#define KERN_SUCCESS 0
static int kernel_thread_start(void *f, void *a, thread_t *t) { (void)f; (void)a; *t = 0; threads++; return 0; }
#define thread_deallocate(t) ((void)(t))
static bool PE_parse_boot_argn(const char *n, void *v, int sz)
{
	(void)sz;
	if (!strcmp(n, "sweetcam") || !strcmp(n, "sweetfbflip")) { *(uint32_t *)v = strcmp(n, "sweetcam") ? 1 : 2; return true; }
	return false;
}

/* camera processor */
static void *nami_kpi_mtx_alloc(const char *name) { (void)name; return (void *)1; }
static void *sweet_icp_lock;
static void sweet_icp_register_sysctls(void) {}
static struct { char status[64]; } icp;
static int icp_mode = 1;
static void *icp_boot_thread;
static const int sweet_icp_isp_ops;
#define nami_camera_register_isp(o, c) (registered++, 0)
/* camera */
static void *sweet_cam_lock, *sweet_cam_common_lock, *sweet_cam_smmu_mtx, *ios_lock;
static void sweet_cam_register_sysctls(void) {}
static struct { uint32_t mode; } cm;
static uint32_t camdev = 1;
static struct { uint32_t flags; } sweet_cam_ops;
#define NAMI_CAM_OPS_F_NO_DEV 1u
#define nami_camera_register_ops(o, c) (registered++, 0)
static void *cam_thread;
/* video */
static void *sv_lock;
static void sv_register_sysctls(void) {}
static struct { int owner, win_cb, etag_next; struct { int slot; } np_saved; } sv;
static bool sv_initialized;
static int sv_kernel_on = 1;
static const int sv_video_ops;
static const struct nami_venus_profile *sv_prof;
static bool sv_prof_probed;
static const char *sv_prof_decline_reason;
#define nami_video_register_ops(o, c) (registered++, 0)
/* scaler (SYS-79b: pure-C backend in qcom/nami_mdss_m2scaler.c) */
typedef void IOLock;
static const struct nami_mdss_profile *sweet_m2_mdss_prof;
static bool sweet_m2_mdss_probed;
static const int mdss_m2scaler_ops;
static void *m2_get_hw_lock(void) { return (void *)&mdss_m2scaler_ops; }
#define nami_m2scaler_register_ops(o, c) (registered++, 0)
#define nami_iface_decline(iface, why) ((void)(iface), (void)(why))
#define IOLockAlloc() ((IOLock *)&mdss_m2scaler_ops)
/* display registers and the table the GPU driver flips through */
static const struct nami_mdss_profile *sweet_mdss_prof;
static bool sweet_mdss_prof_probed;
#define MDP_WINDOW 0x200000u
#define MDP_DMA(n) 0u
#define MDP_VIG(n) 0u
#define MDP_CTL(n) 0u
#define MDP_CTL_FLUSH 0u
#define MDP_FLUSH_DMA0 1u
#define MDP_FLUSH_VIG01 2u
#define SSPP_OUT_SIZE 0x0cu
#define SSPP_SRC0 0x14u
#define SSPP_YSTRIDE0 0x24u
static inline uint32_t sweet_mdp_pipe_base(uint32_t p) { return p < 2 ? MDP_VIG(p) : MDP_DMA(p - 2); }
static struct nami_mdss_warm_pipes sweet_flip_warm;
static bool sweet_flip_warm_probed;
static void sweet_flip_take(void) {}
static void sweet_flip_give(void) {}
static void nami_fb_sysctl_register(void) {}
#define NAMI_IO_MAP_DEVICE 0
#define NAMI_IO_MAP_PERMANENT 0
static int maps;
static uintptr_t nami_kpi_io_map(uint64_t pa, uint64_t len, int how)
{
	static unsigned char window[MDP_WINDOW];
	(void)pa; (void)len; (void)how; maps++; return (uintptr_t)window;
}
static volatile uint8_t *sweet_mdp_window_va;
static uint64_t sweet_mdp_window_pa;
static void sweet_mmio_enter(const char *what, uint64_t pa) { (void)pa; if (!strcmp(what, "mdp_rd")) reads++; else writes++; }
#define sweet_mmio_exit() ((void)0)
#define nami_mmio_enter sweet_mmio_enter
#define nami_mmio_exit sweet_mmio_exit
static bool sweet_flip_on_dma;
static IOLock *sweet_flip_lock_get(void) { return IOLockAlloc(); }
struct nami_display_gpu_ops { bool (*flip)(uint64_t, uint64_t); int (*flip_state)(void); };
static struct nami_display_gpu_ops sweet_fb_gpu_ops;
static const struct nami_display_gpu_ops *display_gpu;
static bool sweet_fb_gpu_flip(uint64_t from, uint64_t to) { (void)from; (void)to; return true; }
static int sweet_fb_gpu_flip_state(void) { return 0; }
static const int sweet_fb_display_ops;
static const int mdss_fb_hw_ops;
static bool fb_hw_registered;
static bool mdss_has_flip(void *ctx);
static int nami_fb_hw_register(const void *ops, void *ctx) { (void)ops; (void)ctx; fb_hw_registered = true; registered++; return 0; }
static void nami_fb_sysctl_register(void) {}
static bool nami_fb_hw_has_flip(void) { return fb_hw_registered && mdss_has_flip(NULL); }
#define nami_display_register(o) ((void)(o))
static void sweet_fb_cmd(const char *a, const char *e) { (void)a; (void)e; }
#define nami_poke_register_p_fallback(fn) ((void)(fn))
static void nami_display_gpu_register(const struct nami_display_gpu_ops *o) { display_gpu = o; }
static const struct nami_display_gpu_ops *nami_display_gpu(void) { return display_gpu; }
#define A6_FB_BUF_OFF 0x1000u
static int fb_flip = -1;
#define __unused __attribute__((unused))

#define printf(...) SAY(__VA_ARGS__)
@FUNCTIONS@
#undef printf

int main(int argc, char **argv)
{
	nami_qcom_sm7250_profile_init();
	board_soc = argv[1];
	if (argc > 2) {
		static unsigned char blob[4096];
		FILE *f = fopen(argv[2], "rb");
		size_t n = fread(blob, 1, sizeof(blob), f);
		fclose(f);
		if (!nami_fdt_init_blob(blob, n)) return 2;
	}
	printf("chip=%d\n", nami_qcom_chip_is_sm7250());
#define RUN(name, call) do { logs = registered = threads = reads = writes = published = maps = 0; call; \
	printf("%s logs=%d registered=%d threads=%d reads=%d writes=%d published=%d maps=%d\n", \
	    name, logs, registered, threads, reads, writes, published, maps); } while (0)
	RUN("icp", sweet_icp_init());
	RUN("cam", sweet_cam_init());
	RUN("venus", sweet_venus_init());
	RUN("m2scaler", nami_mdss_m2scaler_init());
	RUN("mdp", (sweet_mdp_wr(0x100, 1), (void)sweet_mdp_rd(0x100)));
	RUN("stride", sweet_fb_panel_stride(4352));
	RUN("flip", (nami_mdss_fb_init(), sweet_fb_register_hooks(), published = fb_flip_on()));
	return 0;
}
"""

COMPILED = [
    (QCOM / "nami_icp.c", "sweet_icp_init"),
    (QCOM / "nami_cam.c", "sweet_cam_init"),
    (QCOM / "nami_venus.c", "sv_venus_profile"),
    (QCOM / "nami_venus.c", "sweet_venus_init"),
    (QCOM / "nami_mdss_m2scaler.c", "sweet_m2_profile"),
    (QCOM / "nami_mdss_m2scaler.c", "nami_mdss_m2scaler_init"),
    (QCOM / "nami_mdss_fb.c", "sweet_mdss_profile"),
    (QCOM / "nami_mdss_fb.c", "sweet_mdp_reg"),
    (QCOM / "nami_mdss_fb.c", "sweet_mdp_rd"),
    (QCOM / "nami_mdss_fb.c", "sweet_mdp_wr"),
    (QCOM / "nami_mdss_fb.c", "sweet_fb_probe_warm_pipes_locked"),
    (QCOM / "nami_mdss_fb.c", "sweet_fb_panel_stride"),
    (QCOM / "nami_mdss_fb.c", "mdss_has_flip"),
    (QCOM / "nami_mdss_fb.c", "nami_mdss_fb_init"),
    (IOKIT_NAMI / "NamiFramebuffer.cpp", "sweet_fb_register_hooks"),
    (QCOM / "nami_qcom_gpu.c", "fb_flip_on"),
]

SM7250 = {
    "redfin": ("sm7250", ["google,redfin-sm7250", "qcom,sm7250"]),
    "bramble": ("sm7250", ["google,bramble-sm7250", "qcom,sm7250"]),
    "barbet": ("sm7250", ["google,barbet-sm7250", "qcom,sm7250"]),
    "base tree only": ("sm7250", ["qcom,lito-mtp", "qcom,lito", "qcom,mtp"]),
    "image only": ("sm7250", None),
    "image and a tree naming no Qualcomm chip": ("sm7250", ["google,redfin"]),
    "phone tree only": ("", ["google,redfin-sm7250", "qcom,sm7250"]),
}
OTHER = {
    "sunfish": ("sm7150", ["google,sunfish", "qcom,sdmmagpie"]),
    "sunfish, image only": ("sm7150", None),
    "sunfish, tree only": ("", ["qcom,sm7150"]),
    "flame": ("sm8150", ["google,flame", "qcom,sm8150"]),
    "flame, image only": ("sm8150", None),
    "flame, tree only": ("", ["qcom,msmnile"]),
    "unknown chip": ("sm9999", None),
    "unknown chip, tree": ("", ["qcom,kona"]),
    "SM7250 image on an SM8150": ("sm7250", ["qcom,sm8150"]),
    "SM7150 image on an SM7250": ("sm7150", ["qcom,sm7250"]),
    "nothing to go by": ("", None),
}


@unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "no host C compiler")
class ChipGate(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        cut = "\n".join(function(p, n) for p, n in COMPILED)
        # ARM barriers mean nothing to the host compiler
        src = HARNESS.replace("@FUNCTIONS@", re.sub(r"__asm__ volatile \([^;]*\);", "", cut))
        (d / "gate.c").write_text(src)
        cls.exe = d / "gate"
        cc = shutil.which("clang") or shutil.which("cc")
        r = subprocess.run(
            [cc, "-std=gnu11", "-o", str(cls.exe), str(d / "gate.c"),
             str(CORE / "nami_fdt.c"), str(CORE / "nami_profile.c"),
             str(QCOM / "nami_qcom_sm7250_profile.c"),
             "-I", str(CORE), "-I", str(QCOM), "-I", str(SRC / "pexpert")],
            capture_output=True, text=True)
        assert r.returncode == 0, r.stderr

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_chip(self, soc, compat):
        args = [str(self.exe), soc]
        if compat is not None:
            dtb = Path(self.tmp.name) / "t.dtb"
            dtb.write_bytes(build_dtb(("", [("compatible", cstr_list(*compat))], [])))
            args.append(str(dtb))
        out = subprocess.run(args, capture_output=True, text=True, check=True).stdout.splitlines()
        res = {}
        for line in out[1:]:
            name, *kv = line.split()
            res[name] = {k: int(v) for k, v in (x.split("=") for x in kv)}
        return out[0] == "chip=1", res

    def test_sm7250_starts(self):
        for case, (soc, compat) in SM7250.items():
            with self.subTest(case):
                known, r = self.run_chip(soc, compat)
                self.assertTrue(known)
                self.assertEqual((r["icp"]["registered"], r["icp"]["threads"]), (1, 1))
                self.assertEqual((r["cam"]["registered"], r["cam"]["threads"]), (1, 1))
                self.assertEqual(r["venus"]["registered"], 1)
                self.assertEqual(r["m2scaler"]["registered"], 1)
                self.assertEqual((r["mdp"]["reads"], r["mdp"]["writes"]), (1, 1))
                self.assertGreater(r["stride"]["writes"], 0)
                self.assertEqual(r["flip"]["published"], 1)
                self.assertEqual(r["flip"]["registered"], 1)

    def test_others_decline_with_one_line(self):
        for case, (soc, compat) in OTHER.items():
            with self.subTest(case):
                known, r = self.run_chip(soc, compat)
                self.assertFalse(known)
                for block, c in r.items():
                    self.assertEqual(
                        (c["registered"], c["threads"], c["reads"], c["writes"], c["published"], c["maps"]),
                        (0, 0, 0, 0, 0, 0), block)
                for block in ("icp", "cam", "venus", "m2scaler"):
                    self.assertEqual(r[block]["logs"], 1, block)

    def test_device_packs(self):
        """What each image says its chip is, from the device.toml mkadt.py packs."""
        got = {}
        for toml in sorted((REPO / "devices").glob("*/device.toml")):
            soc = tomllib.loads(toml.read_text())["device"]["soc"]
            got[toml.parent.name] = self.run_chip(soc, None)[0]
        self.assertEqual({k: got[k] for k in ("redfin", "bramble", "barbet", "sunfish", "flame")},
                         {"redfin": True, "bramble": True, "barbet": True, "sunfish": False, "flame": False})


class GateComesFirst(unittest.TestCase):
    """The blocks not compiled above: the chip question stands before anything that reaches hardware."""

    HARDWARE = re.compile(
        r"nami_soc_pa|io_map|sweet_fb_board_pa|register_|kernel_thread_start|icp_bufs_alloc|"
        r"\biwr\(|\bird\(|sweet_mdp_(rd|wr)\b|ml_io_map|sweet_mdp\.lock|icp_power_up")

    def check(self, path: Path, name: str, gate: str = "nami_qcom_chip_is_sm7250"):
        body = function(path, name)
        at = body.find(gate)
        self.assertGreaterEqual(at, 0, f"{name} does not ask")
        first = self.HARDWARE.search(body)
        if first:
            self.assertLess(at, first.start(), f"{name} reaches {first.group(0)} before asking")

    def test_camera_and_video(self):
        self.check(QCOM / "nami_icp.c", "icp_bringup_locked")
        self.check(QCOM / "nami_cam.c", "cam_common_maps_locked")
        self.check(QCOM / "nami_ife.c", "nami_ife_clocks_up")
        self.check(QCOM / "nami_venus.c", "sv_map_mmio", "sv_venus_profile")
        self.check(IOKIT_NAMI / "NamiVenus.cpp", "nami_venus_publish", "nami_video_is_registered")

    def test_display(self):
        fb_c = QCOM / "nami_mdss_fb.c"
        fb_cpp = IOKIT_NAMI / "NamiFramebuffer.cpp"
        self.check(QCOM / "nami_mdss_m2scaler.c", "mdss_m2scaler_blit", "sweet_m2_profile")
        self.check(IOKIT_NAMI / "NamiM2Scaler.cpp", "nami_m2scaler_publish", "nami_m2scaler_is_registered")
        self.check(fb_c, "nami_mdss_fb_init", "sweet_mdss_profile")
        self.check(fb_c, "mdss_fb_probe", "sweet_mdss_profile")
        self.check(fb_c, "sweet_fb_vsync_irq", "sweet_mdss_profile")
        self.check(fb_c, "mdss_dsi_init", "sweet_mdss_profile")
        self.check(fb_c, "mdss_mdp_cmd", "sweet_mdss_profile")
        for name in ("AppleCLCD::blStart", "AppleCLCD::setHz", "AppleCLCD::mdpCmd"):
            self.check(fb_cpp, name, "!fHasHwDpu")
        self.check(fb_cpp, "sweet_scan_set", "!fb->fHasHwDpu")
        start = function(fb_cpp, "AppleCLCD::start")
        self.assertIn("fHasHwDpu = (nami_fb_hw_probe(&fHwInfo) == 0)", start)
        self.assertEqual(start.count("fHasHwDpu ="), 1)
        inner = function(fb_cpp, "AppleCLCD::presentInner")
        for call in ("presentCPU(rec)", "presentGPU(rec)"):
            line = next(ln for ln in inner.splitlines() if call in ln)
            self.assertIn("fHasHwDpu &&", line)


if __name__ == "__main__":
    unittest.main()
