#!/usr/bin/env python3
"""Host unit & kext integration tests for SYS-78 MaliG710CSF GPU probe kext:
  1. Pure-C hardware decoder, FDT discovery, and PMU-guarded probe under C11
     ASan+UBSan (`kexts/soc/exynos/MaliG710CSF/src/mali_g710_hw.h`):
     - Valhall / CSF v10 `GPU_ID`, `CSF_ID`, `L2_FEATURES`, `MMU_FEATURES`,
       `TILER_FEATURES`, `THREAD_FEATURES`, and 64-bit core-mask popcount
       decoding (including Mali-G710 MC10 `0xA8620004` and UBSan shift guards).
     - Synthetic GS201 (`cheetah`) FDT discovery: `/mali@28000000`, 3 GIC SPI
       INTIDs (`JOB`=361, `MMU`=362, `GPU`=360), `pd-g3d@18061E00` and
       `pd-embedded_g3d@18062000` via `power-domains` phandles, plus
       `arm,mali-valhall-csf` / `gpu_job` alternate bindings and PD fallback.
     - Optional live A17 `cheetah-live-a17.dtb` FDT discovery verification when
       available on the host.
     - AXI safety gate: PD-OFF (`g3d=0`, `emb=0`, or both off) and PD-UNKNOWN
       guarantee ZERO reads to `MALI_G710_SPACE_GPU`.
     - PD-ON full Mali-G710 MC10 register probe and bad-ID (`0x0`/`0xFFFFFFFF`)
       rejection.
     - Strict decline on non-Mali FDTs (Qualcomm SM7250 / Pixel 5 & QEMU virt).
  2. C++20 header cleanliness (`-std=gnu++20 -Wall -Wextra -Werror`).
  3. Portable KPI ABI v2 manifest, `cheetah` selection, `redfin` isolation,
     `.kext` Mach-O build (0 B `xnu_init`, 0 peer imports, 0 `FROM_MACROS`),
     prelink check, and `layer-audit.py --check`.
"""
from __future__ import annotations

import importlib.util
import os
import re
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
MALI_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "MaliG710CSF"
LIVE_A17_DTB = Path.home() / "ios27-redfin-data" / "scratch-cheetah-assess" / "cheetah-live-a17.dtb"
SCRATCH_KERNEL = Path.home() / "ios27-redfin-data" / "scratch-cheetah-assess" / "kernel.release.nami"

_XNU_NODRIVERS_DIR = Path(
    os.environ.get("NAMI_XNU_BUILD_DIR")
    or (Path.home() / "redfin27-build" / "work" / "xnu-nodrivers")
)


def _find_nodrivers_kernel() -> Path | None:
    kdir = _XNU_NODRIVERS_DIR / "dst" / "System" / "Library" / "Kernels"
    for name in ("kernel.release.nami", "kernel.development.nami"):
        p = kdir / name
        if p.is_file():
            return p
    if SCRATCH_KERNEL.is_file():
        return SCRATCH_KERNEL
    return None


def _load_mod(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, str(path))
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


mk_kext = _load_mod("mk_nami_kext_sys78_mali", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_mod("nami_kext_link_sys78_mali", TOOLS_DIR / "nami-kext-link.py")
bdk = _load_mod("build_device_kexts_sys78_mali", TOOLS_DIR / "build-device-kexts.py")


# ---------------------------------------------------------------------------
# Minimal big-endian FDT builders (GS201 cheetah, generic Valhall CSF, redfin)
# ---------------------------------------------------------------------------

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_END = 9


def _align4(buf: bytearray) -> None:
    while len(buf) & 3:
        buf.append(0)


def _finish_fdt(struct_buf: bytearray, strings: bytearray) -> bytes:
    struct_buf.extend(struct.pack(">I", FDT_END))
    hdr_size = 40
    mem_rsv = b"\x00" * 16
    off_mem_rsvmap = hdr_size
    off_dt_struct = off_mem_rsvmap + len(mem_rsv)
    off_dt_strings = off_dt_struct + len(struct_buf)
    totalsize = off_dt_strings + len(strings)
    header = struct.pack(
        ">10I",
        FDT_MAGIC,
        totalsize,
        off_dt_struct,
        off_dt_strings,
        off_mem_rsvmap,
        17,
        16,
        0,
        len(strings),
        len(struct_buf),
    )
    return header + mem_rsv + bytes(struct_buf) + bytes(strings)


def _make_fdt_writer():
    strings = bytearray()
    str_cache: dict[str, int] = {}
    struct_buf = bytearray()

    def str_off(s: str) -> int:
        if s not in str_cache:
            str_cache[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\x00")
        return str_cache[s]

    def begin_node(name: str) -> None:
        struct_buf.extend(struct.pack(">I", FDT_BEGIN_NODE))
        struct_buf.extend(name.encode("ascii") + b"\x00")
        _align4(struct_buf)

    def end_node() -> None:
        struct_buf.extend(struct.pack(">I", FDT_END_NODE))

    def prop(name: str, data: bytes) -> None:
        struct_buf.extend(struct.pack(">III", FDT_PROP, len(data), str_off(name)))
        struct_buf.extend(data)
        _align4(struct_buf)

    def u32s(*vals: int) -> bytes:
        return struct.pack(f">{len(vals)}I", *vals)

    def strlist(*items: str) -> bytes:
        return b"".join(s.encode("ascii") + b"\x00" for s in items)

    return struct_buf, strings, begin_node, end_node, prop, u32s, strlist


def _build_gs201_mali_fdt() -> bytes:
    """Faithful GS201 cheetah A17 FDT slice for /mali@28000000 + G3D power domains."""
    struct_buf, strings, begin_node, end_node, prop, u32s, strlist = _make_fdt_writer()

    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("compatible", strlist("google,GS201 CHEETAH", "google,GS201"))
    prop("interrupt-parent", u32s(1))

    begin_node("interrupt-controller@10400000")
    prop("compatible", strlist("arm,gic-v3"))
    prop("#interrupt-cells", u32s(3))
    prop("interrupt-controller", b"")
    prop("phandle", u32s(1))
    end_node()

    begin_node("pd-g3d@18061E00")
    prop("compatible", strlist("samsung,exynos-pd"))
    prop("reg", u32s(0, 0x18061E00, 0x20))
    prop("cal_id", u32s(0xB1380007))
    prop("status", strlist("okay"))
    prop("#power-domain-cells", u32s(0))
    prop("phandle", u32s(0x57))
    end_node()

    begin_node("pd-embedded_g3d@18062000")
    prop("compatible", strlist("samsung,exynos-pd"))
    prop("reg", u32s(0, 0x18062000, 0x20))
    prop("cal_id", u32s(0xB1380006))
    prop("status", strlist("okay"))
    prop("power-domains", u32s(0x57))
    prop("#power-domain-cells", u32s(0))
    prop("phandle", u32s(0x58))
    end_node()

    begin_node("mali@28000000")
    prop("compatible", strlist("arm,malit6xx"))
    prop("reg", u32s(0, 0x28000000, 0x480000))
    prop("interrupts", u32s(0, 0x149, 4, 0, 0x14A, 4, 0, 0x148, 4))
    prop("interrupt-names", strlist("JOB", "MMU", "GPU"))
    prop("power-domains", u32s(0x57, 0x58))
    prop("power-domain-names", strlist("top", "cores"))
    prop("g3d_genpd_name", strlist("pd-embedded_g3d"))
    prop("gpu_pmu_status_reg_offset", u32s(0x2004))
    prop("gpu_pmu_status_local_pwr_mask", u32s(0x01))
    prop("gpu0_cmu_cal_id", u32s(0x0B040006))
    prop("gpu1_cmu_cal_id", u32s(0x0B040005))
    prop("gpu_dvfs_max_freq", u32s(0xDBBA0))
    prop("gpu_dvfs_min_freq", u32s(0))
    end_node()

    end_node()
    return _finish_fdt(struct_buf, strings)


def _build_valhall_alt_fdt() -> bytes:
    """Alternate Valhall CSF FDT using arm,mali-valhall-csf + gpu_job/gpu_mmu/gpu_gpu."""
    struct_buf, strings, begin_node, end_node, prop, u32s, strlist = _make_fdt_writer()

    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("interrupt-parent", u32s(1))

    begin_node("interrupt-controller@10400000")
    prop("compatible", strlist("arm,gic-v3"))
    prop("#interrupt-cells", u32s(3))
    prop("interrupt-controller", b"")
    prop("phandle", u32s(1))
    end_node()

    begin_node("gpu@1f000000")
    prop("compatible", strlist("arm,mali-valhall-csf", "arm,mali-g710"))
    prop("reg", u32s(0, 0x1F000000, 0x200000))
    prop("interrupts", u32s(0, 100, 4, 0, 101, 4, 0, 102, 4))
    prop("interrupt-names", strlist("gpu_gpu", "gpu_mmu", "gpu_job"))
    end_node()

    end_node()
    return _finish_fdt(struct_buf, strings)


def _build_exynos_missing_pd_fdt() -> bytes:
    """Exynos Mali FDT marking G3D PD required but missing both PD nodes (must fail safe)."""
    struct_buf, strings, begin_node, end_node, prop, u32s, strlist = _make_fdt_writer()

    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))

    begin_node("mali@28000000")
    prop("compatible", strlist("arm,malit6xx"))
    prop("reg", u32s(0, 0x28000000, 0x480000))
    prop("g3d_genpd_name", strlist("pd-embedded_g3d"))
    prop("gpu_pmu_status_reg_offset", u32s(0x2004))
    end_node()

    end_node()
    return _finish_fdt(struct_buf, strings)


def _build_non_mali_qcom_fdt() -> bytes:
    """Qualcomm SM7250 (Pixel 5 / redfin) FDT with Adreno 620 — must decline cleanly."""
    struct_buf, strings, begin_node, end_node, prop, u32s, strlist = _make_fdt_writer()

    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("compatible", strlist("google,redfin", "qcom,lito"))

    begin_node("gpu@3d00000")
    prop("compatible", strlist("qcom,adreno-620.1", "qcom,adreno"))
    prop("reg", u32s(0, 0x03D00000, 0x40000))
    end_node()

    end_node()
    return _finish_fdt(struct_buf, strings)


def _c_byte_array(name: str, data: bytes) -> str:
    hex_bytes = ", ".join(f"0x{b:02x}" for b in data)
    return f"static const uint8_t {name}[] = {{ {hex_bytes} }};\n"


class TestSys78MaliG710CSF(unittest.TestCase):
    def _compile_and_run_c(self, src_code: str, tag: str, extra_args: list[str] | None = None) -> str:
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix=f"sys78-mali-{tag}-") as td:
            src = Path(td) / f"{tag}.c"
            exe = Path(td) / tag
            src.write_text(src_code, encoding="utf-8")
            cmd = [
                cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                f"-I{CORE_DIR}",
                f"-I{MALI_DIR / 'src'}",
                str(src),
                str(CORE_DIR / "nami_fdt.c"),
                "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C compile failed:\n{r.stderr}")
            run_cmd = [str(exe)] + (extra_args or [])
            run = subprocess.run(run_cmd, capture_output=True, text=True, timeout=30)
            self.assertEqual(
                run.returncode, 0,
                f"Test binary failed ({run.returncode}):\nSTDOUT:\n{run.stdout}\nSTDERR:\n{run.stderr}",
            )
            return run.stdout

    def test_mali_g710_hw_decoders_fdt_and_mock_probe_asan(self):
        gs201_fdt = _build_gs201_mali_fdt()
        alt_fdt = _build_valhall_alt_fdt()
        missing_pd_fdt = _build_exynos_missing_pd_fdt()
        qcom_fdt = _build_non_mali_qcom_fdt()

        src = (
            '#include <assert.h>\n'
            '#include <stdio.h>\n'
            '#include <stdlib.h>\n'
            '#include <string.h>\n'
            '#include "nami_fdt.h"\n'
            '#include "mali_g710_hw.h"\n\n'
            + _c_byte_array("g_gs201_fdt", gs201_fdt)
            + _c_byte_array("g_alt_fdt", alt_fdt)
            + _c_byte_array("g_missing_pd_fdt", missing_pd_fdt)
            + _c_byte_array("g_qcom_fdt", qcom_fdt)
            + r'''
struct mock_mali_hw {
    uint32_t pd_g3d_status;
    uint32_t pd_emb_status;
    uint32_t pd_g3d_reads;
    uint32_t pd_emb_reads;
    uint32_t gpu_mmio_reads;
    uint32_t regs[MALI_GPU_CTRL_PAGE_SIZE / 4u];
};

static uint32_t
mock_rd32(void *ctx, uint32_t space, uint32_t off)
{
    struct mock_mali_hw *hw = (struct mock_mali_hw *)ctx;
    if (space == MALI_G710_SPACE_PD_G3D) {
        assert(off == MALI_EXYNOS_PD_STATUS_OFF);
        hw->pd_g3d_reads++;
        return hw->pd_g3d_status;
    }
    if (space == MALI_G710_SPACE_PD_EMB) {
        assert(off == MALI_EXYNOS_PD_STATUS_OFF);
        hw->pd_emb_reads++;
        return hw->pd_emb_status;
    }
    assert(space == MALI_G710_SPACE_GPU);
    assert((off & 3u) == 0u && off < MALI_GPU_CTRL_PAGE_SIZE);
    hw->gpu_mmio_reads++;
    return hw->regs[off / 4u];
}

static const struct mali_g710_io_ops g_mock_io = {
    .rd32 = mock_rd32,
};

static void
populate_mali_g710_mc10_regs(struct mock_mali_hw *hw)
{
    memset(hw->regs, 0, sizeof(hw->regs));
    /* GS201 Mali-G710: arch 10.8 rev 6, prod_major 2 (0xA862), r0p0 status 4 */
    hw->regs[MALI_REG_GPU_ID / 4u]                    = 0xA8620004u;
    /* L2: line=2^6 (64B), assoc=2^3 (8-way), slice=2^19 (512KiB), bus=2^8 (256-bit) */
    hw->regs[MALI_REG_L2_FEATURES / 4u]               = (8u << 24) | (19u << 16) | (3u << 8) | 6u;
    hw->regs[MALI_REG_CORE_FEATURES / 4u]             = 0x00000002u;
    /* Tiler: bin_size=2^9 (512B), max_active_levels=8 */
    hw->regs[MALI_REG_TILER_FEATURES / 4u]            = (8u << 8) | 9u;
    /* Mem features: 2 L2 slices ((1 << 8)) + coherent core group */
    hw->regs[MALI_REG_MEM_FEATURES / 4u]              = (1u << 8) | 1u;
    /* MMU: 48-bit VA, 40-bit PA */
    hw->regs[MALI_REG_MMU_FEATURES / 4u]              = (40u << 8) | 48u;
    /* 8 Address Spaces (AS0..AS7) */
    hw->regs[MALI_REG_AS_PRESENT / 4u]                = 0x000000FFu;
    /* CSF_ID: CSH 1.0.0, MCU 1.0.0 */
    hw->regs[MALI_REG_CSF_ID / 4u]                    = (1u << 26) | (1u << 10);
    hw->regs[MALI_REG_GPU_STATUS / 4u]                = MALI_GPU_STATUS_PWR_ACTIVE;
    hw->regs[MALI_REG_THREAD_MAX_THREADS / 4u]        = 2048u;
    hw->regs[MALI_REG_THREAD_MAX_WORKGROUP_SIZE / 4u] = 1024u;
    hw->regs[MALI_REG_THREAD_MAX_BARRIER_SIZE / 4u]   = 1024u;
    hw->regs[MALI_REG_THREAD_FEATURES / 4u]           = (1u << 30) | (4u << 24) | (16u << 16) | 32768u;
    /* MC10 shader core mask split across LO (6 cores) + HI (4 cores) = 10 cores */
    hw->regs[MALI_REG_SHADER_PRESENT_LO / 4u]         = 0x00070007u; /* 6 bits */
    hw->regs[MALI_REG_SHADER_PRESENT_HI / 4u]         = 0x0000000Fu; /* 4 bits */
    hw->regs[MALI_REG_TILER_PRESENT_LO / 4u]          = 0x00000001u;
    hw->regs[MALI_REG_L2_PRESENT_LO / 4u]             = 0x00000003u; /* 2 L2 slices */
    hw->regs[MALI_REG_L2_READY_LO / 4u]               = 0x00000003u;
    hw->regs[MALI_REG_COHERENCY_FEATURES / 4u]        = 0x00000001u;
    hw->regs[MALI_REG_COHERENCY_ENABLE / 4u]          = 31u;
    hw->regs[MALI_REG_MCU_STATUS / 4u]                = MALI_MCU_STATUS_DISABLED;
}

static void
test_decoders(void)
{
    /* GPU_ID decoding */
    struct mali_g710_gpu_id id;
    mali_g710_decode_gpu_id(0xA8620004u, &id);
    assert(id.arch_major == 10u && id.arch_minor == 8u && id.arch_rev == 6u);
    assert(id.product_major == 2u && id.product_id == 0xA862u);
    assert(id.version_major == 0u && id.version_minor == 0u && id.version_status == 4u);
    assert(id.is_csf);
    assert(strcmp(mali_g710_product_name(&id), "Mali-G710") == 0);

    mali_g710_decode_gpu_id(0xA8621060u, &id);
    assert(id.version_major == 1u && id.version_minor == 6u && id.version_status == 0u);
    assert(strcmp(mali_g710_product_name(&id), "Mali-G710") == 0);

    mali_g710_decode_gpu_id(0xA8670000u, &id);
    assert(strcmp(mali_g710_product_name(&id), "Mali-G610") == 0);

    mali_g710_decode_gpu_id(0xB8620000u, &id);
    assert(strcmp(mali_g710_product_name(&id), "Mali-G715") == 0);

    mali_g710_decode_gpu_id(0xFFFFFFFFu, &id);
    assert(!id.is_csf);
    assert(strcmp(mali_g710_product_name(&id), "Mali-Unknown") == 0);

    /* CSF_ID decoding */
    struct mali_g710_csf_id csf;
    uint32_t csf_raw = (2u << 26) | (3u << 20) | (4u << 16) | (5u << 10) | (6u << 4) | 7u;
    mali_g710_decode_csf_id(csf_raw, &csf);
    assert(csf.csh_major == 2u && csf.csh_minor == 3u && csf.csh_rev == 4u);
    assert(csf.mcu_major == 5u && csf.mcu_minor == 6u && csf.mcu_rev == 7u);

    /* L2_FEATURES shift-safety against 0xFFFFFFFF (must not UB under UBSan) */
    struct mali_g710_l2_info l2;
    mali_g710_decode_l2_features(0xFFFFFFFFu, 0u, 0u, &l2);
    assert(l2.line_size_bytes == 0u && l2.slice_size_bytes == 0u && l2.total_size_bytes == 0u);

    /* Popcount 64-bit */
    assert(mali_g710_popcount64(0x0000000F00070007ULL) == 10u);
    assert(mali_g710_popcount64(0ULL) == 0u);
    assert(mali_g710_popcount64(~0ULL) == 64u);

    /* AS_LOCKADDR encoding */
    assert(mali_g710_as_lockaddr(0x100000000ULL, 4096u) == (0x100000000ULL | 11ULL));
    assert(mali_g710_as_lockaddr(0x100200000ULL, 0x200000u) == (0x100200000ULL | 20ULL));
    assert(mali_g710_as_lockaddr(0x100000000ULL, 0u) == 47ULL);
    assert(mali_g710_as_lockaddr(~0ULL - 1024ULL, 4096u) == 47ULL);

    /* CSF instruction encoders */
    assert(mali_csf_nop() == 0ULL);
    assert(mali_csf_move48(92u, 0x000123456789ULL) == ((1ULL << 56) | (92ULL << 48) | 0x000123456789ULL));
    assert(mali_csf_move32(94u, 0x12345678u) == ((2ULL << 56) | (94ULL << 48) | 0x12345678ULL));
    assert(mali_csf_call(92u, 94u) == ((32ULL << 56) | (92ULL << 40) | (94ULL << 32)));
    assert(mali_csf_wait(0xFFu) == ((3ULL << 56) | (0xFFULL << 16)));
    assert(mali_csf_req_resource(0xFu) == ((34ULL << 56) | 0xFULL));
    assert(mali_csf_sync_add64_csg(92u, 94u) == ((51ULL << 56) | (92ULL << 40) | (94ULL << 32) | (2ULL << 1)));

    /* 30-bit Ring-0 fence sequence wrap comparison */
    assert(mali_g710_fence_seq_done(0u, 0u));
    assert(mali_g710_fence_seq_done(5u, 5u));
    assert(mali_g710_fence_seq_done(6u, 5u));
    assert(!mali_g710_fence_seq_done(4u, 5u));
    assert(mali_g710_fence_seq_done(1u, 0x3FFFFFFFu));
    assert(!mali_g710_fence_seq_done(0x3FFFFFFFu, 1u));

    /* CSF firmware binary header & TLV entry parser */
    uint8_t fw[128];
    memset(fw, 0, sizeof(fw));
    /* Header: magic 0xC3F13A6E, minor=3, major=0, hash=0xDEADBEEF, entries_end=0x44 */
    fw[0] = 0x6Eu; fw[1] = 0x3Au; fw[2] = 0xF1u; fw[3] = 0xC3u;
    fw[4] = 3u; fw[5] = 0u;
    fw[8] = 0xEFu; fw[9] = 0xBEu; fw[10] = 0xADu; fw[11] = 0xDEu;
    fw[0x10] = 0x44u;
    /* Entry 0 at 0x14: type=0 (IFACE), size=24 (0x18) -> ends at 0x2C */
    fw[0x14] = 0u; fw[0x15] = 24u;
    /* flags = READ|WRITE|CACHE(3), va=0x04000000..0x04001000, data=0x50..0x60 */
    fw[0x18] = (uint8_t)(MALI_FW_IF_READ | MALI_FW_IF_WRITE | (3u << 3));
    fw[0x1C + 3] = 0x04u;
    fw[0x20 + 1] = 0x10u; fw[0x20 + 3] = 0x04u;
    fw[0x24] = 0x50u;
    fw[0x28] = 0x60u;
    /* Entry 1 at 0x2C: type=0 (IFACE), size=24 (0x18), protected -> ends at 0x44 */
    fw[0x2C] = 0u; fw[0x2D] = 24u;
    fw[0x30] = (uint8_t)MALI_FW_IF_PROTECTED;
    fw[0x34 + 3] = 0x08u;
    fw[0x38 + 1] = 0x10u; fw[0x38 + 3] = 0x08u;

    struct mali_g710_fw_header fh;
    assert(mali_g710_fw_parse_header(fw, sizeof(fw), &fh));
    assert(fh.magic == MALI_FW_MAGIC && fh.major == 0u && fh.minor == 3u);
    assert(fh.git_hash == 0xDEADBEEFu && fh.entries_end == 0x44u);

    uint32_t cur = MALI_FW_HEADER_SIZE;
    struct mali_g710_fw_entry ent;
    struct mali_g710_fw_iface sec;
    assert(mali_g710_fw_next_entry(fw, fh.entries_end, &cur, &ent));
    assert(ent.type == MALI_FW_ENTRY_IFACE && ent.size == 24u);
    assert(mali_g710_fw_decode_iface(fw, sizeof(fw), &ent, &sec));
    assert(!sec.is_protected && sec.va_start == MALI_SHARED_IFACE_VA && sec.va_size == 0x1000u);
    assert(sec.data_start == 0x50u && sec.data_size == 0x10u && sec.cache_mode == 3u);

    assert(mali_g710_fw_next_entry(fw, fh.entries_end, &cur, &ent));
    assert(mali_g710_fw_decode_iface(fw, sizeof(fw), &ent, &sec));
    assert(sec.is_protected);
    assert(cur == fh.entries_end);
    assert(!mali_g710_fw_next_entry(fw, fh.entries_end, &cur, &ent));

    /* Bad magic must fail */
    fw[0] = 0u;
    assert(!mali_g710_fw_parse_header(fw, sizeof(fw), &fh));

    /* Valhall v10 MSAA sample count mask: 1x and 4x only (no 2x sample pattern) */
    assert(MALI_G710_SAMPLE_COUNT_MASK == ((1u << 1) | (1u << 4)));
    assert((MALI_G710_SAMPLE_COUNT_MASK & (1u << 2)) == 0u);

    /* GS201 GPU DMA pool policy constants & limit math */
    assert(MALI_G710_POOL_DEFAULT_MB == 768u);
    assert(MALI_G710_POOL_PREALLOC_MB == 512u);
    assert(MALI_G710_POOL_CLIENT_CAP_MB == 512u);
    assert(MALI_G710_POOL_PREALLOC_SLAB == (64ULL << 20));
    assert(MALI_G710_POOL_MAX_SLABS >= 512u);
    assert(MALI_G710_POOL_SG_GROW_TRIES >= 64u);

    uint32_t pool_mb = 0u, prealloc_mb = 0u, client_cap_mb = 0u, reserve_mb = 0u;
    mali_g710_pool_compute_limits(MALI_G710_POOL_DEFAULT_MB, MALI_G710_POOL_PREALLOC_MB,
        &pool_mb, &prealloc_mb, &client_cap_mb, &reserve_mb);
    assert(pool_mb == 768u && prealloc_mb == 512u && client_cap_mb == 512u && reserve_mb == 64u);

    /* Small pool clamps prealloc and client cap below pool budget */
    mali_g710_pool_compute_limits(256u, 512u, &pool_mb, &prealloc_mb, &client_cap_mb, &reserve_mb);
    assert(pool_mb == 256u && prealloc_mb == 256u && reserve_mb == 32u && client_cap_mb == 224u);

    /* Below-min and above-max pool sizes clamp safely */
    mali_g710_pool_compute_limits(16u, 128u, &pool_mb, &prealloc_mb, &client_cap_mb, &reserve_mb);
    assert(pool_mb == 64u && prealloc_mb == 64u && reserve_mb == 8u && client_cap_mb == 56u);

    mali_g710_pool_compute_limits(2048u, 768u, &pool_mb, &prealloc_mb, &client_cap_mb, &reserve_mb);
    assert(pool_mb == 1024u && prealloc_mb == 768u && reserve_mb == 64u && client_cap_mb == 512u);
}

static void
test_gs201_fdt_and_probe(void)
{
    assert(nami_fdt_init_blob(g_gs201_fdt, sizeof(g_gs201_fdt)));
    struct mali_g710_fdt_info fdt;
    assert(mali_g710_discover_fdt(&fdt));
    assert(fdt.found);
    assert(fdt.gpu_pa == 0x28000000ULL);
    assert(fdt.gpu_size == 0x480000ULL);
    assert(fdt.irq_job == 361u); /* SPI 0x149 + 32 */
    assert(fdt.irq_mmu == 362u); /* SPI 0x14A + 32 */
    assert(fdt.irq_gpu == 360u); /* SPI 0x148 + 32 */
    assert(fdt.pd_required);
    assert(fdt.has_pd_g3d && fdt.pd_g3d_pa == 0x18061E00ULL);
    assert(fdt.has_pd_emb_g3d && fdt.pd_emb_g3d_pa == 0x18062000ULL);
    assert(fdt.pmu_pwr_mask == 1u);
    assert(fdt.pmu_status_reg_off == 0x2004u);
    assert(!fdt.has_l2_hash);
    assert(fdt.gpu0_cmu_cal_id == 0x0B040006u);
    assert(fdt.gpu1_cmu_cal_id == 0x0B040005u);
    assert(fdt.dvfs_max_freq_khz == 0xDBBA0u);
    assert(strcmp(fdt.compat, "arm,malit6xx") == 0);

    struct mock_mali_hw hw;
    struct mali_g710_hw_probe probe;
    populate_mali_g710_mc10_regs(&hw);

    /* AXI SAFETY 1: pd-g3d OFF, pd-embedded_g3d ON -> ZERO GPU MMIO reads */
    hw.pd_g3d_status = 0u;
    hw.pd_emb_status = 1u;
    hw.pd_g3d_reads = hw.pd_emb_reads = hw.gpu_mmio_reads = 0u;
    assert(!mali_g710_probe_hw(&g_mock_io, &hw, &fdt, &probe));
    assert(probe.state == MALI_G710_STATE_PD_OFF);
    assert(!probe.pd_g3d_on && probe.pd_emb_on);
    assert(hw.pd_g3d_reads == 1u && hw.pd_emb_reads == 1u);
    assert(hw.gpu_mmio_reads == 0u);

    /* AXI SAFETY 2: pd-g3d ON, pd-embedded_g3d OFF -> ZERO GPU MMIO reads */
    hw.pd_g3d_status = 1u;
    hw.pd_emb_status = 0u;
    hw.pd_g3d_reads = hw.pd_emb_reads = hw.gpu_mmio_reads = 0u;
    assert(!mali_g710_probe_hw(&g_mock_io, &hw, &fdt, &probe));
    assert(probe.state == MALI_G710_STATE_PD_OFF);
    assert(probe.pd_g3d_on && !probe.pd_emb_on);
    assert(hw.pd_g3d_reads == 1u && hw.pd_emb_reads == 1u);
    assert(hw.gpu_mmio_reads == 0u);

    /* AXI SAFETY 3: both PDs OFF -> ZERO GPU MMIO reads */
    hw.pd_g3d_status = 0u;
    hw.pd_emb_status = 0u;
    hw.pd_g3d_reads = hw.pd_emb_reads = hw.gpu_mmio_reads = 0u;
    assert(!mali_g710_probe_hw(&g_mock_io, &hw, &fdt, &probe));
    assert(probe.state == MALI_G710_STATE_PD_OFF);
    assert(hw.gpu_mmio_reads == 0u);

    /* PD-ON FULL PROBE: Mali-G710 MC10 */
    hw.pd_g3d_status = 1u;
    hw.pd_emb_status = 1u;
    hw.pd_g3d_reads = hw.pd_emb_reads = hw.gpu_mmio_reads = 0u;
    assert(mali_g710_probe_hw(&g_mock_io, &hw, &fdt, &probe));
    assert(probe.state == MALI_G710_STATE_PROBED);
    assert(probe.pd_g3d_on && probe.pd_emb_on);
    assert(hw.pd_g3d_reads == 1u && hw.pd_emb_reads == 1u);
    assert(hw.gpu_mmio_reads > 0u);
    assert(probe.gpu_id == 0xA8620004u);
    assert(probe.id.arch_major == 10u && probe.id.arch_minor == 8u && probe.id.arch_rev == 6u);
    assert(probe.shader_core_count == 10u);
    assert(probe.shader_present == 0x0000000F00070007ULL);
    assert(probe.tiler_core_count == 1u);
    assert(probe.l2_slice_count == 2u);
    assert(probe.l2.line_size_bytes == 64u);
    assert(probe.l2.associativity == 8u);
    assert(probe.l2.slice_size_bytes == 512u * 1024u);
    assert(probe.l2.total_size_bytes == 1024u * 1024u);
    assert(probe.l2.bus_width_bits == 256u);
    assert(probe.mmu.va_bits == 48u && probe.mmu.pa_bits == 40u);
    assert(probe.mmu.as_present == 0xFFu && probe.mmu.as_count == 8u);
    assert(probe.csf.csh_major == 1u && probe.csf.mcu_major == 1u);
    assert(probe.tiler.max_bin_size_bytes == 512u && probe.tiler.max_active_levels == 8u);
    assert(probe.thread.max_workgroup_size == 1024u && probe.thread.max_registers == 32768u);

    /* BAD GPU_ID (0xFFFFFFFF) when PD is ON */
    hw.regs[MALI_REG_GPU_ID / 4u] = 0xFFFFFFFFu;
    hw.gpu_mmio_reads = 0u;
    assert(!mali_g710_probe_hw(&g_mock_io, &hw, &fdt, &probe));
    assert(probe.state == MALI_G710_STATE_BAD_ID);
    assert(hw.gpu_mmio_reads == 1u);

    nami_fdt_reset();
}

static void
test_alt_missing_pd_and_non_mali_fdt(void)
{
    /* Alternate Valhall CSF FDT with arm,mali-valhall-csf + gpu_* IRQ names */
    assert(nami_fdt_init_blob(g_alt_fdt, sizeof(g_alt_fdt)));
    struct mali_g710_fdt_info fdt;
    assert(mali_g710_discover_fdt(&fdt));
    assert(fdt.gpu_pa == 0x1F000000ULL && fdt.gpu_size == 0x200000ULL);
    assert(fdt.irq_gpu == 132u && fdt.irq_mmu == 133u && fdt.irq_job == 134u);
    assert(!fdt.pd_required);
    assert(strcmp(fdt.compat, "arm,mali-valhall-csf") == 0);
    nami_fdt_reset();

    /* Exynos FDT with pd_required=true but missing PD nodes must refuse GPU MMIO */
    assert(nami_fdt_init_blob(g_missing_pd_fdt, sizeof(g_missing_pd_fdt)));
    assert(mali_g710_discover_fdt(&fdt));
    assert(fdt.pd_required && !fdt.has_pd_g3d && !fdt.has_pd_emb_g3d);
    struct mock_mali_hw hw;
    struct mali_g710_hw_probe probe;
    memset(&hw, 0, sizeof(hw));
    populate_mali_g710_mc10_regs(&hw);
    assert(!mali_g710_probe_hw(&g_mock_io, &hw, &fdt, &probe));
    assert(probe.state == MALI_G710_STATE_PD_UNKNOWN);
    assert(hw.gpu_mmio_reads == 0u);
    nami_fdt_reset();

    /* Non-Mali Qualcomm FDT must decline cleanly */
    assert(nami_fdt_init_blob(g_qcom_fdt, sizeof(g_qcom_fdt)));
    assert(!mali_g710_discover_fdt(&fdt));
    assert(!fdt.found);
    hw.gpu_mmio_reads = 0u;
    assert(!mali_g710_probe_hw(&g_mock_io, &hw, &fdt, &probe));
    assert(probe.state == MALI_G710_STATE_ABSENT);
    assert(hw.gpu_mmio_reads == 0u);
    nami_fdt_reset();
}

int
main(int argc, char **argv)
{
    test_decoders();
    test_gs201_fdt_and_probe();
    test_alt_missing_pd_and_non_mali_fdt();

    /* Optional real live A17 cheetah DTB check when path is passed on argv[1] */
    if (argc > 1 && argv[1][0] != '\0') {
        FILE *fp = fopen(argv[1], "rb");
        assert(fp != NULL);
        assert(fseek(fp, 0, SEEK_END) == 0);
        long sz = ftell(fp);
        assert(sz > 64 && sz < (long)NAMI_FDT_MAX_SIZE);
        rewind(fp);
        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
        assert(buf != NULL);
        assert(fread(buf, 1u, (size_t)sz, fp) == (size_t)sz);
        fclose(fp);

        assert(nami_fdt_init_blob(buf, (size_t)sz));
        struct mali_g710_fdt_info live;
        assert(mali_g710_discover_fdt(&live));
        assert(live.found);
        assert(live.gpu_pa == 0x28000000ULL);
        assert(live.gpu_size == 0x480000ULL);
        assert(live.irq_job == 361u && live.irq_mmu == 362u && live.irq_gpu == 360u);
        assert(live.pd_required);
        assert(live.has_pd_g3d && live.pd_g3d_pa == 0x18061E00ULL);
        assert(live.has_pd_emb_g3d && live.pd_emb_g3d_pa == 0x18062000ULL);
        assert(live.pmu_pwr_mask == 1u);
        nami_fdt_reset();
        free(buf);
        printf("LIVE_A17_DTB_OK\n");
    }

    printf("MALI_G710_HW_OK\n");
    return 0;
}
'''
        )
        extra = [str(LIVE_A17_DTB)] if LIVE_A17_DTB.is_file() else []
        out = self._compile_and_run_c(src, "mali_g710_hw", extra_args=extra)
        self.assertIn("MALI_G710_HW_OK", out)
        if extra:
            self.assertIn("LIVE_A17_DTB_OK", out)

    def test_header_cpp20_clean(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        code = (
            '#include "mali_g710_hw.h"\n'
            'int main() {\n'
            '  struct mali_g710_gpu_id id{};\n'
            '  mali_g710_decode_gpu_id(0xA8620004u, &id);\n'
            '  struct mali_g710_csf_id csf{};\n'
            '  mali_g710_decode_csf_id(0x04000400u, &csf);\n'
            '  return (id.arch_major == 10u && id.product_id == 0xA862u && csf.mcu_major == 1u) ? 0 : 1;\n'
            '}\n'
        )
        with tempfile.TemporaryDirectory(prefix="sys78-mali-cpp20-") as td:
            src = Path(td) / "hdr.cpp"
            exe = Path(td) / "hdr"
            src.write_text(code, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", f"-I{MALI_DIR / 'src'}",
                str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C++20 compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"C++20 run failed:\n{run.stdout}\n{run.stderr}")

    def test_manifest_cheetah_selection_and_redfin_isolation(self):
        reg = bdk.load_kext_registry(REPO_ROOT)
        self.assertIn("MaliG710CSF", reg)
        kd = reg["MaliG710CSF"]
        self.assertEqual(kd["class"], "portable")
        self.assertEqual(kd["kpi_abi_version"], 2)
        self.assertEqual(kd["version"], "2.1.0")
        self.assertEqual(kd["category"], "soc/exynos")
        self.assertFalse(kd["in_tree"])
        self.assertEqual(kd["depends"], [])
        self.assertEqual(
            kd["provides"],
            [
                "nami_gpu_caps",
                "nami_gpu_pm_ops",
                "nami_gpu_surface_ops",
                "nami_gpu_scanout_ops",
                "nami_gpu_accel_ops",
            ],
        )

        _, cheetah_kexts = bdk.resolve_device_kexts("cheetah", repo_root=REPO_ROOT, registry=reg)
        cheetah_names = [k["name"] for k in cheetah_kexts]
        self.assertIn("MaliG710CSF", cheetah_names)
        self.assertNotIn("QcomAdrenoA6xx", cheetah_names)

        _, redfin_kexts = bdk.resolve_device_kexts("redfin", repo_root=REPO_ROOT, registry=reg)
        redfin_names = {k["name"] for k in redfin_kexts}
        self.assertNotIn("MaliG710CSF", redfin_names)
        self.assertIn("QcomAdrenoA6xx", redfin_names)

    def test_advertised_caps_and_pool_constants(self):
        csf_raw = (MALI_DIR / "src" / "mali_g710_csf.c").read_text(encoding="utf-8")
        csf_code = re.sub(r"/\*.*?\*/|//[^\n]*", "", csf_raw, flags=re.S)
        # Publish 1x/4x MSAA only via MALI_G710_SAMPLE_COUNT_MASK (never 2x MSAA).
        self.assertIn("caps.sample_count_mask            = MALI_G710_SAMPLE_COUNT_MASK;", csf_code)
        self.assertNotIn("(1u << 2)", csf_code)
        # Clear XR10 and AFBC until NamiMetalMali and ExynosDisplayDECON support them.
        self.assertNotIn("NAMI_GPU_CAP_XR10", csf_code)
        self.assertNotIn("NAMI_GPU_CAP_AFBC", csf_code)
        self.assertNotIn("NAMI_DISP_MOD_ARM_AFBC", csf_code)
        self.assertIn("caps.surface_mod                  = 0u;", csf_code)
        self.assertIn("out->surface_mod        = 0u;", csf_code)

        pool_src = (MALI_DIR / "src" / "mali_g710_pool.c").read_text(encoding="utf-8")
        self.assertIn("mali_g710_pool_compute_limits(", pool_src)
        self.assertIn("g_grow_max_bytes", pool_src)
        self.assertIn("MALI_POOL_PREALLOC_SLAB", pool_src)
        self.assertIn("MALI_POOL_SG_GROW_TRIES", pool_src)

    def test_cheetah_build_portable_zero_xnu_init_prelink_and_layer_audit(self):
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")
        kernel = _find_nodrivers_kernel()
        if kernel is None:
            self.skipTest("driverless base kernel not built")

        port_allow = nkl.load_kpi_allowlist(portable=True)
        forbid_macros = nkl.FROM_MACROS - nkl.PORTABLE_RUNTIME_HELPERS

        with tempfile.TemporaryDirectory(prefix="sys78-mali-build-") as td:
            out_dir = Path(td)
            summary = bdk.build_device_kexts(
                device="cheetah",
                out_dir=out_dir,
                kernel_path=kernel,
                repo_root=REPO_ROOT,
                jobs=1,
            )
            self.assertIsNotNone(summary["prelink_check"])
            by_name = {k["name"]: k for k in summary["prelink_check"]["kexts"]}
            self.assertIn("MaliG710CSF", by_name)

            kp = out_dir / "MaliG710CSF.kext"
            self.assertTrue(kp.is_file(), f"missing {kp}")
            meta = nkl.read_kext_meta(kp)
            self.assertEqual(meta["class"], "portable")
            self.assertIsNone(meta["kernel_uuid"])
            self.assertEqual(meta["kpi_abi_version"], 2)

            secs, syms = nkl.parse_macho_object(kp.read_bytes())
            xnu_init = sum(
                s.size for s in secs if s.sectname in ("__init_entry_set", "__mod_init_func")
            )
            self.assertEqual(xnu_init, 0, f"MaliG710CSF xnu_init must be 0 B, got {xnu_init}")

            undef = {s.name for s in syms if s.n_sect == 0 and (s.n_type & 0x0E) == 0}
            self.assertEqual(undef & forbid_macros, set(), "MaliG710CSF forbidden FROM_MACROS")
            disallowed = sorted(s for s in undef if not port_allow(s))
            self.assertEqual(disallowed, [], f"MaliG710CSF non-portable imports: {disallowed}")

            self.assertEqual(by_name["MaliG710CSF"]["peer_imports"], 0)
            self.assertEqual(by_name["MaliG710CSF"]["sections"]["xnu_init"], 0)
            self.assertEqual(by_name["MaliG710CSF"]["sections"]["startup"], 32)

            audit = subprocess.run(
                [
                    sys.executable,
                    str(TOOLS_DIR / "layer-audit.py"),
                    "--check",
                    "--kexts",
                    str(out_dir),
                    "--kernel",
                    str(kernel),
                    "--base",
                    "main",
                ],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
            )
            self.assertEqual(audit.returncode, 0, f"layer-audit failed:\n{audit.stdout}\n{audit.stderr}")


if __name__ == "__main__":
    unittest.main()
