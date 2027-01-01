#!/usr/bin/env python3
"""Host unit tests for SYS-68 portability decoupling:
  1. core/nami_abp.c & core/nami_ios_profile.h: baseband_chipset gating of Mav17/QMI RAM patches.
  2. NamiFPKext / /chosen/nami-ios "fairplay" profile packing & C struct validation.
  3. shim/: ADT pmic-volup fallback (zero hardcoded google,redfin), sde.c 64-bit FB guard,
     fdt.c prefix UFSHCI matching (google,gs101-ufs / jedec,ufs-*), ufs.c inline-crypto PRDT clear.
  4. pexpert/ & qcom/nami_qcom_audio_cfg.h: opaque audio-cfg parsing & mic-codec board properties.
"""
from __future__ import annotations

import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools"))
import adt  # noqa: E402
import ios_profile as ip  # noqa: E402
import mkadt  # noqa: E402

CORE_DIR = REPO / "xnu/src/bsd/dev/nami/core"
QCOM_DIR = REPO / "xnu/src/bsd/dev/nami/qcom"
SHIM_DIR = REPO / "shim"


def _cc() -> str:
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    assert cc is not None, "host C compiler required"
    return cc


def _build_fdt(nodes: list[tuple[str, dict[str, bytes]]]) -> bytes:
    """Build a minimal valid big-endian FDT blob with root properties and depth-1 children."""
    strings = bytearray()
    str_off: dict[str, int] = {}

    def s_off(name: str) -> int:
        if name not in str_off:
            str_off[name] = len(strings)
            strings.extend(name.encode("ascii") + b"\0")
        return str_off[name]

    def pad4(b: bytearray) -> None:
        while len(b) & 3:
            b.append(0)

    def emit_prop(buf: bytearray, k: str, v: bytes) -> None:
        buf.extend(struct.pack(">III", 3, len(v), s_off(k)))
        buf.extend(v)
        pad4(buf)

    dt = bytearray()
    # root begin
    dt.extend(struct.pack(">I", 1))
    dt.extend(b"\0")
    pad4(dt)
    emit_prop(dt, "#address-cells", struct.pack(">I", 2))
    emit_prop(dt, "#size-cells", struct.pack(">I", 2))
    for name, props in nodes:
        dt.extend(struct.pack(">I", 1))
        dt.extend(name.encode("ascii") + b"\0")
        pad4(dt)
        for pk, pv in props.items():
            emit_prop(dt, pk, pv)
        dt.extend(struct.pack(">I", 2))
    dt.extend(struct.pack(">I", 2))  # root end
    dt.extend(struct.pack(">I", 9))  # FDT_END

    off_mem_rsvmap = 40
    rsv = b"\0" * 16
    off_dt_struct = off_mem_rsvmap + len(rsv)
    off_dt_strings = off_dt_struct + len(dt)
    totalsize = off_dt_strings + len(strings)
    hdr = struct.pack(
        ">IIIIIIIIII",
        0xD00DFEED,
        totalsize,
        off_dt_struct,
        off_dt_strings,
        off_mem_rsvmap,
        17,
        16,
        0,
        len(strings),
        len(dt),
    )
    return hdr + rsv + bytes(dt) + bytes(strings)


class TestSys68Portability(unittest.TestCase):
    def test_abp_baseband_gating_and_fairplay_profile_c(self) -> None:
        """Compile nami_ios_profile.h on host and test baseband classification, ABP plan, and FairPlay blob."""
        prof_path = REPO / "profiles/ios-27.3-24C69/profile.toml"
        prof = tomllib.loads(prof_path.read_text(encoding="utf-8"))
        self.assertIn("fairplay", prof)
        fp_blob = ip.pack_fairplay(prof["fairplay"])
        self.assertEqual(len(fp_blob), ip.FP_CFG_SIZE)

        # Custom future iOS slots also pack and validate cleanly.
        custom_fp = dict(prof["fairplay"])
        custom_fp["aes_perform_slot"] = 175
        custom_fp["aes_caps_slot"] = 178
        custom_fp["aes_capabilities"] = 0x3D
        custom_blob = ip.pack_fairplay(custom_fp)
        self.assertEqual(len(custom_blob), ip.FP_CFG_SIZE)

        # Invalid FairPlay configs fail closed in pack_fairplay().
        bad_fp = dict(custom_fp, aes_perform_slot=160)
        with self.assertRaises(ip.ProfileError):
            ip.pack_fairplay(bad_fp)
        bad_fp2 = dict(custom_fp, aes_caps_slot=175)
        with self.assertRaises(ip.ProfileError):
            ip.pack_fairplay(bad_fp2)

        harness = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "nami_ios_profile.h"

int main(int argc, char **argv) {
    assert(argc == 3);

    /* 1. Baseband chipset classification */
    assert(nami_ios_classify_baseband("mav17", false) == NAMI_BB_PATCH_QCOM_MAV17);
    assert(nami_ios_classify_baseband("MAV20", false) == NAMI_BB_PATCH_QCOM_MAV17);
    assert(nami_ios_classify_baseband("qcom", false) == NAMI_BB_PATCH_QCOM_MAV17);
    assert(nami_ios_classify_baseband("qmi", false) == NAMI_BB_PATCH_QCOM_MAV17);
    assert(nami_ios_classify_baseband("none", true) == NAMI_BB_PATCH_NONE);
    assert(nami_ios_classify_baseband("", true) == NAMI_BB_PATCH_NONE);
    assert(nami_ios_classify_baseband("shannon", false) == NAMI_BB_PATCH_NONE);
    assert(nami_ios_classify_baseband("exynos5123", false) == NAMI_BB_PATCH_NONE);
    assert(nami_ios_classify_baseband("ice19", true) == NAMI_BB_PATCH_INTEL_ICE);
    assert(nami_ios_classify_baseband("intel", false) == NAMI_BB_PATCH_INTEL_ICE);
    assert(nami_ios_classify_baseband(NULL, true) == NAMI_BB_PATCH_QCOM_MAV17);
    assert(nami_ios_classify_baseband(NULL, false) == NAMI_BB_PATCH_NONE);

    assert(nami_ios_soc_is_qcom("sm7250"));
    assert(nami_ios_soc_is_qcom("sm8150"));
    assert(!nami_ios_soc_is_qcom("gs101"));
    assert(!nami_ios_soc_is_qcom("gs201"));
    assert(!nami_ios_soc_is_qcom("exynos2200"));
    assert(!nami_ios_soc_is_qcom("qemu-virt"));

    /* 2. ABP RAM-patch plan gating */
    struct nami_abp_patch_plan p_redfin =
        nami_abp_compute_patch_plan(NAMI_BB_PATCH_QCOM_MAV17, true, true, false, true, true);
    assert(p_redfin.patch_gnss_ice_off && p_redfin.patch_gnss_qmi_on && p_redfin.patch_qcom_mav17);

    struct nami_abp_patch_plan p_redfin_no_qmi =
        nami_abp_compute_patch_plan(NAMI_BB_PATCH_QCOM_MAV17, true, true, false, true, false);
    assert(p_redfin_no_qmi.patch_gnss_ice_off && !p_redfin_no_qmi.patch_gnss_qmi_on && p_redfin_no_qmi.patch_qcom_mav17);

    struct nami_abp_patch_plan p_tensor =
        nami_abp_compute_patch_plan(NAMI_BB_PATCH_NONE, true, true, false, true, true);
    assert(p_tensor.patch_gnss_ice_off && !p_tensor.patch_gnss_qmi_on && !p_tensor.patch_qcom_mav17);

    struct nami_abp_patch_plan p_tensor_forced =
        nami_abp_compute_patch_plan(NAMI_BB_PATCH_NONE, true, true, true, true, false);
    assert(p_tensor_forced.patch_gnss_ice_off && p_tensor_forced.patch_gnss_qmi_on && !p_tensor_forced.patch_qcom_mav17);

    struct nami_abp_patch_plan p_intel =
        nami_abp_compute_patch_plan(NAMI_BB_PATCH_INTEL_ICE, true, true, false, true, false);
    assert(!p_intel.patch_gnss_ice_off && !p_intel.patch_gnss_qmi_on && !p_intel.patch_qcom_mav17);

    /* 3. FairPlay profile blobs */
    unsigned char buf[512];
    FILE *f = fopen(argv[1], "rb");
    assert(f != NULL);
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    struct nami_ios_fp_cfg cfg;
    assert(nami_ios_fp_cfg_check(buf, n, &cfg));
    assert(cfg.nsegs == 5);
    assert(cfg.min_filesize == 0x2a05b8u);
    assert(cfg.mod_init_va == 0xfffffff007f8c870ULL);
    assert(cfg.mod_init_count == 3);
    assert(cfg.aes_perform_slot == 170 && cfg.aes_caps_slot == 172 && cfg.aes_capabilities == 0x1du);
    assert(cfg.segs[0].va == 0xfffffff0077b4bc0ULL && cfg.segs[1].prot == 5u);

    /* Corrupt magic & truncated size must be rejected. */
    buf[0] ^= 0xff;
    assert(!nami_ios_fp_cfg_check(buf, n, &cfg));
    buf[0] ^= 0xff;
    assert(!nami_ios_fp_cfg_check(buf, n - 4, &cfg));

    f = fopen(argv[2], "rb");
    assert(f != NULL);
    n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    assert(nami_ios_fp_cfg_check(buf, n, &cfg));
    assert(cfg.aes_perform_slot == 175 && cfg.aes_caps_slot == 178 && cfg.aes_capabilities == 0x3du);

    printf("ABP_FP_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="sys68-abp-") as td:
            p = Path(td)
            (p / "h.c").write_text(harness, encoding="utf-8")
            (p / "fp24.bin").write_bytes(fp_blob)
            (p / "fp_custom.bin").write_bytes(custom_blob)
            exe = p / "h"
            subprocess.run(
                [_cc(), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{CORE_DIR}", str(p / "h.c"), "-o", str(exe)],
                check=True,
            )
            r = subprocess.run([str(exe), str(p / "fp24.bin"), str(p / "fp_custom.bin")], check=True, capture_output=True, text=True)
            self.assertIn("ABP_FP_OK", r.stdout)

    def test_apply_nami_ios_packs_baseband_and_fairplay(self) -> None:
        dev = mkadt.load_device_toml(REPO, "redfin")
        root = mkadt.build(highmem=True, device="redfin")
        ip.apply_nami_ios(root, dev, REPO)
        chosen = next(c for c in root.children if c.name == "chosen")
        nios = next(c for c in chosen.children if c.name == "nami-ios")
        self.assertEqual(nios.prop("baseband-chipset"), b"mav17\0")
        self.assertEqual(len(nios.prop("fairplay")), ip.FP_CFG_SIZE)

        nonq = {
            "ios": {"version": "27.3", "build": "24C69", "baseband_chipset": "shannon"},
        }
        ip.apply_nami_ios(root, nonq, REPO)
        nios2 = next(c for c in chosen.children if c.name == "nami-ios")
        self.assertEqual(nios2.prop("baseband-chipset"), b"shannon\0")

    def test_shim_volup_adt_sde_64bit_and_ufs_crypto(self) -> None:
        """Verify shim.c removes google,redfin fallback; ADT pmic-volup, SDE 64-bit guard, FDT UFS prefix, and UFS PRDT crypto clear."""
        shim_src = (SHIM_DIR / "shim.c").read_text(encoding="utf-8")
        self.assertNotIn("google,redfin", shim_src)

        # Build real redfin ADT and verify pmic-volup = [4, 0xc400, 1] is packed.
        root = mkadt.build(highmem=True, device="redfin")
        mkadt.apply_nami_board(root, repo_dir=REPO, codename="redfin")
        adt_blob = adt.serialize(root)

        # Build synthetic FDTs for google,gs101-ufs and jedec,ufs-3.1.
        fdt_gs101 = _build_fdt([
            (
                "ufs@14700000",
                {
                    "compatible": b"google,gs101-ufs\0samsung,exynos-ufs\0",
                    "reg": struct.pack(">QQQQ", 0x14700000, 0x1000, 0x14701000, 0x1000),
                    "reg-names": b"hci\0vs_hci\0",
                },
            ),
        ])
        fdt_jedec31 = _build_fdt([
            (
                "ufshc@11270000",
                {
                    "compatible": b"vendor,custom-ufs\0jedec,ufs-3.1\0",
                    "reg": struct.pack(">QQ", 0x11270000, 0x3000),
                },
            ),
        ])

        harness = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adt.h"
#include "fdt.h"
#include "log.h"
#include "sde.h"
#include "ufs.h"
#include "util.h"

void log_printf(const char *fmt, ...) { (void)fmt; }
void vzero(void *p, unsigned long n) { memset(p, 0, n); }
void vcopy(void *dst, const void *src, unsigned long n) { memcpy(dst, src, n); }
void delay_ms(unsigned ms) { (void)ms; }
uint64_t ticks_now(void) { return 0; }
uint64_t ms_to_ticks(uint64_t ms) { return ms; }

static unsigned char *read_all(const char *path, uint32_t *out_sz) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    assert(sz > 0);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc((size_t)sz);
    assert(b != NULL);
    assert(fread(b, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *out_sz = (uint32_t)sz;
    return b;
}

int main(int argc, char **argv) {
    assert(argc == 4);

    /* 1. ADT pmic-volup read via adt_board_u32_triple() */
    uint32_t adt_sz = 0;
    unsigned char *adt_buf = read_all(argv[1], &adt_sz);
    uint32_t sid = 0, gpio = 0, alow = 0;
    int cells = adt_board_u32_triple((uintptr_t)adt_buf, adt_sz, "pmic-volup", &sid, &gpio, &alow);
    assert(cells == 3);
    assert(sid == 4u && gpio == 0xc400u && alow == 1u);
    free(adt_buf);

    /* 2. SDE 64-bit / >= 4 GiB framebuffer guard */
    assert(sde_fb_within_32bit_splash(0xa0000000ULL, 4320u, 2340u, 0xa0000000ULL, 0x2300000ULL) == 1);
    assert(sde_fb_within_32bit_splash(0xa0000000ULL, 4320u, 2340u, 0x100000000ULL, 0x2300000ULL) == 0);
    assert(sde_fb_within_32bit_splash(0xa0000000ULL, 4320u, 2340u, 0x1a0000000ULL, 0x2300000ULL) == 0);
    assert(sde_fb_within_32bit_splash(0xffff0000ULL, 4320u, 2340u, 0ULL, 0ULL) == 0);
    assert(sde_fb_within_32bit_splash(0x100000000ULL, 4320u, 2340u, 0ULL, 0ULL) == 0);

    /* Pipe with 32-bit wraparound addr (0xffff0000 + 4320*2340 > 4 GiB) must be skipped by sde_probe(). */
    uint8_t *mdp = calloc(1, 0x90000UL);
    assert(mdp != NULL);
    *(uint32_t *)(mdp + 0x000UL) = 0x60010000U;
    uint32_t *vig0 = (uint32_t *)(mdp + 0x5000UL);
    vig0[0x00 / 4] = (2340U << 16) | 1080U;
    vig0[0x14 / 4] = 0xffff0000U;
    vig0[0x24 / 4] = 4320U;
    assert(sde_probe((uintptr_t)mdp) == -1);
    assert(sde.fb_pa == 0);
    free(mdp);

    /* 3. FDT UFSHCI compat matching: google,gs101-ufs & jedec,ufs-* prefix */
    uint32_t fsz1 = 0, fsz2 = 0;
    unsigned char *f1 = read_all(argv[2], &fsz1);
    unsigned char *f2 = read_all(argv[3], &fsz2);
    uint64_t pa = 0;
    assert(fdt_find_compat_reg((uintptr_t)f1, "google,gs101-ufs", "hci", 0, &pa, 0) == 1);
    assert(pa == 0x14700000ULL);
    pa = 0;
    assert(fdt_find_compat_prefix_reg((uintptr_t)f2, "jedec,ufs-", (const char *)0, 0, &pa, 0) == 1);
    assert(pa == 0x11270000ULL);
    free(f1);
    free(f2);

    /* 4. UFS UTRD + PRDT inline-crypto bit clearing */
    struct ufs_utrd utrd;
    struct ufs_prdt_entry prdt;
    memset(&utrd, 0xff, sizeof(utrd));
    memset(&prdt, 0xff, sizeof(prdt));
    assert(ufs_fill_utrd_prdt(&utrd, &prdt, 0x123456789ULL, 0x2abcdef00ULL, 4096u, 2) == 0);
    assert((utrd.dw0 & UFS_UTRD_DW0_CRYPTO_EN) == 0);
    assert((utrd.dw0 & UFS_UTRD_DW0_CCI_MASK) == 0);
    assert(utrd.dw1 == 0 && utrd.dw3 == 0);
    assert(utrd.ucdba == 0x23456789u && utrd.ucdbau == 0x1u);
    assert(prdt.addr_lo == 0xabcdef00u && prdt.addr_hi == 0x2u);
    assert(prdt.rsvd == 0);
    assert(prdt.dbc == 4095u);
    assert((prdt.dbc & ~UFS_PRDT_DBC_MASK) == 0);
    /* Oversized transfer > 256 KiB rejected */
    assert(ufs_fill_utrd_prdt(&utrd, &prdt, 0x1000ULL, 0x2000ULL, UFS_PRDT_MAX_BYTES + 4096u, 1) == -1);

    printf("SHIM_SYS68_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="sys68-shim-") as td:
            p = Path(td)
            (p / "h.c").write_text(harness, encoding="utf-8")
            (p / "redfin.adt").write_bytes(adt_blob)
            (p / "gs101.dtb").write_bytes(fdt_gs101)
            (p / "jedec31.dtb").write_bytes(fdt_jedec31)
            exe = p / "h"
            subprocess.run(
                [
                    _cc(),
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    f"-I{SHIM_DIR}",
                    str(p / "h.c"),
                    str(SHIM_DIR / "adt.c"),
                    str(SHIM_DIR / "fdt.c"),
                    str(SHIM_DIR / "sde.c"),
                    str(SHIM_DIR / "ufs.c"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            r = subprocess.run(
                [str(exe), str(p / "redfin.adt"), str(p / "gs101.dtb"), str(p / "jedec31.dtb")],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("SHIM_SYS68_OK", r.stdout)

    def test_qcom_audio_cfg_decoupled_from_pexpert(self) -> None:
        """Verify qcom/nami_qcom_audio_cfg.h parses redfin's audio-cfg blob and pexpert boot init no longer caches NAU1."""
        board_dt = (REPO / "xnu/src/pexpert/arm/nami_board_dt.c").read_text(encoding="utf-8")
        self.assertNotIn("nami_dt_audio_valid", board_dt)

        dev = mkadt.load_device_toml(REPO, "redfin")
        nb = mkadt.build_nami_board_node(dev, 1)
        audio_blob = nb.prop("audio-cfg")
        self.assertIsNotNone(audio_blob)
        self.assertEqual(nb.prop("audio-mic-codec"), b"rt5514\0")
        self.assertEqual(struct.unpack("<I", nb.prop("audio-mic-codec-addr"))[0], 0x57)
        self.assertEqual(struct.unpack("<I", nb.prop("audio-mic-codec-reset-pin"))[0], 91)
        self.assertEqual(struct.unpack("<II", nb.prop("audio-mic-codec-ldo")), (2, 0xC5))

        harness = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "nami_qcom_audio_cfg.h"

int main(int argc, char **argv) {
    assert(argc == 2);
    unsigned char buf[512];
    FILE *f = fopen(argv[1], "rb");
    assert(f != NULL);
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    assert(n == NAMI_QCOM_AUDIO_CFG_BYTES);

    struct nami_qcom_audio_cfg cfg;
    assert(nami_qcom_audio_cfg_parse(buf, n, "rt5514", &cfg));
    assert(cfg.rx.port_id == 0x9040u);
    assert(cfg.rx.clk_id == 0x208u);
    assert(cfg.rx.rate == 48000u && cfg.rx.channels == 2u && cfg.rx.pin_bus == NAMI_QCOM_AUDIO_PIN_LPI);
    assert(cfg.tx.port_id == 0x9001u && cfg.tx.group_enable == 1u && cfg.tx.pin_bus == NAMI_QCOM_AUDIO_PIN_APPS);
    assert(cfg.mic_codec_addr == 0x57u && cfg.mic_codec_reset_pin == 91u);
    assert(cfg.mic_codec_ldo_sid == 2u && cfg.mic_codec_ldo_periph == 0xc5u);
    assert(strcmp(cfg.mic_codec, "rt5514") == 0);

    buf[0] ^= 0x55;
    assert(!nami_qcom_audio_cfg_parse(buf, n, "rt5514", &cfg));
    buf[0] ^= 0x55;
    assert(!nami_qcom_audio_cfg_parse(buf, n - 4, "rt5514", &cfg));

    printf("QCOM_AUDIO_CFG_OK\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="sys68-audio-") as td:
            p = Path(td)
            (p / "h.c").write_text(harness, encoding="utf-8")
            (p / "audio.bin").write_bytes(audio_blob)
            exe = p / "h"
            subprocess.run(
                [_cc(), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{QCOM_DIR}", str(p / "h.c"), "-o", str(exe)],
                check=True,
            )
            r = subprocess.run([str(exe), str(p / "audio.bin")], check=True, capture_output=True, text=True)
            self.assertIn("QCOM_AUDIO_CFG_OK", r.stdout)


if __name__ == "__main__":
    unittest.main()
