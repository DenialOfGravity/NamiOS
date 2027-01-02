#!/usr/bin/env python3
"""Host unit & kext integration tests for SYS-78 Phase 4:
  1. ExynosThermalTMU@2.0.0 pure-C hardware & protocol logic under ASan+UBSan:
     - TRIMINFO 1-point & 2-point fuse decoding (9-bit GS201/Exynos7 + 8-bit
       Exynos4/5, invalid 0 / all-ones fallback, inverted trim_85 <= trim_25 guard)
     - code <-> millidegree C conversion (1-point, 2-point, negative temps,
       clamping [-40 C, 150 C], deci-degC rounding & invalid sentinel)
     - TMU v2 packed 2-probe CURRENT_TEMP extraction, packed 2-trip THD_RISE /
       THD_FALL programming, INTSTAT rise/fall decode, and mock MMIO INTCLEAR ack
     - ACPM TMU IPC 4-word packet framing (READ_TEMP, error ret != 0, range check,
       extended deci-degC precision) and bounds-checked ACPM SRAM mailbox ring
       transport (descriptor validation, ring wrap, seq wrap skipping 0, bad
       bounds rejection, timeout, channel-9 INTGR1/INTCR0 doorbell verification)
     - 4-level GS201 thermal cooling hysteresis policy & per-cluster CPU/GPU caps
     - GS201 cheetah MP FDT discovery (TMU_TOP 0x100a0000 INTID 833 + TMU_SUB
       0x100b0000 INTID 834, 7 zones BIG/MID/LITTLE/G3D/ISP/TPU/AUR, /acpm_tmu
       ch 9 + /acpm_ipc, /thermal-zones trips) and strict decline on Qualcomm FDT
  2. ExynosCPUFreq@2.0.0 pure-C DVFS/OPP/ACPM logic under ASan+UBSan:
     - GS201 tri-cluster FDT discovery (/exynos-acme 4x A55 + 2x A78 + 2x X1,
       cal-id 0x0b040002..4, min/max/resume, cpu_to_dom[0..7], /cal_if ch 0 +
       /acpm_ipc fvmap_addr=0x31000), exynos-dvfs-manager fallback, and strict
       decline on Qualcomm qcom,cpufreq-hw FDT
     - sibling-cpus CPU range parser ("0-3", "4-5", "6,7", OOB guard)
     - OPP normalization (sort, dedup keeping higher uV, [min, max] filter) &
       ACPM SRAM FVMAP parser (valid multi-domain table + OOB offset guard)
     - ACPM DVFS FREQ_REQ & FREQ_GET packet framing + mock ACPM SRAM ring
       transport (channel-0 doorbell, granted frequency, error status handling)
     - Safe frequency clamping (floor, thermal cap, BCL cap, cap beats boost)
     - DVFS governor step (immediate ramp up, 2x saturated jump at >= 95%,
       CLPC hint, boost floor, 3-tick down-hysteresis, immediate cap drop)
  3. C++20 header cleanliness for exynos_tmu_hw.h & exynos_cpufreq_hw.h.
  4. Portable KPI ABI v2 manifests, 12-kext cheetah build, xnu_init == 0 B,
     zero peer imports, zero FROM_MACROS, strict prelink against base XNU,
     layer-audit 0 violations, and redfin 100% isolation.
"""
from __future__ import annotations

import importlib.util
import os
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
TMU_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "ExynosThermalTMU"
CPUFREQ_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "ExynosCPUFreq"
EXYNOS_SOC_DIR = REPO_ROOT / "kexts" / "soc" / "exynos" / "ExynosSoC"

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


mk_kext = _load_mod("mk_nami_kext_sys78p4", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_mod("nami_kext_link_sys78p4", TOOLS_DIR / "nami-kext-link.py")
bdk = _load_mod("build_device_kexts_sys78p4", TOOLS_DIR / "build-device-kexts.py")


# ---------------------------------------------------------------------------
# Minimal big-endian FDT builders (GS201 cheetah MP & Qualcomm redfin)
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


def _build_gs201_cheetah_fdt() -> bytes:
    """Faithful GS201 cheetah MP FDT with TMU_TOP/TMU_SUB, ACPM IPC, exynos-acme, and thermal-zones."""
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

    begin_node("cal_if")
    prop("compatible", strlist("samsung,exynos_cal_if"))
    prop("reg", u32s(0, 0x1E080000, 0x8000))
    prop("acpm-ipc-channel", u32s(0))
    end_node()

    begin_node("acpm_ipc")
    prop("compatible", strlist("google,gs-acpm-ipc"))
    prop("reg", u32s(0, 0x18210000, 0x1000, 0, 0x18500000, 0x48000))
    prop("initdata-base", u32s(0xA000))
    prop("fvmap_addr", u32s(0x31000))
    end_node()

    begin_node("acpm_tmu")
    prop("acpm-ipc-channel", u32s(9))
    end_node()

    # 7 GS201 TMU v2 zones across TMU_TOP (0x100a0000, SPI 0x321) and TMU_SUB (0x100b0000, SPI 0x322)
    tmu_specs = [
        ("BIG@100A0000", 0x100A0000, 0x321, "BIG", 0, 0x187, True),
        ("MID@100A0000", 0x100A0000, 0x321, "MID", 1, 0x18A, True),
        ("LITTLE@100A0000", 0x100A0000, 0x321, "LITTLE", 2, 0x18D, False),
        ("G3D@100B0000", 0x100B0000, 0x322, "G3D", 3, 0x190, True),
        ("ISP@100A0000", 0x100A0000, 0x321, "ISP", 4, 0x193, False),
        ("TPU@100B0000", 0x100B0000, 0x322, "TPU", 5, 0x194, True),
        ("AUR@100B0000", 0x100B0000, 0x322, "AUR", 6, 0x197, False),
    ]
    for node_name, pa, spi, tname, tzid, ph, dfs in tmu_specs:
        begin_node(node_name)
        prop("compatible", strlist("samsung,gs201-tmu-v2"))
        prop("reg", u32s(0, pa, 0x800))
        prop("interrupts", u32s(0, spi, 4))
        prop("tmu_name", strlist(tname))
        prop("id", u32s(tzid))
        if dfs:
            prop("has-dfs-support", b"")
        prop("phandle", u32s(ph))
        end_node()

    begin_node("thermal-zones")
    begin_node("BIG")
    prop("thermal-sensors", u32s(0x187))
    begin_node("trips")
    begin_node("big-switch-on")
    prop("temperature", u32s(80000))
    prop("hysteresis", u32s(2000))
    prop("type", strlist("active"))
    end_node()
    begin_node("big-hot")
    prop("temperature", u32s(110000))
    prop("hysteresis", u32s(5000))
    prop("type", strlist("critical"))
    end_node()
    end_node()  # trips
    end_node()  # BIG
    end_node()  # thermal-zones

    # /exynos-acme (tri-cluster GS201: 4x A55 + 2x A78 + 2x X1)
    begin_node("exynos-acme")
    prop("compatible", strlist("samsung,exynos-acme"))
    prop("status", strlist("okay"))
    acme_specs = [
        ("domain@0", "0-3", 0x0B040002, 0, 300000, 1803000, 1197000, "LITTLE"),
        ("domain@1", "4-5", 0x0B040003, 1, 400000, 2348000, 1491000, "MID"),
        ("domain@2", "6-7", 0x0B040004, 2, 500000, 2850000, 1826000, "BIG"),
    ]
    for dname, sib, cal_id, dm_type, fmin, fmax, fres, cool in acme_specs:
        begin_node(dname)
        prop("sibling-cpus", strlist(sib))
        prop("cal-id", u32s(cal_id))
        prop("dm-type", u32s(dm_type))
        prop("min-freq", u32s(fmin))
        prop("max-freq", u32s(fmax))
        prop("resume-freq", u32s(fres))
        prop("tz-cooling-name", strlist(cool))
        end_node()
    end_node()  # exynos-acme

    end_node()  # root
    return _finish_fdt(struct_buf, strings)


def _build_qcom_redfin_fdt() -> bytes:
    """Qualcomm SM7250 FDT (must be strictly declined by both ExynosThermalTMU & ExynosCPUFreq)."""
    struct_buf, strings, begin_node, end_node, prop, u32s, strlist = _make_fdt_writer()

    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(2))
    prop("compatible", strlist("google,redfin", "qcom,lito"))

    begin_node("soc")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(2))
    prop("ranges", b"")

    begin_node("thermal-sensor@c263000")
    prop("compatible", strlist("qcom,tsens26xx"))
    prop("reg", u32s(0, 0x0C263000, 0, 0x1000))
    end_node()

    begin_node("cpufreq-hw@18323000")
    prop("compatible", strlist("qcom,cpufreq-hw"))
    prop("reg", u32s(0, 0x18323000, 0, 0x1000))
    end_node()

    end_node()
    end_node()
    return _finish_fdt(struct_buf, strings)


def _c_byte_array(name: str, data: bytes) -> str:
    hex_bytes = ", ".join(f"0x{b:02x}" for b in data)
    return f"static const uint8_t {name}[{len(data)}] = {{ {hex_bytes} }};\n"


class TestSys78ExynosThermalAndCPUFreq(unittest.TestCase):
    def _compile_and_run_c(self, src_code: str, tag: str) -> str:
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix=f"sys78-p4-{tag}-") as td:
            src = Path(td) / f"{tag}.c"
            exe = Path(td) / tag
            src.write_text(src_code, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-O1", "-g",
                "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                f"-I{CORE_DIR}",
                f"-I{TMU_DIR / 'src'}",
                f"-I{CPUFREQ_DIR / 'src'}",
                f"-I{EXYNOS_SOC_DIR / 'src'}",
                str(src),
                str(CORE_DIR / "nami_fdt.c"),
                str(CORE_DIR / "nami_mbox.c"),
                "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C compile failed:\n{r.stderr}")
            env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
            run = subprocess.run([str(exe)], capture_output=True, text=True, env=env, timeout=30)
            self.assertEqual(run.returncode, 0, f"C test failed:\n{run.stdout}\n{run.stderr}")
            return run.stdout

    def test_exynos_tmu_hw_asan_ubsan(self):
        gs201_dtb = _build_gs201_cheetah_fdt()
        qcom_dtb = _build_qcom_redfin_fdt()

        src = (
            "#include <assert.h>\n"
            "#include <stdio.h>\n"
            "#include <string.h>\n"
            '#include "nami_fdt.h"\n'
            '#include "nami_mbox.h"\n'
            '#include "exynos_acpm_hw.h"\n'
            '#include "exynos_tmu_hw.h"\n\n'
            + _c_byte_array("g_gs201_dtb", gs201_dtb)
            + _c_byte_array("g_qcom_dtb", qcom_dtb)
            + r'''
struct mock_tmu_hw {
    uint32_t bank_regs[EXYNOS_TMU_MAX_BANKS][0x200];
    uint32_t mbox_regs[0x40];
    uint32_t sram[0x4000]; /* 64 KiB word-addressed */
    uint32_t irq_clears;
    uint32_t last_intgr1;
    uint32_t last_intcr0;
    uint32_t acpm_auto_reply;
    int8_t   acpm_reply_temp_c;
    uint8_t  acpm_reply_ret;
    uint8_t  acpm_reply_stat;
    uint8_t  acpm_force_zero_w1;
};

static uint32_t mock_bank_rd32(void *ctx, uint32_t space, uint32_t bank_idx, uint32_t off) {
    struct mock_tmu_hw *m = (struct mock_tmu_hw *)ctx;
    assert(space == EXYNOS_TMU_SPACE_BANK && bank_idx < EXYNOS_TMU_MAX_BANKS && (off / 4u) < 0x200u);
    return m->bank_regs[bank_idx][off / 4u];
}

static void mock_bank_wr32(void *ctx, uint32_t space, uint32_t bank_idx, uint32_t off, uint32_t val) {
    struct mock_tmu_hw *m = (struct mock_tmu_hw *)ctx;
    assert(space == EXYNOS_TMU_SPACE_BANK && bank_idx < EXYNOS_TMU_MAX_BANKS && (off / 4u) < 0x200u);
    m->bank_regs[bank_idx][off / 4u] = val;
    if (off == EXYNOS_TMUV2_REG_INTCLEAR) {
        m->bank_regs[bank_idx][EXYNOS_TMUV2_REG_INTSTAT / 4u] &= ~val;
        m->irq_clears++;
    }
}

static uint32_t mock_acpm_rd32(void *ctx, uint32_t space, uint32_t off) {
    struct mock_tmu_hw *m = (struct mock_tmu_hw *)ctx;
    if (space == EXYNOS_ACPM_SPACE_MBOX) {
        assert((off / 4u) < 0x40u);
        return m->mbox_regs[off / 4u];
    }
    assert(space == EXYNOS_ACPM_SPACE_SRAM && (off / 4u) < 0x4000u);
    return m->sram[off / 4u];
}

static void mock_acpm_wr32(void *ctx, uint32_t space, uint32_t off, uint32_t val) {
    struct mock_tmu_hw *m = (struct mock_tmu_hw *)ctx;
    if (space == EXYNOS_ACPM_SPACE_MBOX) {
        assert((off / 4u) < 0x40u);
        m->mbox_regs[off / 4u] = val;
        if (off == EXYNOS_ACPM_MBOX_INTGR1) {
            m->last_intgr1 = val;
            if (m->acpm_auto_reply) {
                uint32_t desc = 0x2000u;
                uint32_t q_len = m->sram[(desc + EXYNOS_ACPM_DESC_Q_LEN_OFF) / 4u];
                uint32_t rx_rear_off = m->sram[(desc + EXYNOS_ACPM_DESC_RX_REAR_OFF) / 4u];
                uint32_t rx_base = m->sram[(desc + EXYNOS_ACPM_DESC_RX_BASE_OFF) / 4u];
                uint32_t tx_front_off = m->sram[(desc + EXYNOS_ACPM_DESC_TX_FRONT_OFF) / 4u];
                uint32_t tx_base = m->sram[(desc + EXYNOS_ACPM_DESC_TX_BASE_OFF) / 4u];
                uint32_t rslot = m->sram[rx_rear_off / 4u];
                uint32_t req0 = m->sram[(rx_base + rslot * 16u + 0u) / 4u];
                uint32_t req1 = m->sram[(rx_base + rslot * 16u + 4u) / 4u];
                m->sram[rx_rear_off / 4u] = (rslot + 1u) % q_len;

                uint8_t rtype = (uint8_t)(req1 & 0xFFu);
                uint8_t rtzid = (uint8_t)((req1 >> 16u) & 0xFFu);
                uint32_t tslot = m->sram[tx_front_off / 4u];
                m->sram[(tx_base + tslot * 16u + 0u) / 4u] = req0;
                if (m->acpm_force_zero_w1) {
                    m->sram[(tx_base + tslot * 16u + 4u) / 4u] = 0u;
                } else {
                    m->sram[(tx_base + tslot * 16u + 4u) / 4u] =
                        ((uint32_t)rtype) |
                        ((uint32_t)m->acpm_reply_ret << 8u) |
                        ((uint32_t)rtzid << 16u) |
                        ((uint32_t)(uint8_t)m->acpm_reply_temp_c << 24u);
                }
                m->sram[(tx_base + tslot * 16u + 8u) / 4u] = (uint32_t)m->acpm_reply_stat;
                m->sram[(tx_base + tslot * 16u + 12u) / 4u] = 0u;
                m->sram[tx_front_off / 4u] = (tslot + 1u) % q_len;
            }
        } else if (off == EXYNOS_ACPM_MBOX_INTCR0) {
            m->last_intcr0 = val;
        }
        return;
    }
    assert(space == EXYNOS_ACPM_SPACE_SRAM && (off / 4u) < 0x4000u);
    m->sram[off / 4u] = val;
}

static void mock_delay(void *ctx, uint32_t us) { (void)ctx; (void)us; }

static void setup_mock_acpm_ch(struct mock_tmu_hw *m, uint32_t init_off, uint32_t ch, uint32_t q_len) {
    uint32_t desc = 0x2000u;
    m->sram[(init_off + EXYNOS_ACPM_INIT_CH_TAB_OFF) / 4u] = desc;
    m->sram[(init_off + EXYNOS_ACPM_INIT_AP_MAX_OFF) / 4u] = 1u;
    m->sram[(desc + EXYNOS_ACPM_DESC_ID_OFF) / 4u] = ch;
    m->sram[(desc + EXYNOS_ACPM_DESC_TYPE_OFF) / 4u] = 1u;
    m->sram[(desc + EXYNOS_ACPM_DESC_Q_LEN_OFF) / 4u] = q_len;
    m->sram[(desc + EXYNOS_ACPM_DESC_Q_ELEM_OFF) / 4u] = 16u;
    m->sram[(desc + EXYNOS_ACPM_DESC_RX_REAR_OFF) / 4u] = 0x2100u;
    m->sram[(desc + EXYNOS_ACPM_DESC_RX_FRONT_OFF) / 4u] = 0x2104u;
    m->sram[(desc + EXYNOS_ACPM_DESC_RX_BASE_OFF) / 4u] = 0x2200u;
    m->sram[(desc + EXYNOS_ACPM_DESC_TX_REAR_OFF) / 4u] = 0x2108u;
    m->sram[(desc + EXYNOS_ACPM_DESC_TX_FRONT_OFF) / 4u] = 0x210Cu;
    m->sram[(desc + EXYNOS_ACPM_DESC_TX_BASE_OFF) / 4u] = 0x2400u;
}

int main(void) {
    /* 1. TRIMINFO 1-point & 2-point calibration + round-trip */
    struct exynos_tmu_cal cal;
    uint32_t raw_1pt = (1u << 18u) | (120u << 0u);
    exynos_tmu_parse_triminfo(raw_1pt, true, &cal);
    assert(cal.fuse_valid && cal.is_9bit && cal.cal_type == EXYNOS_TMU_CAL_1POINT && cal.trim_25 == 120u);
    int32_t mc = 0;
    assert(exynos_tmu_code_to_mc(&cal, 120u, &mc) && mc == 25000);
    assert(exynos_tmu_code_to_mc(&cal, 175u, &mc) && mc == 80000);
    assert(exynos_tmu_code_to_mc(&cal, 80u, &mc) && mc == -15000);
    assert(exynos_tmu_mc_to_dc(41350) == 414);
    assert(exynos_tmu_mc_to_dc(-1260) == -13);
    assert(exynos_tmu_mc_to_dc(EXYNOS_TMU_TEMP_INVALID_MC) == EXYNOS_TMU_TEMP_INVALID_DC);

    /* 2-point calibration: trim_25=100, trim_85=220 (2 codes/degC) */
    uint32_t raw_2pt = (2u << 18u) | (220u << 9u) | (100u << 0u);
    exynos_tmu_parse_triminfo(raw_2pt, true, &cal);
    assert(cal.cal_type == EXYNOS_TMU_CAL_2POINT && cal.trim_25 == 100u && cal.trim_85 == 220u);
    assert(exynos_tmu_code_to_mc(&cal, 100u, &mc) && mc == 25000);
    assert(exynos_tmu_code_to_mc(&cal, 220u, &mc) && mc == 85000);
    assert(exynos_tmu_code_to_mc(&cal, 161u, &mc) && mc == 55500);
    uint32_t rcode = 0u;
    assert(exynos_tmu_mc_to_code(&cal, 55500, &rcode) && rcode == 161u);

    /* Invalid fuse (0 or 0x1ff) and inverted trim_85 <= trim_25 fall back cleanly to 1-point */
    exynos_tmu_parse_triminfo(0u, true, &cal);
    assert(!cal.fuse_valid && cal.cal_type == EXYNOS_TMU_CAL_1POINT && cal.trim_25 == EXYNOS_TMU_DEF_TRIM25_9BIT);
    exynos_tmu_parse_triminfo((2u << 18u) | (90u << 9u) | (100u << 0u), true, &cal);
    assert(cal.fuse_valid && cal.cal_type == EXYNOS_TMU_CAL_1POINT);

    /* 8-bit Exynos4/5 fuse (cal_raw=8 -> 2-point) */
    exynos_tmu_parse_triminfo((8u << 28u) | (170u << 8u) | (50u << 0u), false, &cal);
    assert(!cal.is_9bit && cal.cal_type == EXYNOS_TMU_CAL_2POINT && cal.code_mask == 0xFFu);
    assert(exynos_tmu_code_to_mc(&cal, 110u, &mc) && mc == 55000);

    /* 2. Packed probe/trip words + mock MMIO load_bank_cal / read_probe / program_trips / ack_irq */
    struct mock_tmu_hw hw;
    memset(&hw, 0, sizeof(hw));
    struct exynos_tmu_io_ops ops = { mock_bank_rd32, mock_bank_wr32, mock_delay };
    struct exynos_tmu_bank_info bank;
    memset(&bank, 0, sizeof(bank));
    bank.ver = EXYNOS_TMU_VER_V2_GS201;
    hw.bank_regs[0][EXYNOS_TMUV2_REG_CONTROL1 / 4u] = (4u << EXYNOS_TMU_CTRL1_NUM_PROBE_SHIFT);
    hw.bank_regs[0][EXYNOS_TMUV2_REG_TRIMINFO(0) / 4u] = raw_2pt;
    hw.bank_regs[0][EXYNOS_TMUV2_REG_TRIMINFO(1) / 4u] = raw_1pt;
    hw.bank_regs[0][EXYNOS_TMUV2_REG_CURRENT_TEMP(0) / 4u] =
        exynos_tmu_v2_pack_trip_pair(160u, 155u);
    exynos_tmu_hw_load_bank_cal(&ops, &hw, 0u, &bank);
    assert(bank.num_probes == 4u && bank.cal[0].cal_type == EXYNOS_TMU_CAL_2POINT);
    assert(exynos_tmu_hw_read_probe_mc(&ops, &hw, 0u, &bank, 0u, &mc) && mc == 55000);
    assert(exynos_tmu_hw_read_probe_mc(&ops, &hw, 0u, &bank, 1u, &mc) && mc == 60000);

    struct exynos_tmu_trip_desc trips[2] = {
        { 75000, 5000, false },
        { 95000, 7000, true },
    };
    assert(exynos_tmu_hw_program_v2_trips(&ops, &hw, 0u, &bank.cal[0], trips, 2u));
    uint32_t rise0 = hw.bank_regs[0][EXYNOS_TMUV2_REG_THD_RISE(0) / 4u];
    uint32_t fall0 = hw.bank_regs[0][EXYNOS_TMUV2_REG_THD_FALL(0) / 4u];
    assert(exynos_tmu_v2_unpack_trip(rise0, 0u) == 200u);
    assert(exynos_tmu_v2_unpack_trip(rise0, 1u) == 240u);
    assert(exynos_tmu_v2_unpack_trip(fall0, 0u) == 190u);
    assert(exynos_tmu_v2_unpack_trip(fall0, 1u) == 226u);

    hw.bank_regs[0][EXYNOS_TMUV2_REG_INTSTAT / 4u] = (0x05u << 0u) | (0x02u << 16u);
    uint8_t rmask = 0u, fmask = 0u;
    uint32_t istat = exynos_tmu_hw_ack_irq(&ops, &hw, 0u, EXYNOS_TMU_VER_V2_GS201, &rmask, &fmask);
    assert(istat == 0x00020005u && rmask == 0x05u && fmask == 0x02u);
    assert(hw.irq_clears == 1u && hw.bank_regs[0][EXYNOS_TMUV2_REG_INTSTAT / 4u] == 0u);

    /* 3. ACPM TMU IPC packet framing (struct acpm_tmu_tx/rx) via unified core/nami_mbox provider */
    setup_mock_acpm_ch(&hw, 0x1000u, EXYNOS_GS201_ACPM_TMU_CH, 4u);
    hw.acpm_auto_reply = 1u;
    hw.acpm_reply_temp_c = 62;
    hw.acpm_reply_ret = 0u;
    hw.acpm_reply_stat = 0x03u;
    hw.acpm_force_zero_w1 = 0u;

    nami_mbox_reset_for_test();
    static const struct exynos_acpm_hw_ops acpm_hw_ops = {
        .rd32 = mock_acpm_rd32,
        .wr32 = mock_acpm_wr32,
        .delay_us = mock_delay,
    };
    struct exynos_acpm_dev acpm_dev;
    exynos_acpm_dev_init(&acpm_dev, &acpm_hw_ops, &hw, 0x10000u, 0x1000u);
    acpm_dev.chs[EXYNOS_GS201_ACPM_TMU_CH].seq = 62u;
    static const struct nami_mbox_ops acpm_mops = {
        NAMI_OPS_INIT(NAMI_MBOX_OPS_ABI_VERSION, struct nami_mbox_ops),
        .name = "test-exynos-acpm",
        .open = exynos_acpm_mbox_open_cb,
        .close = exynos_acpm_mbox_close_cb,
        .send = exynos_acpm_mbox_send_cb,
        .ready = exynos_acpm_mbox_ready_cb,
        .xfer = exynos_acpm_mbox_xfer_cb,
    };
    assert(nami_mbox_register_controller(&acpm_mops, &acpm_dev, 0x18210000ULL, 0u) == 0);
    nami_mbox_chan_t *tmu_ch = nami_mbox_open_by_pa(0x18210000ULL, 0u, EXYNOS_GS201_ACPM_TMU_CH, NULL, NULL);
    assert(tmu_ch != NULL);

    /* Verify TX wire layout puts type in word1[7:0] and tzid in word1[23:16], leaving word0=0 */
    {
        uint32_t raw_req[4];
        exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, 5u, 0u, 0u, 0u, 0u, raw_req);
        assert(raw_req[0] == 0u);
        assert((raw_req[1] & 0xFFu) == EXYNOS_ACPM_TMU_IPC_READ_TEMP);
        assert(((raw_req[1] >> 16u) & 0xFFu) == 5u);
    }

    /* Seed a stale TX entry before first transfer to verify pre-xfer stale drain */
    hw.sram[0x2400u / 4u] = (9u << EXYNOS_ACPM_SEQ_SHIFT);
    hw.sram[0x2404u / 4u] = 0u;
    hw.sram[0x210Cu / 4u] = 1u; /* tx_front = 1, tx_rear = 0 */

    /* Exercise ring wrap + seq 63->1 wrap (skipping 0) across 6 transfers */
    for (int i = 0; i < 6; i++) {
        uint32_t req[4], rep[4] = { 0 };
        exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, (uint8_t)i, 0u, 0u, 0u, 0u, req);
        assert(exynos_tmu_mbox_xfer(tmu_ch, req, rep, 5u));
        assert(hw.last_intgr1 == (1u << EXYNOS_GS201_ACPM_TMU_CH));
        assert(hw.last_intcr0 == (1u << EXYNOS_GS201_ACPM_TMU_CH));
        assert(((rep[0] >> EXYNOS_ACPM_SEQ_SHIFT) & EXYNOS_ACPM_SEQ_MASK) != 0u);
        struct exynos_acpm_tmu_resp resp;
        assert(exynos_acpm_tmu_decode_resp(rep, &resp) && resp.valid &&
            resp.type == EXYNOS_ACPM_TMU_IPC_READ_TEMP && resp.temp_mc == 62000 &&
            resp.tzid == (uint8_t)i && resp.stat == 0x03u);
    }

    /* Negative signed temp_c (-10 C) decodes accurately */
    hw.acpm_reply_temp_c = -10;
    {
        uint32_t req[4], rep[4] = { 0 };
        exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, 2u, 0u, 0u, 0u, 0u, req);
        assert(exynos_tmu_mbox_xfer(tmu_ch, req, rep, 5u));
        struct exynos_acpm_tmu_resp resp;
        assert(exynos_acpm_tmu_decode_resp(rep, &resp) && resp.valid && resp.temp_mc == -10000);
    }
    hw.acpm_reply_temp_c = 62;

    /* All-zero word1 (type==0) response must be rejected, not decoded as 0 C */
    hw.acpm_force_zero_w1 = 1u;
    {
        uint32_t req[4], rep[4] = { 0 };
        exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, 0u, 0u, 0u, 0u, 0u, req);
        assert(exynos_tmu_mbox_xfer(tmu_ch, req, rep, 5u));
        struct exynos_acpm_tmu_resp resp;
        assert(!exynos_acpm_tmu_decode_resp(rep, &resp) && !resp.valid);
    }
    hw.acpm_force_zero_w1 = 0u;

    /* Error ret != 0 rejection */
    hw.acpm_reply_ret = 1u;
    {
        uint32_t req[4], rep[4] = { 0 };
        exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, 0u, 0u, 0u, 0u, 0u, req);
        assert(exynos_tmu_mbox_xfer(tmu_ch, req, rep, 5u));
        struct exynos_acpm_tmu_resp resp;
        assert(!exynos_acpm_tmu_decode_resp(rep, &resp) && !resp.valid && resp.ret == 1u);
    }
    hw.acpm_reply_ret = 0u;
    /* Timeout when APM does not reply */
    hw.acpm_auto_reply = 0u;
    {
        uint32_t req[4], rep[4] = { 0 };
        exynos_acpm_tmu_encode_req(EXYNOS_ACPM_TMU_IPC_READ_TEMP, 0u, 0u, 0u, 0u, 0u, req);
        assert(!exynos_tmu_mbox_xfer(tmu_ch, req, rep, 1u));
    }
    /* Corrupt SRAM bounds rejected cleanly */
    hw.sram[(0x1000u + EXYNOS_ACPM_INIT_CH_TAB_OFF) / 4u] = 0xFFFF0u;
    {
        uint32_t req[4] = { 0 }, rep[4] = { 0 };
        assert(!exynos_tmu_mbox_xfer(tmu_ch, req, rep, 1u));
    }
    nami_mbox_close(tmu_ch);

    /* 4. GS201 4-level cooling hysteresis policy */
    assert(exynos_tmu_policy_step(0, 740) == 0);
    assert(exynos_tmu_policy_step(0, 755) == 1);
    assert(exynos_tmu_policy_step(1, 720) == 1); /* hysteresis holds L1 above 70 C */
    assert(exynos_tmu_policy_step(1, 695) == 0);
    assert(exynos_tmu_policy_step(0, 960) == 4);
    assert(exynos_tmu_policy_step(4, 890) == 4);
    assert(exynos_tmu_policy_step(4, 875) == 3);
    uint32_t ccaps[3] = { 0 };
    uint32_t gcap = 99u;
    exynos_tmu_policy_caps(3, ccaps, &gcap);
    assert(ccaps[0] == 1401000u && ccaps[1] == 1197000u && ccaps[2] == 1277000u && gcap == 2u);

    /* 5. FDT discovery: GS201 cheetah MP vs Qualcomm redfin decline */
    assert(nami_fdt_init_blob(g_gs201_dtb, sizeof(g_gs201_dtb)));
    struct exynos_tmu_fdt_info fdt;
    assert(exynos_tmu_discover_fdt(&fdt));
    assert(fdt.bank_count == 2u);
    assert(fdt.banks[0].pa == EXYNOS_GS201_TMU_TOP_PA && fdt.banks[0].irq_intid == EXYNOS_GS201_TMU_TOP_INTID);
    assert(fdt.banks[1].pa == EXYNOS_GS201_TMU_SUB_PA && fdt.banks[1].irq_intid == EXYNOS_GS201_TMU_SUB_INTID);
    assert(fdt.zone_count == 7u);
    assert(fdt.zones[0].kind == EXYNOS_TMU_ZONE_BIG && fdt.zones[0].tzid == 0u && fdt.zones[0].trip_count == 2u);
    assert(fdt.zones[0].trips[1].temp_mc == 110000 && fdt.zones[0].trips[1].critical);
    assert(fdt.zones[3].kind == EXYNOS_TMU_ZONE_G3D && fdt.zones[3].bank_idx == 1u);
    assert(fdt.has_acpm && fdt.acpm_channel == 9u && fdt.acpm_mbox_pa == 0x18210000ULL && fdt.acpm_sram_pa == 0x18500000ULL);

    nami_fdt_reset();
    assert(nami_fdt_init_blob(g_qcom_dtb, sizeof(g_qcom_dtb)));
    assert(!exynos_tmu_discover_fdt(&fdt));
    nami_fdt_reset();

    printf("EXYNOS_TMU_HW_OK\n");
    return 0;
}
'''
        )
        out = self._compile_and_run_c(src, "tmu_hw")
        self.assertIn("EXYNOS_TMU_HW_OK", out)

    def test_exynos_cpufreq_hw_asan_ubsan(self):
        gs201_dtb = _build_gs201_cheetah_fdt()
        qcom_dtb = _build_qcom_redfin_fdt()

        src = (
            "#include <assert.h>\n"
            "#include <stdio.h>\n"
            "#include <string.h>\n"
            '#include "nami_fdt.h"\n'
            '#include "nami_mbox.h"\n'
            '#include "exynos_acpm_hw.h"\n'
            '#include "exynos_cpufreq_hw.h"\n\n'
            + _c_byte_array("g_gs201_dtb", gs201_dtb)
            + _c_byte_array("g_qcom_dtb", qcom_dtb)
            + r'''
struct mock_cf_hw {
    uint32_t mbox[0x40];
    uint32_t sram[0x12000]; /* 288 KiB word-addressed (covers fvmap at 0x31000) */
    uint32_t last_intgr1;
    uint32_t last_intcr0;
    uint32_t cur_freq[16];
    uint32_t reply_status;
};

static uint32_t cf_rd32(void *ctx, uint32_t space, uint32_t off) {
    struct mock_cf_hw *m = (struct mock_cf_hw *)ctx;
    if (space == EXYNOS_ACPM_SPACE_MBOX) {
        assert((off / 4u) < 0x40u);
        return m->mbox[off / 4u];
    }
    assert(space == EXYNOS_ACPM_SPACE_SRAM && (off / 4u) < 0x12000u);
    return m->sram[off / 4u];
}

static void cf_wr32(void *ctx, uint32_t space, uint32_t off, uint32_t val) {
    struct mock_cf_hw *m = (struct mock_cf_hw *)ctx;
    if (space == EXYNOS_ACPM_SPACE_MBOX) {
        assert((off / 4u) < 0x40u);
        m->mbox[off / 4u] = val;
        if (off == EXYNOS_ACPM_MBOX_INTGR1) {
            m->last_intgr1 = val;
            uint32_t desc = 0x2000u;
            uint32_t q_len = m->sram[(desc + EXYNOS_ACPM_DESC_Q_LEN_OFF) / 4u];
            uint32_t rx_rear_off = m->sram[(desc + EXYNOS_ACPM_DESC_RX_REAR_OFF) / 4u];
            uint32_t rx_base = m->sram[(desc + EXYNOS_ACPM_DESC_RX_BASE_OFF) / 4u];
            uint32_t tx_front_off = m->sram[(desc + EXYNOS_ACPM_DESC_TX_FRONT_OFF) / 4u];
            uint32_t tx_base = m->sram[(desc + EXYNOS_ACPM_DESC_TX_BASE_OFF) / 4u];
            uint32_t rslot = m->sram[rx_rear_off / 4u];
            uint32_t req0 = m->sram[(rx_base + rslot * 16u + 0u) / 4u];
            uint32_t req1 = m->sram[(rx_base + rslot * 16u + 4u) / 4u];
            uint32_t req2 = m->sram[(rx_base + rslot * 16u + 8u) / 4u];
            m->sram[rx_rear_off / 4u] = (rslot + 1u) % q_len;

            uint8_t dom = (uint8_t)(req0 & 0xFFu);
            uint8_t cmd_id = (uint8_t)(req2 & 0xFFu);
            uint32_t out_freq = 0u;
            if (m->reply_status == 0u && dom < 16u) {
                if (cmd_id == EXYNOS_ACPM_DVFS_CMD_FREQ_REQ) {
                    m->cur_freq[dom] = req1;
                    out_freq = req1;
                } else if (cmd_id == EXYNOS_ACPM_DVFS_CMD_FREQ_GET) {
                    out_freq = m->cur_freq[dom];
                }
            }
            uint32_t tslot = m->sram[tx_front_off / 4u];
            m->sram[(tx_base + tslot * 16u + 0u) / 4u] = req0 & 0x00FFFFFFu;
            m->sram[(tx_base + tslot * 16u + 4u) / 4u] = out_freq;
            m->sram[(tx_base + tslot * 16u + 8u) / 4u] = req2;
            m->sram[(tx_base + tslot * 16u + 12u) / 4u] = m->reply_status;
            m->sram[tx_front_off / 4u] = (tslot + 1u) % q_len;
        } else if (off == EXYNOS_ACPM_MBOX_INTCR0) {
            m->last_intcr0 = val;
        }
        return;
    }
    assert(space == EXYNOS_ACPM_SPACE_SRAM && (off / 4u) < 0x12000u);
    m->sram[off / 4u] = val;
}

static void cf_delay(void *ctx, uint32_t us) { (void)ctx; (void)us; }

int main(void) {
    /* 1. sibling-cpus parser */
    uint32_t first = 0u, cnt = 0u;
    assert(exynos_cpufreq_parse_cpu_list("0-3", &first, &cnt) == 0x0Fu && first == 0u && cnt == 4u);
    assert(exynos_cpufreq_parse_cpu_list("4-5", &first, &cnt) == 0x30u && first == 4u && cnt == 2u);
    assert(exynos_cpufreq_parse_cpu_list("6,7", &first, &cnt) == 0xC0u && first == 6u && cnt == 2u);
    assert(exynos_cpufreq_parse_cpu_list("0,2-3,99", &first, &cnt) == 0x0Du && first == 0u && cnt == 3u);

    /* 2. FDT discovery: GS201 cheetah MP vs Qualcomm decline */
    assert(nami_fdt_init_blob(g_gs201_dtb, sizeof(g_gs201_dtb)));
    struct exynos_cpufreq_fdt_info fdt;
    assert(exynos_cpufreq_discover_fdt(&fdt));
    assert(fdt.dom_count == 3u && fdt.ncpu == 8u);
    assert(fdt.doms[0].cal_id == EXYNOS_GS201_CAL_CPUCL0 && fdt.doms[0].acpm_dom_id == 2u && fdt.doms[0].opp_count == 11u);
    assert(fdt.doms[1].cal_id == EXYNOS_GS201_CAL_CPUCL1 && fdt.doms[1].acpm_dom_id == 3u && fdt.doms[1].opp_count == 15u);
    assert(fdt.doms[2].cal_id == EXYNOS_GS201_CAL_CPUCL2 && fdt.doms[2].acpm_dom_id == 4u && fdt.doms[2].opp_count == 18u);
    assert(fdt.cpu_to_dom[0] == 0 && fdt.cpu_to_dom[3] == 0);
    assert(fdt.cpu_to_dom[4] == 1 && fdt.cpu_to_dom[5] == 1);
    assert(fdt.cpu_to_dom[6] == 2 && fdt.cpu_to_dom[7] == 2);
    assert(fdt.cpu_to_dom[8] == -1);
    assert(fdt.has_acpm && fdt.acpm_channel == 0u && fdt.acpm_fvmap_off == 0x31000u);

    nami_fdt_reset();
    assert(nami_fdt_init_blob(g_qcom_dtb, sizeof(g_qcom_dtb)));
    struct exynos_cpufreq_fdt_info qfdt;
    assert(!exynos_cpufreq_discover_fdt(&qfdt));
    nami_fdt_reset();

    /* 3. OPP normalization (unsorted + duplicate + out-of-range) */
    struct exynos_cpufreq_opp raw_opps[6] = {
        { 1803000u, 900000u }, { 300000u, 600000u }, { 930000u, 700000u },
        { 930000u, 720000u },  { 2500000u, 999000u }, { 0u, 0u },
    };
    uint32_t nnorm = exynos_cpufreq_normalize_opps(raw_opps, 6u, 300000u, 1803000u);
    assert(nnorm == 3u);
    assert(raw_opps[0].khz == 300000u && raw_opps[1].khz == 930000u && raw_opps[1].uv == 720000u && raw_opps[2].khz == 1803000u);

    /* 4. Safe clamping & DVFS governor math */
    uint32_t idx = 0u;
    /* Cap overrides boost/floor */
    uint32_t clamped = exynos_cpufreq_clamp_khz(&fdt.doms[2], 2850000u, 2000000u, 1745000u, 0u, &idx);
    assert(clamped == 1745000u && fdt.doms[2].opps[idx].khz == 1745000u);
    /* Non-OPP request snaps up to next valid OPP within cap */
    clamped = exynos_cpufreq_clamp_khz(&fdt.doms[2], 1300000u, 0u, 0u, 0u, &idx);
    assert(clamped == 1426000u);

    struct exynos_cpufreq_gov_state gst = { 0u, 0u, 0u };
    /* Saturated (>=95%) jumps quickly upward */
    uint32_t f1 = exynos_cpufreq_gov_step(&fdt.doms[2], &gst, 98u, 0u, 0u, 0u, 0u);
    assert(f1 >= 1106000u);
    /* CLPC hint raises target immediately */
    uint32_t f2 = exynos_cpufreq_gov_step(&fdt.doms[2], &gst, 20u, 2188000u, 0u, 0u, 0u);
    assert(f2 == 2188000u);
    /* Low util holds for 2 ticks (hysteresis = 3), drops on 3rd */
    assert(exynos_cpufreq_gov_step(&fdt.doms[2], &gst, 10u, 0u, 0u, 0u, 0u) == 2188000u);
    assert(exynos_cpufreq_gov_step(&fdt.doms[2], &gst, 10u, 0u, 0u, 0u, 0u) == 2188000u);
    uint32_t f3 = exynos_cpufreq_gov_step(&fdt.doms[2], &gst, 10u, 0u, 0u, 0u, 0u);
    assert(f3 < 2188000u);
    /* Thermal/BCL cap drops immediately without waiting for down-hysteresis */
    assert(exynos_cpufreq_gov_step(&fdt.doms[2], &gst, 100u, 0u, 2500000u, 0u, 1277000u) == 1277000u);

    /* 5. Mock ACPM SRAM FVMAP parsing + FREQ_REQ / FREQ_GET IPC via core/nami_mbox */
    static struct mock_cf_hw hw;
    memset(&hw, 0, sizeof(hw));
    struct exynos_cpufreq_io_ops fv_ops = { cf_rd32 };
    uint32_t init_off = 0xA000u;
    uint32_t desc = 0x2000u;
    hw.sram[(init_off + EXYNOS_ACPM_INIT_CH_TAB_OFF) / 4u] = desc;
    hw.sram[(init_off + EXYNOS_ACPM_INIT_AP_MAX_OFF) / 4u] = 1u;
    hw.sram[(desc + EXYNOS_ACPM_DESC_ID_OFF) / 4u] = 0u;
    hw.sram[(desc + EXYNOS_ACPM_DESC_TYPE_OFF) / 4u] = 1u;
    hw.sram[(desc + EXYNOS_ACPM_DESC_Q_LEN_OFF) / 4u] = 4u;
    hw.sram[(desc + EXYNOS_ACPM_DESC_Q_ELEM_OFF) / 4u] = 16u;
    hw.sram[(desc + EXYNOS_ACPM_DESC_RX_REAR_OFF) / 4u] = 0x2100u;
    hw.sram[(desc + EXYNOS_ACPM_DESC_RX_FRONT_OFF) / 4u] = 0x2104u;
    hw.sram[(desc + EXYNOS_ACPM_DESC_RX_BASE_OFF) / 4u] = 0x2200u;
    hw.sram[(desc + EXYNOS_ACPM_DESC_TX_REAR_OFF) / 4u] = 0x2108u;
    hw.sram[(desc + EXYNOS_ACPM_DESC_TX_FRONT_OFF) / 4u] = 0x210Cu;
    hw.sram[(desc + EXYNOS_ACPM_DESC_TX_BASE_OFF) / 4u] = 0x2400u;

    /* Populate mock FVMAP at 0x31000 for domain 4 (BIG) */
    uint32_t fv = 0x31000u;
    hw.sram[(fv + 0u) / 4u] = (4u << 0u) | (3u << 8u); /* dom_id=4, num_lv=3 */
    hw.sram[(fv + 12u) / 4u] = (0x40u << 16u);         /* o_ratevolt = 0x40 */
    hw.sram[(fv + 0x40u) / 4u] = (2850000u & 0xFFFFFFu) | (160u << 24u);
    hw.sram[(fv + 0x44u) / 4u] = (1826000u & 0xFFFFFFu) | (130u << 24u);
    hw.sram[(fv + 0x48u) / 4u] = (500000u & 0xFFFFFFu)  | (100u << 24u);
    struct exynos_cpufreq_opp fv_opps[EXYNOS_CPUFREQ_MAX_OPPS];
    uint32_t nfv = exynos_cpufreq_parse_fvmap(&fv_ops, &hw, 0x48000u, fv, 4u, 500000u, 2850000u, fv_opps, EXYNOS_CPUFREQ_MAX_OPPS);
    assert(nfv == 3u && fv_opps[0].khz == 500000u && fv_opps[1].khz == 1826000u && fv_opps[2].khz == 2850000u);
    /* OOB fvmap offset rejected safely */
    assert(exynos_cpufreq_parse_fvmap(&fv_ops, &hw, 0x48000u, 0x47FF8u, 4u, 0u, 0u, fv_opps, EXYNOS_CPUFREQ_MAX_OPPS) == 0u);

    /* FREQ_REQ + FREQ_GET round-trip on channel 0 via unified core/nami_mbox provider */
    nami_mbox_reset_for_test();
    static const struct exynos_acpm_hw_ops cf_acpm_ops = {
        .rd32 = cf_rd32,
        .wr32 = cf_wr32,
        .delay_us = cf_delay,
    };
    struct exynos_acpm_dev cf_acpm_dev;
    exynos_acpm_dev_init(&cf_acpm_dev, &cf_acpm_ops, &hw, 0x48000u, init_off);
    static const struct nami_mbox_ops cf_mops = {
        NAMI_OPS_INIT(NAMI_MBOX_OPS_ABI_VERSION, struct nami_mbox_ops),
        .name = "test-exynos-acpm-cf",
        .open = exynos_acpm_mbox_open_cb,
        .close = exynos_acpm_mbox_close_cb,
        .send = exynos_acpm_mbox_send_cb,
        .ready = exynos_acpm_mbox_ready_cb,
        .xfer = exynos_acpm_mbox_xfer_cb,
    };
    assert(nami_mbox_register_controller(&cf_mops, &cf_acpm_dev, 0x18210000ULL, 0u) == 0);
    nami_mbox_chan_t *cf_ch = nami_mbox_open_by_name("acpm:0", NULL, NULL);
    assert(cf_ch != NULL);
    uint32_t granted = 0u, readback = 0u;
    assert(exynos_cpufreq_mbox_set_rate(cf_ch, 4u, 2401000u, 5u, &granted) && granted == 2401000u);
    assert(hw.last_intgr1 == 1u && hw.last_intcr0 == 1u);
    assert(exynos_cpufreq_mbox_get_rate(cf_ch, 4u, 5u, &readback) && readback == 2401000u);
    hw.reply_status = 5u;
    assert(!exynos_cpufreq_mbox_set_rate(cf_ch, 4u, 1826000u, 5u, &granted));
    nami_mbox_close(cf_ch);

    printf("EXYNOS_CPUFREQ_HW_OK\n");
    return 0;
}
'''
        )
        out = self._compile_and_run_c(src, "cpufreq_hw")
        self.assertIn("EXYNOS_CPUFREQ_HW_OK", out)

    def test_headers_cpp20_clean(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        code = (
            '#include "exynos_tmu_hw.h"\n'
            '#include "exynos_cpufreq_hw.h"\n'
            'int main() {\n'
            '  struct exynos_tmu_cal cal{};\n'
            '  exynos_tmu_parse_triminfo((1u << 18u) | 100u, true, &cal);\n'
            '  int32_t mc = 0;\n'
            '  bool ok = exynos_tmu_code_to_mc(&cal, 125u, &mc);\n'
            '  uint32_t cmd[4]{};\n'
            '  exynos_acpm_dvfs_encode_freq_req(4u, 1826000u, EXYNOS_ACPM_DVFS_FLAG_SYNC, cmd);\n'
            '  return (ok && mc == 50000 && cmd[1] == 1826000u) ? 0 : 1;\n'
            '}\n'
        )
        with tempfile.TemporaryDirectory(prefix="sys78-p4-cpp20-") as td:
            src = Path(td) / "hdr.cpp"
            exe = Path(td) / "hdr"
            src.write_text(code, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", f"-I{TMU_DIR / 'src'}", f"-I{CPUFREQ_DIR / 'src'}",
                str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C++20 compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"C++20 run failed:\n{run.stdout}\n{run.stderr}")

    def test_manifests_cheetah_12_kexts_and_redfin_isolation(self):
        reg = bdk.load_kext_registry(REPO_ROOT)
        self.assertEqual(len(reg), 48)
        portable_count = sum(1 for kd in reg.values() if kd["class"] == "portable")
        self.assertEqual(portable_count, len(reg) - 2)

        for name, prov in (
            ("ExynosThermalTMU", ["nami_thermal_ops"]),
            ("ExynosCPUFreq", ["nami_cpufreq_ops"]),
        ):
            self.assertIn(name, reg)
            kd = reg[name]
            self.assertEqual(kd["class"], "portable")
            self.assertEqual(kd["kpi_abi_version"], 2)
            self.assertEqual(kd["version"], "2.0.0")
            self.assertEqual(kd["category"], "soc/exynos")
            self.assertFalse(kd["in_tree"])
            self.assertEqual(kd["depends"], [])
            self.assertEqual(kd["provides"], prov)

        _, cheetah_kexts = bdk.resolve_device_kexts("cheetah", repo_root=REPO_ROOT, registry=reg)
        cheetah_names = [k["name"] for k in cheetah_kexts]
        self.assertEqual(len(cheetah_names), 14)
        self.assertIn("ExynosThermalTMU", cheetah_names)
        self.assertIn("ExynosCPUFreq", cheetah_names)
        self.assertNotIn("QcomThermal", cheetah_names)

        _, redfin_kexts = bdk.resolve_device_kexts("redfin", repo_root=REPO_ROOT, registry=reg)
        redfin_names = {k["name"] for k in redfin_kexts}
        self.assertNotIn("ExynosThermalTMU", redfin_names)
        self.assertNotIn("ExynosCPUFreq", redfin_names)
        self.assertIn("QcomThermal", redfin_names)

    def test_cheetah_12_kext_build_portable_zero_xnu_init_prelink_and_layer_audit(self):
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

        with tempfile.TemporaryDirectory(prefix="sys78-p4-build-") as td:
            out_dir = Path(td)
            summary = bdk.build_device_kexts(
                device="cheetah",
                out_dir=out_dir,
                kernel_path=kernel,
                repo_root=REPO_ROOT,
                jobs=1,
            )
            self.assertEqual(len(summary["kexts"]), 14)
            self.assertIsNotNone(summary["prelink_check"])
            self.assertEqual(summary["prelink_check"]["count"], 14)

            by_name = {k["name"]: k for k in summary["prelink_check"]["kexts"]}
            for name in ("ExynosThermalTMU", "ExynosCPUFreq"):
                kp = out_dir / f"{name}.kext"
                self.assertTrue(kp.is_file(), f"missing {kp}")
                meta = nkl.read_kext_meta(kp)
                self.assertEqual(meta["class"], "portable")
                self.assertIsNone(meta["kernel_uuid"])
                self.assertEqual(meta["kpi_abi_version"], 2)

                secs, syms = nkl.parse_macho_object(kp.read_bytes())
                xnu_init = sum(
                    s.size for s in secs if s.sectname in ("__init_entry_set", "__mod_init_func")
                )
                self.assertEqual(xnu_init, 0, f"{name} xnu_init must be 0 B, got {xnu_init}")

                undef = {s.name for s in syms if s.n_sect == 0 and (s.n_type & 0x0E) == 0}
                self.assertEqual(undef & forbid_macros, set(), f"{name} forbidden FROM_MACROS")
                disallowed = sorted(s for s in undef if not port_allow(s))
                self.assertEqual(disallowed, [], f"{name} non-portable imports: {disallowed}")

                self.assertEqual(by_name[name]["peer_imports"], 0)
                self.assertEqual(by_name[name]["sections"]["xnu_init"], 0)
                self.assertEqual(by_name[name]["sections"]["startup"], 64)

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
