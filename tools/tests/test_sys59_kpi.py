#!/usr/bin/env python3
"""SYS-59: the unmap, cache-op and IRQ detach KPIs do what nami_kpi.h says.

Compiles the real code on the host: io_map() (osfmk/arm/io_map.c), nami_kpi_io_unmap() and
nami_kpi_dcache_op() (core/nami_kpi.c) cut out of the sources against recording stubs, and the
whole of nami_gic_spi.c (with nami_irq_sync.h) against stub XNU headers, a fake distributor and
threads standing in for CPUs.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SRC = REPO / "xnu" / "src"
KPI_C = SRC / "bsd" / "dev" / "nami" / "core" / "nami_kpi.c"
KPI_H = SRC / "bsd" / "dev" / "nami" / "core" / "nami_kpi.h"
IO_MAP_C = SRC / "osfmk" / "arm" / "io_map.c"
PLAT = SRC / "osfmk" / "platform" / "nami"
GIC_H = SRC / "osfmk" / "arm64" / "nami_gic_spi.h"
CC = shutil.which("clang") or shutil.which("gcc")


def function(path: Path, name: str) -> str:
    """The definition of `name`, from its return type to the closing brace in column 0."""
    text = path.read_text()
    m = re.search(rf"^{re.escape(name)}\([^;]*?\)\n\{{\n.*?^\}}\n", text, re.M | re.S)
    assert m, f"{name} not found in {path.name}"
    head = text[:m.start()].rstrip("\n").rsplit("\n", 1)[-1]
    return head + "\n" + m.group(0)


def defines(path: Path, prefix: str) -> str:
    return "".join(l + "\n" for l in path.read_text().splitlines()
                   if l.startswith(f"#define {prefix}"))


def run(source: str, extra: dict[str, str] | None = None, flags: tuple[str, ...] = ()) -> str:
    with tempfile.TemporaryDirectory() as d:
        root = Path(d)
        for name, text in (extra or {}).items():
            p = root / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text)
        (root / "main.c").write_text(source)
        subprocess.run([CC, "-std=gnu11", "-O2", "-Wall", "-Werror", "-Wno-unused-function",
                        "-pthread", "-I", str(root), *flags, str(root / "main.c"), "-o", str(root / "t")],
                       check=True, capture_output=False)
        return subprocess.run([str(root / "t")], check=True, capture_output=True,
                              text=True, timeout=120).stdout


MAP_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef uintptr_t vm_offset_t;
typedef uintptr_t vm_map_offset_t;
typedef uintptr_t vm_size_t;
typedef int vm_prot_t;
typedef int kma_flags_t;
#define PAGE_SIZE ((vm_offset_t)0x4000)
#define PAGE_MASK (PAGE_SIZE - 1)
#define trunc_page(x) ((vm_offset_t)(x) & ~PAGE_MASK)
#define round_page(x) trunc_page((vm_offset_t)(x) + PAGE_MASK)
#define STARTUP_SUB_KMEM 1
static int startup_phase = 2;
static vm_offset_t virtual_space_start;
#define VM_WIMG_WCOMB 1
#define VM_WIMG_IO 2
#define PMAP_MAP_BD_WCOMB 0
#define KMA_NOFAIL 1
#define KMA_PAGEABLE 2
#define KMA_IO 4
#define KMA_PERMANENT 8
#define VM_KERN_MEMORY_IOKIT 0
#define KASAN 0
#define assert(x) ((void)0)
static int kernel_map;
static vm_offset_t got_va, got_len, map_pa, map_len, freed_va, freed_len;
static void kmem_alloc(int m, vm_offset_t *a, vm_size_t n, int f, int t)
{ (void)m; (void)f; (void)t; *a = got_va = 0xfffffff000400000ull; got_len = n; }
static void pmap_map(vm_offset_t v, vm_offset_t s, vm_offset_t e, int p, int f)
{ (void)v; (void)p; (void)f; map_pa = s; map_len = e - s; }
static void pmap_map_bd(vm_offset_t v, vm_offset_t s, vm_offset_t e, int p) { pmap_map(v, s, e, p, 0); }
static void pmap_map_bd_with_options(vm_offset_t v, vm_offset_t s, vm_offset_t e, int p, int f) { pmap_map(v, s, e, p, f); }
static void ml_io_unmap(vm_offset_t a, vm_size_t n) { freed_va = a; freed_len = n; }
@IO_MAP@
@IO_UNMAP@
int main(void)
{
	static const vm_offset_t offs[] = { 0, 0x4, 0x1000, 0x2000, 0x3000, 0x3800, 0x3ffc };
	static const vm_size_t sizes[] = { 1, 4, 0x800, 0x1000, 0x1001, 0x3fff, 0x4000, 0x4001, 0x10000 };
	int n = 0, bad = 0;
	for (unsigned i = 0; i < sizeof(offs) / sizeof(offs[0]); i++) {
		for (unsigned j = 0; j < sizeof(sizes) / sizeof(sizes[0]); j++) {
			vm_offset_t va = io_map(0x15000000ull + offs[i], sizes[j], VM_WIMG_IO, 3, true);
			freed_va = freed_len = 0;
			nami_kpi_io_unmap(va, sizes[j]);
			n++;
			bad += va != got_va + offs[i] || freed_va != got_va || freed_len != got_len || map_len != got_len;
		}
	}
	/* A 4 KiB block that crosses a 16 KiB page boundary takes two pages. */
	vm_offset_t va = io_map(0x15003800ull, 0x1000, VM_WIMG_IO, 3, true);
	nami_kpi_io_unmap(va, 0x1000);
	printf("cases=%d bad=%d cross=%#lx\n", n, bad, (unsigned long)freed_len);
	freed_va = freed_len = 0;
	nami_kpi_io_unmap(0, 0x1000);
	nami_kpi_io_unmap(va, 0);
	printf("noop=%d\n", freed_va == 0 && freed_len == 0);
	return 0;
}
"""

DCACHE_HARNESS = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
typedef uintptr_t vm_offset_t;
typedef uint64_t addr64_t;
typedef int boolean_t;
#define TRUE 1
#define PAGE_SIZE 0x4000u
#define PAGE_MASK 0x3fffu
#define DMB_OSH 0x3
#define DMB_ISH 0xb
#define phystokv(pa) ((pa) + 0x1000000000ull)
static void dmb(int k) { printf("dmb:%s ", k == DMB_OSH ? "osh" : "other"); }
#define OP(name) static void name(vm_offset_t a, size_t n) { (void)a; (void)n; printf(#name " "); }
OP(InvalidatePoU_IcacheRegion)
OP(CleanPoU_DcacheRegion)
OP(CleanPoC_DcacheRegion_Force)
OP(CleanPoC_DcacheRegion)
OP(FlushPoC_DcacheRegion)
static void clean_dcache64(addr64_t a, unsigned n, boolean_t p) { (void)a; (void)n; (void)p; printf("clean64 "); }
static void flush_dcache64(addr64_t a, unsigned n, boolean_t p) { (void)a; (void)n; (void)p; printf("flush64 "); }
@DEFINES@
@DCACHE@
static void go(const char *label, uint32_t flags, size_t len)
{
	printf("%s: ", label);
	nami_kpi_dcache_op(0x10000, len, flags);
	printf("\n");
}
int main(void)
{
	go("clean_coh", NAMI_DCACHE_CLEAN | NAMI_DCACHE_DMA_COHERENT, 64);
	go("flush_coh", NAMI_DCACHE_FLUSH | NAMI_DCACHE_DMA_COHERENT, 64);
	go("inv_coh", NAMI_DCACHE_INVALIDATE | NAMI_DCACHE_DMA_COHERENT, 64);
	go("icache_coh", NAMI_DCACHE_ICACHE_INV | NAMI_DCACHE_DMA_COHERENT, 64);
	go("icache_coh_phys", NAMI_DCACHE_ICACHE_INV | NAMI_DCACHE_DMA_COHERENT | NAMI_DCACHE_PHYS, 0x5000);
	go("icache", NAMI_DCACHE_ICACHE_INV, 64);
	go("clean", NAMI_DCACHE_CLEAN, 64);
	go("empty_coh", NAMI_DCACHE_DMA_COHERENT, 0);
	return 0;
}
"""

# Stub XNU headers for nami_gic_spi.c. Threads are CPUs; "interrupt context" is per thread.
STUB = r"""
#pragma once
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
typedef uintptr_t vm_offset_t;
typedef const void *DTEntry;
#define kSuccess 0
#define SecureDTGetProperty(e, n, p, s) ((void)(e), (void)(p), (void)(s), 1)
#define SECURITY_READ_ONLY_LATE(t) t
#define MAX_CPUS 16
#define TRUE 1
#define FALSE 0
#define NSEC_PER_MSEC 1000000ull
#define GICD_CTLR 0x0
#define GICD_CTLR_RWP (1u << 31)
#define GICD_CTLR_ARE_NS (1u << 4)
#define GICD_CTLR_ENABLEGRP1A 2u
#define GICD_CTLR_ENABLEGRP1 1u
#define GICR_WAKER 0x14
#define GICR_WAKER_CHILDRENASLEEP 4u
#define GICR_WAKER_PROCESSORSLEEP 2u
#define GICR_IGROUPR0 0x80
#define GICR_ISENABLER0 0x100
#define GICR_IPRIORITYR0 0x400
#define ICC_SRE_SRE 1u
#define ICC_CTLR_EOIMODE 2u
#define SWEET_IPI_SGI 1
#define os_atomic_load(p, m) atomic_load(p)
#define os_atomic_store(p, v, m) atomic_store(p, v)
#define os_atomic_cmpxchg(p, o, n, m) ({ uint32_t old_ = (o); atomic_compare_exchange_strong(p, &old_, n); })
#define __builtin_arm_yield() sched_yield()
#define __builtin_arm_dmb(x) __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define __builtin_arm_dsb(x) __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define __builtin_arm_isb(x) ((void)0)
#define __builtin_arm_rsr64(r) 0ull
#define __builtin_arm_wsr64(r, v) ((void)(v))
#define kprintf(...) ((void)0)
#define panic(...) __builtin_trap()
static __thread int stub_cpu, stub_irq_context;
#define cpu_number() stub_cpu
#define ml_at_interrupt_context() stub_irq_context
static inline int ml_set_interrupts_enabled(int e) { (void)e; return 1; }
static inline uint64_t mach_absolute_time(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
#define nanoseconds_to_absolutetime(ns, out) (*(out) = (ns))
"""

GIC_HARNESS = r"""
#define ARM64_BOARD_CONFIG_NAMI 1
#define HAS_GIC_V3 1
#include "stub.h"
#include <assert.h>
#include <string.h>
#include <unistd.h>
static uint8_t gicd[0x10000];
vm_offset_t sweet_gic_gicd_base(void) { return (vm_offset_t)gicd; }
vm_offset_t sweet_gic_pe_base(void) { return 0; }
#include "@GIC_C@"

#define ID 100u
#define OTHER 101u
static int entered, release, done, result, self_rc = 1;
static uint64_t self_ns;

struct cpu_arg { int cpu; uint32_t intid; };
static void *dispatch_thread(void *p)
{
	struct cpu_arg *a = p;
	stub_cpu = a->cpu;
	stub_irq_context = 1;
	result = sweet_spi_dispatch(a->intid);
	return NULL;
}
static void blocking(void *arg)
{
	(void)arg;
	__atomic_store_n(&entered, 1, __ATOMIC_SEQ_CST);
	while (!__atomic_load_n(&release, __ATOMIC_SEQ_CST)) {
		sched_yield();
	}
	__atomic_store_n(&done, 1, __ATOMIC_SEQ_CST);
}
static void self_detach(void *arg)
{
	(void)arg;
	uint64_t t = mach_absolute_time();
	self_rc = nami_gic_irq_detach(ID);
	self_ns = mach_absolute_time() - t;
}
static void *releaser(void *p)
{
	(void)p;
	usleep(3000);
	__atomic_store_n(&release, 1, __ATOMIC_SEQ_CST);
	return NULL;
}
static pthread_t start_blocked(struct cpu_arg *a)
{
	pthread_t t;
	entered = release = done = 0;
	pthread_create(&t, NULL, dispatch_thread, a);
	while (!__atomic_load_n(&entered, __ATOMIC_SEQ_CST)) {
		sched_yield();
	}
	return t;
}

/* Stress: two handler/argument pairs, never mixed, and no argument used after detach returned. */
struct obj { int owner; int live; };
static struct obj objs[2] = { { 0, 0 }, { 1, 0 } };
static int stop, mixed, stale;
static long calls;
static void use(void *arg, int owner)
{
	struct obj *o = arg;
	mixed += o->owner != owner;
	for (int i = 0; i < 20; i++) {
		if (!__atomic_load_n(&o->live, __ATOMIC_RELAXED)) {
			__atomic_add_fetch(&stale, 1, __ATOMIC_RELAXED);
			break;
		}
	}
	__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);
}
static void h0(void *arg) { use(arg, 0); }
static void h1(void *arg) { use(arg, 1); }
static void *hammer(void *p)
{
	stub_cpu = (int)(intptr_t)p;
	stub_irq_context = 1;
	while (!__atomic_load_n(&stop, __ATOMIC_RELAXED)) {
		sweet_spi_dispatch(ID);
	}
	return NULL;
}

int main(void)
{
	struct cpu_arg a = { 3, ID };
	pthread_t t, r;
	int rc;

	/* Errors are negative. */
	printf("einval=%d,%d,%d\n", nami_gic_irq_attach(27, 0, blocking, NULL),
	    nami_gic_irq_attach(ID, 0, NULL, NULL), nami_gic_irq_detach(5));
	printf("ppi=%d unattached=%d\n", sweet_spi_dispatch(27), sweet_spi_dispatch(ID));

	/* Detach waits for the handler on another CPU. */
	assert(nami_gic_irq_attach(ID, 0, blocking, NULL) == 0);
	t = start_blocked(&a);
	pthread_create(&r, NULL, releaser, NULL);
	rc = nami_gic_irq_detach(ID);
	printf("wait=%d done=%d\n", rc, __atomic_load_n(&done, __ATOMIC_SEQ_CST));
	pthread_join(t, NULL);
	pthread_join(r, NULL);
	printf("after=%d\n", sweet_spi_dispatch(ID));

	/* A handler that never returns: detach gives up; calling again waits again. */
	assert(nami_gic_irq_attach(ID, 0, blocking, NULL) == 0);
	t = start_blocked(&a);
	uint64_t before = mach_absolute_time();
	rc = nami_gic_irq_detach(ID);
	printf("stuck=%d waited=%d\n", rc, mach_absolute_time() - before >= 20 * NSEC_PER_MSEC);
	printf("again=%d\n", nami_gic_irq_detach(ID));
	/* Another INTID's detach, and one from interrupt context, do not wait for it. */
	printf("unrelated=%d\n", nami_gic_irq_detach(OTHER));
	stub_irq_context = 1;
	printf("other_context=%d\n", nami_gic_irq_detach(ID));
	stub_irq_context = 0;
	__atomic_store_n(&release, 1, __ATOMIC_SEQ_CST);
	pthread_join(t, NULL);
	printf("settled=%d\n", nami_gic_irq_detach(ID));

	/* Detach from the handler itself returns at once. */
	assert(nami_gic_irq_attach(ID, 0, self_detach, NULL) == 0);
	pthread_create(&t, NULL, dispatch_thread, &a);
	pthread_join(t, NULL);
	printf("self=%d quick=%d handled=%d after=%d\n", self_rc, self_ns < 10 * NSEC_PER_MSEC, result,
	    sweet_spi_dispatch(ID));

	/* ESPI/LPI: an LPI dispatcher is marked too, so synchronize sees it. */
	nami_gic_irq_set_mask(ID, true);

	pthread_t cpus[3];
	for (int i = 0; i < 3; i++) {
		pthread_create(&cpus[i], NULL, hammer, (void *)(intptr_t)(i + 1));
	}
	int rounds = 0, failed = 0;
	uint64_t end = mach_absolute_time() + 1500 * NSEC_PER_MSEC;
	while (mach_absolute_time() < end) {
		int k = rounds++ & 1;
		__atomic_store_n(&objs[k].live, 1, __ATOMIC_SEQ_CST);
		assert(nami_gic_irq_attach(ID, 0, k ? h1 : h0, &objs[k]) == 0);
		/* Attaching over an attached handler must not mix the pair either. */
		__atomic_store_n(&objs[!k].live, 1, __ATOMIC_SEQ_CST);
		assert(nami_gic_irq_attach(ID, 0, k ? h0 : h1, &objs[!k]) == 0);
		long seen = __atomic_load_n(&calls, __ATOMIC_RELAXED);
		for (int spin = 0; spin < 100 && __atomic_load_n(&calls, __ATOMIC_RELAXED) == seen; spin++) {
			sched_yield();
		}
		failed += nami_gic_irq_detach(ID) != 0;
		__atomic_store_n(&objs[0].live, 0, __ATOMIC_SEQ_CST); /* "freed" */
		__atomic_store_n(&objs[1].live, 0, __ATOMIC_SEQ_CST);
	}
	__atomic_store_n(&stop, 1, __ATOMIC_SEQ_CST);
	for (int i = 0; i < 3; i++) {
		pthread_join(cpus[i], NULL);
	}
	printf("mixed=%d stale=%d failed=%d busy=%d\n", mixed, stale, failed, calls > 1000 && rounds > 100);
	return 0;
}
"""


@unittest.skipUnless(CC, "needs a C compiler")
class TestUnmap(unittest.TestCase):
    def test_unmap_releases_exactly_what_io_map_allocated(self) -> None:
        src = MAP_HARNESS.replace("@IO_MAP@", function(IO_MAP_C, "io_map")) \
            .replace("@IO_UNMAP@", function(KPI_C, "nami_kpi_io_unmap"))
        out = run(src)
        self.assertIn("cases=63 bad=0 cross=0x8000", out)
        self.assertIn("noop=1", out)

    def test_no_driver_unmaps_a_permanent_mapping(self) -> None:
        """nami_sound.c probed a bank through ml_io_map() (permanent) and then unmapped it."""
        text = (SRC / "bsd" / "dev" / "nami" / "qcom" / "nami_sound.c").read_text()
        calls = list(re.finditer(r"nami_kpi_io_unmap\((\w+)", text))
        self.assertTrue(calls)
        for m in calls:
            last = re.findall(rf"\b{m.group(1)} = (\w+)\(", text[:m.start()])[-1]
            self.assertEqual(last, "nami_kpi_io_map", m.group(1))


@unittest.skipUnless(CC, "needs a C compiler")
class TestDcache(unittest.TestCase):
    def test_coherent_flag(self) -> None:
        body = function(KPI_C, "nami_kpi_dcache_op").replace("__builtin_arm_dmb", "dmb")
        src = DCACHE_HARNESS.replace("@DEFINES@", defines(KPI_H, "NAMI_DCACHE_") + defines(KPI_C, "NAMI_DCACHE_")) \
            .replace("@DCACHE@", body)
        got = dict(l.split(": ", 1) for l in run(src).splitlines())
        got = {k: v.split() for k, v in got.items()}
        for k in ("clean_coh", "flush_coh", "inv_coh"):
            self.assertEqual(got[k], ["dmb:osh"], k)
        self.assertEqual(got["icache_coh"], ["dmb:osh", "InvalidatePoU_IcacheRegion"])
        # physical: one call per page of the 0x5000 bytes
        self.assertEqual(got["icache_coh_phys"], ["dmb:osh"] + ["InvalidatePoU_IcacheRegion"] * 2)
        self.assertEqual(got["icache"], ["InvalidatePoU_IcacheRegion"])
        self.assertEqual(got["clean"], ["CleanPoC_DcacheRegion"])
        self.assertEqual(got.get("empty_coh", []), [])


@unittest.skipUnless(CC, "needs a C compiler")
class TestIrqDetach(unittest.TestCase):
    def test_real_gic_driver(self) -> None:
        stubs = {"stub.h": STUB}
        for name in ("libkern/section_keywords.h", "arm/cpu_data_internal.h", "arm64/proc_reg.h",
                     "kern/clock.h", "kern/cpu_number.h", "kern/debug.h", "machine/atomic.h",
                     "machine/machine_routines.h", "pexpert/pexpert.h", "pexpert/device_tree.h",
                     "pexpert/arm64/board_config.h", "mach/vm_types.h"):
            stubs[name] = '#include "stub.h"\n'
        stubs["arm64/nami_gic_spi.h"] = GIC_H.read_text()
        out = run(GIC_HARNESS.replace("@GIC_C@", str(PLAT / "nami_gic_spi.c")), stubs)
        for line in ("einval=-22,-22,-22", "ppi=0 unattached=0", "wait=0 done=1", "after=0",
                     "stuck=-60 waited=1", "again=-60", "unrelated=0", "other_context=0", "settled=0",
                     "self=0 quick=1 handled=1 after=0", "mixed=0 stale=0 failed=0 busy=1"):
            self.assertIn(line, out.splitlines())


if __name__ == "__main__":
    unittest.main()
