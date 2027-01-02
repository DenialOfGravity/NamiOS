#!/usr/bin/env python3
"""SYS-82 host unit & integration tests:
  - QcomSoC, QcomVenus, QcomCamera, and QcomAdrenoA6xx promoted to class = "portable"
    with KPI ABI v2, xnu_init = 0 B, zero FROM_MACROS, and zero private XNU imports.
  - Real host C verification of the 5 new additive KPI ABI v2 wrappers in
    core/nami_kpi.c: nami_kpi_mtx_sleep, nami_kpi_mtx_sleep_deadline,
    nami_kpi_rootfs_ready, nami_kpi_panic_active, nami_kpi_strnstr, plus the
    legacy "kern" sysctl parent lookup in nami_kpi_sysctl_parent.
  - Real ARM64 .kext compilation and strict portable KPI allowlist checks for all 4 kexts.
"""
from __future__ import annotations

import importlib.util
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
TOOLS = REPO / "tools"
CORE = REPO / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
KPI_C = CORE / "nami_kpi.c"
CORE_EXPORTS = TOOLS / "nami-core.exports"
CC = shutil.which("clang") or shutil.which("gcc")

PROMOTED_KEXTS = ("QcomSoC", "QcomVenus", "QcomCamera", "QcomAdrenoA6xx")
NEW_KPI_SYMBOLS = (
    "_nami_kpi_mtx_sleep",
    "_nami_kpi_mtx_sleep_deadline",
    "_nami_kpi_panic_active",
    "_nami_kpi_rootfs_ready",
    "_nami_kpi_strnstr",
)


def _load(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nkl = _load("nami_kext_link", TOOLS / "nami-kext-link.py")
mk = _load("mk_nami_kext", TOOLS / "mk-nami-kext.py")
bdk = _load("build_device_kexts", TOOLS / "build-device-kexts.py")


def extract_function(path: Path, name: str) -> str:
    text = path.read_text(encoding="utf-8")
    m = re.search(rf"^{re.escape(name)}\([^;]*?\)\n\{{\n.*?^\}}\n", text, re.M | re.S)
    assert m, f"{name} not found in {path.name}"
    head = text[: m.start()].rstrip("\n").rsplit("\n", 1)[-1]
    return head + "\n" + m.group(0)


HOST_KPI_HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef void *event_t;
typedef int   wait_result_t;
typedef int   wait_interrupt_t;
typedef struct lck_mtx lck_mtx_t;
typedef struct nami_kpi_mtx *nami_kpi_mtx_t;
typedef void *vnode_t;

#define NULLVP ((vnode_t)NULL)
#define THREAD_AWAKENED 0
#define THREAD_TIMED_OUT 1
#define THREAD_UNINT 0
#define LCK_SLEEP_DEFAULT 0

static int g_fake_mtx_obj;
static int g_sleep_calls;
static int g_sleep_dl_calls;
static uint64_t g_last_dl;

static wait_result_t lck_mtx_sleep(lck_mtx_t *lck, int action, event_t ev, wait_interrupt_t intr) {
	(void)lck; (void)action; (void)ev; (void)intr;
	g_sleep_calls++;
	return THREAD_AWAKENED;
}

static wait_result_t lck_mtx_sleep_deadline(lck_mtx_t *lck, int action, event_t ev,
    wait_interrupt_t intr, uint64_t dl) {
	(void)lck; (void)action; (void)ev; (void)intr;
	g_sleep_dl_calls++;
	g_last_dl = dl;
	return THREAD_TIMED_OUT;
}

static vnode_t rootvnode = NULLVP;
static unsigned g_fake_panic = 0u;
static unsigned panic_active(void) { return g_fake_panic; }

static char *strnstr(const char *s, const char *find, size_t slen) {
	char c = *find++;
	if (c == '\0') return (char *)s;
	size_t len = strlen(find);
	for (;;) {
		char sc;
		do {
			if (slen-- < 1 || (sc = *s++) == '\0') return NULL;
		} while (sc != c);
		if (len > slen) return NULL;
		if (strncmp(s, find, len) == 0) return (char *)(s - 1);
	}
}

struct sysctl_oid_list { int tag; };
static struct sysctl_oid_list
    sysctl__nami_board_children = {1}, sysctl__nami_gpu_children = {2},
    sysctl__nami_display_children = {3}, sysctl__nami_power_children = {4},
    sysctl__nami_sched_children = {5}, sysctl__nami_ufs_children = {6},
    sysctl__nami_usb_children = {7}, sysctl__nami_net_children = {8},
    sysctl__nami_audio_children = {9}, sysctl__nami_cam_children = {10},
    sysctl__nami_input_children = {11}, sysctl__nami_sec_children = {12},
    sysctl__nami_debug_children = {13}, sysctl__nami_children = {14},
    sysctl__kern_children = {15};

@FUNCS@

int main(void) {
	int chan = 0;
	wait_result_t r0 = nami_kpi_mtx_sleep(NULL, &chan, THREAD_UNINT);
	wait_result_t r1 = nami_kpi_mtx_sleep((nami_kpi_mtx_t)&g_fake_mtx_obj, &chan, THREAD_UNINT);
	wait_result_t r2 = nami_kpi_mtx_sleep_deadline(NULL, &chan, THREAD_UNINT, 999ULL);
	wait_result_t r3 = nami_kpi_mtx_sleep_deadline((nami_kpi_mtx_t)&g_fake_mtx_obj, &chan, THREAD_UNINT, 12345ULL);
	printf("sleep=%d,%d,%d,%d calls=%d,%d dl=%llu\n",
	    r0, r1, r2, r3, g_sleep_calls, g_sleep_dl_calls, (unsigned long long)g_last_dl);

	int rf0 = nami_kpi_rootfs_ready() ? 1 : 0;
	rootvnode = (vnode_t)&chan;
	int rf1 = nami_kpi_rootfs_ready() ? 1 : 0;
	printf("rootfs=%d,%d\n", rf0, rf1);

	int p0 = nami_kpi_panic_active() ? 1 : 0;
	g_fake_panic = 1u;
	int p1 = nami_kpi_panic_active() ? 1 : 0;
	printf("panic=%d,%d\n", p0, p1);

	const char *hay = "com.apple.PosterBoard";
	char *h1 = nami_kpi_strnstr(hay, "Poster", 21);
	char *h2 = nami_kpi_strnstr(hay, "Poster", 12);
	char *h3 = nami_kpi_strnstr(NULL, "Poster", 10);
	printf("strnstr=%d,%d,%d\n",
	    (h1 != NULL && strcmp(h1, "PosterBoard") == 0) ? 1 : 0,
	    h2 == NULL ? 1 : 0,
	    h3 == NULL ? 1 : 0);

	struct sysctl_oid_list *kp = nami_kpi_sysctl_parent("kern");
	struct sysctl_oid_list *gp = nami_kpi_sysctl_parent("gpu");
	struct sysctl_oid_list *bp = nami_kpi_sysctl_parent("nope");
	printf("parent=%d,%d,%d\n", kp ? kp->tag : 0, gp ? gp->tag : 0, bp ? bp->tag : 0);
	return 0;
}
"""


class TestSys82PortableQcomKexts(unittest.TestCase):
    def test_manifests_and_core_exports(self):
        reg = bdk.load_kext_registry(REPO)
        for name in PROMOTED_KEXTS:
            kd = reg[name]
            self.assertEqual(kd["class"], "portable", f"{name} must be class = 'portable'")
            self.assertEqual(kd["kpi_abi_version"], 2, f"{name} must target KPI ABI v2")

        self.assertTrue(reg["QcomSoC"]["platform"])
        self.assertEqual(reg["QcomSoC"]["platform_abi_version"], 2)
        self.assertEqual(reg["QcomSoC"]["depends"], [])
        for name in ("QcomVenus", "QcomCamera", "QcomAdrenoA6xx"):
            self.assertEqual(reg[name]["depends"], ["QcomSoC"])

        active, deprecated = nkl.parse_core_exports_file(CORE_EXPORTS)
        port_allow = nkl.load_kpi_allowlist(portable=True)
        for sym in NEW_KPI_SYMBOLS:
            self.assertIn(sym, active, f"{sym} missing from active tools/nami-core.exports")
            self.assertNotIn(sym, deprecated)
            self.assertTrue(port_allow(sym), f"{sym} rejected by portable allowlist")

    @unittest.skipUnless(CC, "needs a host C compiler")
    def test_sys82_kpi_wrappers_on_host(self):
        funcs = "\n".join(
            extract_function(KPI_C, fn)
            for fn in (
                "nami_kpi_mtx_sleep",
                "nami_kpi_mtx_sleep_deadline",
                "nami_kpi_rootfs_ready",
                "nami_kpi_panic_active",
                "nami_kpi_strnstr",
                "nami_kpi_sysctl_parent",
            )
        )
        src = HOST_KPI_HARNESS.replace("@FUNCS@", funcs)
        with tempfile.TemporaryDirectory(prefix="sys82-c-") as td:
            cpath = Path(td) / "main.c"
            exe = Path(td) / "t"
            cpath.write_text(src, encoding="utf-8")
            subprocess.run([CC, "-std=gnu11", "-O2", "-Wall", "-Werror", str(cpath), "-o", str(exe)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30).stdout.splitlines()

        for expected in (
            "sleep=0,0,0,1 calls=1,1 dl=12345",
            "rootfs=0,1",
            "panic=0,1",
            "strnstr=1,1,1",
            "parent=15,2,0",
        ):
            self.assertIn(expected, out)

    def test_all_four_promoted_kexts_compile_portable_zero_xnu_init_zero_private_imports(self):
        try:
            mk.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        reg = bdk.load_kext_registry(REPO)
        port_allow = nkl.load_kpi_allowlist(portable=True)
        forbid_macros = nkl.FROM_MACROS - nkl.PORTABLE_RUNTIME_HELPERS

        with tempfile.TemporaryDirectory(prefix="sys82-arm64-") as td:
            td_path = Path(td)
            strict_ptr_flags = [
                "-Werror=incompatible-pointer-types",
                "-Wno-error=incompatible-pointer-types-discards-qualifiers",
            ]
            # 1. Build portable platform kext QcomSoC first
            soc_kd = reg["QcomSoC"]
            soc_out = td_path / "QcomSoC.kext"
            mk.compile_kext(
                [REPO / s for s in soc_kd["sources"]],
                soc_out,
                bundle_meta=("QcomSoC", soc_kd["version"]),
                platform=True,
                kext_class="portable",
                kernel_uuid=None,
                extra_cflags=list(soc_kd.get("extra_cflags") or []) + strict_ptr_flags,
                in_tree=True,
                check_kpi=True,
            )
            soc_meta = nkl.read_kext_meta(soc_out)
            self.assertEqual(soc_meta["class"], "portable")
            self.assertIsNone(soc_meta["kernel_uuid"])
            self.assertEqual(soc_meta["kpi_abi_version"], 2)
            self.assertEqual(soc_meta["platform_provides"], {"QcomSoC": 2})

            soc_secs, soc_syms = nkl.parse_macho_object(soc_out.read_bytes())
            soc_xnu_init = sum(
                s.size for s in soc_secs if s.sectname in ("__init_entry_set", "__mod_init_func")
            )
            self.assertEqual(soc_xnu_init, 0, f"QcomSoC must have xnu_init == 0 B, got {soc_xnu_init}")
            fdt_sz = sum(s.size for s in soc_secs if s.sectname == "__nami_fdt")
            self.assertEqual(fdt_sz, 32, f"QcomSoC must preserve 32 B __nami_fdt early resolver, got {fdt_sz}")

            soc_undef = {s.name for s in soc_syms if s.n_sect == 0 and (s.n_type & 0x0e) == 0}
            self.assertEqual(soc_undef & forbid_macros, set())
            self.assertNotIn("_msleep", soc_undef)
            self.assertEqual(sorted(s for s in soc_undef if not port_allow(s)), [])

            soc_defined = {s.name for s in soc_syms if s.n_sect != 0 and (s.n_type & 0x01)}

            # 2. Build portable consumer kexts depending on portable QcomSoC
            for name in ("QcomVenus", "QcomCamera", "QcomAdrenoA6xx"):
                kd = reg[name]
                out = td_path / f"{name}.kext"
                mk.compile_kext(
                    [REPO / s for s in kd["sources"]],
                    out,
                    bundle_meta=(name, kd["version"]),
                    platform=False,
                    kext_class="portable",
                    kernel_uuid=None,
                    dep_kexts=[soc_out],
                    extra_cflags=list(kd.get("extra_cflags") or []) + strict_ptr_flags,
                    in_tree=True,
                    check_kpi=True,
                )
                meta = nkl.read_kext_meta(out)
                self.assertEqual(meta["class"], "portable", name)
                self.assertIsNone(meta["kernel_uuid"], name)
                self.assertEqual(meta["kpi_abi_version"], 2, name)
                self.assertEqual(meta["platform_requires"], {"QcomSoC": 2}, name)

                secs, syms = nkl.parse_macho_object(out.read_bytes())
                xnu_init = sum(
                    s.size for s in secs if s.sectname in ("__init_entry_set", "__mod_init_func")
                )
                self.assertEqual(xnu_init, 0, f"{name} must have xnu_init == 0 B, got {xnu_init}")

                undef = {s.name for s in syms if s.n_sect == 0 and (s.n_type & 0x0e) == 0}
                self.assertNotIn("_msleep", undef, f"{name} must use nami_kpi_mtx_sleep*, not msleep()")
                self.assertEqual(
                    undef & forbid_macros,
                    set(),
                    f"{name} imported forbidden FROM_MACROS: {sorted(undef & forbid_macros)}",
                )
                non_plat = undef - soc_defined
                disallowed = sorted(s for s in non_plat if not port_allow(s))
                self.assertEqual(
                    disallowed,
                    [],
                    f"{name} imported non-portable symbols: {disallowed}",
                )


if __name__ == "__main__":
    unittest.main()
