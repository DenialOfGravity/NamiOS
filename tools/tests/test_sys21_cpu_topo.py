#!/usr/bin/env python3
"""Host unit tests for SYS-21: multi-cluster FDT CPU topology, mkadt cpu_clusters, and PAC decode.

Compiles xnu/src/bsd/dev/nami/core/{nami_fdt.c,nami_cpu_topo.c} natively with -Wall -Wextra -Werror
and verifies:
  1. 1-cluster symmetric 4-core DTBs (with uniform capacity-dmips-mhz and QEMU-like without dmips)
  2. 2-cluster Pixel 5 (SM7250: 6E @ 0x400 + 2P @ 0x6cc, 3 cpu-map clusters, 64-bit reg MPIDRs)
  3. 3-cluster tri-cluster DTB (4E @ 446 + 3M @ 850 + 1P @ 1024, Aff1 cluster MPIDRs + cpu-map)
  4. Non-contiguous / big-first (2P + 4E) and clock-frequency fallback DTBs
  5. Optional live Pixel 5 DTB cross-check if present on disk
  6. Runtime ID_AA64ISAR1_EL1.{APA,API,GPA,GPI} PAC capability decode + force_nopac policy
  7. tools/mkadt.py explicit [device].cpu_clusters alongside backwards-compatible amp_first_p
"""
from __future__ import annotations

import copy
import importlib.util
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
TOOLS = REPO / "tools"
CORE_DIR = REPO / "xnu/src/bsd/dev/nami/core"
NAMI_FDT_C = CORE_DIR / "nami_fdt.c"
NAMI_CPU_TOPO_C = CORE_DIR / "nami_cpu_topo.c"

sys.path.insert(0, str(TOOLS))
import adt  # noqa: E402
import mkadt  # noqa: E402

_SOC_SPEC = importlib.util.spec_from_file_location("test_soc_args", TOOLS / "test_soc_args.py")
_SOC_MOD = importlib.util.module_from_spec(_SOC_SPEC)
assert _SOC_SPEC and _SOC_SPEC.loader
_SOC_SPEC.loader.exec_module(_SOC_MOD)
fdt_pack = _SOC_MOD.fdt
u32 = _SOC_MOD.u32
s = _SOC_MOD.s


HARNESS_C = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_fdt.h"
#include "nami_cpu_topo.h"

static void
test_pac_decode(void)
{
	/* SM7250 / ARMv8.2 (no PAC, other ISAR1 features present) */
	uint64_t sm7250_isar1 = (1ULL << 0) | (1ULL << 12) | (1ULL << 16) | (1ULL << 20);
	assert(!nami_pac_isar1_has_pac(0ULL));
	assert(!nami_pac_isar1_has_pac(sm7250_isar1));
	assert(nami_pac_compute_nopac_compat(false, false));
	assert(nami_pac_compute_nopac_compat(false, true));

	/* Individual APA / API / GPA / GPI nibbles */
	assert(nami_pac_isar1_has_pac(1ULL << 4));   /* APA (QARMA5) */
	assert(nami_pac_isar1_has_pac(3ULL << 8));   /* API (impl-defined) */
	assert(nami_pac_isar1_has_pac(1ULL << 24));  /* GPA (QARMA5 generic) */
	assert(nami_pac_isar1_has_pac(1ULL << 28));  /* GPI (impl-defined generic) */

	/* ARMv8.3+ PAC silicon (e.g. Cortex-A710 / Snapdragon 8 Gen 2) */
	uint64_t pac_isar1 = sm7250_isar1 | (3ULL << 4) | (1ULL << 24);
	assert(nami_pac_isar1_has_pac(pac_isar1));
	assert(!nami_pac_compute_nopac_compat(true, false));
	assert(nami_pac_compute_nopac_compat(true, true));
	printf("pac-decode: ok\n");
}

static int
dump_dtb(const char *path)
{
	FILE *fp = fopen(path, "rb");
	if (!fp) {
		perror("fopen");
		return 2;
	}
	fseek(fp, 0, SEEK_END);
	long sz = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	if (sz <= 0 || sz > 4 * 1024 * 1024) {
		fclose(fp);
		return 3;
	}
	void *buf = malloc((size_t)sz);
	assert(buf != NULL);
	assert(fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
	fclose(fp);

	nami_fdt_reset();
	if (!nami_fdt_init_blob(buf, (size_t)sz)) {
		fprintf(stderr, "nami_fdt_init_blob failed\n");
		free(buf);
		return 4;
	}
	struct nami_cpu_topo topo;
	bool ok = nami_cpu_topo_parse_fdt(&topo);
	if (!ok) {
		printf("VALID=0\n");
		free(buf);
		return 0;
	}

	printf("VALID=1\n");
	printf("SUMMARY ncpus=%u hw_clusters=%u tiers=%u dmips=%d cpu_map=%d e_mask=0x%llx p_mask=0x%llx\n",
	    topo.num_cpus, topo.num_hw_clusters, topo.num_tiers,
	    topo.has_dmips ? 1 : 0, topo.has_cpu_map ? 1 : 0,
	    (unsigned long long)topo.e_mask, (unsigned long long)topo.p_mask);

	struct nami_cpu_runtime rt[NAMI_CPU_TOPO_MAX_CPUS];
	for (uint32_t i = 0; i < topo.num_cpus; i++) {
		const struct nami_cpu_info *c = &topo.cpus[i];
		int lk = nami_cpu_topo_lookup_xnu_type(&topo, c->mpidr, i);
		assert(lk == (int)(unsigned char)c->xnu_type);
		printf("CPU %u mpidr=0x%llx dmips=%u clk=%u hwcl=%u tier=%u(%c) xnu=%c\n",
		    i, (unsigned long long)c->mpidr, c->dmips, c->clock_hz,
		    c->hw_cluster, c->tier_index, c->tier_char,
		    c->xnu_type ? c->xnu_type : 'S');
		rt[i].cpu_id = i;
		rt[i].mpidr = c->mpidr;
		rt[i].xnu_cluster_id = (c->xnu_type == 'P') ? 1u : 0u;
		rt[i].xnu_type = c->xnu_type ? c->xnu_type : 'S';
	}
	char fmt[1024];
	size_t n = nami_cpu_topo_format(&topo, rt, topo.num_cpus,
	    topo.num_tiers > 1 ? 2u : 1u, "fdt", fmt, sizeof(fmt));
	assert(n > 0 && n < sizeof(fmt));
	printf("FMT %s\n", fmt);

	free(buf);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "--pac-test") == 0) {
		test_pac_decode();
		return 0;
	}
	if (argc == 3 && strcmp(argv[1], "--dump") == 0) {
		return dump_dtb(argv[2]);
	}
	fprintf(stderr, "usage: %s --pac-test | --dump <dtb>\n", argv[0]);
	return 1;
}
"""


def compile_harness(out_dir: Path) -> Path:
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        raise RuntimeError("no host C compiler found")
    src = out_dir / "harness.c"
    src.write_text(HARNESS_C, encoding="utf-8")
    out_bin = out_dir / "test_cpu_topo"
    cmd = [
        cc, "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
        f"-I{CORE_DIR}",
        str(NAMI_FDT_C), str(NAMI_CPU_TOPO_C), str(src),
        "-o", str(out_bin),
    ]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"compile failed:\n{r.stdout}{r.stderr}")
    return out_bin


def build_symmetric_dtb(with_dmips: bool) -> bytes:
    kids = []
    for i in range(4):
        props = [
            ("device_type", s("cpu")),
            ("compatible", s("arm,cortex-a76")),
            ("reg", u32(i)),
            ("phandle", u32(0x10 + i)),
        ]
        if with_dmips:
            props.append(("capacity-dmips-mhz", u32(1024)))
        kids.append((f"cpu@{i}", props, []))
    cpus = ("cpus", [("#address-cells", u32(1)), ("#size-cells", u32(0))], kids)
    return fdt_pack(("", [("model", s("Symmetric Quad-Core")), ("compatible", s("test,sym4"))], [cpus]))


def build_pixel5_dtb() -> bytes:
    kids = []
    for i in range(8):
        dmips = 0x400 if i < 6 else 0x6cc
        kids.append((
            f"cpu@{i * 0x100:x}",
            [
                ("device_type", s("cpu")),
                ("compatible", s("arm,armv8")),
                ("reg", u32(0, i << 8)),
                ("capacity-dmips-mhz", u32(dmips)),
                ("phandle", u32(0x10 + i)),
            ],
            [],
        ))
    cpu_map = ("cpu-map", [], [
        ("cluster0", [], [(f"core{i}", [("cpu", u32(0x10 + i))], []) for i in range(6)]),
        ("cluster1", [], [("core0", [("cpu", u32(0x16))], [])]),
        ("cluster2", [], [("core0", [("cpu", u32(0x17))], [])]),
    ])
    kids.append(cpu_map)
    cpus = ("cpus", [("#address-cells", u32(2)), ("#size-cells", u32(0))], kids)
    return fdt_pack(("", [("model", s("Google Pixel 5")), ("compatible", s("google,redfin", "qcom,sm7250"))], [cpus]))


def build_tricluster_dtb() -> bytes:
    # 4E (446) + 3M (850) + 1P (1024), using Aff1 cluster encoding:
    # cluster0: 0x000..0x003, cluster1: 0x100..0x102, cluster2: 0x200
    specs = [
        (0x000, 446, 0x20), (0x001, 446, 0x21), (0x002, 446, 0x22), (0x003, 446, 0x23),
        (0x100, 850, 0x24), (0x101, 850, 0x25), (0x102, 850, 0x26),
        (0x200, 1024, 0x27),
    ]
    kids = []
    for mpidr, dmips, ph in specs:
        kids.append((
            f"cpu@{mpidr:x}",
            [
                ("device_type", s("cpu")),
                ("compatible", s("arm,armv8")),
                ("reg", u32(0, mpidr)),
                ("capacity-dmips-mhz", u32(dmips)),
                ("phandle", u32(ph)),
            ],
            [],
        ))
    cpu_map = ("cpu-map", [], [
        ("cluster0", [], [(f"core{i}", [("cpu", u32(0x20 + i))], []) for i in range(4)]),
        ("cluster1", [], [(f"core{i}", [("cpu", u32(0x24 + i))], []) for i in range(3)]),
        ("cluster2", [], [("core0", [("cpu", u32(0x27))], [])]),
    ])
    kids.append(cpu_map)
    cpus = ("cpus", [("#address-cells", u32(2)), ("#size-cells", u32(0))], kids)
    return fdt_pack(("", [("model", s("Tri-Cluster 4E+3M+1P")), ("compatible", s("test,tri8"))], [cpus]))


def build_big_first_dtb() -> bytes:
    # 2P @ cpu0..1 + 4E @ cpu2..5 (tests non-contiguous/reverse ordering)
    specs = [(0, 1024), (1, 1024), (2, 512), (3, 512), (4, 512), (5, 512)]
    kids = [
        (f"cpu@{i}", [("device_type", s("cpu")), ("reg", u32(i)), ("capacity-dmips-mhz", u32(dm))], [])
        for i, dm in specs
    ]
    cpus = ("cpus", [("#address-cells", u32(1)), ("#size-cells", u32(0))], kids)
    return fdt_pack(("", [("model", s("Big-First 2P+4E"))], [cpus]))


def build_clock_fallback_dtb() -> bytes:
    # No capacity-dmips-mhz, only clock-frequency (4x 1.8 GHz + 4x 2.8 GHz)
    kids = []
    for i in range(8):
        hz = 1800000000 if i < 4 else 2800000000
        kids.append((f"cpu@{i}", [("device_type", s("cpu")), ("reg", u32(i)), ("clock-frequency", u32(hz))], []))
    cpus = ("cpus", [("#address-cells", u32(1)), ("#size-cells", u32(0))], kids)
    return fdt_pack(("", [("model", s("Clock-Fallback 4+4"))], [cpus]))


def parse_dump(out: str):
    summary = {}
    cpus = []
    fmt = ""
    for line in out.splitlines():
        if line.startswith("SUMMARY "):
            for tok in line[8:].split():
                k, _, v = tok.partition("=")
                summary[k] = v
        elif line.startswith("CPU "):
            parts = line.split()
            row = {"idx": int(parts[1])}
            for tok in parts[2:]:
                k, _, v = tok.partition("=")
                row[k] = v
            cpus.append(row)
        elif line.startswith("FMT "):
            fmt = line[4:]
    return summary, cpus, fmt


class TestSys21CpuTopo(unittest.TestCase):
    _tmpdir: tempfile.TemporaryDirectory
    _bin: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmpdir = tempfile.TemporaryDirectory(prefix="sys21-topo-")
        cls._bin = compile_harness(Path(cls._tmpdir.name))

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmpdir.cleanup()

    def _run_dtb(self, name: str, blob: bytes):
        p = Path(self._tmpdir.name) / f"{name}.dtb"
        p.write_bytes(blob)
        r = subprocess.run([str(self._bin), "--dump", str(p)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return parse_dump(r.stdout)

    def test_pac_decode(self) -> None:
        r = subprocess.run([str(self._bin), "--pac-test"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("pac-decode: ok", r.stdout)

    def test_1cluster_symmetric_with_dmips(self) -> None:
        s_map, cpus, fmt = self._run_dtb("sym4_dmips", build_symmetric_dtb(True))
        self.assertEqual(s_map["ncpus"], "4")
        self.assertEqual(s_map["hw_clusters"], "1")
        self.assertEqual(s_map["tiers"], "1")
        self.assertEqual(s_map["e_mask"], "0xf")
        self.assertEqual(s_map["p_mask"], "0x0")
        for c in cpus:
            self.assertEqual(c["xnu"], "S")
            self.assertEqual(c["tier"], "0(S)")
            self.assertEqual(c["dmips"], "1024")
        self.assertIn("clusters=1(hw=1,tiers=1)", fmt)

    def test_1cluster_qemu_without_dmips(self) -> None:
        s_map, cpus, _ = self._run_dtb("sym4_qemu", build_symmetric_dtb(False))
        self.assertEqual(s_map["ncpus"], "4")
        self.assertEqual(s_map["tiers"], "1")
        self.assertEqual(s_map["e_mask"], "0xf")
        self.assertEqual(s_map["p_mask"], "0x0")
        for c in cpus:
            self.assertEqual(c["xnu"], "S")

    def test_2cluster_pixel5_sm7250(self) -> None:
        s_map, cpus, fmt = self._run_dtb("pixel5", build_pixel5_dtb())
        self.assertEqual(s_map["ncpus"], "8")
        self.assertEqual(s_map["hw_clusters"], "3")
        self.assertEqual(s_map["tiers"], "2")
        self.assertEqual(s_map["cpu_map"], "1")
        self.assertEqual(s_map["e_mask"], "0x3f")
        self.assertEqual(s_map["p_mask"], "0xc0")
        for i in range(6):
            self.assertEqual(cpus[i]["mpidr"], f"0x{i << 8:x}")
            self.assertEqual(cpus[i]["xnu"], "E")
            self.assertEqual(cpus[i]["hwcl"], "0")
            self.assertEqual(cpus[i]["dmips"], "1024")
        self.assertEqual(cpus[6]["mpidr"], "0x600")
        self.assertEqual(cpus[6]["xnu"], "P")
        self.assertEqual(cpus[6]["hwcl"], "1")
        self.assertEqual(cpus[6]["dmips"], "1740")
        self.assertEqual(cpus[7]["mpidr"], "0x700")
        self.assertEqual(cpus[7]["xnu"], "P")
        self.assertEqual(cpus[7]["hwcl"], "2")
        self.assertEqual(cpus[7]["dmips"], "1740")
        self.assertIn("e_mask=0x3f p_mask=0xc0", fmt)
        self.assertIn("cpu6:mpidr=0x600 cl=1(P) hwcl=1(P) dmips=1740", fmt)

    def test_3cluster_4e_3m_1p(self) -> None:
        s_map, cpus, fmt = self._run_dtb("tri8", build_tricluster_dtb())
        self.assertEqual(s_map["ncpus"], "8")
        self.assertEqual(s_map["hw_clusters"], "3")
        self.assertEqual(s_map["tiers"], "3")
        self.assertEqual(s_map["e_mask"], "0xf")
        self.assertEqual(s_map["p_mask"], "0xf0")
        for i in range(4):
            self.assertEqual(cpus[i]["xnu"], "E")
            self.assertEqual(cpus[i]["tier"], "0(E)")
            self.assertEqual(cpus[i]["hwcl"], "0")
            self.assertEqual(cpus[i]["dmips"], "446")
        for i in range(4, 7):
            self.assertEqual(cpus[i]["xnu"], "P")
            self.assertEqual(cpus[i]["tier"], "1(M)")
            self.assertEqual(cpus[i]["hwcl"], "1")
            self.assertEqual(cpus[i]["dmips"], "850")
        self.assertEqual(cpus[7]["mpidr"], "0x200")
        self.assertEqual(cpus[7]["xnu"], "P")
        self.assertEqual(cpus[7]["tier"], "2(P)")
        self.assertEqual(cpus[7]["hwcl"], "2")
        self.assertEqual(cpus[7]["dmips"], "1024")
        self.assertIn("clusters=2(hw=3,tiers=3) e_mask=0xf p_mask=0xf0", fmt)
        self.assertIn("cpu4:mpidr=0x100 cl=1(P) hwcl=1(M) dmips=850", fmt)

    def test_noncontiguous_big_first(self) -> None:
        s_map, cpus, _ = self._run_dtb("bigfirst", build_big_first_dtb())
        self.assertEqual(s_map["e_mask"], "0x3c")
        self.assertEqual(s_map["p_mask"], "0x3")
        self.assertEqual([c["xnu"] for c in cpus], ["P", "P", "E", "E", "E", "E"])

    def test_clock_frequency_fallback(self) -> None:
        s_map, cpus, _ = self._run_dtb("clkfb", build_clock_fallback_dtb())
        self.assertEqual(s_map["tiers"], "2")
        self.assertEqual(s_map["e_mask"], "0xf")
        self.assertEqual(s_map["p_mask"], "0xf0")
        self.assertEqual([c["xnu"] for c in cpus], ["E", "E", "E", "E", "P", "P", "P", "P"])

    def test_mkadt_cpu_clusters_and_amp_first_p(self) -> None:
        base = mkadt.load_device_toml(repo_dir=REPO, codename="redfin")

        # 1. Backwards-compatible Pixel 5 amp_first_p = 6
        self.assertEqual(
            mkadt.resolve_cpu_cluster_types(base),
            [ord("E")] * 6 + [ord("P")] * 2,
        )

        # 2. 3-cluster explicit cpu_clusters = 4E + 3M + 1P -> 4E + 4P in XNU ADT
        tri = copy.deepcopy(base)
        tri["device"]["cpus"] = 8
        tri["device"]["amp"] = True
        tri["device"]["cpu_clusters"] = ["E", "E", "E", "E", "M", "M", "M", "P"]
        tri_root = mkadt.build(seed=b"\x42" * 256, device_data=tri, adt_path="/nonexistent")
        tri_cpus = next(c for c in tri_root.children if c.name == "cpus").children
        got = [struct.unpack("<I", c.prop("cluster-type"))[0] for c in tri_cpus]
        self.assertEqual(got, [ord("E")] * 4 + [ord("P")] * 4)

        # 3. 1-cluster symmetric explicit list -> collapses to all 0 (SMP)
        sym = copy.deepcopy(base)
        sym["device"]["cpus"] = 4
        sym["device"]["amp"] = True
        sym["device"]["cpu_clusters"] = ["E", "E", "E", "E"]
        self.assertEqual(mkadt.resolve_cpu_cluster_types(sym), [0, 0, 0, 0])

        # 4. Non-contiguous P-first explicit list + apply_cpu_cluster_types
        rev = copy.deepcopy(base)
        rev["device"]["cpus"] = 6
        rev["device"]["amp"] = True
        rev["device"]["cpu_clusters"] = ["P", "P", "E", "E", "E", "E"]
        rev_root = mkadt.build(seed=b"\x43" * 256, device_data=rev, adt_path="/nonexistent")
        rev_cpus = next(c for c in rev_root.children if c.name == "cpus").children
        for c in rev_cpus:
            mkadt._set_prop(c, "cluster-type", struct.pack("<I", 0))
        updated = mkadt.apply_cpu_cluster_types(rev_root, rev)
        self.assertEqual(updated, 6)
        self.assertEqual(
            [struct.unpack("<I", c.prop("cluster-type"))[0] for c in rev_cpus],
            [ord("P"), ord("P"), ord("E"), ord("E"), ord("E"), ord("E")],
        )

        # 5. Validation errors
        bad_len = copy.deepcopy(base)
        bad_len["device"]["cpu_clusters"] = ["E", "P"]
        with self.assertRaises(ValueError):
            mkadt.resolve_cpu_cluster_types(bad_len)

        bad_tok = copy.deepcopy(base)
        bad_tok["device"]["cpu_clusters"] = ["E"] * 7 + ["X"]
        with self.assertRaises(ValueError):
            mkadt.resolve_cpu_cluster_types(bad_tok)

    def test_real_pixel5_dtb_if_present(self) -> None:
        base_dts = Path.home() / "redfin27-work/re/ife/vboot_0.dts"
        ovl_dts = Path.home() / "redfin27-work/re/ife/redfin.dts"
        dtc = shutil.which("dtc")
        fdtoverlay = shutil.which("fdtoverlay")
        if not (base_dts.is_file() and ovl_dts.is_file() and dtc and fdtoverlay):
            self.skipTest("local Pixel 5 DTS or dtc/fdtoverlay not present")
        td = Path(self._tmpdir.name)
        b_dtb = td / "real_vboot.dtb"
        o_dtb = td / "real_ovl.dtb"
        m_dtb = td / "real_redfin.dtb"
        subprocess.run([dtc, "-I", "dts", "-O", "dtb", "-q", "-@", "-o", str(b_dtb), str(base_dts)], check=True)
        subprocess.run([dtc, "-I", "dts", "-O", "dtb", "-q", "-@", "-o", str(o_dtb), str(ovl_dts)], check=True)
        subprocess.run([fdtoverlay, "-i", str(b_dtb), "-o", str(m_dtb), str(o_dtb)], check=True)
        r = subprocess.run([str(self._bin), "--dump", str(m_dtb)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        s_map, cpus, fmt = parse_dump(r.stdout)
        self.assertEqual(s_map["ncpus"], "8")
        self.assertEqual(s_map["hw_clusters"], "3")
        self.assertEqual(s_map["tiers"], "2")
        self.assertEqual(s_map["e_mask"], "0x3f")
        self.assertEqual(s_map["p_mask"], "0xc0")
        self.assertEqual([c["xnu"] for c in cpus], ["E"] * 6 + ["P"] * 2)
        self.assertEqual([c["dmips"] for c in cpus], ["1024"] * 6 + ["1740"] * 2)
        self.assertIn("e_mask=0x3f p_mask=0xc0", fmt)


if __name__ == "__main__":
    unittest.main()
