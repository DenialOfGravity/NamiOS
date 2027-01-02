#!/usr/bin/env python3
"""SYS-61 host unit & integration tests:
  - Step 2: two-class kexts (portable vs build-bound), stripped private defines/headers on portable,
            __DATA_CONST,__nami_build_id LC_UUID stamping & refusal on mismatch, alpha5 transition rule,
            mkimage.py & installer refusal checks.
  - Step 3: closed KPI export list (unlisted _nami_* refused), portable kexts disallow Private/Unsupported.
  - Step 4: boot manifest dependency bitmask (NAMI_KEXT_MANIFEST_F_DEPS), missing-dep refusal, CRC32 check.
  - Step 5: check-kext-ifaces.py comparison (ok, declined-not-error, rejected, missing naming iface+kext).
  - Step 6: SDK export defaults to portable and ships closed portable kpi-exports.txt.
"""
from __future__ import annotations

import importlib.util
import json
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"

UUID_A = "11111111-2222-3333-4444-555555555555"
UUID_B = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"


def _load(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


nkl = _load("nami_kext_link", TOOLS_DIR / "nami-kext-link.py")
mk = _load("mk_nami_kext", TOOLS_DIR / "mk-nami-kext.py")
bdk = _load("build_device_kexts", TOOLS_DIR / "build-device-kexts.py")
chk_if = _load("check_kext_ifaces", TOOLS_DIR / "check-kext-ifaces.py")
mkimg = _load("mkimage_sys61", TOOLS_DIR / "agent" / "mkimage.py")


class TestSys61Contracts(unittest.TestCase):
    def test_struct_sizes_unchanged_and_build_id_48_bytes(self):
        self.assertEqual(nkl.META_SIZE, 96)
        self.assertEqual(nkl.BUILD_ID_SIZE, 48)
        self.assertEqual(nkl.PLAT_ABI_SIZE, 64)
        self.assertEqual(nkl.ENTRY_SIZE, 240)
        self.assertEqual(nkl.MANIFEST_SIZE, 64)

        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        code = (
            '#include <stdint.h>\n'
            '#include "nami_kext.h"\n'
            'NAMI_KEXT_BUILD_ID_UUID(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16);\n'
            'int main(void) {\n'
            '  return sizeof(struct nami_kext_meta) == 96 &&\n'
            '         sizeof(struct nami_build_id_record) == 48 &&\n'
            '         sizeof(struct nami_kext_entry) == 240 &&\n'
            '         sizeof(struct nami_kext_manifest) == 64 ? 0 : 1;\n'
            '}\n'
        )
        with tempfile.TemporaryDirectory(prefix="sys61-hdr-") as td:
            src = Path(td) / "t.c"
            obj = Path(td) / "t.o"
            src.write_text(code, encoding="utf-8")
            r = subprocess.run([cc, "-std=c11", "-c", f"-I{CORE_DIR}", str(src), "-o", str(obj)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)

    def test_registry_sorting_11_portable_9_build_bound(self):
        reg = bdk.load_kext_registry(REPO_ROOT)
        portable = sorted(n for n, kd in reg.items() if kd["class"] == "portable")
        build_bound = sorted(n for n, kd in reg.items() if kd["class"] == "build-bound")
        self.assertEqual(
            portable,
            sorted([
                "QcomSM7150Profile", "QcomSM8150Profile", "QcomSM7250Profile",
                "QcomSM8250Profile", "QcomSM8350Profile", "QcomSM8450Profile",
                "QcomSM8550Profile", "QcomSM8650Profile",
                "QcomSoC", "QcomIPC", "QcomAdrenoA6xx", "QcomAdrenoA7xx", "QcomPCIeDWC", "QcomMHI",
                "QcomSMMU", "QcomThermal", "QcomQSEE",
                "QcomPMU", "QcomStorageUFS", "QcomUSB", "QcomDisplayMDSS",
                "QcomCamera", "QcomVenus",
                "QcomAudioADSP", "QcomModemIPA", "QcomWCN399x",
                "ExynosSoC", "ExynosSysMMU", "ExynosDisplayDECON", "ExynosPCIeDWC", "ExynosUSB",
                "ExynosThermalTMU", "ExynosCPUFreq", "MaliG710CSF",
                "NamiPanelS6E3HC2", "NamiPanelS6E3HC4",
                "NamiRT5514", "NamiPMICQcom", "NamiPMICMax77759",
                "NamiTouchSecTS", "NamiTouchSynapticsTCM",
                "NamiAmpCS35L41", "NamiHapticDRV2624", "NamiHapticCS40L26",
                "NamiNFCST54J", "NamiFPC",
            ]),
        )
        self.assertEqual(
            build_bound,
            sorted([
                "NamiCoreCrypto", "NamiAMFI",
            ]),
        )

    def test_closed_export_list_refuses_unlisted_nami_symbol(self):
        bb_allow = nkl.load_kpi_allowlist(portable=False)
        port_allow = nkl.load_kpi_allowlist(portable=True)

        # Listed core exports pass both
        self.assertTrue(bb_allow("_nami_kpi_abi_version"))
        self.assertTrue(port_allow("_nami_kpi_abi_version"))
        self.assertTrue(port_allow("_nami_iface_decline"))
        self.assertTrue(port_allow("_nami_kpi_sleep_ms"))

        # Unlisted _nami_* and _sysctl__nami_* symbols MUST be refused
        self.assertFalse(bb_allow("_nami_unlisted_internal_helper"))
        self.assertFalse(port_allow("_nami_unlisted_internal_helper"))
        self.assertFalse(bb_allow("_sysctl__nami_fake_children"))
        self.assertFalse(port_allow("_sysctl__nami_fake_children"))

        # Private/Unsupported Apple exports and FROM_MACROS allowed ONLY for build-bound, NOT portable
        self.assertTrue(bb_allow("_delay_for_interval"))
        self.assertFalse(port_allow("_delay_for_interval"))
        self.assertTrue(bb_allow("_lck_mtx_startup_init"))
        self.assertFalse(port_allow("_lck_mtx_startup_init"))
        self.assertTrue(bb_allow("_kalloc_data"))
        self.assertFalse(port_allow("_kalloc_data"))

    def test_iface_checker_ok_declined_rejected_and_missing(self):
        expected = {
            "NamiPanelS6E3HC2": ["nami_panel_ops"],
            "NamiRT5514": ["nami_mic_codec_ops"],
            "NamiHapticDRV2624": ["nami_haptic_ops"],
        }
        # 1. All ok + one declined (chip absent) -> PASS
        txt_ok = (
            "nami.debug.ifaces: iface=nami_panel_ops state=ok kext=NamiPanelS6E3HC2\n"
            "iface=nami_mic_codec_ops state=declined kext=NamiRT5514 detail=chip-absent\n"
            "iface=nami_haptic_ops state=ok kext=NamiHapticDRV2624\n"
            "iface=nami_pcie_rc_ops state=none\n"
        )
        res_ok = chk_if.compare_ifaces(expected, chk_if.parse_ifaces_text(txt_ok))
        self.assertTrue(res_ok["passed"], res_ok)
        self.assertEqual(len(res_ok["ok"]), 2)
        self.assertEqual(len(res_ok["declined"]), 1)
        self.assertEqual(res_ok["declined"][0]["iface"], "nami_mic_codec_ops")

        # 2. One registration removed -> FAIL naming exact interface and kext
        txt_missing = (
            "iface=nami_panel_ops state=ok kext=NamiPanelS6E3HC2\n"
            "iface=nami_mic_codec_ops state=ok kext=NamiRT5514\n"
            "iface=nami_haptic_ops state=none\n"
        )
        res_miss = chk_if.compare_ifaces(expected, chk_if.parse_ifaces_text(txt_missing))
        self.assertFalse(res_miss["passed"])
        self.assertEqual(len(res_miss["missing"]), 1)
        self.assertEqual(res_miss["missing"][0]["iface"], "nami_haptic_ops")
        self.assertEqual(res_miss["missing"][0]["kext"], "NamiHapticDRV2624")

        # 3. One table rejected -> FAIL naming interface, kext, and detail
        txt_rej = (
            "iface=nami_panel_ops state=ok kext=NamiPanelS6E3HC2\n"
            "iface=nami_mic_codec_ops state=ok kext=NamiRT5514\n"
            "iface=nami_haptic_ops state=rejected kext=NamiHapticDRV2624 detail=abi-version(ver=99/1,sz=24/24)\n"
        )
        res_rej = chk_if.compare_ifaces(expected, chk_if.parse_ifaces_text(txt_rej))
        self.assertFalse(res_rej["passed"])
        self.assertEqual(len(res_rej["rejected"]), 1)
        self.assertEqual(res_rej["rejected"][0]["iface"], "nami_haptic_ops")
        self.assertIn("abi-version", res_rej["rejected"][0]["detail"])


class TestSys61BuiltKexts(unittest.TestCase):
    """Cross-compile real ARM64 .kext fixtures to test all SYS-61 enforcement paths."""

    def setUp(self):
        try:
            mk.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")
        self.tmp = tempfile.TemporaryDirectory(prefix="sys61-kext-")
        self.dir = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)
        self.base_syms = {
            "_printf": 0xFFFFFE0007001000,
            "_nami_kpi_abi_version": 0xFFFFFE0007001100,
            "_nami_kpi_sleep_ms": 0xFFFFFE0007001200,
            "_nami_unlisted_secret": 0xFFFFFE0007001300,
            "_delay_for_interval": 0xFFFFFE0007001400,
        }

    def _ksyms(self, *, uuid_str: str = UUID_A, build_policy: int = 1):
        return nkl.KernelSymbols(
            self.base_syms,
            exported=set(self.base_syms),
            kernel_uuid=uuid_str,
            build_policy=build_policy,
        )

    def _build(
        self,
        name: str,
        code: str,
        *,
        kext_class: str = "portable",
        kernel_uuid: str | None = None,
        platform: bool = False,
        check_kpi: bool = True,
        bundle_meta: tuple[str, str] | None = None,
        use_meta: bool = True,
    ) -> Path:
        src = self.dir / f"{name}.c"
        src.write_text(code, encoding="utf-8")
        out = self.dir / f"{name}.kext"
        bm = bundle_meta if bundle_meta is not None else ((name, "2.0.0") if use_meta else None)
        mk.compile_kext(
            [src],
            out,
            bundle_meta=bm,
            platform=platform,
            kext_class=kext_class,
            kernel_uuid=kernel_uuid,
            check_kpi=check_kpi,
        )
        return out

    def test_portable_strips_private_defines_and_links_on_any_kernel_uuid(self):
        code = (
            "#ifdef XNU_KERNEL_PRIVATE\n#error XNU_KERNEL_PRIVATE must not be defined for portable\n#endif\n"
            "#ifdef KERNEL_PRIVATE\n#error KERNEL_PRIVATE must not be defined for portable\n#endif\n"
            "#ifdef PRIVATE\n#error PRIVATE must not be defined for portable\n#endif\n"
            '#include "nami_kpi.h"\n'
            "uint32_t port_fn(void) { nami_kpi_sleep_ms(1); return nami_kpi_abi_version(); }\n"
        )
        k = self._build("PortGood", code, kext_class="portable")
        meta = nkl.read_kext_meta(k)
        self.assertEqual(meta["class"], "portable")
        self.assertIsNone(meta["kernel_uuid"])

        # Links cleanly onto UUID_A, UUID_B, and legacy alpha5 kernel (build_policy=0)
        for ku, bp in ((UUID_A, 1), (UUID_B, 1), (UUID_A, 0)):
            blob, info = nkl.prelink_kexts(
                "<fake>", [k], base_va=0xFFFFFE0008000000, expected_abi=2,
                kernel_syms=self._ksyms(uuid_str=ku, build_policy=bp),
            )
            self.assertEqual(info["count"], 1)
            self.assertEqual(info["has_deps"], bp >= 1)
            m = nkl.verify_manifest(blob, 0xFFFFFE0008000000)
            self.assertEqual(m["has_deps"], bp >= 1)

    def test_portable_refuses_unsupported_apple_symbol(self):
        code = (
            "extern void delay_for_interval(unsigned, unsigned);\n"
            "void bad_port(void) { delay_for_interval(1, 1000000); }\n"
        )
        with self.assertRaises(nkl.KextLinkError) as ctx:
            self._build("PortBadApple", code, kext_class="portable", check_kpi=True)
        self.assertIn("_delay_for_interval", str(ctx.exception))

    def test_unlisted_nami_symbol_refused_for_both_classes(self):
        code = (
            "extern int nami_unlisted_secret(void);\n"
            "int call_secret(void) { return nami_unlisted_secret(); }\n"
        )
        # Refused at compile time by mk-nami-kext.py
        with self.assertRaises(nkl.KextLinkError) as ctx:
            self._build("UnlistedPort", code, kext_class="portable", check_kpi=True)
        self.assertIn("_nami_unlisted_secret", str(ctx.exception))

        # Also refused at prelink time by nami-kext-link.py (even if built with check_kpi=False)
        bb = self._build("UnlistedBB", code, kext_class="build-bound", kernel_uuid=UUID_A, check_kpi=False)
        with self.assertRaises(nkl.KextLinkError) as ctx2:
            nkl.prelink_kexts(
                "<fake>", [bb], base_va=0xFFFFFE0008000000, expected_abi=2,
                kernel_syms=self._ksyms(uuid_str=UUID_A, build_policy=1),
            )
        self.assertIn("_nami_unlisted_secret", str(ctx2.exception))

    def test_build_bound_uuid_match_and_mismatch_refusal(self):
        bb = self._build(
            "BBDriver",
            '#include "nami_kpi.h"\nuint32_t bb_fn(void) { return nami_kpi_abi_version(); }\n',
            kext_class="build-bound",
            kernel_uuid=UUID_A,
        )
        meta = nkl.read_kext_meta(bb)
        self.assertEqual(meta["class"], "build-bound")
        self.assertEqual(meta["kernel_uuid"], UUID_A)

        # Matching UUID succeeds
        _, info = nkl.prelink_kexts(
            "<fake>", [bb], base_va=0xFFFFFE0008000000, expected_abi=2,
            kernel_syms=self._ksyms(uuid_str=UUID_A, build_policy=1),
        )
        self.assertEqual(info["count"], 1)

        # Wrong kernel UUID is refused naming both UUIDs
        with self.assertRaises(nkl.KextLinkError) as ctx:
            nkl.prelink_kexts(
                "<fake>", [bb], base_va=0xFFFFFE0008000000, expected_abi=2,
                kernel_syms=self._ksyms(uuid_str=UUID_B, build_policy=1),
            )
        msg = str(ctx.exception)
        self.assertIn(UUID_A, msg)
        self.assertIn(UUID_B, msg)

        # mkimage.py also refuses the mismatched build-bound kext
        with self.assertRaises(ValueError) as mctx:
            mkimg.collect_and_verify_kexts(str(bb), image_name="test", kernel_uuid=UUID_B, mp_dir=str(TOOLS_DIR), build_policy=1)
        self.assertIn(UUID_A, str(mctx.exception))
        self.assertIn(UUID_B, str(mctx.exception))

    def test_alpha5_unstamped_transition_matrix(self):
        # Build an unstamped alpha5-style kext (flags=0, no __nami_build_id)
        unstamped = self._build(
            "Alpha5Kext",
            '#include "nami_kext.h"\nNAMI_KEXT_META_FLAGS("Alpha5Kext", "2.0.0", 0u);\nint f(void) { return 1; }\n',
            kext_class="portable",
            use_meta=False,
        )
        meta = nkl.read_kext_meta(unstamped)
        self.assertEqual(meta["class"], "unstamped")

        # On alpha5 kernel (build_policy=0): ALLOWED
        _, info_a5 = nkl.prelink_kexts(
            "<fake>", [unstamped], base_va=0xFFFFFE0008000000, expected_abi=2,
            kernel_syms=self._ksyms(uuid_str=UUID_A, build_policy=0),
        )
        self.assertEqual(info_a5["count"], 1)
        self.assertFalse(info_a5["has_deps"])

        # On post-SYS-61 kernel (build_policy=1): REFUSED
        with self.assertRaises(nkl.KextLinkError) as ctx:
            nkl.prelink_kexts(
                "<fake>", [unstamped], base_va=0xFFFFFE0008000000, expected_abi=2,
                kernel_syms=self._ksyms(uuid_str=UUID_A, build_policy=1),
            )
        self.assertIn("built before SYS-61", str(ctx.exception))

        # mkimage.py also refuses unstamped kext on post-SYS-61 kernel
        with self.assertRaises(ValueError) as mctx:
            mkimg.collect_and_verify_kexts(str(unstamped), image_name="test", kernel_uuid=UUID_A, mp_dir=str(TOOLS_DIR), build_policy=1)
        self.assertIn("built before SYS-61", str(mctx.exception))

    def test_boot_manifest_dep_masks_and_missing_dep_refusal(self):
        plat = self._build(
            "DepPlat",
            '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_PROVIDE("DepPlat", 1u);\nint dep_fn(int x) { return x + 2; }\n',
            kext_class="portable",
            platform=True,
        )
        user = self._build(
            "DepUser",
            '#include "nami_kext.h"\nNAMI_KEXT_PLATFORM_REQUIRE("DepPlat", 1u);\nint dep_fn(int x);\nint use_fn(void) { return dep_fn(5); }\n',
            kext_class="portable",
            check_kpi=False,
        )

        # Missing dependency refused when DepUser is linked alone
        with self.assertRaises(nkl.KextLinkError) as ctx:
            nkl.prelink_kexts(
                "<fake>", [user], base_va=0xFFFFFE0008000000, expected_abi=2,
                kernel_syms=self._ksyms(uuid_str=UUID_A, build_policy=1),
            )
        self.assertIn("DepPlat", str(ctx.exception))

        # Linked together: manifest carries NAMI_KEXT_MANIFEST_F_DEPS and dep_mask records DepUser -> DepPlat
        blob, info = nkl.prelink_kexts(
            "<fake>", [plat, user], base_va=0xFFFFFE0008000000, expected_abi=2,
            kernel_syms=self._ksyms(uuid_str=UUID_A, build_policy=1),
        )
        self.assertTrue(info["has_deps"])
        m = nkl.verify_manifest(blob, 0xFFFFFE0008000000)
        self.assertTrue(m["has_deps"])
        by_name = {e["name"]: e for e in m["entries"]}
        self.assertEqual(by_name["DepPlat"]["depends"], [])
        self.assertEqual(by_name["DepUser"]["depends"], ["DepPlat"])
        self.assertEqual(by_name["DepUser"]["dep_mask"], 1)

        # Tampering with dep_mask breaks manifest CRC32
        tampered = bytearray(blob)
        dep_off = nkl.MANIFEST_SIZE + 2 * nkl.ENTRY_SIZE
        tampered[dep_off] ^= 0xFF
        with self.assertRaises(nkl.KextLinkError) as tctx:
            nkl.verify_manifest(bytes(tampered), 0xFFFFFE0008000000)
        self.assertIn("CRC32", str(tctx.exception))


if __name__ == "__main__":
    unittest.main()
