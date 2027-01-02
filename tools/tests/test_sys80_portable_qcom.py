#!/usr/bin/env python3
"""SYS-80 host unit & integration tests:
  - QcomPMU, QcomStorageUFS, QcomUSB, and QcomDisplayMDSS promoted to class = "portable"
    with KPI ABI v2, xnu_init = 0 B, zero FROM_MACROS, and zero private XNU imports.
  - Real host C verification of the 4 new vendor-neutral portable KPI wrappers in
    core/nami_kpi.c: nami_kpi_cpu_number, nami_kpi_preemption_level,
    nami_kpi_adt_get_prop, and nami_kpi_ifnet_ioctl_gifmedia.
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

PROMOTED_KEXTS = ("QcomPMU", "QcomStorageUFS", "QcomUSB", "QcomDisplayMDSS")
NEW_KPI_SYMBOLS = (
    "_nami_kpi_adt_get_prop",
    "_nami_kpi_cpu_number",
    "_nami_kpi_ifnet_ioctl_gifmedia",
    "_nami_kpi_preemption_level",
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

#define EINVAL     22
#define EOPNOTSUPP 45
#define EFAULT     14
#define kSuccess   0
#define kError     (-1)

typedef void     *DTEntry;
typedef uint64_t  user_addr_t;
#define USER_ADDR_NULL ((user_addr_t)0)
#define CAST_USER_ADDR_T(p) ((user_addr_t)(uintptr_t)(p))

#define SIOCGIFMEDIA32 0xc0286938UL
#define SIOCGIFMEDIA64 0xc02c6938UL
#define SIOCSIFFLAGS   0x80206910UL

struct ifmediareq {
	char ifm_name[16];
	int  ifm_current;
	int  ifm_mask;
	int  ifm_status;
	int  ifm_active;
	int  ifm_count;
};
struct ifmediareq32 {
	char     ifm_name[16];
	int      ifm_current;
	int      ifm_mask;
	int      ifm_status;
	int      ifm_active;
	int      ifm_count;
	uint32_t ifmu_ulist;
};
struct ifmediareq64 {
	char        ifm_name[16];
	int         ifm_current;
	int         ifm_mask;
	int         ifm_status;
	int         ifm_active;
	int         ifm_count;
	user_addr_t ifmu_ulist;
};

static int g_fake_cpu = 5;
static int g_fake_preempt = 2;
static int cpu_number(void) { return g_fake_cpu; }
static int get_preemption_level(void) { return g_fake_preempt; }

static const uint64_t g_fake_ufs_reg[2] = { 0x1d84000ULL, 0x3000ULL };
static int g_fake_node_tag = 42;

static int SecureDTLookupEntry(const DTEntry base, const char *path, DTEntry *entry) {
	(void)base;
	if (strcmp(path, "/nami-ufs") == 0) {
		*entry = &g_fake_node_tag;
		return kSuccess;
	}
	return kError;
}

static int SecureDTGetProperty(const DTEntry entry, const char *prop, const void **val, unsigned int *sz) {
	if (entry == &g_fake_node_tag && strcmp(prop, "reg") == 0) {
		*val = g_fake_ufs_reg;
		*sz = (unsigned int)sizeof(g_fake_ufs_reg);
		return kSuccess;
	}
	return kError;
}

static int g_copyout_calls;
static size_t g_copyout_bytes;
static int g_copyout_buf[4];
static int copyout(const void *kaddr, user_addr_t uaddr, size_t len) {
	if (uaddr == 0xdeadbeefULL) {
		return EFAULT;
	}
	g_copyout_calls++;
	g_copyout_bytes = len;
	memcpy(g_copyout_buf, kaddr, len);
	return 0;
}

@FUNCS@

int main(void) {
	/* 1. cpu_number & preemption_level */
	printf("cpu=%d preempt=%d\n", nami_kpi_cpu_number(), nami_kpi_preemption_level());

	/* 2. adt_get_prop: hit, missing node, missing prop, null args */
	const void *d = NULL;
	uint32_t sz = 0;
	bool ok1 = nami_kpi_adt_get_prop("/nami-ufs", "reg", &d, &sz);
	const uint64_t *reg = (const uint64_t *)d;
	printf("adt_ok=%d pa=0x%llx sz=%u\n", ok1 ? 1 : 0,
	    ok1 ? (unsigned long long)reg[0] : 0ULL, sz);
	printf("adt_miss_node=%d adt_miss_prop=%d adt_null=%d\n",
	    nami_kpi_adt_get_prop("/missing", "reg", &d, &sz) ? 1 : 0,
	    nami_kpi_adt_get_prop("/nami-ufs", "nope", &d, &sz) ? 1 : 0,
	    nami_kpi_adt_get_prop(NULL, "reg", &d, &sz) ? 1 : 0);

	/* 3. ifnet_ioctl_gifmedia: non-gifmedia, null data, 64-bit count-only, 64-bit copyout, 32-bit copyout, EFAULT */
	int media[2] = { 0x22, 0x26 };
	struct ifmediareq64 req64;
	memset(&req64, 0, sizeof(req64));
	printf("non_gif=%d null_data=%d\n",
	    nami_kpi_ifnet_ioctl_gifmedia(SIOCSIFFLAGS, &req64, 0x22, 0x26, 3, media, 2),
	    nami_kpi_ifnet_ioctl_gifmedia(SIOCGIFMEDIA64, NULL, 0x22, 0x26, 3, media, 2));

	/* 64-bit count query (ulist == 0) */
	req64.ifm_count = 0;
	req64.ifmu_ulist = USER_ADDR_NULL;
	int r64_q = nami_kpi_ifnet_ioctl_gifmedia(SIOCGIFMEDIA64, &req64, 0x22, 0x26, 3, media, 2);
	printf("q64=%d cur=0x%x act=0x%x st=%d cnt=%d co=%d\n",
	    r64_q, req64.ifm_current, req64.ifm_active, req64.ifm_status, req64.ifm_count, g_copyout_calls);

	/* 64-bit copyout capped by caller ifm_count=1 while reporting full media_count=2 */
	req64.ifm_count = 1;
	req64.ifmu_ulist = 0x10000ULL;
	int r64_c = nami_kpi_ifnet_ioctl_gifmedia(SIOCGIFMEDIA64, &req64, 0x22, 0x26, 3, media, 2);
	printf("c64=%d cnt=%d co=%d bytes=%zu v0=0x%x\n",
	    r64_c, req64.ifm_count, g_copyout_calls, g_copyout_bytes, g_copyout_buf[0]);

	/* 32-bit copyout */
	struct ifmediareq32 req32;
	memset(&req32, 0, sizeof(req32));
	req32.ifm_count = 4;
	req32.ifmu_ulist = 0x20000U;
	int r32_c = nami_kpi_ifnet_ioctl_gifmedia(SIOCGIFMEDIA32, &req32, 0x22, 0x22, 1, media, 2);
	printf("c32=%d cnt=%d bytes=%zu v0=0x%x v1=0x%x\n",
	    r32_c, req32.ifm_count, g_copyout_bytes, g_copyout_buf[0], g_copyout_buf[1]);

	/* EFAULT propagation */
	req64.ifm_count = 1;
	req64.ifmu_ulist = 0xdeadbeefULL;
	int r_ef = nami_kpi_ifnet_ioctl_gifmedia(SIOCGIFMEDIA64, &req64, 0x22, 0x26, 3, media, 1);
	printf("efault=%d\n", r_ef);
	return 0;
}
"""


class TestSys80PortableQcomKexts(unittest.TestCase):
    def test_manifests_and_core_exports(self):
        reg = bdk.load_kext_registry(REPO)
        for name in PROMOTED_KEXTS:
            kd = reg[name]
            self.assertEqual(kd["class"], "portable", f"{name} must be class = 'portable'")
            self.assertEqual(kd["kpi_abi_version"], 2, f"{name} must target KPI ABI v2")
        self.assertEqual(reg["QcomPMU"]["depends"], [])
        for name in ("QcomStorageUFS", "QcomUSB", "QcomDisplayMDSS"):
            self.assertEqual(reg[name]["depends"], ["QcomSoC"])

        active, deprecated = nkl.parse_core_exports_file(CORE_EXPORTS)
        port_allow = nkl.load_kpi_allowlist(portable=True)
        for sym in NEW_KPI_SYMBOLS:
            self.assertIn(sym, active, f"{sym} missing from active tools/nami-core.exports")
            self.assertNotIn(sym, deprecated)
            self.assertTrue(port_allow(sym), f"{sym} rejected by portable allowlist")

        # Existing USB/net/VFS wrappers promoted out of BSD_KERNEL_PRIVATE stay active
        for sym in ("_nami_kpi_dlil_post_link_event", "_nami_kpi_proto_plumb", "_nami_kpi_vfs_sync"):
            self.assertIn(sym, active)
            self.assertTrue(port_allow(sym))

    @unittest.skipUnless(CC, "needs a host C compiler")
    def test_sys80_kpi_wrappers_on_host(self):
        funcs = "\n".join(
            extract_function(KPI_C, fn)
            for fn in (
                "nami_kpi_cpu_number",
                "nami_kpi_preemption_level",
                "nami_kpi_adt_get_prop",
                "nami_kpi_ifnet_ioctl_gifmedia",
            )
        )
        src = HOST_KPI_HARNESS.replace("@FUNCS@", funcs)
        with tempfile.TemporaryDirectory(prefix="sys80-c-") as td:
            cpath = Path(td) / "main.c"
            exe = Path(td) / "t"
            cpath.write_text(src, encoding="utf-8")
            subprocess.run([CC, "-std=gnu11", "-O2", "-Wall", "-Werror", str(cpath), "-o", str(exe)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30).stdout.splitlines()

        for expected in (
            "cpu=5 preempt=2",
            "adt_ok=1 pa=0x1d84000 sz=16",
            "adt_miss_node=0 adt_miss_prop=0 adt_null=0",
            "non_gif=45 null_data=22",
            "q64=0 cur=0x22 act=0x26 st=3 cnt=2 co=0",
            "c64=0 cnt=2 co=1 bytes=4 v0=0x22",
            "c32=0 cnt=2 bytes=8 v0=0x22 v1=0x26",
            "efault=14",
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

        with tempfile.TemporaryDirectory(prefix="sys80-arm64-") as td:
            td_path = Path(td)
            # Build QcomSoC once as platform dep for QcomStorageUFS/QcomUSB/QcomDisplayMDSS
            qcom_soc_kd = reg["QcomSoC"]
            qcom_soc_out = td_path / "QcomSoC.kext"
            mk.compile_kext(
                [REPO / s for s in qcom_soc_kd["sources"]],
                qcom_soc_out,
                bundle_meta=("QcomSoC", qcom_soc_kd["version"]),
                platform=True,
                kext_class=qcom_soc_kd["class"],
                kernel_uuid=None,
                extra_cflags=qcom_soc_kd.get("extra_cflags"),
                in_tree=True,
                check_kpi=True,
            )
            _, soc_syms = nkl.parse_macho_object(qcom_soc_out.read_bytes())
            soc_defined = {s.name for s in soc_syms if s.n_sect != 0 and (s.n_type & 0x01)}

            for name in PROMOTED_KEXTS:
                kd = reg[name]
                out = td_path / f"{name}.kext"
                deps = [qcom_soc_out] if "QcomSoC" in kd["depends"] else []
                mk.compile_kext(
                    [REPO / s for s in kd["sources"]],
                    out,
                    bundle_meta=(name, kd["version"]),
                    platform=False,
                    kext_class="portable",
                    kernel_uuid=None,
                    dep_kexts=deps,
                    in_tree=True,
                    check_kpi=True,
                )
                meta = nkl.read_kext_meta(out)
                self.assertEqual(meta["class"], "portable", name)
                self.assertIsNone(meta["kernel_uuid"], name)
                self.assertEqual(meta["kpi_abi_version"], 2, name)

                secs, syms = nkl.parse_macho_object(out.read_bytes())
                xnu_init = sum(
                    s.size for s in secs if s.sectname in ("__init_entry_set", "__mod_init_func")
                )
                self.assertEqual(xnu_init, 0, f"{name} must have xnu_init == 0 B, got {xnu_init}")

                undef = {s.name for s in syms if s.n_sect == 0 and (s.n_type & 0x0e) == 0}
                self.assertEqual(
                    undef & forbid_macros,
                    set(),
                    f"{name} imported forbidden FROM_MACROS: {sorted(undef & forbid_macros)}",
                )
                non_plat = undef - (soc_defined if deps else set())
                disallowed = sorted(s for s in non_plat if not port_allow(s))
                self.assertEqual(
                    disallowed,
                    [],
                    f"{name} imported non-portable symbols: {disallowed}",
                )


if __name__ == "__main__":
    unittest.main()
