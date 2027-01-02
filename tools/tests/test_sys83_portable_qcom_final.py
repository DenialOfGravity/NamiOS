#!/usr/bin/env python3
"""SYS-83 host unit & integration tests:
  - Final 4 Qualcomm kexts (QcomIPC, QcomWCN399x, QcomAudioADSP, QcomModemIPA)
    promoted to class = "portable" with KPI ABI v2, xnu_init = 0 B, zero _msleep
    imports, zero FROM_MACROS, and zero Private/Unsupported Apple imports.
  - 100% of all Qualcomm, Exynos, and peripheral driver kexts (41/43 registry
    kexts, 24/26 on Pixel 5) are now class = "portable", leaving ONLY
    NamiCoreCrypto and NamiAMFI as build-bound.
  - Real host C verification of the new additive KPI ABI v2 wrappers in
    core/nami_kpi.c: nami_kpi_cdevsw_setkqueueok, nami_kpi_aes128_cbc_decrypt,
    nami_kpi_selinfo_alloc, and nami_kpi_selinfo_free.
  - Real ARM64 .kext compilation with strict -Werror=incompatible-pointer-types
    and portable KPI allowlist checks for all 4 promoted kexts.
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

PROMOTED_KEXTS = ("QcomIPC", "QcomWCN399x", "QcomAudioADSP", "QcomModemIPA")
NEW_KPI_SYMBOLS = (
    "_nami_kpi_aes128_cbc_decrypt",
    "_nami_kpi_cdevsw_setkqueueok",
    "_nami_kpi_selinfo_alloc",
    "_nami_kpi_selinfo_free",
    "_nami_kpi_vnode_readdir64",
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
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct cdevsw { int tag; };
struct selinfo { uint64_t a, b; int cleared; };
typedef struct { uint8_t key[16]; } aes_decrypt_ctx;

#define Z_WAITOK 0x1
#define Z_ZERO   0x2

static int g_kq_maj = -1, g_kq_flags = -1;
static int g_sel_allocs = 0, g_sel_clears = 0, g_sel_frees = 0;
static int g_aes_key_calls = 0, g_aes_cbc_calls = 0, g_aes_null_iv = 0;

static int cdevsw_setkqueueok(int maj, const struct cdevsw *csw, int extra_flags) {
	(void)csw;
	g_kq_maj = maj;
	g_kq_flags = extra_flags;
	return 0;
}

static void selthreadclear(struct selinfo *si) {
	if (si) {
		si->cleared = 1;
		g_sel_clears++;
	}
}

#define kalloc_type(T, flags) ((T *)calloc(1, sizeof(T)))
#define kfree_type(T, p) do { g_sel_frees++; free(p); } while (0)

static int aes_decrypt_key128(const unsigned char *key, aes_decrypt_ctx cx[1]) {
	g_aes_key_calls++;
	memcpy(cx[0].key, key, 16);
	return 0;
}

static int aes_decrypt_cbc(const unsigned char *in_blk, const unsigned char *in_iv,
    unsigned int num_blk, unsigned char *out_blk, aes_decrypt_ctx cx[1]) {
	g_aes_cbc_calls++;
	if (in_iv == NULL) {
		g_aes_null_iv++;
	}
	for (unsigned int b = 0; b < num_blk; b++) {
		for (int i = 0; i < 16; i++) {
			uint8_t ivb = in_iv ? in_iv[i] : 0u;
			out_blk[b * 16 + i] = (uint8_t)(in_blk[b * 16 + i] ^ cx[0].key[i] ^ ivb);
		}
	}
	return 0;
}

@FUNCS@

int main(void) {
	struct cdevsw sw = { 42 };
	int r_kq = nami_kpi_cdevsw_setkqueueok(7, &sw, 3);
	printf("kq=%d,%d,%d\n", r_kq, g_kq_maj, g_kq_flags);

	struct selinfo *si = nami_kpi_selinfo_alloc();
	if (si != NULL) g_sel_allocs++;
	nami_kpi_selinfo_free(NULL);
	nami_kpi_selinfo_free(si);
	printf("sel=%d,%d,%d\n", g_sel_allocs, g_sel_clears, g_sel_frees);

	uint8_t key[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
	uint8_t iv[16]  = {16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1};
	uint8_t in[16]  = {0xaa,0xbb,0xcc,0xdd,0,1,2,3,4,5,6,7,8,9,10,11};
	uint8_t out1[16], out2[16];
	int r_bad = nami_kpi_aes128_cbc_decrypt(NULL, NULL, in, out1, 1);
	int r_zero = nami_kpi_aes128_cbc_decrypt(key, NULL, in, out1, 0);
	int r_ecb = nami_kpi_aes128_cbc_decrypt(key, NULL, in, out1, 1);
	int r_cbc = nami_kpi_aes128_cbc_decrypt(key, iv, in, out2, 1);
	int ok_ecb = (out1[0] == (uint8_t)(0xaa ^ 1)) ? 1 : 0;
	int ok_cbc = (out2[0] == (uint8_t)(0xaa ^ 1 ^ 16)) ? 1 : 0;
	printf("aes=%d,%d,%d,%d ok=%d,%d calls=%d,%d,%d\n",
	    r_bad == EINVAL ? 1 : 0, r_zero == EINVAL ? 1 : 0,
	    r_ecb, r_cbc, ok_ecb, ok_cbc,
	    g_aes_key_calls, g_aes_cbc_calls, g_aes_null_iv);
	return 0;
}
"""


class TestSys83PortableQcomFinal(unittest.TestCase):
    def test_100_percent_of_hardware_driver_kexts_are_portable(self):
        reg = bdk.load_kext_registry(REPO)
        self.assertGreaterEqual(len(reg), 44)

        for name in PROMOTED_KEXTS:
            kd = reg[name]
            self.assertEqual(kd["class"], "portable", f"{name} must be class = 'portable'")
            self.assertEqual(kd["kpi_abi_version"], 2, f"{name} must target KPI ABI v2")

        self.assertTrue(reg["QcomIPC"]["platform"])
        self.assertEqual(reg["QcomIPC"]["platform_abi_version"], 1)
        self.assertEqual(reg["QcomIPC"]["depends"], ["QcomSoC"])
        self.assertEqual(set(reg["QcomWCN399x"]["depends"]), {"QcomSoC", "QcomIPC"})
        self.assertEqual(set(reg["QcomAudioADSP"]["depends"]), {"QcomSoC", "QcomIPC"})
        self.assertEqual(reg["QcomModemIPA"]["depends"], ["QcomIPC"])

        # Landmark milestone: ONLY NamiCoreCrypto and NamiAMFI remain build-bound!
        build_bound = sorted(n for n, kd in reg.items() if kd["class"] != "portable")
        self.assertEqual(build_bound, ["NamiAMFI", "NamiCoreCrypto"])
        portable = [n for n, kd in reg.items() if kd["class"] == "portable"]
        self.assertEqual(len(portable), len(reg) - 2)

        # Redfin device pack: 24/26 portable
        sync = bdk.check_all_devices_kexts_sync(repo_root=REPO)
        by_dev = {d["device"]: d for d in sync["devices"]}
        redfin_kexts = by_dev["redfin"]["kexts"]
        self.assertEqual(len(redfin_kexts), 26)
        redfin_portable = [n for n in redfin_kexts if reg[n]["class"] == "portable"]
        self.assertEqual(len(redfin_portable), 24)

        active, deprecated = nkl.parse_core_exports_file(CORE_EXPORTS)
        port_allow = nkl.load_kpi_allowlist(portable=True, strict=True)
        for sym in NEW_KPI_SYMBOLS:
            self.assertIn(sym, active, f"{sym} missing from active tools/nami-core.exports")
            self.assertNotIn(sym, deprecated)
            self.assertTrue(port_allow(sym), f"{sym} rejected by strict portable allowlist")

    @unittest.skipUnless(CC, "needs a host C compiler")
    def test_sys83_kpi_wrappers_on_host(self):
        funcs = "\n".join(
            extract_function(KPI_C, fn)
            for fn in (
                "nami_kpi_cdevsw_setkqueueok",
                "nami_kpi_selinfo_alloc",
                "nami_kpi_selinfo_free",
                "nami_kpi_aes128_cbc_decrypt",
            )
        )
        src = HOST_KPI_HARNESS.replace("@FUNCS@", funcs)
        with tempfile.TemporaryDirectory(prefix="sys83-c-") as td:
            cpath = Path(td) / "main.c"
            exe = Path(td) / "t"
            cpath.write_text(src, encoding="utf-8")
            subprocess.run(
                [CC, "-std=gnu11", "-O2", "-Wall", "-Werror", str(cpath), "-o", str(exe)],
                check=True,
            )
            out = subprocess.run(
                [str(exe)], check=True, capture_output=True, text=True, timeout=30
            ).stdout.splitlines()

        for expected in (
            "kq=0,7,3",
            "sel=1,1,1",
            "aes=1,1,0,0 ok=1,1 calls=2,2,1",
        ):
            self.assertIn(expected, out)

    def test_all_four_promoted_kexts_compile_portable_strict_zero_xnu_init(self):
        try:
            mk.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        reg = bdk.load_kext_registry(REPO)
        port_allow = nkl.load_kpi_allowlist(portable=True, strict=True)
        forbid_macros = nkl.FROM_MACROS - nkl.PORTABLE_RUNTIME_HELPERS
        strict_flags = [
            "-Werror=incompatible-pointer-types",
            "-Wno-error=incompatible-pointer-types-discards-qualifiers",
            "-Werror=int-conversion",
            "-Werror=implicit-function-declaration",
        ]

        with tempfile.TemporaryDirectory(prefix="sys83-arm64-") as td:
            td_path = Path(td)

            # 1. Build portable platform kext QcomSoC
            soc_kd = reg["QcomSoC"]
            soc_out = td_path / "QcomSoC.kext"
            mk.compile_kext(
                [REPO / s for s in soc_kd["sources"]],
                soc_out,
                bundle_meta=("QcomSoC", soc_kd["version"]),
                platform=True,
                kext_class="portable",
                kernel_uuid=None,
                extra_cflags=list(soc_kd.get("extra_cflags") or []),
                in_tree=True,
                check_kpi=True,
            )
            _, soc_syms = nkl.parse_macho_object(soc_out.read_bytes())
            soc_defined = {s.name for s in soc_syms if s.n_sect != 0 and (s.n_type & 0x01)}

            # 2. Build portable platform kext QcomIPC depending on QcomSoC
            ipc_kd = reg["QcomIPC"]
            ipc_out = td_path / "QcomIPC.kext"
            mk.compile_kext(
                [REPO / s for s in ipc_kd["sources"]],
                ipc_out,
                bundle_meta=("QcomIPC", ipc_kd["version"]),
                platform=True,
                kext_class="portable",
                kernel_uuid=None,
                dep_kexts=[soc_out],
                extra_cflags=list(ipc_kd.get("extra_cflags") or []) + strict_flags,
                in_tree=True,
                check_kpi=True,
            )
            ipc_meta = nkl.read_kext_meta(ipc_out)
            self.assertEqual(ipc_meta["class"], "portable")
            self.assertIsNone(ipc_meta["kernel_uuid"])
            self.assertEqual(ipc_meta["kpi_abi_version"], 2)
            self.assertEqual(ipc_meta["platform_provides"], {"QcomIPC": 1})
            self.assertEqual(ipc_meta["platform_requires"], {"QcomSoC": 2})

            ipc_secs, ipc_syms = nkl.parse_macho_object(ipc_out.read_bytes())
            ipc_xnu_init = sum(
                s.size for s in ipc_secs if s.sectname in ("__init_entry_set", "__mod_init_func")
            )
            self.assertEqual(ipc_xnu_init, 0, f"QcomIPC xnu_init must be 0 B, got {ipc_xnu_init}")
            ipc_undef = {s.name for s in ipc_syms if s.n_sect == 0 and (s.n_type & 0x0e) == 0}
            self.assertNotIn("_msleep", ipc_undef)
            self.assertEqual(ipc_undef & forbid_macros, set())
            self.assertEqual(sorted(s for s in (ipc_undef - soc_defined) if not port_allow(s)), [])

            ipc_defined = {s.name for s in ipc_syms if s.n_sect != 0 and (s.n_type & 0x01)}
            plat_defined = soc_defined | ipc_defined

            # 3. Build portable consumer kexts QcomWCN399x, QcomAudioADSP, QcomModemIPA
            expected_reqs = {
                "QcomWCN399x": {"QcomSoC": 2, "QcomIPC": 1},
                "QcomAudioADSP": {"QcomSoC": 2, "QcomIPC": 1},
                "QcomModemIPA": {"QcomIPC": 1},
            }
            for name in ("QcomWCN399x", "QcomAudioADSP", "QcomModemIPA"):
                kd = reg[name]
                out = td_path / f"{name}.kext"
                deps = [soc_out, ipc_out] if "QcomSoC" in kd["depends"] else [ipc_out]
                mk.compile_kext(
                    [REPO / s for s in kd["sources"]],
                    out,
                    bundle_meta=(name, kd["version"]),
                    platform=False,
                    kext_class="portable",
                    kernel_uuid=None,
                    dep_kexts=deps,
                    extra_cflags=list(kd.get("extra_cflags") or []) + strict_flags,
                    in_tree=True,
                    check_kpi=True,
                )
                meta = nkl.read_kext_meta(out)
                self.assertEqual(meta["class"], "portable", name)
                self.assertIsNone(meta["kernel_uuid"], name)
                self.assertEqual(meta["kpi_abi_version"], 2, name)
                self.assertEqual(meta["platform_requires"], expected_reqs[name], name)

                secs, syms = nkl.parse_macho_object(out.read_bytes())
                xnu_init = sum(
                    s.size for s in secs if s.sectname in ("__init_entry_set", "__mod_init_func")
                )
                self.assertEqual(xnu_init, 0, f"{name} xnu_init must be 0 B, got {xnu_init}")

                undef = {s.name for s in syms if s.n_sect == 0 and (s.n_type & 0x0e) == 0}
                self.assertNotIn("_msleep", undef, f"{name} must use nami_kpi_mtx_sleep*, not msleep()")
                self.assertEqual(
                    undef & forbid_macros,
                    set(),
                    f"{name} imported forbidden FROM_MACROS: {sorted(undef & forbid_macros)}",
                )
                disallowed = sorted(s for s in (undef - plat_defined) if not port_allow(s))
                self.assertEqual(
                    disallowed,
                    [],
                    f"{name} imported non-portable symbols: {disallowed}",
                )


if __name__ == "__main__":
    unittest.main()
