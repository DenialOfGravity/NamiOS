#!/usr/bin/env python3
"""SYS-72 host unit & integration tests: splitting QcomSoC into SoC fabric, leaf
device kexts (QcomStorageUFS, QcomUSB, QcomThermal, QcomPMU, QcomQSEE), QcomSMMU,
and QcomIPC (versioned second platform kext depending one-way on QcomSoC).
"""
from __future__ import annotations

import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
QCOM_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"


def _load(name: str, filename: str):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, TOOLS_DIR / filename)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nl = _load("nami_links_sys72", "nami_links.py")
nkl = _load("nami_kext_link", "nami-kext-link.py")
mk = _load("mk_nami_kext", "mk-nami-kext.py")
bdk = _load("build_device_kexts_sys72", "build-device-kexts.py")
kv = _load("kext_version_sys72", "kext_version.py")

LEAF_KEXTS = (
    "QcomStorageUFS",
    "QcomUSB",
    "QcomThermal",
    "QcomPMU",
    "QcomQSEE",
    "QcomSMMU",
)
STANDALONE_QCOM_KEXTS = ("QcomSoC", "QcomPMU", "QcomSMMU")
QCOM_DEVICES = ("redfin", "barbet", "bramble", "sunfish", "flame")


def _find_nodrivers_kernel() -> tuple[Path | None, Path | None]:
    """Find a local NAMI_NO_DRIVERS=1 kernel that exports current core/ symbols."""
    candidates: list[Path] = []
    for var in ("NAMI_SYS72_KERNEL", "NAMI_TEST_KERNEL"):
        env_k = os.environ.get(var)
        if env_k:
            candidates.append(Path(env_k).expanduser())
    home = Path.home()
    xnu_nodrivers = Path(
        os.environ.get("NAMI_XNU_BUILD_DIR")
        or (home / "redfin27-build/work/xnu-nodrivers")
    )
    for slot in (xnu_nodrivers, home / "redfin27-build/work/xnu-nodrivers-slot-1"):
        for rel in (
            "dst/System/Library/Kernels/kernel.release.nami",
            "dst/System/Library/Kernels/kernel.development.nami",
            "build/xnu.obj/kernel.release.nami",
            "build/xnu.obj/kernel.development.nami",
        ):
            candidates.append(slot / rel)
    for cand in candidates:
        if not cand.is_file():
            continue
        try:
            ksyms, kabi = nkl.extract_kernel_symbols(cand)
        except Exception:
            continue
        if (
            kabi == 2
            and "_nami_rpmb_register" in ksyms
            and "_nami_blkdev_recovery_level" in ksyms
        ):
            xnu_build = xnu_nodrivers
            if (xnu_build / "build/xnu.obj/EXPORT_HDRS").is_dir():
                return cand, xnu_build
            return cand, None
    return None, None


class TestSys72ManifestAndGraphContracts(unittest.TestCase):
    def test_qcomsoc_and_qcomipc_platform_manifests_match_headers(self):
        reg = bdk.load_kext_registry(REPO_ROOT)

        soc = reg["QcomSoC"]
        self.assertTrue(soc["platform"])
        self.assertEqual(soc["depends"], [])
        self.assertEqual(len(soc["sources"]), 9)
        self.assertIn("-DNAMI_QCOM_SOC_PROVIDER=1", soc["extra_cflags"])
        soc_hdr = (QCOM_DIR / "nami_qcom_soc.h").read_text(encoding="utf-8")
        m_soc = re.search(r"#\s*define\s+NAMI_QCOM_SOC_ABI_VERSION\s+(\d+)u?\b", soc_hdr)
        self.assertIsNotNone(m_soc)
        self.assertEqual(soc["platform_abi_version"], int(m_soc.group(1)))
        self.assertGreaterEqual(soc["platform_abi_version"], 2)

        ipc = reg["QcomIPC"]
        self.assertTrue(ipc["platform"])
        self.assertEqual(ipc["depends"], ["QcomSoC"])
        self.assertEqual(len(ipc["sources"]), 4)
        self.assertIn("-DNAMI_QCOM_IPC_PROVIDER=1", ipc["extra_cflags"])
        ipc_hdr = (QCOM_DIR / "nami_qcom_ipc.h").read_text(encoding="utf-8")
        m_ipc = re.search(r"#\s*define\s+NAMI_QCOM_IPC_ABI_VERSION\s+(\d+)u?\b", ipc_hdr)
        self.assertIsNotNone(m_ipc)
        self.assertEqual(ipc["platform_abi_version"], int(m_ipc.group(1)))
        self.assertEqual(ipc["platform_abi_version"], 1)

    def test_leaf_and_smmu_kexts_have_zero_incoming_dependents_and_zero_cycles(self):
        reg = bdk.load_kext_registry(REPO_ROOT)
        declared = {n: set(kd["depends"]) for n, kd in reg.items()}
        platform = {n for n, kd in reg.items() if kd["platform"]}
        self.assertEqual(platform, {"QcomSoC", "QcomIPC", "ExynosSoC"})

        allowed = nl.read_allowed_links()
        self.assertEqual(allowed, set(), f"layer-audit.allow must stay empty, got {allowed}")
        self.assertEqual(nl.link_errors(declared, platform, allowed), [])

        for leaf in LEAF_KEXTS:
            self.assertIn(leaf, reg)
            self.assertFalse(reg[leaf]["platform"], f"{leaf} must not be marked platform = true")
            incoming = sorted(n for n, deps in declared.items() if leaf in deps)
            self.assertEqual(incoming, [], f"{leaf} must have 0 incoming dependents, got {incoming}")

        self.assertEqual(reg["QcomPMU"]["depends"], [])
        self.assertEqual(reg["QcomSMMU"]["depends"], [])
        self.assertEqual(reg["QcomModemIPA"]["depends"], ["QcomIPC"])
        self.assertEqual(set(reg["QcomAudioADSP"]["depends"]), {"QcomSoC", "QcomIPC"})
        self.assertEqual(set(reg["QcomWCN399x"]["depends"]), {"QcomSoC", "QcomIPC"})

    def test_all_six_device_packs_sync_versions_and_headroom(self):
        sync = bdk.check_all_devices_kexts_sync(repo_root=REPO_ROOT)
        self.assertEqual(sync["device_count"], 6)
        self.assertEqual(sync["registry_count"], 48)
        by_dev = {d["device"]: d for d in sync["devices"]}

        for dev in QCOM_DEVICES:
            kset = set(by_dev[dev]["kexts"])
            self.assertLessEqual(len(kset), nkl.NAMI_KEXT_MAX_BUNDLED)
            for k in ("QcomSoC", "QcomIPC", *LEAF_KEXTS):
                self.assertIn(k, kset, f"{dev} missing {k}")

        # Non-Qualcomm cheetah stays clean (zero Qcom* kexts)
        self.assertEqual(
            set(by_dev["cheetah"]["kexts"]),
            {
                "NamiCoreCrypto",
                "NamiAMFI",
                "ExynosSoC",
                "ExynosSysMMU",
                "ExynosDisplayDECON",
                "ExynosPCIeDWC",
                "ExynosUSB",
                "ExynosThermalTMU",
                "ExynosCPUFreq",
                "MaliG710CSF",
                "NamiPanelS6E3HC4",
                "NamiPMICMax77759",
                "NamiTouchSynapticsTCM",
                "NamiHapticCS40L26",
            },
        )

        # Versions check passes cleanly
        vres = kv.check_kext_versions(REPO_ROOT)
        self.assertEqual(vres["total"], 48)

        # core/nami_iface.c tracks nami_rpmb_ops
        iface_c = (CORE_DIR / "nami_iface.c").read_text(encoding="utf-8")
        self.assertIn('"nami_rpmb_ops"', iface_c)

    def test_core_blkdev_recovery_level_and_rpmb_broker_c_unit(self):
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nami_blkdev.h"

static int g_rec_level = 0;
static int g_rpmb_mode = 1;
static int g_xfer_calls = 0;

static int dummy_read(void *ctx, uint64_t lba, uint32_t cnt, void *buf) {
    (void)ctx; (void)lba; (void)cnt; (void)buf; return 0;
}
static int dummy_write(void *ctx, uint64_t lba, uint32_t cnt, const void *buf) {
    (void)ctx; (void)lba; (void)cnt; (void)buf; return 0;
}
static int dummy_rec(void *ctx) { (void)ctx; return g_rec_level; }

static int r_mode(void) { return g_rpmb_mode; }
static int r_set(int m) { int p = g_rpmb_mode; g_rpmb_mode = m; return p; }
static int r_info(uint32_t *sh, uint32_t *rw) {
    if (sh) *sh = 128u;
    if (rw) *rw = 16u;
    return 0;
}
static int r_xfer(uint32_t op, uint32_t nf, uint32_t rwc, const uint8_t *in_f,
                  uint8_t *out_f, uint32_t *out_nf, int32_t *err_out,
                  uint32_t *scsi_st, uint8_t sense[18]) {
    (void)op; (void)rwc; (void)in_f; (void)out_f; (void)sense;
    g_xfer_calls++;
    if (out_nf) *out_nf = nf;
    if (err_out) *err_out = 0;
    if (scsi_st) *scsi_st = 0;
    return 0;
}

int main(void) {
    nami_blkdev_reset_for_test();

    /* Unregistered safe defaults */
    assert(nami_blkdev_recovery_level() == 0);
    assert(nami_rpmb_mode() == 0);
    assert(nami_rpmb_set_mode(2) == -1);
    uint32_t sh = 0, rw = 0;
    assert(nami_rpmb_info(&sh, &rw) == ENXIO);
    assert(nami_rpmb_xfer(1, 1, 0, NULL, NULL, NULL, NULL, NULL, NULL) == ENOTSUP);

    /* Register blkdev with recovery_level tail op */
    struct nami_blkdev_ops bops = {
        NAMI_OPS_INIT(NAMI_BLKDEV_OPS_ABI_VERSION, struct nami_blkdev_ops),
        .name = "test-ufs",
        .read_blocks = dummy_read,
        .write_blocks = dummy_write,
        .recovery_level = dummy_rec,
    };
    struct nami_blkdev_info binfo = { .block_size = 4096, .max_xfer_bytes = 65536 };
    assert(nami_blkdev_register(&bops, NULL, &binfo) == 0);
    g_rec_level = 3;
    assert(nami_blkdev_recovery_level() == 3);
    g_rec_level = 1;
    assert(nami_blkdev_recovery_level() == 1);

    /* Bad RPMB ABI version is rejected */
    struct nami_rpmb_ops bad_rops = {
        NAMI_OPS_INIT(99u, struct nami_rpmb_ops),
        .name = "bad", .mode = r_mode, .set_mode = r_set, .info = r_info, .xfer = r_xfer,
    };
    assert(nami_rpmb_register(&bad_rops) == EINVAL);
    assert(nami_rpmb_mode() == 0);

    /* Valid RPMB registration dispatches cleanly */
    struct nami_rpmb_ops rops = {
        NAMI_OPS_INIT(NAMI_RPMB_OPS_ABI_VERSION, struct nami_rpmb_ops),
        .name = "ufs-rpmb", .mode = r_mode, .set_mode = r_set, .info = r_info, .xfer = r_xfer,
    };
    assert(nami_rpmb_register(&rops) == 0);
    assert(nami_rpmb_mode() == 1);
    assert(nami_rpmb_set_mode(2) == 1);
    assert(nami_rpmb_mode() == 2);
    assert(nami_rpmb_info(&sh, &rw) == 0 && sh == 128u && rw == 16u);
    uint32_t got = 0;
    assert(nami_rpmb_xfer(1, 2, 0, NULL, NULL, &got, NULL, NULL, NULL) == 0);
    assert(got == 2 && g_xfer_calls == 1);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="sys72-cunit-") as td:
            tdp = Path(td)
            src = tdp / "test_blk_rpmb.c"
            exe = tdp / "test_blk_rpmb"
            src.write_text(harness, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}",
                str(src),
                str(CORE_DIR / "nami_blkdev.c"),
                "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            r2 = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r2.returncode, 0, r2.stderr)


class TestSys72BuiltKextsResilience(unittest.TestCase):
    """Cross-compiled redfin 25-kext integration checks: links, ABI, standalone & leaf omission."""

    def setUp(self):
        try:
            mk.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        self.kernel, self.xnu_build = _find_nodrivers_kernel()
        if self.kernel is None or self.xnu_build is None:
            self.skipTest("SYS-72 NAMI_NO_DRIVERS=1 base kernel not built locally")
        self.tmp = tempfile.TemporaryDirectory(prefix="sys72-build-")
        self.out_dir = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)

    def test_redfin_26_kexts_imports_resilience_and_dep_masks(self):
        summary = bdk.build_device_kexts(
            "redfin",
            self.out_dir,
            kernel_path=self.kernel,
            xnu_build_dir=self.xnu_build,
            repo_root=REPO_ROOT,
            verify_sync=True,
        )
        self.assertEqual(len(summary["kexts"]), 26)
        self.assertEqual(summary["prelink_check"]["count"], 26)

        kext_map = {Path(p).stem: Path(p) for p in summary["kexts"]}
        ksyms, _ = nkl.extract_kernel_symbols(self.kernel)
        parsed = [nkl.parse_kext(kext_map[n]) for n in sorted(kext_map)]
        imports = nl.peer_imports(parsed, ksyms.exported)

        reg = bdk.load_kext_registry(REPO_ROOT)
        declared = {n: set(reg[n]["depends"]) for n in kext_map}
        platform = {k.meta_name for k in parsed if k.meta_flags & nkl.NAMI_KEXT_F_PLATFORM}
        self.assertEqual(platform, {"QcomSoC", "QcomIPC"})
        self.assertEqual(nl.import_errors(imports, declared, platform, set()), [])
        self.assertEqual(nl.platform_abi_errors(parsed, imports), [])

        # Exact peer-import shape
        self.assertEqual(imports["QcomSoC"], {})
        self.assertEqual(imports["QcomPMU"], {})
        self.assertEqual(imports["QcomSMMU"], {})
        self.assertEqual(set(imports["QcomIPC"]), {"QcomSoC"})
        self.assertEqual(set(imports["QcomModemIPA"]), {"QcomIPC"})
        self.assertEqual(set(imports["QcomAudioADSP"]), {"QcomSoC", "QcomIPC"})
        self.assertEqual(set(imports["QcomWCN399x"]), {"QcomSoC", "QcomIPC"})

        # Standalone prelink of QcomSoC, QcomSMMU, and QcomPMU individually
        for solo in STANDALONE_QCOM_KEXTS:
            _, sinfo = nkl.prelink_kexts(self.kernel, [kext_map[solo]], base_va=0xFFFFFE0008000000)
            self.assertEqual(sinfo["count"], 1)
            self.assertEqual(sinfo["kexts"][0]["peer_imports"], 0, solo)

        # Boot-without-leaf-kext resilience: drop each leaf/SMMU kext individually AND all 6 together
        all_names = sorted(kext_map)
        for drop in LEAF_KEXTS:
            subset = [kext_map[n] for n in all_names if n != drop]
            _, info = nkl.prelink_kexts(
                self.kernel,
                subset,
                base_va=0xFFFFFE0008000000,
                depends_map={n: declared[n] for n in all_names if n != drop},
            )
            self.assertEqual(info["count"], len(all_names) - 1, f"failed omitting {drop}")

        no_leaves = [kext_map[n] for n in all_names if n not in LEAF_KEXTS]
        blob_nl, info_nl = nkl.prelink_kexts(
            self.kernel,
            no_leaves,
            base_va=0xFFFFFE0008000000,
            depends_map={n: declared[n] for n in all_names if n not in LEAF_KEXTS},
        )
        self.assertEqual(info_nl["count"], len(all_names) - len(LEAF_KEXTS))
        manifest = nkl.verify_manifest(blob_nl, 0xFFFFFE0008000000)
        by_name = {e["name"]: e for e in manifest["entries"]}
        self.assertEqual(by_name["QcomSoC"]["depends"], [])
        self.assertEqual(by_name["QcomIPC"]["depends"], ["QcomSoC"])
        self.assertEqual(by_name["QcomModemIPA"]["depends"], ["QcomIPC"])
        self.assertEqual(set(by_name["QcomAudioADSP"]["depends"]), {"QcomSoC", "QcomIPC"})
        self.assertEqual(set(by_name["QcomWCN399x"]["depends"]), {"QcomSoC", "QcomIPC"})

        # Omitting QcomIPC while keeping QcomModemIPA must fail closed
        without_ipc = [kext_map[n] for n in all_names if n != "QcomIPC"]
        with self.assertRaises(nkl.KextLinkError):
            nkl.prelink_kexts(
                self.kernel,
                without_ipc,
                base_va=0xFFFFFE0008000000,
                depends_map={n: declared[n] for n in all_names if n != "QcomIPC"},
            )

    def test_sdk_export_includes_qcom_ipc_header_and_stamps_require(self):
        kfw = mk.default_xnu_sdk() / "System/Library/Frameworks/Kernel.framework/Versions/A/Headers"
        if not any(kfw.glob("*/*.h")):
            self.skipTest("xnu-sdk Kernel.framework headers not installed")
        sdk_out = self.out_dir / "sdk"
        mk.export_nami_kext_sdk(sdk_out, repo_root=REPO_ROOT)
        self.assertTrue((sdk_out / "include/nami/qcom/nami_qcom_ipc.h").is_file())

        src = self.out_dir / "ipc_consumer.c"
        src.write_text(
            '#include "nami_qcom_ipc.h"\n'
            'bool ipc_probe(void) { return sweet_ipcc_irq_live(); }\n',
            encoding="utf-8",
        )
        out = self.out_dir / "IpcConsumer.kext"
        mk.compile_kext([src], out, sdk_dir=sdk_out, bundle_meta=("IpcConsumer", "2.0.0"), check_kpi=False)
        meta = nkl.read_kext_meta(out)
        self.assertEqual(meta["platform_requires"], {"QcomIPC": 1})
        self.assertIn("_sweet_ipcc_irq_live", meta["undef_symbols"])


if __name__ == "__main__":
    unittest.main()
