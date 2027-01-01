#!/usr/bin/env python3
"""Host unit tests for SYS-65: Snapdragon sibling GPU/GMU, SoC profile,
FDT inline RSCC / carveout / LLCC resolution, multi-SoC tables, Metal kChips,
and QcomCamera / QcomVenus safety guards.
"""
from __future__ import annotations

import re
import shutil
import struct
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
SM7250_SRC = QCOM / "nami_qcom_sm7250_profile.c"
SM7150_SRC = REPO / "kexts" / "data" / "qcom" / "QcomSM7150Profile" / "src" / "nami_qcom_sm7150_profile.c"
SM8150_SRC = REPO / "kexts" / "data" / "qcom" / "QcomSM8150Profile" / "src" / "nami_qcom_sm8150_profile.c"

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_sys46_qcom_datadriven import build_dtb, cstr_list  # noqa: E402


def be32(*vals: int) -> bytes:
    return b"".join(struct.pack(">I", v) for v in vals)


def be64(*vals: int) -> bytes:
    return b"".join(struct.pack(">Q", v) for v in vals)


def cstr(s: str) -> bytes:
    return s.encode("ascii") + b"\x00"


GMU_HARNESS_C = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <pexpert/arm64/nami_board.h>
#include "nami_a6xx.h"
#include "nami_a6xx_profile.h"
#include "nami_profile.h"

extern void nami_qcom_sm7250_profile_init(void);
extern void nami_qcom_sm7150_profile_init(void);
extern void nami_qcom_sm8150_profile_init(void);

/* Host stubs for nami_a6xx.c environment hooks */
static uint64_t g_pool_pa = 0xc4000000ULL;
static const uint8_t *g_fw_buf;
static uint32_t g_fw_len;

struct write_rec {
    uint64_t pa;
    size_t len;
    uint32_t first_word;
};
static struct write_rec g_writes[64];
static unsigned g_nwrites;

uint32_t a6_rd(uint64_t pa) { (void)pa; return 0; }
void a6_wr(uint64_t pa, uint32_t v) { (void)pa; (void)v; }
int a6_write(uint64_t pa, const void *buf, size_t len) {
    if (g_nwrites < 64u) {
        g_writes[g_nwrites].pa = pa;
        g_writes[g_nwrites].len = len;
        uint32_t w = 0;
        if (len >= 4u) memcpy(&w, buf, 4u);
        g_writes[g_nwrites].first_word = w;
        g_nwrites++;
    }
    return 0;
}
int a6_read(uint64_t pa, void *buf, size_t len) { (void)pa; memset(buf, 0, len); return 0; }
void a6_delay_ms(unsigned ms) { (void)ms; }
void a6_delay_us(unsigned us) { (void)us; }
void a6_log(const char *fmt, ...) { (void)fmt; }
void a6_smc(uint64_t x[8]) { (void)x; }
const uint8_t *a6_firmware(const char *name, uint32_t *len) {
    (void)name;
    *len = g_fw_len;
    return g_fw_buf;
}
uint64_t a6_pt_extra(uint32_t n) { (void)n; return 0; }

bool nami_board_boot_video(uint64_t *fb_pa, uint32_t *w, uint32_t *h, uint32_t *stride) {
    if (fb_pa) *fb_pa = 0xa0000000ULL;
    if (w) *w = 1080u;
    if (h) *h = 2340u;
    if (stride) *stride = 4320u;
    return true;
}
const char *nami_board_soc(void) { return "test"; }
const char *nami_board_gpu_model(void) { return ""; }

static bool g_have_rpmh_dict = true;
static bool g_have_kregistry = true;
bool nami_soc_pa(nami_pa_id_t id, uint64_t *out) {
    switch (id) {
    case NAMI_PA_GPU:        *out = 0x03d00000ULL; return true;
    case NAMI_PA_GPUCC:      *out = 0x03d90000ULL; return true;
    case NAMI_PA_GPU_SMMU:   *out = 0x03da0000ULL; return true;
    case NAMI_PA_GCC:        *out = 0x00100000ULL; return true;
    case NAMI_PA_GPU_RSCC:   *out = 0x03de0000ULL; return true;
    case NAMI_PA_PDC:        *out = 0x0b220000ULL; return true;
    case NAMI_PA_CMD_DB:     *out = 0x80860000ULL; return true;
    case NAMI_PA_RPMH_DICT:  if (!g_have_rpmh_dict) return false; *out = 0x0c3f000cULL; return true;
    case NAMI_PA_GPU_ZAP:    *out = 0x8bc15400ULL; return true;
    case NAMI_PA_KREGISTRY:  if (!g_have_kregistry) return false; *out = 0xc8000000ULL; return true;
    default: return false;
    }
}
bool nami_soc_stream(nami_stream_id_t id, uint32_t *sid, uint32_t *mask) {
    (void)id; *sid = 5u; *mask = 0x400u; return true;
}

/* Pull in the real nami_a6xx.c directly so we test production fw_load & gmu_prealloc_map! */
#include "nami_a6xx.c"

static size_t append_blk(uint8_t *dst, size_t off, uint32_t addr, uint32_t size,
                         uint32_t type, uint32_t val, uint32_t fill) {
    uint32_t hdr[4] = { addr, size, type, val };
    memcpy(dst + off, hdr, 16u);
    off += 16u;
    for (uint32_t i = 0; i < size; i += 4u) {
        memcpy(dst + off + i, &fill, 4u);
    }
    return off + size;
}

static void test_a650_vma_fw_load(void) {
    const struct nami_a6xx_profile *a620 = (const struct nami_a6xx_profile *)
        nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06020000",
            NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile));
    assert(a620 != NULL && a620->gmu_vma_a650 == true);
    a6_chip = a620;
    a6_pa_gpu = 0x03d00000ULL;
    a6_resolve_fw_names(a620);

    static uint8_t img[4096];
    size_t o = 0;
    /* Two type-1 PREALLOC_REQ metadata blocks (size == 0) */
    o = append_blk(img, o, 0x00004000u, 0u, 1u, 0x8000u, 0u);
    o = append_blk(img, o, 0x00144000u, 0u, 1u, 0x13000u, 0u);
    /* Actual firmware blocks: ITCM, A650 DTCM, and two prealloc cache blocks */
    o = append_blk(img, o, 0x00000100u, 16u, 0u, 0u, 0x11111111u);
    o = append_blk(img, o, 0x10004200u, 16u, 0u, 0u, 0x22222222u);
    o = append_blk(img, o, 0x00004000u, 16u, 0u, 0u, 0x33333333u);
    o = append_blk(img, o, 0x00144100u, 16u, 0u, 0u, 0x44444444u);

    g_fw_buf = img;
    g_fw_len = (uint32_t)o;

    struct a6_gpu g;
    a6_init_state(&g, g_pool_pa);
    assert(gmu_prealloc_map(&g) == 0);
    assert(gmu_nprealloc == 2u);

    g_nwrites = 0;
    int n = fw_load(&g);
    assert(n == 4);
    assert(g_nwrites == 4u);
    assert(g_writes[0].pa == GMU_REG(GMU_ITCM) + 0x100u && g_writes[0].first_word == 0x11111111u);
    assert(g_writes[1].pa == GMU_REG(GMU_DTCM) + 0x200u && g_writes[1].first_word == 0x22222222u);
    assert(g_writes[2].pa == g_pool_pa + 0x10000u && g_writes[2].first_word == 0x33333333u);
    assert(g_writes[3].pa == g_pool_pa + 0x18000u + 0x100u && g_writes[3].first_word == 0x44444444u);

    /* Legacy 0x40000 DTCM address must NOT match on A650-VMA */
    assert(a6_gmu_fw_block_dst(&g, 0x40000u, 16u) == 0);
    /* Unallocated cache VA must return 0 */
    assert(a6_gmu_fw_block_dst(&g, 0x00200000u, 16u) == 0);
}

static void test_legacy_a618_a640_fw_load(const char *chip_key, uint64_t gpu_base) {
    const struct nami_a6xx_profile *chip = (const struct nami_a6xx_profile *)
        nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, chip_key,
            NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile));
    assert(chip != NULL && chip->gmu_vma_a650 == false);
    a6_chip = chip;
    a6_pa_gpu = gpu_base;
    a6_resolve_fw_names(chip);

    static uint8_t img[4096];
    size_t o = 0;
    /* Legacy GMU ELF segments: ITCM (<0x4000), ICACHE (0x4000..0x40000), DTCM (0x40000..0x44000), DCACHE (0x44000..0x80000) */
    o = append_blk(img, o, 0x00000000u, 16u, 0u, 0u, 0xaaaaaaaau);
    o = append_blk(img, o, 0x00004000u, 16u, 0u, 0u, 0xbbbbbbbbu);
    o = append_blk(img, o, 0x00040080u, 16u, 0u, 0u, 0xccccccccu);
    o = append_blk(img, o, 0x00044200u, 16u, 0u, 0u, 0xddddddddu);

    g_fw_buf = img;
    g_fw_len = (uint32_t)o;

    struct a6_gpu g;
    a6_init_state(&g, g_pool_pa);
    /* Force gmu_nprealloc = 0 (legacy never runs prealloc table) */
    gmu_nprealloc = 0;
    assert(gmu_prealloc_map(&g) == 0);

    g_nwrites = 0;
    int n = fw_load(&g);
    assert(n == 4);
    assert(g_nwrites == 4u);
    assert(g_writes[0].pa == GMU_REG(GMU_ITCM) && g_writes[0].first_word == 0xaaaaaaaau);
    assert(g_writes[1].pa == GMEM_ICACHE(&g) && g_writes[1].first_word == 0xbbbbbbbbu);
    assert(g_writes[2].pa == GMU_REG(GMU_DTCM) + 0x80u && g_writes[2].first_word == 0xccccccccu);
    assert(g_writes[3].pa == GMEM_DCACHE(&g) + 0x200u && g_writes[3].first_word == 0xddddddddu);

    /* A650 DTCM VA must NOT match on legacy A618/A640 */
    assert(a6_gmu_fw_block_dst(&g, GMU_VA_DTCM, 16u) == 0);
    /* Overflow checks */
    assert(a6_gmu_fw_block_dst(&g, 0x3ff0u, 0x20u) == 0);
    assert(a6_gmu_fw_block_dst(&g, 0x43ff0u, 0x20u) == 0);
    assert(a6_gmu_fw_block_dst(&g, VA_DCACHE + CACHE_SIZE - 8u, 16u) == 0);
}

static void test_board_addrs_optional_rpmh_dict_and_kregistry(void) {
    /* On bramble/barbet/sunfish/flame, rpmh_dict and kregistry may be absent when cmd_db + gpu_zap exist. */
    a6_addrs_ready = false;
    g_have_rpmh_dict = false;
    g_have_kregistry = false;

    /* Provide a minimal FDT with qcom,kgsl-3d0 chipid 0x06020000 */
    assert(a6_board_addrs_init() == true);
    assert(a6_pa_cmddb == 0x80860000ULL && a6_pa_rpmh_dict == 0ULL);
    assert(a6_pa_zap == 0x8bc15400ULL && a6_pa_kregistry == 0ULL);
}

static void test_profile_fixes(void) {
    const struct nami_a6xx_profile *a620 = (const struct nami_a6xx_profile *)
        nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06020000",
            NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile));
    const struct nami_a6xx_profile *a618 = (const struct nami_a6xx_profile *)
        nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06010800",
            NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile));
    const struct nami_a6xx_profile *a640 = (const struct nami_a6xx_profile *)
        nami_profile_find(NAMI_A6XX_PROFILE_DOMAIN, "0x06040001",
            NAMI_A6XX_PROFILE_ABI_VERSION, sizeof(struct nami_a6xx_profile));

    assert(a620 && a618 && a640);

    /* SM7250 A620 unchanged */
    assert(a620->rsc_seq[0] == 0xeaaae5a0u);
    assert(a620->gcc.cfg_ahb == 0x71004u && a620->gcc.ddrss_gpu_axi == 0x71154u);
    assert(a620->hwcg_count == 49u && a620->protect_count == 39u);

    /* SM7150 A618 fixed: legacy rsc_seq, gcc-sm7150 ddrss_gpu_axi=0x4452c, a615_hwcg, a630_protect */
    assert(a618->rsc_seq[0] == 0xa7a506a0u && a618->rsc_seq[4] == 0x0020e8a8u);
    assert(a618->gcc.cfg_ahb == 0x71004u && a618->gcc.ddrss_gpu_axi == 0x4452cu);
    assert(a618->hwcg_regs != NULL && a618->hwcg_count == 63u);
    assert(a618->protect_regs != NULL && a618->protect_count == 32u && a618->protect_slots == 32u);
    assert(a618->gmu_cgc_mode == 0x00000222u && a618->rbbm_clock_cntl_on == 0x8aa8aa82u);

    /* SM8150 A640 fixed: legacy rsc_seq, verified gcc-sm8150 cfg_ahb=0x71004, a640_hwcg, a630_protect */
    assert(a640->rsc_seq[0] == 0xa7a506a0u && a640->rsc_seq[4] == 0x0020e8a8u);
    assert(a640->gcc.cfg_ahb == 0x71004u && a640->gcc.ddrss_gpu_axi == 0x71154u);
    assert(strcmp(a640->gmu_fw, "a640_gmu.bin") == 0);
    assert(a640->hwcg_regs != NULL && a640->hwcg_count == 49u);
    assert(a640->protect_regs != NULL && a640->protect_count == 32u && a640->protect_slots == 32u);
    assert(a640->gmu_cgc_mode == 0x00020202u && a640->rbbm_clock_cntl_on == 0x8aa8aa82u);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    static uint8_t dtb[4096];
    FILE *f = fopen(argv[1], "rb");
    assert(f != NULL);
    size_t n = fread(dtb, 1, sizeof(dtb), f);
    fclose(f);
    assert(nami_fdt_init_blob(dtb, n));

    nami_profile_reset_for_test();
    nami_qcom_sm7250_profile_init();
    nami_qcom_sm7150_profile_init();
    nami_qcom_sm8150_profile_init();

    test_a650_vma_fw_load();
    test_legacy_a618_a640_fw_load("0x06010800", 0x05000000ULL);
    test_legacy_a618_a640_fw_load("0x06040001", 0x02c00000ULL);
    test_board_addrs_optional_rpmh_dict_and_kregistry();
    test_profile_fixes();
    printf("SYS-65 GMU loader + profile host tests PASS\n");
    return 0;
}
"""

FDT_HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_fdt.h"
#include <pexpert/arm64/nami_board.h>

extern void nami_qcom_fdt_register(void);

int main(int argc, char **argv) {
    assert(argc == 2);
    static uint8_t dtb[16384];
    FILE *f = fopen(argv[1], "rb");
    assert(f != NULL);
    size_t n = fread(dtb, 1, sizeof(dtb), f);
    fclose(f);
    assert(nami_fdt_init_blob(dtb, n));
    nami_qcom_fdt_register();

    uint64_t val = 0;
    printf("gpu=%d:%#llx\n", nami_fdt_resolve_pa(NAMI_PA_GPU, &val), (unsigned long long)val); val = 0;
    printf("rscc=%d:%#llx\n", nami_fdt_resolve_pa(NAMI_PA_GPU_RSCC, &val), (unsigned long long)val); val = 0;
    printf("rmtfs=%d:%#llx\n", nami_fdt_resolve_pa(NAMI_PA_RMTFS_MEM, &val), (unsigned long long)val); val = 0;
    printf("mdss_carve=%d:%#llx\n", nami_fdt_resolve_pa(NAMI_PA_MDSS_CARVE, &val), (unsigned long long)val); val = 0;
    printf("dsi_pkt=%d:%#llx\n", nami_fdt_resolve_pa(NAMI_PA_DSI_PKT_MEM, &val), (unsigned long long)val); val = 0;
    printf("llcc=%d:%#llx\n", nami_fdt_resolve_pa(NAMI_PA_LLCC, &val), (unsigned long long)val); val = 0;
    printf("llcc_bcast=%d:%#llx\n", nami_fdt_resolve_pa(NAMI_PA_LLCC_BCAST, &val), (unsigned long long)val);
    return 0;
}
"""


@unittest.skipUnless(shutil.which("clang") or shutil.which("cc"), "no host C compiler")
class TestSys65SiblingFixes(unittest.TestCase):
    def test_gmu_fw_loader_and_profiles(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        with tempfile.TemporaryDirectory(prefix="sys65-gmu-") as td:
            d = Path(td)
            (d / "gmu_test.c").write_text(GMU_HARNESS_C, encoding="utf-8")
            dtb = d / "a620.dtb"
            dtb.write_bytes(
                build_dtb(
                    (
                        "",
                        [("#address-cells", be32(2)), ("#size-cells", be32(2))],
                        [
                            (
                                "qcom,kgsl-3d0@3d00000",
                                [
                                    ("compatible", cstr("qcom,kgsl-3d0")),
                                    ("qcom,chipid", be32(0x06020000)),
                                ],
                                [],
                            )
                        ],
                    )
                )
            )
            exe = d / "gmu_test"
            r = subprocess.run(
                [
                    cc,
                    "-std=gnu11",
                    "-Wall",
                    "-Wextra",
                    "-Wno-unused-function",
                    "-Wno-unused-parameter",
                    "-Wno-format",
                    f"-I{CORE}",
                    f"-I{QCOM}",
                    f"-I{SRC / 'pexpert'}",
                    f"-I{SRC / 'pexpert' / 'pexpert' / 'arm64'}",
                    f"-I{SRC}",
                    str(CORE / "nami_fdt.c"),
                    str(CORE / "nami_profile.c"),
                    str(SM7250_SRC),
                    str(SM7150_SRC),
                    str(SM8150_SRC),
                    str(d / "gmu_test.c"),
                    "-o",
                    str(exe),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            run = subprocess.run([str(exe), str(dtb)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn("SYS-65 GMU loader + profile host tests PASS", run.stdout)

    def test_fdt_inline_rscc_and_carveouts(self) -> None:
        cc = shutil.which("clang") or shutil.which("cc")
        with tempfile.TemporaryDirectory(prefix="sys65-fdt-") as td:
            d = Path(td)
            wrapper = d / "fdt_wrap.c"
            wrapper.write_text(FDT_HARNESS_C, encoding="utf-8")
            exe = d / "fdt_test"
            r = subprocess.run(
                [
                    cc,
                    "-std=gnu11",
                    "-DNAMI_FDT_WITH_BOARD_SCHEMA",
                    f"-I{CORE}",
                    f"-I{QCOM}",
                    f"-I{SRC / 'pexpert'}",
                    f"-I{SRC / 'pexpert' / 'pexpert' / 'arm64'}",
                    f"-I{SRC}",
                    str(CORE / "nami_fdt.c"),
                    str(QCOM / "nami_qcom_fdt.c"),
                    str(wrapper),
                    "-o",
                    str(exe),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(r.returncode, 0, r.stderr)

            def run_dtb(tree) -> dict[str, tuple[int, int]]:
                p = d / "t.dtb"
                p.write_bytes(build_dtb(tree))
                out = subprocess.run([str(exe), str(p)], capture_output=True, text=True, check=True).stdout
                res = {}
                for line in out.strip().splitlines():
                    k, v = line.split("=")
                    ok_s, val_s = v.split(":")
                    res[k] = (int(ok_s), int(val_s, 0))
                return res

            # Case 1: SM7250 (redfin/bramble/barbet) separate "rscc" + 35 MiB cont_splash_region + rmtfs-mem
            r7250 = run_dtb((
                "",
                [("#address-cells", be32(2)), ("#size-cells", be32(2))],
                [
                    ("qcom,kgsl-3d0@3d00000", [
                        ("compatible", cstr("qcom,kgsl-3d0")),
                        ("reg", be64(0x3d00000, 0x40000, 0x3de0000, 0x10000)),
                        ("reg-names", cstr_list("kgsl_3d0_reg_memory", "rscc")),
                    ], []),
                    ("reserved-memory", [("#address-cells", be32(2)), ("#size-cells", be32(2))], [
                        ("cont_splash_region@a0000000", [("reg", be64(0xa0000000, 0x2300000))], []),
                        ("rmtfs_mem@f2900000", [("compatible", cstr("qcom,rmtfs-mem")), ("reg", be64(0xf2900000, 0x280000))], []),
                    ]),
                    ("llcc@9200000", [
                        ("compatible", cstr("qcom,llcc-v1")),
                        ("reg", be64(0x9200000, 0x100000, 0x9600000, 0x50000)),
                    ], []),
                ],
            ))
            self.assertEqual(r7250["gpu"], (1, 0x3d00000))
            self.assertEqual(r7250["rscc"], (1, 0x3de0000))
            self.assertEqual(r7250["rmtfs"], (1, 0xf2900000))
            self.assertEqual(r7250["mdss_carve"], (1, 0xa1400000))
            self.assertEqual(r7250["dsi_pkt"], (1, 0xa22ff000))
            self.assertEqual(r7250["llcc"], (1, 0x9200000))
            self.assertEqual(r7250["llcc_bcast"], (1, 0x9600000))

            # Case 2: SM7150 (sunfish) inline RSCC in qcom,gpu-gmu + 23 MiB cont_splash_region + sdmmagpie LLCC broadcast-off
            r7150 = run_dtb((
                "",
                [("#address-cells", be32(2)), ("#size-cells", be32(2))],
                [
                    ("qcom,kgsl-3d0@5000000", [
                        ("compatible", cstr("qcom,kgsl-3d0")),
                        ("reg", be64(0x5000000, 0x40000)),
                        ("reg-names", cstr("kgsl_3d0_reg_memory")),
                    ], []),
                    ("qcom,gmu@506a000", [
                        ("compatible", cstr("qcom,gpu-gmu")),
                        ("reg", be64(0x506a000, 0x30000, 0xb290000, 0x10000, 0xb490000, 0x10000)),
                        ("reg-names", cstr_list("kgsl_gmu_reg", "kgsl_gmu_pdc_cfg", "kgsl_gmu_pdc_seq")),
                    ], []),
                    ("reserved-memory", [("#address-cells", be32(2)), ("#size-cells", be32(2))], [
                        ("cont_splash_region@9c000000", [("reg", be64(0x9c000000, 0x1700000))], []),
                    ]),
                    ("qcom,llcc@9200000", [
                        ("compatible", cstr("qcom,llcc-core")),
                        ("reg", be64(0x9200000, 0x450000)),
                        ("qcom,llcc-broadcast-off", be32(0x400000)),
                    ], []),
                ],
            ))
            self.assertEqual(r7150["gpu"], (1, 0x5000000))
            self.assertEqual(r7150["rscc"], (1, 0x508d000))  # 0x506a000 + 0x23000
            self.assertEqual(r7150["mdss_carve"], (0, 0))    # 23 MiB < 33 MiB: refused safely
            self.assertEqual(r7150["dsi_pkt"], (1, 0x9d6ff000))  # 0x9c000000 + 0x1700000 - 0x1000
            self.assertEqual(r7150["llcc"], (1, 0x9200000))
            self.assertEqual(r7150["llcc_bcast"], (1, 0x9600000))

            # Case 3: SM8150 (flame) upstream qcom,adreno-gmu-640.1 inline RSCC + 5-reg sm8150-llcc
            r8150 = run_dtb((
                "",
                [("#address-cells", be32(2)), ("#size-cells", be32(2))],
                [
                    ("gpu@2c00000", [
                        ("compatible", cstr_list("qcom,adreno-640.1", "qcom,adreno")),
                        ("reg", be64(0x2c00000, 0x40000)),
                    ], []),
                    ("gmu@2c6a000", [
                        ("compatible", cstr_list("qcom,adreno-gmu-640.1", "qcom,adreno-gmu")),
                        ("reg", be64(0x2c6a000, 0x30000, 0xb290000, 0x10000, 0xb490000, 0x10000)),
                        ("reg-names", cstr_list("gmu", "gmu_pdc", "gmu_pdc_seq")),
                    ], []),
                    ("system-cache-controller@9200000", [
                        ("compatible", cstr("qcom,sm8150-llcc")),
                        ("reg", be64(
                            0x9200000, 0x50000,
                            0x9280000, 0x50000,
                            0x9300000, 0x50000,
                            0x9380000, 0x50000,
                            0x9600000, 0x50000,
                        )),
                        ("reg-names", cstr_list("llcc0_base", "llcc1_base", "llcc2_base", "llcc3_base", "llcc_broadcast_base")),
                    ], []),
                ],
            ))
            self.assertEqual(r8150["gpu"], (1, 0x2c00000))
            self.assertEqual(r8150["rscc"], (1, 0x2c8d000))  # 0x2c6a000 + 0x23000
            self.assertEqual(r8150["llcc"], (1, 0x9200000))
            self.assertEqual(r8150["llcc_bcast"], (1, 0x9600000))

    def test_device_packs_and_multisoc_tables(self) -> None:
        # Verify flame GMU firmware filename matches QcomSM8150Profile ("a640_gmu.bin")
        flame = tomllib.loads((REPO / "devices" / "flame" / "device.toml").read_text())
        self.assertIn("a640_gmu.bin", flame["firmware"]["gpu_boot_files"])
        self.assertNotIn("a630_gmu.bin", flame["firmware"]["gpu_boot_files"])

        # Verify every device pack's board_only_addrs are populated and present in [soc.addrs]
        for dev in ("redfin", "bramble", "barbet", "sunfish", "flame"):
            cfg = tomllib.loads((REPO / "devices" / dev / "device.toml").read_text())
            board_only = set((cfg.get("soc") or {}).get("board_only_addrs") or ())
            addrs = set(((cfg.get("soc") or {}).get("addrs") or {}).keys())
            self.assertTrue(board_only, f"{dev}: board_only_addrs must not be empty")
            self.assertTrue(board_only.issubset(addrs), f"{dev}: board_only_addrs missing from [soc.addrs]: {board_only - addrs}")

        # Verify multi-SoC entries in nami_usb.c, nami_llcc.c, nami_ufs.c
        usb_src = (QCOM / "nami_usb.c").read_text()
        for soc in ('"sm7250"', '"sm7150"', '"sm8150"'):
            self.assertIn(f".soc               = {soc}", usb_src)
        llcc_src = (QCOM / "nami_llcc.c").read_text()
        for soc in ('"sm7250"', '"sm7150"', '"sm8150"'):
            self.assertIn(f".soc         = {soc}", llcc_src)
        ufs_src = (QCOM / "nami_ufs.c").read_text()
        for tok in ("sm7250_rails", "sm7150_rails", "sm8150_rails", "ufs_pwr_add_fdt_rail"):
            self.assertIn(tok, ufs_src)

        # Verify QcomCamera / QcomVenus defensive guards
        cam_src = (QCOM / "nami_cam.c").read_text()
        self.assertIn("refgen_on declined on non-SM7250", cam_src)
        venus_src = (QCOM / "nami_venus.c").read_text()
        self.assertIn("SMMU setup declined: no runnable video.venus profile", venus_src)
        icp_src = (QCOM / "nami_icp.c").read_text()
        self.assertIn("SMMU setup declined on non-SM7250", icp_src)


if __name__ == "__main__":
    unittest.main()
