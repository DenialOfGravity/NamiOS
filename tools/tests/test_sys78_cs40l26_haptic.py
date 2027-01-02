#!/usr/bin/env python3
"""Host unit & kext integration tests for SYS-78 Phase 5:
  1. NamiHapticCS40L26@2.0.0 pure-C hardware & protocol logic under ASan+UBSan:
     - 32-bit big-endian I2C register address & write-frame encoding/decoding
       and unaligned register address rejection
     - Chip ID validation (0x40A260 CS40L26A, 0x40A261 CS40L26B, 0x40A262 CS40L26M)
       and invalid ID rejection
     - F0 Q10.14 Hz conversion/clamping, ReDC clamping, boost voltage/peak
       current/VPBR register encoding, strength -> gain % / Q1.15 mapping,
       and click/tick/buzz ROM/RAM waveform selection
     - DSP_VIRTUAL1_MBOX_1 mailbox command encoding (ROM/RAM/OWT bounds,
       HIBERNATE/WAKEUP/PREVENT_HIBER/ALLOW_HIBER, STOP_PLAYBACK)
     - Full mock I2C hardware sequences: probe_id, wait_boot_done, IRQ1_EINT_1..5
       W1C status/clear & fault detection, ERROR_RELEASE toggle, configure,
       wake+play_waveform, and safe stop+hibernate
     - Faithful Pixel 7 Pro (cheetah MP) FDT discovery (/hsi2c@10970000/cs40l26a@43,
       gpp24 reset GPIO under pinctrl@10c40000, Cirrus F0/ReDC/boost/VPBR props),
       cs40l26b variant discovery, disabled-node skipping, and strict decline on
       Qualcomm redfin FDT (ti,drv2624 only)
  2. C++20 header cleanliness for nami_cs40l26_hw.h.
  3. Portable KPI ABI v2 manifest (47 registry kexts, 45 portable), 13-kext
     cheetah build, xnu_init == 0 B, peer_imports == 0, zero FROM_MACROS,
     strict prelink against driverless base XNU, layer-audit 0 violations,
     and Pixel 5 (redfin) 100% isolation.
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
CS40_DIR = REPO_ROOT / "kexts" / "periph" / "haptic" / "NamiHapticCS40L26"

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


mk_kext = _load_mod("mk_nami_kext_sys78p5", TOOLS_DIR / "mk-nami-kext.py")
nkl = _load_mod("nami_kext_link_sys78p5", TOOLS_DIR / "nami-kext-link.py")
bdk = _load_mod("build_device_kexts_sys78p5", TOOLS_DIR / "build-device-kexts.py")


# ---------------------------------------------------------------------------
# Minimal big-endian FDT builders (cheetah MP CS40L26A, CS40L26B, redfin DRV2624)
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


def _build_cheetah_cs40l26a_fdt() -> bytes:
    """Faithful Pixel 7 Pro (cheetah MP) DTB fragment for /hsi2c@10970000/cs40l26a@43."""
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

    begin_node("pinctrl@10C40000")
    prop("compatible", strlist("samsung,gs201-pinctrl"))
    prop("reg", u32s(0, 0x10C40000, 0x1000))
    begin_node("gpp24")
    prop("gpio-controller", b"")
    prop("#gpio-cells", u32s(2))
    prop("phandle", u32s(0x90))
    end_node()
    end_node()

    begin_node("hsi2c@10970000")
    prop("compatible", strlist("samsung,exynos5-hsi2c"))
    prop("#address-cells", u32s(1))
    prop("#size-cells", u32s(0))
    prop("clock-frequency", u32s(400000))
    prop("reg", u32s(0, 0x10970000, 0x1000))
    prop("status", strlist("ok"))
    prop("phandle", u32s(0x25B))

    # Disabled decoy node before active cs40l26a@43 must be skipped
    begin_node("cs40l26a@40")
    prop("compatible", strlist("cirrus,cs40l26a"))
    prop("reg", u32s(0x40))
    prop("status", strlist("disabled"))
    end_node()

    begin_node("cs40l26a@43")
    prop("compatible", strlist("cirrus,cs40l26a"))
    prop("reg", u32s(0x43))
    prop("status", strlist("okay"))
    prop("reset-gpios", u32s(0x90, 3, 0))
    prop("cirrus,f0-default", u32s(0x00244000))
    prop("cirrus,redc-default", u32s(0x00068000))
    prop("cirrus,boost-ctl-microvolt", u32s(11000000))
    prop("cirrus,bst-ipk-microamp", u32s(2500000))
    prop("cirrus,vpbr-thld-mv", u32s(3000))
    prop("cirrus,vpbr-enable", b"")
    prop("cirrus,bst-expl-mode-disable", b"")
    prop("cirrus,bst-dcm-en", u32s(0))
    end_node()
    end_node()  # hsi2c@10970000

    end_node()  # root
    return _finish_fdt(struct_buf, strings)


def _build_cs40l26b_fdt() -> bytes:
    """Generic board with cirrus,cs40l26b and active-low reset GPIO + vdd-supply."""
    struct_buf, strings, begin_node, end_node, prop, u32s, strlist = _make_fdt_writer()

    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(1))
    prop("compatible", strlist("generic,cs40l26b-board"))

    begin_node("vdd_hap")
    prop("regulator-name", strlist("ldo_haptic"))
    prop("regulator-min-microvolt", u32s(1800000))
    prop("regulator-max-microvolt", u32s(1800000))
    prop("phandle", u32s(0x55))
    end_node()

    begin_node("gpio@20000000")
    prop("gpio-controller", b"")
    prop("#gpio-cells", u32s(2))
    prop("reg", u32s(0, 0x20000000, 0x1000))
    prop("phandle", u32s(0x66))
    end_node()

    begin_node("i2c@20010000")
    prop("#address-cells", u32s(1))
    prop("#size-cells", u32s(0))
    prop("clock-frequency", u32s(100000))
    prop("reg", u32s(0, 0x20010000, 0x1000))
    prop("status", strlist("okay"))
    prop("phandle", u32s(0x77))

    begin_node("cs40l26b@42")
    prop("compatible", strlist("cirrus,cs40l26b"))
    prop("reg", u32s(0x42))
    prop("status", strlist("okay"))
    prop("reset-gpios", u32s(0x66, 7, 1))
    prop("vdd-supply", u32s(0x55))
    prop("cirrus,bst-dcm-en", u32s(1))
    end_node()
    end_node()

    end_node()
    return _finish_fdt(struct_buf, strings)


def _build_redfin_drv2624_fdt() -> bytes:
    """Pixel 5 (redfin) FDT with TI DRV2624 only — NamiHapticCS40L26 must decline."""
    struct_buf, strings, begin_node, end_node, prop, u32s, strlist = _make_fdt_writer()

    begin_node("")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(2))
    prop("compatible", strlist("google,redfin", "qcom,lito"))

    begin_node("soc")
    prop("#address-cells", u32s(2))
    prop("#size-cells", u32s(2))
    prop("ranges", b"")

    begin_node("i2c@98c000")
    prop("#address-cells", u32s(1))
    prop("#size-cells", u32s(0))
    prop("reg", u32s(0, 0x0098C000, 0, 0x4000))
    prop("status", strlist("okay"))

    begin_node("drv2624@5a")
    prop("compatible", strlist("ti,drv2624"))
    prop("reg", u32s(0x5A))
    prop("status", strlist("okay"))
    end_node()
    end_node()

    end_node()
    end_node()
    return _finish_fdt(struct_buf, strings)


def _c_byte_array(name: str, data: bytes) -> str:
    hex_bytes = ", ".join(f"0x{b:02x}" for b in data)
    return f"static const uint8_t {name}[{len(data)}] = {{ {hex_bytes} }};\n"


class TestSys78CS40L26Haptic(unittest.TestCase):
    def _compile_and_run_c(self, src_code: str, tag: str) -> str:
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix=f"sys78-p5-{tag}-") as td:
            src = Path(td) / f"{tag}.c"
            exe = Path(td) / tag
            src.write_text(src_code, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-O1", "-g",
                "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                f"-I{CORE_DIR}",
                f"-I{CS40_DIR / 'src'}",
                str(src),
                str(CORE_DIR / "nami_fdt.c"),
                "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C compile failed:\n{r.stderr}")
            env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")
            run = subprocess.run([str(exe)], capture_output=True, text=True, env=env, timeout=30)
            self.assertEqual(run.returncode, 0, f"C test failed:\n{run.stdout}\n{run.stderr}")
            return run.stdout

    def test_cs40l26_hw_asan_ubsan(self):
        cheetah_dtb = _build_cheetah_cs40l26a_fdt()
        b_dtb = _build_cs40l26b_fdt()
        redfin_dtb = _build_redfin_drv2624_fdt()

        src = (
            "#include <assert.h>\n"
            "#include <stdio.h>\n"
            "#include <string.h>\n"
            '#include "nami_fdt.h"\n'
            '#include "nami_cs40l26_hw.h"\n\n'
            + _c_byte_array("g_cheetah_dtb", cheetah_dtb)
            + _c_byte_array("g_b_dtb", b_dtb)
            + _c_byte_array("g_redfin_dtb", redfin_dtb)
            + r'''
struct reg_slot {
    uint32_t addr;
    uint32_t val;
    bool     used;
};

struct mock_cs40l26 {
    struct reg_slot regs[64];
    uint32_t mbox_log[32];
    uint32_t mbox_count;
    uint32_t err_rel_log[8];
    uint32_t err_rel_count;
    uint32_t boot_polls_left;
    uint32_t delay_calls;
    int      force_err;
};

static struct reg_slot *mock_find(struct mock_cs40l26 *m, uint32_t addr, bool create) {
    for (size_t i = 0; i < 64u; i++) {
        if (m->regs[i].used && m->regs[i].addr == addr) {
            return &m->regs[i];
        }
    }
    if (!create) {
        return NULL;
    }
    for (size_t i = 0; i < 64u; i++) {
        if (!m->regs[i].used) {
            m->regs[i].used = true;
            m->regs[i].addr = addr;
            m->regs[i].val = 0u;
            return &m->regs[i];
        }
    }
    assert(0 && "mock reg table full");
    return NULL;
}

static void mock_set(struct mock_cs40l26 *m, uint32_t addr, uint32_t val) {
    mock_find(m, addr, true)->val = val;
}

static uint32_t mock_get(struct mock_cs40l26 *m, uint32_t addr) {
    struct reg_slot *s = mock_find(m, addr, false);
    return s ? s->val : 0u;
}

static int mock_i2c_xfer(void *ctx, const uint8_t *tx, unsigned tx_len,
    uint8_t *rx, unsigned rx_len)
{
    struct mock_cs40l26 *m = (struct mock_cs40l26 *)ctx;
    if (m->force_err != 0) {
        return m->force_err;
    }
    if (tx_len == 4u && rx != NULL && rx_len == 4u) {
        uint32_t addr = cs40l26_decode_be32(tx);
        if (addr == CS40L26_REG_PWRMGT_STS && m->boot_polls_left > 0u) {
            m->boot_polls_left--;
            if (m->boot_polls_left == 0u) {
                mock_set(m, CS40L26_REG_PWRMGT_STS, CS40L26_PWRMGT_BOOT_DONE_BIT);
            }
        }
        uint32_t v = mock_get(m, addr);
        cs40l26_encode_reg_addr(v, rx);
        return 0;
    }
    if (tx_len == 8u && rx == NULL && rx_len == 0u) {
        uint32_t addr = cs40l26_decode_be32(tx);
        uint32_t val = cs40l26_decode_be32(tx + 4u);
        if (addr >= CS40L26_REG_IRQ1_EINT_1 &&
            addr <= CS40L26_REG_IRQ1_EINT_5) {
            /* W1C interrupt status registers */
            uint32_t old = mock_get(m, addr);
            mock_set(m, addr, old & ~val);
            return 0;
        }
        mock_set(m, addr, val);
        if (addr == CS40L26_REG_DSP_VIRTUAL1_MBOX_1 && m->mbox_count < 32u) {
            m->mbox_log[m->mbox_count++] = val;
        }
        if (addr == CS40L26_REG_ERROR_RELEASE && m->err_rel_count < 8u) {
            m->err_rel_log[m->err_rel_count++] = val;
        }
        return 0;
    }
    return -22;
}

static void mock_delay_us(void *ctx, uint32_t us) {
    struct mock_cs40l26 *m = (struct mock_cs40l26 *)ctx;
    (void)us;
    m->delay_calls++;
}

int main(void) {
    /* 1. 32-bit big-endian I2C register framing & alignment */
    uint8_t a4[4] = { 0 };
    uint8_t w8[8] = { 0 };
    cs40l26_encode_reg_addr(CS40L26_REG_DSP_VIRTUAL1_MBOX_1, a4);
    assert(a4[0] == 0x00u && a4[1] == 0x01u && a4[2] == 0x30u && a4[3] == 0x20u);
    assert(cs40l26_decode_be32(a4) == 0x00013020u);

    cs40l26_encode_reg_write(0x02B80200u, 0x00244000u, w8);
    assert(w8[0] == 0x02u && w8[1] == 0xB8u && w8[2] == 0x02u && w8[3] == 0x00u);
    assert(w8[4] == 0x00u && w8[5] == 0x24u && w8[6] == 0x40u && w8[7] == 0x00u);
    assert(cs40l26_reg_addr_valid(0x00013020u));
    assert(!cs40l26_reg_addr_valid(0x00013022u));

    /* 2. Chip ID validation (0x40A260 / 0x40A261 / 0x40A262) */
    assert(cs40l26_devid_valid(0x0040A260u));
    assert(cs40l26_devid_valid(0xAA40A261u));
    assert(cs40l26_devid_valid(0x0040A262u));
    assert(!cs40l26_devid_valid(0x00000000u));
    assert(!cs40l26_devid_valid(0x00FFFFFFu));
    assert(!cs40l26_devid_valid(0x0040A250u));
    assert(strcmp(cs40l26_devid_name(0x40A260u), "CS40L26A") == 0);
    assert(strcmp(cs40l26_devid_name(0x40A261u), "CS40L26B") == 0);
    assert(strcmp(cs40l26_devid_name(0x40A262u), "CS40L26M") == 0);
    assert(strcmp(cs40l26_devid_name(0x123456u), "unknown") == 0);

    /* 3. F0 / ReDC / Boost / VPBR / Gain clamping & waveform selection */
    assert(cs40l26_f0_hz_to_q14(145u) == 0x00244000u);
    assert(cs40l26_f0_q14_to_hz(0x00244000u) == 145u);
    assert(cs40l26_clamp_f0_q14(0u) == CS40L26_F0_DEFAULT_Q14);
    assert(cs40l26_clamp_f0_q14(10u << 14) == (50u << 14));
    assert(cs40l26_clamp_f0_q14(500u << 14) == (300u << 14));

    assert(cs40l26_clamp_redc(0u) == CS40L26_REDC_DEFAULT);
    assert(cs40l26_clamp_redc(0x100u) == CS40L26_REDC_MIN);
    assert(cs40l26_clamp_redc(0x01000000u) == CS40L26_REDC_MAX);

    assert(cs40l26_boost_mv_to_reg(5000u) == 0u);
    assert(cs40l26_boost_mv_to_reg(11000u) == 120u);
    assert(cs40l26_boost_mv_to_reg(2000u) == 0u);
    assert(cs40l26_boost_mv_to_reg(15000u) == 120u);

    assert(cs40l26_bst_ipk_ma_to_reg(1600u) == 0x10u);
    assert(cs40l26_bst_ipk_ma_to_reg(2500u) == 0x22u);
    assert(cs40l26_bst_ipk_ma_to_reg(9000u) == 0x50u);

    assert(cs40l26_vpbr_config_reg(3000u, true) == (CS40L26_VPBR_ENABLE_BIT | 4u));
    assert(cs40l26_vpbr_config_reg(2600u, false) == 0u);

    assert(cs40l26_strength_to_gain_pct(0u) == 1u);
    assert(cs40l26_strength_to_gain_pct(127u) == 100u);
    assert(cs40l26_strength_to_gain_pct(255u) == 100u);
    assert(cs40l26_strength_to_gain_q15(0u) == (CS40L26_GAIN_Q15_MAX / CS40L26_STRENGTH_MAX));
    assert(cs40l26_strength_to_gain_q15(1u) >= CS40L26_GAIN_Q15_MIN);
    assert(cs40l26_strength_to_gain_q15(127u) == CS40L26_GAIN_Q15_MAX);

    /* 4. Mailbox command encodings & bounds */
    assert(cs40l26_mbox_cmd_rom(CS40L26_ROM_WF_CLICK) == 0x01800001u);
    assert(cs40l26_mbox_cmd_rom(26u) == 0x0180001Au);
    assert(cs40l26_mbox_cmd_rom(27u) == 0u);
    assert(cs40l26_mbox_cmd_ram(5u) == 0x01000005u);
    assert(cs40l26_mbox_cmd_ram(256u) == 0u);
    assert(cs40l26_mbox_cmd_owt(2u) == 0x01C00002u);
    assert(cs40l26_mbox_cmd_owt(256u) == 0u);
    assert(cs40l26_mbox_cmd_pm(CS40L26_PM_HIBERNATE) == 0x02000001u);
    assert(cs40l26_mbox_cmd_pm(CS40L26_PM_WAKEUP) == 0x02000002u);
    assert(cs40l26_mbox_cmd_pm(CS40L26_PM_PREVENT_HIBER) == 0x02000003u);
    assert(cs40l26_mbox_cmd_pm(CS40L26_PM_ALLOW_HIBER) == 0x02000004u);
    assert(cs40l26_mbox_cmd_pm(99u) == 0u);
    assert(cs40l26_mbox_cmd_stop() == 0x05000000u);

    struct cs40l26_waveform_plan plan;
    assert(cs40l26_select_waveform(10u, 64u, false, &plan));
    assert(plan.bank == CS40L26_BANK_ROM && plan.index == CS40L26_ROM_WF_CLICK);
    assert(plan.mbox_cmd == 0x01800001u && plan.timeout_ms == 10u);

    assert(cs40l26_select_waveform(30u, 100u, false, &plan));
    assert(plan.index == CS40L26_ROM_WF_TICK && plan.mbox_cmd == 0x01800002u);

    assert(cs40l26_select_waveform(5000u, 200u, true, &plan));
    assert(plan.bank == CS40L26_BANK_RAM && plan.index == CS40L26_ROM_WF_BUZZ);
    assert(plan.mbox_cmd == 0x0100000Au && plan.timeout_ms == CS40L26_MAX_DURATION_MS);
    assert(plan.gain_q15 == CS40L26_GAIN_Q15_MAX);

    /* 5. FDT discovery: cheetah MP CS40L26A, generic CS40L26B, redfin decline */
    assert(nami_fdt_init_blob(g_cheetah_dtb, sizeof(g_cheetah_dtb)));
    struct cs40l26_fdt_info fdt;
    assert(cs40l26_discover_fdt(&fdt));
    assert(fdt.bus_pa == 0x10970000ULL && fdt.bus_phandle == 0x25Bu && fdt.bus_khz == 400u);
    assert(fdt.i2c_addr == 0x43u && !fdt.is_variant_b);
    assert(fdt.has_rst_gpio && fdt.rst_phandle == 0x90u && fdt.rst_ctrl_pa == 0x10C40000ULL);
    assert(fdt.rst_pin == 3u && !fdt.rst_active_low);
    assert(fdt.f0_q14 == 0x00244000u && fdt.redc_raw == 0x00068000u);
    assert(fdt.boost_mv == 11000u && fdt.bst_ipk_ma == 2500u);
    assert(fdt.vpbr_thld_mv == 3000u && fdt.vpbr_enable);
    assert(!fdt.bst_dcm_en && fdt.bst_expl_mode_disable);

    nami_fdt_reset();
    assert(nami_fdt_init_blob(g_b_dtb, sizeof(g_b_dtb)));
    struct cs40l26_fdt_info fb;
    assert(cs40l26_discover_fdt(&fb));
    assert(fb.is_variant_b && fb.bus_pa == 0x20010000ULL && fb.i2c_addr == 0x42u && fb.bus_khz == 100u);
    assert(fb.has_rst_gpio && fb.rst_pin == 7u && fb.rst_active_low && fb.rst_ctrl_pa == 0x20000000ULL);
    assert(fb.has_vdd_supply && strcmp(fb.vdd_supply, "ldo_haptic") == 0 && fb.vdd_min_mv == 1800u);
    assert(fb.bst_dcm_en && fb.f0_q14 == CS40L26_F0_DEFAULT_Q14);

    nami_fdt_reset();
    assert(nami_fdt_init_blob(g_redfin_dtb, sizeof(g_redfin_dtb)));
    struct cs40l26_fdt_info fr;
    assert(!cs40l26_discover_fdt(&fr));
    nami_fdt_reset();

    /* 6. Mock I2C hardware probe, boot wait, IRQ1_EINT_1..5 W1C, config, play & stop */
    struct mock_cs40l26 hw;
    memset(&hw, 0, sizeof(hw));
    struct cs40l26_io_ops io = { mock_i2c_xfer, mock_delay_us };

    /* Unaligned register access refused */
    uint32_t tmp = 0u;
    assert(cs40l26_hw_read32(&io, &hw, 0x00000002u, &tmp) == -22);
    assert(cs40l26_hw_write32(&io, &hw, 0x00000001u, 1u) == -22);

    /* Invalid DEVID refused with -ENODEV */
    mock_set(&hw, CS40L26_REG_DEVID, 0x00DEAD00u);
    assert(cs40l26_hw_probe_id(&io, &hw, NULL, NULL) == -19);

    /* Valid CS40L26A rev A1 probe */
    mock_set(&hw, CS40L26_REG_DEVID, CS40L26_DEVID_A);
    mock_set(&hw, CS40L26_REG_REVID, CS40L26_REVID_A1);
    uint32_t devid = 0u, revid = 0u;
    assert(cs40l26_hw_probe_id(&io, &hw, &devid, &revid) == 0);
    assert(devid == CS40L26_DEVID_A && revid == CS40L26_REVID_A1);

    /* Boot done polling succeeds after 3 polls */
    hw.boot_polls_left = 3u;
    assert(cs40l26_hw_wait_boot_done(&io, &hw, 10u) == 0);
    assert(hw.delay_calls >= 2u);

    /* IRQ1_EINT_1..5 status read, fault decode, and W1C clear */
    mock_set(&hw, CS40L26_REG_IRQ1_EINT_1, CS40L26_IRQ1_AMP_ERR | CS40L26_IRQ1_BST_OVP_ERR | CS40L26_IRQ1_VIRTUAL2_MBOX_WR);
    mock_set(&hw, CS40L26_REG_IRQ1_EINT_3, 0x00000080u);
    struct cs40l26_irq_snapshot snap;
    assert(cs40l26_hw_clear_irqs(&io, &hw, &snap) == 0);
    assert(snap.any_active && snap.mbox_event);
    assert(snap.fault_mask == (CS40L26_IRQ1_AMP_ERR | CS40L26_IRQ1_BST_OVP_ERR));
    assert(snap.eint[2] == 0x00000080u);
    assert(mock_get(&hw, CS40L26_REG_IRQ1_EINT_1) == 0u);
    assert(mock_get(&hw, CS40L26_REG_IRQ1_EINT_3) == 0u);

    /* Error release pulse sequence */
    assert(cs40l26_hw_release_error(&io, &hw) == 0);
    assert(hw.err_rel_count == 3u);
    assert(hw.err_rel_log[0] == 0u && hw.err_rel_log[1] == 0xFFFFFFFFu && hw.err_rel_log[2] == 0u);

    /* Configure from cheetah FDT */
    assert(cs40l26_hw_configure(&io, &hw, &fdt) == 0);
    assert(mock_get(&hw, CS40L26_REG_VBST_CTL_1) == 120u);
    assert(mock_get(&hw, CS40L26_REG_VBST_CTL_2) == CS40L26_BST_EXPL_MODE_DIS_BIT);
    assert(mock_get(&hw, CS40L26_REG_BST_IPK_CTL) == 0x22u);
    assert(mock_get(&hw, CS40L26_REG_VPBR_CONFIG) == (CS40L26_VPBR_ENABLE_BIT | 4u));
    assert(mock_get(&hw, CS40L26_REG_DSP_F0_STORED) == 0x00244000u);
    assert(mock_get(&hw, CS40L26_REG_DSP_REDC_STORED) == 0x00068000u);
    assert(mock_get(&hw, CS40L26_REG_IRQ1_MASK_1) == ~(CS40L26_IRQ1_FAULT_MASK | CS40L26_IRQ1_VIRTUAL2_MBOX_WR));
    assert(mock_get(&hw, CS40L26_REG_IRQ1_MASK_5) == 0xFFFFFFFFu);

    /* Wake + play ROM waveform + stop + allow hibernate */
    assert(cs40l26_select_waveform(25u, 96u, false, &plan));
    assert(cs40l26_hw_play_waveform(&io, &hw, &plan, true) == 0);
    assert(cs40l26_hw_stop(&io, &hw) == 0);
    assert(cs40l26_hw_allow_hibernate(&io, &hw) == 0);
    assert(hw.mbox_count == 5u);
    assert(hw.mbox_log[0] == CS40L26_MBOX_CMD_WAKEUP);
    assert(hw.mbox_log[1] == CS40L26_MBOX_CMD_PREVENT_HIBER);
    assert(hw.mbox_log[2] == CS40L26_MBOX_CMD_ROM_BASE + CS40L26_ROM_WF_TICK);
    assert(hw.mbox_log[3] == CS40L26_MBOX_CMD_STOP_PLAYBACK);
    assert(hw.mbox_log[4] == CS40L26_MBOX_CMD_ALLOW_HIBER);
    assert(mock_get(&hw, CS40L26_REG_DSP_GAIN_CTL) == plan.gain_q15);
    assert(mock_get(&hw, CS40L26_REG_DSP_TIMEOUT_MS) == 25u);

    printf("CS40L26_HW_OK\n");
    return 0;
}
'''
        )
        out = self._compile_and_run_c(src, "cs40l26_hw")
        self.assertIn("CS40L26_HW_OK", out)

    def test_header_cpp20_clean(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        code = (
            '#include "nami_cs40l26_hw.h"\n'
            'int main() {\n'
            '  struct cs40l26_waveform_plan p{};\n'
            '  bool ok = cs40l26_select_waveform(40u, 127u, false, &p);\n'
            '  return (ok && cs40l26_devid_valid(CS40L26_DEVID_A) && p.mbox_cmd == 0x01800002u) ? 0 : 1;\n'
            '}\n'
        )
        with tempfile.TemporaryDirectory(prefix="sys78-p5-cpp20-") as td:
            src = Path(td) / "hdr.cpp"
            exe = Path(td) / "hdr"
            src.write_text(code, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", f"-I{CS40_DIR / 'src'}",
                str(src), "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"C++20 compile failed:\n{r.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"C++20 run failed:\n{run.stdout}\n{run.stderr}")

    def test_manifest_cheetah_13_kexts_and_redfin_isolation(self):
        reg = bdk.load_kext_registry(REPO_ROOT)
        self.assertEqual(len(reg), 47)
        portable_count = sum(1 for kd in reg.values() if kd["class"] == "portable")
        self.assertEqual(portable_count, 45)

        self.assertIn("NamiHapticCS40L26", reg)
        kd = reg["NamiHapticCS40L26"]
        self.assertEqual(kd["class"], "portable")
        self.assertEqual(kd["kpi_abi_version"], 2)
        self.assertEqual(kd["version"], "2.0.0")
        self.assertEqual(kd["category"], "periph/haptic")
        self.assertFalse(kd["in_tree"])
        self.assertEqual(kd["depends"], [])
        self.assertEqual(kd["provides"], ["nami_haptic_ops"])

        _, cheetah_kexts = bdk.resolve_device_kexts("cheetah", repo_root=REPO_ROOT, registry=reg)
        cheetah_names = [k["name"] for k in cheetah_kexts]
        self.assertEqual(len(cheetah_names), 13)
        self.assertIn("NamiHapticCS40L26", cheetah_names)
        self.assertNotIn("NamiHapticDRV2624", cheetah_names)

        # periph/haptic cleared from cheetah [[missing]]
        import tomllib
        cheetah_toml = tomllib.loads((REPO_ROOT / "devices/cheetah/kexts.toml").read_text(encoding="utf-8"))
        missing_cats = {m["category"] for m in cheetah_toml.get("missing", [])}
        self.assertNotIn("periph/haptic", missing_cats)

        _, redfin_kexts = bdk.resolve_device_kexts("redfin", repo_root=REPO_ROOT, registry=reg)
        redfin_names = {k["name"] for k in redfin_kexts}
        self.assertNotIn("NamiHapticCS40L26", redfin_names)
        self.assertIn("NamiHapticDRV2624", redfin_names)

    def test_cheetah_13_kext_build_portable_zero_xnu_init_prelink_and_layer_audit(self):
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

        with tempfile.TemporaryDirectory(prefix="sys78-p5-build-") as td:
            out_dir = Path(td)
            summary = bdk.build_device_kexts(
                device="cheetah",
                out_dir=out_dir,
                kernel_path=kernel,
                repo_root=REPO_ROOT,
                jobs=1,
            )
            self.assertEqual(len(summary["kexts"]), 13)
            self.assertIsNotNone(summary["prelink_check"])
            self.assertEqual(summary["prelink_check"]["count"], 13)

            by_name = {k["name"]: k for k in summary["prelink_check"]["kexts"]}
            kp = out_dir / "NamiHapticCS40L26.kext"
            self.assertTrue(kp.is_file(), f"missing {kp}")
            meta = nkl.read_kext_meta(kp)
            self.assertEqual(meta["class"], "portable")
            self.assertIsNone(meta["kernel_uuid"])
            self.assertEqual(meta["kpi_abi_version"], 2)

            secs, syms = nkl.parse_macho_object(kp.read_bytes())
            xnu_init = sum(
                s.size for s in secs if s.sectname in ("__init_entry_set", "__mod_init_func")
            )
            self.assertEqual(xnu_init, 0, f"NamiHapticCS40L26 xnu_init must be 0 B, got {xnu_init}")

            undef = {s.name for s in syms if s.n_sect == 0 and (s.n_type & 0x0E) == 0}
            self.assertEqual(undef & forbid_macros, set(), "NamiHapticCS40L26 forbidden FROM_MACROS")
            disallowed = sorted(s for s in undef if not port_allow(s))
            self.assertEqual(disallowed, [], f"NamiHapticCS40L26 non-portable imports: {disallowed}")

            self.assertEqual(by_name["NamiHapticCS40L26"]["peer_imports"], 0)
            self.assertEqual(by_name["NamiHapticCS40L26"]["sections"]["xnu_init"], 0)
            self.assertEqual(by_name["NamiHapticCS40L26"]["sections"]["startup"], 64)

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
