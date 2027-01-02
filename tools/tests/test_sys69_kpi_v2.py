#!/usr/bin/env python3
"""SYS-69 host unit & integration tests:
  - Strictly additive KPI ABI v2 wrappers (NAMI_KPI_ABI_VERSION stays 2):
      nami_kpi_kmem_{alloc,free}, nami_kpi_alloc_contig, nami_kpi_thread_bind_cpu,
      nami_kpi_cpu_xcall, nami_kpi_vfs_context_kernel, nami_kpi_{alloc,alloc_nowait,free},
      nami_kpi_{mtx,rw,spin}_*, nami_kpi_sysctl_add_{int,uint,quad,string,proc},
      nami_kpi_sysctl_remove, nami_kpi_sleep_leeway_ms.
  - Real C host execution of core/nami_kpi.c wrapper logic against recording stubs.
  - Real ARM64 portable .kext compilation using the new wrappers (zero FROM_MACROS,
    zero Private/Unsupported Apple exports, links cleanly with portable=True).
  - Real C host execution of core/nami_kext.c panic attribution
    (nami_kext_addr_info, nami_kext_owner_of_addr, nami_kext_panic_format_addr)
    plus osfmk/arm/model_dep.c panic backtrace hook presence check.
  - All 8 peripheral IC kexts (including NamiPMICQcom) are class="portable" with depends=[].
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
SRC = REPO / "xnu" / "src"
CORE = SRC / "bsd" / "dev" / "nami" / "core"
KPI_C = CORE / "nami_kpi.c"
KPI_H = CORE / "nami_kpi.h"
KEXT_C = CORE / "nami_kext.c"
KEXT_H = CORE / "nami_kext.h"
MODEL_DEP_C = SRC / "osfmk" / "arm" / "model_dep.c"
CC = shutil.which("clang") or shutil.which("gcc")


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


def extract_defines(path: Path, prefixes: tuple[str, ...]) -> str:
    out = []
    for line in path.read_text(encoding="utf-8").splitlines():
        if any(line.startswith(f"#define {p}") for p in prefixes):
            out.append(line + "\n")
    return "".join(out)


def run_host_c(source: str) -> str:
    assert CC, "no host C compiler"
    with tempfile.TemporaryDirectory(prefix="sys69-c-") as td:
        root = Path(td)
        src = root / "main.c"
        exe = root / "t"
        src.write_text(source, encoding="utf-8")
        subprocess.run(
            [CC, "-std=gnu11", "-O2", "-Wall", "-Werror", "-Wno-unused-function",
             "-I", str(CORE), str(src), "-o", str(exe)],
            check=True,
        )
        return subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30).stdout


KPI_WRAPPERS_HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uintptr_t vm_offset_t;
typedef uintptr_t vm_size_t;
typedef uint32_t  ppnum_t;
typedef int       kern_return_t;
typedef int       boolean_t;
typedef unsigned  kma_flags_t;
typedef unsigned  vm_tag_t;
typedef void     *vm_map_t;
typedef void     *vfs_context_t;

struct processor { int cpu_id; };
typedef struct processor *processor_t;
#define PROCESSOR_NULL ((processor_t)NULL)
#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define TRUE 1
#define FALSE 0
#define PAGE_SHIFT 14u
#define PAGE_SIZE  (1ULL << PAGE_SHIFT)
#define PAGE_MASK  (PAGE_SIZE - 1ULL)
#define trunc_page(x) ((vm_offset_t)(x) & ~PAGE_MASK)
#define KMA_NONE       0x00u
#define KMA_ZERO       0x01u
#define KMA_DATA       0x02u
#define KMA_NOPAGEWAIT 0x04u
#define VM_KERN_MEMORY_IOKIT 7u

/* Sysctl stub types */
struct sysctl_oid_list { int id; };
struct sysctl_req;
struct sysctl_oid {
	struct sysctl_oid_list *oid_parent;
	int oid_number;
	int oid_kind;
	void *oid_arg1;
	int oid_arg2;
	const char *oid_name;
	int (*oid_handler)(struct sysctl_oid *, void *, int, struct sysctl_req *);
	const char *oid_fmt;
	const char *oid_descr;
	int oid_version;
};
typedef struct sysctl_oid *nami_sysctl_oid_t;
typedef int (*nami_sysctl_handler_t)(struct sysctl_oid *, void *, int, struct sysctl_req *);
typedef void (*nami_xcall_fn_t)(void *arg);

#define OID_AUTO (-1)
#define SYSCTL_OID_VERSION 1
#define CTLTYPE_INT    2u
#define CTLTYPE_STRING 3u
#define CTLTYPE_QUAD   4u
#define CTLTYPE_OPAQUE 5u
#define CTLFLAG_RD      0x80000000u
#define CTLFLAG_WR      0x40000000u
#define CTLFLAG_RW      (CTLFLAG_RD | CTLFLAG_WR)
#define CTLFLAG_ANYBODY 0x10000000u
#define CTLFLAG_LOCKED  0x00800000u
#define CTLFLAG_MASKED  0x00400000u
#define CTLFLAG_OID2    0x00400000u

static struct sysctl_oid_list
    sysctl__nami_board_children   = { 1 },
    sysctl__nami_gpu_children     = { 2 },
    sysctl__nami_display_children = { 3 },
    sysctl__nami_power_children   = { 4 },
    sysctl__nami_sched_children   = { 5 },
    sysctl__nami_ufs_children     = { 6 },
    sysctl__nami_usb_children     = { 7 },
    sysctl__nami_net_children     = { 8 },
    sysctl__nami_audio_children   = { 9 },
    sysctl__nami_cam_children     = { 10 },
    sysctl__nami_input_children   = { 11 },
    sysctl__nami_sec_children     = { 12 },
    sysctl__nami_debug_children   = { 13 },
    sysctl__nami_children         = { 14 },
    sysctl__kern_children         = { 15 };

static int sysctl_handle_int(struct sysctl_oid *o, void *a1, int a2, struct sysctl_req *r) { (void)o; (void)a1; (void)a2; (void)r; return 11; }
static int sysctl_handle_quad(struct sysctl_oid *o, void *a1, int a2, struct sysctl_req *r) { (void)o; (void)a1; (void)a2; (void)r; return 22; }
static int sysctl_handle_string(struct sysctl_oid *o, void *a1, int a2, struct sysctl_req *r) { (void)o; (void)a1; (void)a2; (void)r; return 33; }
static int custom_proc(struct sysctl_oid *o, void *a1, int a2, struct sysctl_req *r) { (void)o; (void)a1; (void)a2; (void)r; return 44; }

#define Z_WAITOK 1
#define Z_NOWAIT 2
#define Z_ZERO   4
#define KHEAP_DEFAULT 1
#define kalloc_type(T, fl) ((T *)calloc(1, sizeof(T)))
#define kfree_type(T, p)   free(p)
static int g_heap_allocs, g_heap_frees, g_last_heap_flags;
static void *kheap_alloc(int heap, size_t sz, int fl) { (void)heap; g_heap_allocs++; g_last_heap_flags = fl; return calloc(1, sz); }
static void kheap_free(int heap, void *p, size_t sz) { (void)heap; (void)sz; g_heap_frees++; free(p); }

static vm_map_t kernel_map = (vm_map_t)0x1234;
static kma_flags_t g_last_kma;
static vm_offset_t g_last_va_mask, g_last_free_va;
static vm_size_t g_last_free_sz;
static ppnum_t g_last_max_pnum, g_last_pnum_mask;

static kern_return_t kmem_alloc(vm_map_t map, vm_offset_t *addrp, vm_size_t size, kma_flags_t fl, vm_tag_t tag) {
	(void)map; (void)size; (void)tag;
	g_last_kma = fl;
	*addrp = 0xFFFFFE0010000000ULL;
	return KERN_SUCCESS;
}
static void kmem_free(vm_map_t map, vm_offset_t addr, vm_size_t size) {
	(void)map;
	g_last_free_va = addr;
	g_last_free_sz = size;
}
static kern_return_t kmem_alloc_contig(vm_map_t map, vm_offset_t *addrp, vm_size_t size,
    vm_offset_t mask, ppnum_t max_pnum, ppnum_t pnum_mask, kma_flags_t fl, vm_tag_t tag) {
	(void)map; (void)size; (void)tag;
	g_last_va_mask = mask;
	g_last_max_pnum = max_pnum;
	g_last_pnum_mask = pnum_mask;
	g_last_kma = fl;
	*addrp = 0xFFFFFE0020000000ULL;
	return KERN_SUCCESS;
}

static struct processor g_procs[8] = { {0},{1},{2},{3},{4},{5},{6},{7} };
static processor_t g_bound_proc = (processor_t)0xdead;
static int ml_get_max_cpu_number(void) { return 7; }
static processor_t cpu_to_processor(int cpu) { return (cpu >= 0 && cpu <= 7 && cpu != 5) ? &g_procs[cpu] : PROCESSOR_NULL; }
static processor_t thread_bind(processor_t p) { processor_t old = g_bound_proc; g_bound_proc = p; return old; }

static int g_xcall_count, g_xcall_self;
static unsigned int cpu_broadcast_xcall_simple(boolean_t self, nami_xcall_fn_t fn, void *arg) {
	g_xcall_self = self;
	g_xcall_count++;
	fn(arg);
	return self ? 8u : 7u;
}
static vfs_context_t vfs_context_kernel(void) { return (vfs_context_t)0xCAFEBABEULL; }

static int g_sysctl_regs, g_sysctl_unregs;
static void sysctl_register_oid(struct sysctl_oid *oid) { (void)oid; g_sysctl_regs++; }
static void sysctl_unregister_oid(struct sysctl_oid *oid) { (void)oid; g_sysctl_unregs++; }

@DEFINES@
@FUNCS@

static void my_xcall(void *arg) { (*(int *)arg) += 10; }

int main(void) {
	/* 1. kmem_alloc / kmem_free */
	vm_offset_t va = 0;
	printf("kmem_null=%d\n", nami_kpi_kmem_alloc(NULL, 4096, 0));
	printf("kmem_zero_sz=%d\n", nami_kpi_kmem_alloc(&va, 0, 0));
	printf("kmem_ok=%d flags=%#x va=%#lx\n",
	    nami_kpi_kmem_alloc(&va, 0x4000, NAMI_KMEM_ZERO | NAMI_KMEM_DATA | NAMI_KMEM_NOPAGEWAIT),
	    g_last_kma, (unsigned long)va);
	nami_kpi_kmem_free(va + 0x123, 0x4000);
	printf("kmem_free=%#lx:%#lx\n", (unsigned long)g_last_free_va, (unsigned long)g_last_free_sz);

	/* 2. alloc_contig (64 KiB align + 32-bit cap) */
	printf("contig_bad=%d\n", nami_kpi_alloc_contig(NULL, 0x10000, 0, 0, 0));
	printf("contig_ok=%d vamask=%#lx pmask=%u maxp=%#x kma=%#x\n",
	    nami_kpi_alloc_contig(&va, 0x10000, 0xFFFF, 0, NAMI_CONTIG_ZERO | NAMI_CONTIG_DATA | NAMI_CONTIG_32BIT),
	    (unsigned long)g_last_va_mask, g_last_pnum_mask, g_last_max_pnum, g_last_kma);

	/* 3. thread_bind_cpu */
	printf("bind_oob=%d\n", nami_kpi_thread_bind_cpu(99));
	printf("bind_offline=%d\n", nami_kpi_thread_bind_cpu(5));
	printf("bind_ok=%d cpu=%d\n", nami_kpi_thread_bind_cpu(3), g_bound_proc ? g_bound_proc->cpu_id : -1);
	printf("unbind_ok=%d null=%d\n", nami_kpi_thread_bind_cpu(-1), g_bound_proc == PROCESSOR_NULL);

	/* 4. cpu_xcall */
	int acc = 5;
	printf("xcall_null=%u\n", nami_kpi_cpu_xcall(true, NULL, NULL));
	printf("xcall_ok=%u acc=%d self=%d\n", nami_kpi_cpu_xcall(true, my_xcall, &acc), acc, g_xcall_self);

	/* 5. vfs_context_kernel */
	printf("vfs_ctx=%#lx\n", (unsigned long)(uintptr_t)nami_kpi_vfs_context_kernel());

	/* 6. heap alloc/free */
	void *p1 = nami_kpi_alloc(64);
	void *p2 = nami_kpi_alloc_nowait(32);
	printf("heap_zero=%d allocs=%d nowait=%d\n",
	    nami_kpi_alloc(0) == NULL, g_heap_allocs, (g_last_heap_flags & Z_NOWAIT) != 0);
	nami_kpi_free(p1, 64);
	nami_kpi_free(p2, 32);
	nami_kpi_free(NULL, 64);
	printf("heap_frees=%d\n", g_heap_frees);

	/* 7. dynamic sysctl */
	int iv = 0; unsigned uv = 0; int64_t qv = 0; char sv[16] = "";
	printf("sc_bad_sub=%d\n", nami_kpi_sysctl_add_int("nope", "x", NAMI_SYSCTL_RD, &iv, "d") == NULL);
	nami_sysctl_oid_t o1 = nami_kpi_sysctl_add_int("power", "a", NAMI_SYSCTL_RW, &iv, "d1");
	nami_sysctl_oid_t o2 = nami_kpi_sysctl_add_uint("cam", "b", NAMI_SYSCTL_RD, &uv, "d2");
	nami_sysctl_oid_t o3 = nami_kpi_sysctl_add_quad("gpu", "c", NAMI_SYSCTL_RD, &qv, "d3");
	nami_sysctl_oid_t o4 = nami_kpi_sysctl_add_string("board", "d", NAMI_SYSCTL_RD, sv, sizeof(sv), "d4");
	nami_sysctl_oid_t o5 = nami_kpi_sysctl_add_proc("input", "e", NAMI_SYSCTL_RW | NAMI_SYSCTL_ANYBODY, "I", NULL, 7, custom_proc, "d5");
	printf("sc_regs=%d o1_parent=%d o5_arg2=%d o5_any=%d\n",
	    g_sysctl_regs, o1->oid_parent->id, o5->oid_arg2, (o5->oid_kind & CTLFLAG_ANYBODY) != 0);
	nami_kpi_sysctl_remove(o1);
	nami_kpi_sysctl_remove(o2);
	nami_kpi_sysctl_remove(o3);
	nami_kpi_sysctl_remove(o4);
	nami_kpi_sysctl_remove(o5);
	nami_kpi_sysctl_remove(NULL);
	printf("sc_unregs=%d\n", g_sysctl_unregs);
	return 0;
}
"""

PANIC_ATTR_HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nami_kext.h"

struct nami_kext_state {
	struct nami_kext_entry entry;
	bool accepted;
};
static struct nami_kext_state g_kexts[NAMI_KEXT_MAX_BUNDLED];
static uint32_t g_kext_total;

@FUNCS@

int main(void) {
	g_kext_total = 2;
	strncpy(g_kexts[0].entry.name, "NamiPMICQcom", NAMI_KEXT_NAME_MAX - 1);
	g_kexts[0].entry.text_rx       = (struct nami_kext_range){ 0xFFFFFE0009000000ULL, 0x8000ULL };
	g_kexts[0].entry.data_const_ro = (struct nami_kext_range){ 0xFFFFFE0009008000ULL, 0x4000ULL };
	g_kexts[0].entry.data_rw       = (struct nami_kext_range){ 0xFFFFFE000900C000ULL, 0x4000ULL };
	g_kexts[0].accepted = true;

	strncpy(g_kexts[1].entry.name, "QcomSoC", NAMI_KEXT_NAME_MAX - 1);
	g_kexts[1].entry.text_rx       = (struct nami_kext_range){ 0xFFFFFE000A000000ULL, 0x40000ULL };
	g_kexts[1].accepted = true;

	char buf[80];
	bool ok;

	/* Text hit */
	ok = nami_kext_panic_format_addr(0xFFFFFE0009001234ULL, buf, sizeof(buf));
	printf("text=%d:%s owner=%s\n", ok, buf, nami_kext_owner_of_addr((const void *)0xFFFFFE0009001234ULL));

	/* Boundary start & end-1 & end (exclusive) */
	ok = nami_kext_panic_format_addr(0xFFFFFE0009000000ULL, buf, sizeof(buf));
	printf("start=%d:%s\n", ok, buf);
	ok = nami_kext_panic_format_addr(0xFFFFFE0009007FFFULL, buf, sizeof(buf));
	printf("end1=%d:%s\n", ok, buf);

	/* RO and RW segments */
	ok = nami_kext_panic_format_addr(0xFFFFFE0009008040ULL, buf, sizeof(buf));
	printf("ro=%d:%s\n", ok, buf);
	ok = nami_kext_panic_format_addr(0xFFFFFE000900C100ULL, buf, sizeof(buf));
	printf("rw=%d:%s\n", ok, buf);

	/* Second kext */
	ok = nami_kext_panic_format_addr(0xFFFFFE000A03ABC0ULL, buf, sizeof(buf));
	printf("second=%d:%s\n", ok, buf);

	/* Base kernel (outside all kexts) */
	ok = nami_kext_panic_format_addr(0xFFFFFE0007004000ULL, buf, sizeof(buf));
	printf("kern=%d:%s owner=%s\n", ok, buf, nami_kext_owner_of_addr((const void *)0xFFFFFE0007004000ULL));

	/* Just past end of data_rw */
	ok = nami_kext_panic_format_addr(0xFFFFFE0009010000ULL, buf, sizeof(buf));
	printf("past=%d owner=%s\n", ok, nami_kext_owner_of_addr((const void *)0xFFFFFE0009010000ULL));

	/* NULL / 0 */
	ok = nami_kext_panic_format_addr(0, buf, sizeof(buf));
	printf("null=%d owner=%s\n", ok, nami_kext_owner_of_addr(NULL));
	return 0;
}
"""


class TestSys69KpiV2AndPanicAttr(unittest.TestCase):
    def test_kpi_abi_remains_v2_and_all_8_periph_kexts_portable(self):
        self.assertEqual(nkl.read_header_kpi_abi_version(REPO), 2)
        self.assertEqual(nkl.META_SIZE, 96)
        reg = bdk.load_kext_registry(REPO)
        periph = {n: kd for n, kd in reg.items() if kd["category"].startswith("periph/")}
        self.assertEqual(len(periph), 12, sorted(periph))
        for name, kd in sorted(periph.items()):
            self.assertEqual(kd["class"], "portable", f"{name} must be portable")
            self.assertEqual(kd["depends"], [], f"{name} must have depends=[]")

    @unittest.skipUnless(CC, "needs a host C compiler")
    def test_kpi_v2_wrapper_logic_on_host(self):
        funcs = "\n".join(
            extract_function(KPI_C, fn)
            for fn in (
                "nami_kpi_thread_bind_cpu",
                "nami_kpi_cpu_xcall",
                "nami_kpi_kmem_alloc",
                "nami_kpi_kmem_free",
                "nami_kpi_alloc_contig",
                "nami_kpi_alloc",
                "nami_kpi_alloc_nowait",
                "nami_kpi_free",
                "nami_kpi_vfs_context_kernel",
                "nami_kpi_sysctl_parent",
                "nami_kpi_sysctl_flags_to_ctl",
                "nami_kpi_sysctl_add_common",
                "nami_kpi_sysctl_add_int",
                "nami_kpi_sysctl_add_uint",
                "nami_kpi_sysctl_add_quad",
                "nami_kpi_sysctl_add_string",
                "nami_kpi_sysctl_add_proc",
                "nami_kpi_sysctl_remove",
            )
        )
        defs = extract_defines(KPI_H, ("NAMI_KMEM_", "NAMI_CONTIG_", "NAMI_SYSCTL_"))
        src = KPI_WRAPPERS_HARNESS.replace("@DEFINES@", defs).replace("@FUNCS@", funcs)
        out = run_host_c(src).splitlines()
        for expected in (
            "kmem_null=4",
            "kmem_zero_sz=4",
            "kmem_ok=0 flags=0x7 va=0xfffffe0010000000",
            "kmem_free=0xfffffe0010000000:0x4000",
            "contig_bad=4",
            "contig_ok=0 vamask=0xffff pmask=3 maxp=0x40000 kma=0x3",
            "bind_oob=4",
            "bind_offline=4",
            "bind_ok=0 cpu=3",
            "unbind_ok=0 null=1",
            "xcall_null=0",
            "xcall_ok=8 acc=15 self=1",
            "vfs_ctx=0xcafebabe",
            "heap_zero=1 allocs=2 nowait=1",
            "heap_frees=2",
            "sc_bad_sub=1",
            "sc_regs=5 o1_parent=4 o5_arg2=7 o5_any=1",
            "sc_unregs=5",
        ):
            self.assertIn(expected, out)

    @unittest.skipUnless(CC, "needs a host C compiler")
    def test_kext_panic_attribution_on_host_and_model_dep_hook(self):
        funcs = "\n".join(
            extract_function(KEXT_C, fn)
            for fn in (
                "nami_kext_addr_info",
                "nami_kext_owner_of_addr",
                "nami_kext_panic_format_addr",
            )
        )
        out = run_host_c(PANIC_ATTR_HARNESS.replace("@FUNCS@", funcs)).splitlines()
        for expected in (
            "text=1:NamiPMICQcom+0x1234 owner=NamiPMICQcom",
            "start=1:NamiPMICQcom+0x0",
            "end1=1:NamiPMICQcom+0x7fff",
            "ro=1:NamiPMICQcom(ro)+0x40",
            "rw=1:NamiPMICQcom(rw)+0x100",
            "second=1:QcomSoC+0x3abc0",
            "kern=0: owner=kernel",
            "past=0 owner=kernel",
            "null=0 owner=unknown",
        ):
            self.assertIn(expected, out)

        md_txt = MODEL_DEP_C.read_text(encoding="utf-8")
        self.assertGreaterEqual(
            md_txt.count("nami_kext_panic_format_addr("),
            4,  # extern decl + backtrace + last_pc_lr + panic_print_symbol_name
        )

    def test_portable_kext_compiles_with_all_new_wrappers_without_from_macros(self):
        try:
            mk.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        code = r"""
#ifdef XNU_KERNEL_PRIVATE
#error portable kext must not define XNU_KERNEL_PRIVATE
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_kpi.h"
#include "nami_pmic.h"
#include "nami_thermal.h"
#include "nami_cpufreq.h"

static int g_val;
static void xcall_cb(void *arg) { (void)arg; }
static int proc_cb(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
	(void)oidp; (void)arg1; (void)arg2;
	int changed = 0;
	return nami_kpi_sysctl_io_number(req, g_val, sizeof(g_val), &g_val, &changed);
}

int test_all_sys69_portable_kpis(void) {
	vm_offset_t va = 0;
	if (nami_kpi_kmem_alloc(&va, 0x4000, NAMI_KMEM_ZERO | NAMI_KMEM_DATA) == 0) {
		nami_kpi_kmem_free(va, 0x4000);
	}
	if (nami_kpi_alloc_contig(&va, 0x10000, 0xFFFF, 0, NAMI_CONTIG_ZERO | NAMI_CONTIG_32BIT) == 0) {
		nami_kpi_kmem_free(va, 0x10000);
	}
	void *p = nami_kpi_alloc(128);
	nami_kpi_free(p, 128);
	void *q = nami_kpi_alloc_nowait(64);
	nami_kpi_free(q, 64);

	nami_kpi_mtx_t m = nami_kpi_mtx_alloc("t");
	nami_kpi_mtx_lock(m);
	(void)nami_kpi_mtx_trylock(m);
	nami_kpi_mtx_unlock(m);
	nami_kpi_mtx_free(m);

	nami_kpi_rw_t rw = nami_kpi_rw_alloc("t");
	nami_kpi_rw_lock_shared(rw);
	nami_kpi_rw_unlock_shared(rw);
	nami_kpi_rw_lock_exclusive(rw);
	nami_kpi_rw_unlock_exclusive(rw);
	nami_kpi_rw_free(rw);

	nami_kpi_spin_t sp = nami_kpi_spin_alloc("t");
	nami_kpi_spin_lock(sp);
	(void)nami_kpi_spin_trylock(sp);
	nami_kpi_spin_unlock(sp);
	nami_kpi_spin_free(sp);

	(void)nami_kpi_thread_bind_cpu(0);
	(void)nami_kpi_thread_bind_cpu(-1);
	(void)nami_kpi_cpu_xcall(true, xcall_cb, NULL);
	(void)nami_kpi_vfs_context_kernel();
	nami_kpi_sleep_leeway_ms(10, 5);

	nami_sysctl_oid_t o1 = nami_kpi_sysctl_add_int("debug", "sys69_i", NAMI_SYSCTL_RW, &g_val, "test");
	nami_sysctl_oid_t o2 = nami_kpi_sysctl_add_proc("debug", "sys69_p", NAMI_SYSCTL_RD, "I", NULL, 0, proc_cb, "test");
	nami_kpi_sysctl_remove(o1);
	nami_kpi_sysctl_remove(o2);

	(void)nami_pmic_write_enabled();
	(void)nami_thermal_torch_dc();
	(void)nami_cpufreq_bcl_cap(0, 0);
	return (int)nami_kpi_abi_version();
}
"""
        with tempfile.TemporaryDirectory(prefix="sys69-port-") as td:
            src = Path(td) / "sys69_port.c"
            out = Path(td) / "Sys69Port.kext"
            src.write_text(code, encoding="utf-8")
            mk.compile_kext(
                [src],
                out,
                bundle_meta=("Sys69Port", "2.0.0"),
                kext_class="portable",
                check_kpi=True,
            )
            meta = nkl.read_kext_meta(out)
            self.assertEqual(meta["class"], "portable")
            self.assertEqual(meta["kpi_abi_version"], 2)
            # Zero FROM_MACROS private symbols pulled!
            self.assertEqual(set(meta["undef_symbols"]) & (nkl.FROM_MACROS - nkl.PORTABLE_RUNTIME_HELPERS), set())
            # Key new wrappers appear in undef_symbols and pass portable allowlist
            allow = nkl.load_kpi_allowlist(portable=True)
            for sym in (
                "_nami_kpi_kmem_alloc",
                "_nami_kpi_kmem_free",
                "_nami_kpi_alloc_contig",
                "_nami_kpi_thread_bind_cpu",
                "_nami_kpi_cpu_xcall",
                "_nami_kpi_vfs_context_kernel",
                "_nami_kpi_alloc",
                "_nami_kpi_mtx_alloc",
                "_nami_kpi_sysctl_add_int",
                "_nami_kpi_sysctl_add_proc",
                "_nami_kpi_sysctl_remove",
                "_nami_thermal_torch_dc",
            ):
                self.assertIn(sym, meta["undef_symbols"])
                self.assertTrue(allow(sym), f"{sym} missing from portable allowlist")


if __name__ == "__main__":
    unittest.main()
