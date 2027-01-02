#!/usr/bin/env python3
"""Unit & integration tests for tools/agent/kext_syms.py and profiling tool kext symbolication."""
from __future__ import annotations

import gzip
import importlib.util
import os
import stat
import struct
import subprocess
import sys
from pathlib import Path

AGENT_DIR = Path(__file__).resolve().parent
REPO_ROOT = AGENT_DIR.parent.parent
if str(AGENT_DIR) not in sys.path:
    sys.path.insert(0, str(AGENT_DIR))

from _pytest_compat import ensure_pf_sandbox, pytest, run_module  # noqa: E402

if __name__ == '__main__':
    ensure_pf_sandbox()

import kext_syms


def _load_script(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


SAMPLE_MKPAYLOAD_LOG = """\
mkpayload: kernel VA 0xfffffe0007004000..0xfffffe00087d4000
kexts: {'region_vmaddr': '0xfffffe00087d4000', 'region_vmsize': '0x24000', 'manifest_crc32': '0x12345678', 'expected_abi': 2, 'count': 3, 'has_deps': True, 'kexts': [{'name': 'QcomPMU', 'version': '2.0.1', 'class': 'build-bound', 'kpi_abi_version': 2, 'depends': [], 'text_rx': ('0xfffffe0008bb8000', '0x4000'), 'data_const_ro': ('0xfffffe0008bbc000', '0x4000'), 'data_rw': ('0xfffffe0008bc0000', '0x8000')}, {'name': 'QcomMissing', 'version': '2.0.0', 'class': 'portable', 'kpi_abi_version': 2, 'depends': [], 'text_rx': ('0xfffffe0008bc8000', '0x8000'), 'data_const_ro': ('0xfffffe0008bd0000', '0x4000'), 'data_rw': ('0xfffffe0008bd4000', '0x4000')}, {'name': 'QcomUSB', 'version': '2.0.1', 'class': 'build-bound', 'kpi_abi_version': 2, 'depends': ['QcomSoC'], 'text_rx': ('0xfffffe0008c4c000', '0x10000'), 'data_const_ro': ('0xfffffe0008c5c000', '0x4000'), 'data_rw': ('0xfffffe0008c60000', '0x8000')}], 'warnings': []}
mkpayload: done
"""


def _write_fake_nm(tmp_path: Path, mapping: dict[str, str]) -> Path:
    """Create an executable fake llvm-nm script returning canned symbol tables per filename."""
    script = tmp_path / "fake-nm"
    lines = ["#!/usr/bin/env python3", "import os, sys", f"DATA = {mapping!r}", "fn = os.path.basename(sys.argv[-1])", "sys.stdout.write(DATA.get(fn, ''))"]
    script.write_text("\n".join(lines) + "\n", encoding="utf-8")
    script.chmod(script.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return script


def _make_minimal_macho_obj(text_syms: list[tuple[int, str]], data_syms: list[tuple[int, str]]) -> bytes:
    """Build a tiny valid 64-bit ARM64 MH_OBJECT with __TEXT,__text and __DATA,__data + LC_SYMTAB."""
    text_size = 0x400
    data_size = 0x200
    hdr_size = 32
    seg_cmd_size = 72 + 2 * 80  # LC_SEGMENT_64 + 2 section_64
    sym_cmd_size = 24
    ncmds = 2
    sizeofcmds = seg_cmd_size + sym_cmd_size
    sec_data_off = hdr_size + sizeofcmds
    data_sec_off = sec_data_off + text_size
    symoff = data_sec_off + data_size

    strtab = bytearray(b"\x00")
    nlists = bytearray()
    for off, name in text_syms:
        strx = len(strtab)
        strtab.extend(name.encode("ascii") + b"\x00")
        nlists.extend(struct.pack("<IBBHQ", strx, 0x0F, 1, 0, off))  # N_SECT | N_EXT, sect 1
    for off, name in data_syms:
        strx = len(strtab)
        strtab.extend(name.encode("ascii") + b"\x00")
        nlists.extend(struct.pack("<IBBHQ", strx, 0x0F, 2, 0, text_size + off))  # N_SECT | N_EXT, sect 2
    nsyms = len(text_syms) + len(data_syms)
    stroff = symoff + len(nlists)

    hdr = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 0, 1, ncmds, sizeofcmds, 0, 0)
    seg = struct.pack(
        "<II16sQQQQIIII",
        0x19,
        seg_cmd_size,
        b"",
        0,
        text_size + data_size,
        sec_data_off,
        text_size + data_size,
        7,
        7,
        2,
        0,
    )
    sec1 = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__text",
        b"__TEXT",
        0,
        text_size,
        sec_data_off,
        2,
        0,
        0,
        0x80000400,
        0,
        0,
        0,
    )
    sec2 = struct.pack(
        "<16s16sQQIIIIIIII",
        b"__data",
        b"__DATA",
        text_size,
        data_size,
        data_sec_off,
        3,
        0,
        0,
        0,
        0,
        0,
        0,
    )
    symcmd = struct.pack("<IIIIII", 0x2, sym_cmd_size, symoff, nsyms, stroff, len(strtab))
    return hdr + seg + sec1 + sec2 + symcmd + (b"\x00" * (text_size + data_size)) + bytes(nlists) + bytes(strtab)


def test_parse_mkpayload_log_and_find_kexts_dir(tmp_path: Path):
    img_dir = tmp_path / "r27-test"
    kdir = tmp_path / "kexts-dir"
    img_dir.mkdir()
    kdir.mkdir()
    (kdir / "QcomPMU.kext").write_bytes(b"stub")
    (img_dir / "mkpayload.log").write_text(SAMPLE_MKPAYLOAD_LOG, encoding="utf-8")
    (img_dir / "README.txt").write_text(
        f"kernel         builds/xnu/test-kern/kernel.development.nami.gz\n"
        f"kexts          3 kexts (clean, git deadbeef; KEXTS-MANIFEST.json) from {kdir}\n",
        encoding="utf-8",
    )

    ranges = kext_syms.parse_mkpayload_log(img_dir / "mkpayload.log")
    assert [r.name for r in ranges] == ["QcomPMU", "QcomMissing", "QcomUSB"]
    assert ranges[0].text_va == 0xFFFFFE0008BB8000
    assert ranges[0].text_size == 0x4000
    assert ranges[0].rw_va == 0xFFFFFE0008BC0000
    assert ranges[2].text_va == 0xFFFFFE0008C4C000

    # Discovery order: README.txt, $NAMI_KEXTS_DIR, explicit override
    assert kext_syms.find_kexts_dir(image_dir=img_dir) == str(kdir)
    kdir2 = tmp_path / "kexts-override"
    kdir2.mkdir()
    (kdir2 / "QcomUSB.kext").write_bytes(b"stub")
    assert kext_syms.find_kexts_dir(image_dir=img_dir, kexts_dir=kdir2) == str(kdir2)
    assert kext_syms.find_kexts_dir(env={"NAMI_KEXTS_DIR": str(kdir2)}) == str(kdir2)


def test_resolve_symbols_filters_local_labels_and_handles_missing_kexts(tmp_path: Path):
    img_dir = tmp_path / "r27-test"
    kdir = tmp_path / "kexts"
    img_dir.mkdir()
    kdir.mkdir()
    (img_dir / "mkpayload.log").write_text(SAMPLE_MKPAYLOAD_LOG, encoding="utf-8")
    (img_dir / "README.txt").write_text(f"kexts 3 kexts from {kdir}\n", encoding="utf-8")

    # QcomPMU.kext & QcomUSB.kext present; QcomMissing.kext deliberately absent on disk
    (kdir / "QcomPMU.kext").write_bytes(
        _make_minimal_macho_obj(
            text_syms=[(0x0, "_sweet_pmu_switch"), (0x1C0, "_sweet_pmu_idle")],
            data_syms=[(0x40, "_sweet_pmu_on")],
        )
    )
    (kdir / "QcomUSB.kext").write_bytes(b"not-a-macho")

    fake_nm = _write_fake_nm(
        tmp_path,
        {
            "QcomPMU.kext": (
                "0000000000000000 T _sweet_pmu_switch\n"
                "0000000000000000 t ltmp0\n"
                "00000000000001c0 T _sweet_pmu_idle\n"
                "0000000000000df0 s LC1\n"
            ),
            "QcomUSB.kext": (
                "0000000000000000 t _ud_irq\n"
                "0000000000000200 t _ud_thread\n"
            ),
        },
    )

    tab = kext_syms.load_kext_symbols(image_dir=img_dir, nm=str(fake_nm), include_data=True)
    assert tab.missing_kexts == ["QcomMissing"]

    # Exact symbol & offset (ltmp0 must NOT shadow _sweet_pmu_switch at +0)
    assert kext_syms.resolve_addr(tab, 0xFFFFFE0008BB8000, fmt="hex") == "QcomPMU!_sweet_pmu_switch"
    assert kext_syms.resolve_addr(tab, 0xFFFFFE0008BB8014, fmt="hex") == "QcomPMU!_sweet_pmu_switch+0x14"
    assert kext_syms.resolve_addr(tab, 0xFFFFFE0008BB81D0, fmt="dec") == "QcomPMU!_sweet_pmu_idle + 16"
    assert kext_syms.resolve_addr(tab, 0xFFFFFE0008C4C220, fmt="name") == "QcomUSB!_ud_thread"

    # Data symbol inside __DATA,__data resolved via Mach-O bucket packing
    assert kext_syms.resolve_addr(tab, 0xFFFFFE0008BC0040, fmt="hex") == "QcomPMU!_sweet_pmu_on"

    # Missing .kext on disk MUST fall back to <KextName>+0x<off> and NOT bleed from QcomPMU!
    assert kext_syms.resolve_addr(tab, 0xFFFFFE0008BC8120, fmt="hex") == "QcomMissing+0x120"
    assert kext_syms.resolve_addr(tab, 0xFFFFFE0008BC8120, fmt="dec") == "QcomMissing + 288"
    assert kext_syms.resolve_addr(tab, 0xFFFFFE0008BC8120, fmt="name") == "QcomMissing+0x120"

    # Address outside all kext ranges returns None
    assert kext_syms.resolve_addr(tab, 0xFFFFFE0007004100, fmt="hex") is None

    # CLI --dump-nm emits both real symbols and missing-kext fallback base
    r = subprocess.run(
        [sys.executable, str(AGENT_DIR / "kext_syms.py"), "--image-dir", str(img_dir), "--nm", str(fake_nm), "--dump-nm"],
        capture_output=True,
        text=True,
        check=True,
    )
    assert "fffffe0008bb8000 T QcomPMU!_sweet_pmu_switch" in r.stdout
    assert "fffffe0008bc8000 t QcomMissing" in r.stdout
    assert "fffffe0008c4c200 t QcomUSB!_ud_thread" in r.stdout


def test_real_built_kext_macho_if_present(tmp_path: Path):
    """Verify exact resolution against a real cross-compiled ARM64 .kext when present on host."""
    cand_dir = Path.home() / "redfin27-build" / "kexts-sys79d"
    if not (cand_dir / "QcomPMU.kext").is_file() or not kext_syms.find_nm():
        pytest.skip("prebuilt kexts-sys79d or llvm-nm not available")
    log = tmp_path / "mkpayload.log"
    log.write_text(SAMPLE_MKPAYLOAD_LOG, encoding="utf-8")
    tab = kext_syms.load_kext_symbols(mkpayload_log=log, kexts_dir=cand_dir, include_data=True)
    res = kext_syms.resolve_addr(tab, 0xFFFFFE0008BB8008, fmt="hex")
    assert res is not None and res.startswith("QcomPMU!_") and res.endswith("+0x8")


def test_irq_pc_and_spindump_sym_integration(tmp_path: Path):
    img_dir = tmp_path / "r27-test"
    kdir = tmp_path / "kexts"
    img_dir.mkdir()
    kdir.mkdir()
    (img_dir / "mkpayload.log").write_text(SAMPLE_MKPAYLOAD_LOG, encoding="utf-8")
    (kdir / "QcomUSB.kext").write_bytes(b"stub")
    fake_nm = _write_fake_nm(tmp_path, {"QcomUSB.kext": "0000000000000100 t _ud_thread\n"})
    ktab_kexts = kext_syms.load_kext_symbols(image_dir=img_dir, kexts_dir=kdir, nm=str(fake_nm))

    # 1. irq-pc.py resolve_pc
    irq_pc = _load_script("irq_pc_mod", AGENT_DIR / "irq-pc.py")
    k_addrs = [0xFFFFFE0007004000, 0xFFFFFE0007005000]
    k_names = ["_kernel_foo", "_kernel_bar"]
    slide = 0x1000000
    assert irq_pc.resolve_pc(0xFFFFFE0008C4C124 + slide, slide, k_addrs, k_names, ktab_kexts) == "QcomUSB!_ud_thread"
    assert irq_pc.resolve_pc(0xFFFFFE0008BC8040 + slide, slide, k_addrs, k_names, ktab_kexts) == "QcomMissing+0x40"
    assert irq_pc.resolve_pc(0xFFFFFE0007004010 + slide, slide, k_addrs, k_names, ktab_kexts) == "_kernel_foo"
    # Graceful degradation without kext table
    assert irq_pc.resolve_pc(0xFFFFFE0008C4C124 + slide, slide, k_addrs, k_names, None) == hex(0xFFFFFE0008C4C124 + slide)

    # 2. spindump-sym.py symbolicate_text
    sd = _load_script("spindump_sym_mod", AGENT_DIR / "spindump-sym.py")
    base_ktab = sd.Table([(0xFFFFFE0007004000, "_machine_idle")])
    sample_report = (
        "  10  ??? (__kernel__ + 100) [0xfffffe0007004020]\n"
        "  10  ??? (__kernel__ + 292) [0xfffffe0008c4c124]\n"
        "  10  ??? (__kernel__ + 64) [0xfffffe0008bc8040]\n"
    )
    sym_out = sd.symbolicate_text(sample_report, ktab=base_ktab, kext_table=ktab_kexts)
    assert "_machine_idle + 32 (__kernel__ + 100)" in sym_out
    assert "QcomUSB!_ud_thread + 36 (__kernel__ + 292)" in sym_out
    assert "QcomMissing + 64 (__kernel__ + 64)" in sym_out

    # Graceful degradation when kext_table is None
    sym_no_kext = sd.symbolicate_text(sample_report, ktab=base_ktab, kext_table=None)
    assert "_machine_idle + 32 (__kernel__ + 100)" in sym_no_kext


def test_wake_top_sh_merges_kext_symbols(tmp_path: Path):
    """End-to-end check of wake-top.sh --file with a fake PF, kernel .nm cache, and mkpayload.log."""
    pf = tmp_path / "pf"
    img_dir = pf / "r27-unit"
    kbuild = pf / "builds" / "xnu" / "unit-kern"
    syms_dir = pf / "work" / "syms"
    kdir = tmp_path / "kexts"
    for d in (img_dir, kbuild, syms_dir, kdir):
        d.mkdir(parents=True)

    # Create dummy kernel.development.nami.gz and pre-populated .nm cache so llvm-nm is not needed on kernel
    with gzip.open(kbuild / "kernel.development.nami.gz", "wb") as gz:
        gz.write(b"dummy")
    (syms_dir / "unit-kern.nm").write_text("fffffe0007004000 T _kernel_wait\n", encoding="utf-8")
    (img_dir / "mkpayload.log").write_text(SAMPLE_MKPAYLOAD_LOG, encoding="utf-8")
    (img_dir / "README.txt").write_text(
        f"kernel builds/xnu/unit-kern/kernel.development.nami.gz\nkexts 3 kexts from {kdir}\n",
        encoding="utf-8",
    )

    # Write a real minimal Mach-O for QcomPMU (so real llvm-nm works if available; QcomMissing tests range fallback!)
    (kdir / "QcomPMU.kext").write_bytes(
        _make_minimal_macho_obj(
            text_syms=[(0x0, "_sweet_pmu_switch")],
            data_syms=[(0x40, "_sweet_pmu_chan")],
        )
    )

    saved = tmp_path / "wake_top.txt"
    slide = 0x10000
    ev = 0xFFFFFE0008BC0040 + slide
    cont = 0xFFFFFE0008BB8010 + slide
    bt_missing = 0xFFFFFE0008BC8020 + slide
    bt_kern = 0xFFFFFE0007004008 + slide
    saved.write_text(
        f"nami.power.wake_top: prof 1 ms 1000 slide 0x{slide:x}\n"
        f"0x{ev:x} 0x{cont:x} 5 0 0 100 0x{bt_missing:x},0x{bt_kern:x}\n",
        encoding="utf-8",
    )

    env = os.environ.copy()
    env["PF27"] = str(pf)
    env["IOS27_PF"] = str(pf)
    env["PF"] = str(pf)
    env["P"] = str(pf)
    r = subprocess.run(
        [
            "bash",
            str(AGENT_DIR / "wake-top.sh"),
            "--kernel",
            str(kbuild),
            "--image-dir",
            str(img_dir),
            "--kexts",
            str(kdir),
            "--file",
            str(saved),
        ],
        env=env,
        capture_output=True,
        text=True,
        check=True,
    )
    # Missing kext range fallback & base kernel symbol MUST always resolve
    assert "QcomMissing+0x20" in r.stdout, r.stdout
    assert "_kernel_wait+0x8" in r.stdout, r.stdout
    assert "QcomPMU!_sweet_pmu_chan" in r.stdout, r.stdout
    if kext_syms.find_nm():
        assert "QcomPMU!_sweet_pmu_switch+0x10" in r.stdout, r.stdout


if __name__ == '__main__':
    sys.exit(run_module(globals()))
