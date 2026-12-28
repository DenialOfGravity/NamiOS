#!/usr/bin/env python3
"""SYS-62: the display's scanout slots live in the GPU driver's pool, and either driver may start first.

Compiles the real registration and waiter code (core/nami_gpu.c) with the real reservation code
(NamiSurface.cpp), cut out of the sources, against a stub pool. Before the fix a reservation that ran first
took "no GPU driver yet" for "out of memory", and that boot had one scanout slot of seven for good.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
NAMI = REPO / "xnu" / "src" / "bsd" / "dev" / "nami"
SURFACE = REPO / "xnu" / "src" / "iokit" / "Kernel" / "arm" / "nami" / "NamiSurface.cpp"


def function(path: Path, name: str) -> str:
    """The definition of `name`, from its return type to the closing brace in column 0."""
    text = path.read_text()
    m = re.search(rf"^{re.escape(name)}\([^;]*?\)\n\{{\n.*?^\}}\n", text, re.M | re.S)
    assert m, f"{name} not found in {path.name}"
    return text[:m.start()].rstrip("\n").rsplit("\n", 1)[-1] + "\n" + m.group(0)


HARNESS = r"""
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* core */
struct nami_gpu_surface_ops { int (*pool_alloc)(uint64_t, uint64_t *); };
static const struct nami_gpu_surface_ops *nami_gpu_surf_ops_ptr;
#define NAMI_ABI_ADOPT(n, o, v) (o)
typedef pthread_mutex_t lck_mtx_t;
static void lck_mtx_lock(lck_mtx_t *l) { pthread_mutex_lock(l); }
static void lck_mtx_unlock(lck_mtx_t *l) { pthread_mutex_unlock(l); }
static lck_mtx_t nami_gpu_pool_lck = PTHREAD_MUTEX_INITIALIZER;
#define NAMI_GPU_POOL_WAITERS 4
struct nami_gpu_pool_waiter { void (*fn)(void *); void *ctx; };
static struct nami_gpu_pool_waiter nami_gpu_pool_waiters[NAMI_GPU_POOL_WAITERS];

static int nami_gpu_pool_alloc(uint64_t bytes, uint64_t *pa)
{
	const struct nami_gpu_surface_ops *ops = __atomic_load_n(&nami_gpu_surf_ops_ptr, __ATOMIC_ACQUIRE);
	if (ops == NULL) { *pa = 0; return ENODEV; }
	return ops->pool_alloc(bytes, pa);
}
@CORE@

/* the surface driver's surroundings */
#define __unused __attribute__((unused))
#define __asm__(...)
#define IOLog(...) do { printf(__VA_ARGS__); } while (0)
typedef pthread_mutex_t IOLock;
static IOLock the_lock = PTHREAD_MUTEX_INITIALIZER;
static int sweet_scan_lock_ready(void);
#define IOLockLock(l) pthread_mutex_lock(l)
#define IOLockUnlock(l) pthread_mutex_unlock(l)
static int zeroed;
struct IOMemoryMap {
	uintptr_t getVirtualAddress() { static char b[1]; return (uintptr_t)b; }
	void release() { delete this; }
};
#define bzero(p, n) (zeroed++)
struct IOMemoryDescriptor {
	static IOMemoryDescriptor *withPhysicalAddress(uint64_t, uint64_t, int) { return new IOMemoryDescriptor; }
	IOMemoryMap *map(int) { return new IOMemoryMap; }
};
#define kIODirectionInOut 0
#define kIOMapWriteCombineCache 0
struct nami_display_caps { uint64_t scanout_max_pa, scanout_carve_pa; };
static bool nami_display_caps_get(struct nami_display_caps *c) { c->scanout_max_pa = 1ULL << 32; c->scanout_carve_pa = 0x80000000ULL; return true; }
static bool nami_board_prop_u64(const char *, uint64_t *) { return false; }
static uint64_t sweet_surface_scan_len() { return 0xc00000; }
static uint32_t sweet_surface_scan_mode() { return 2; }
static uint32_t sweet_surface_ubwc_boot() { return 0; }
static bool nami_display_has_mod_ops() { return false; }
static uint32_t nami_display_mod_ops_modifier() { return 0; }
static uint32_t nami_display_supported_mods() { return 0; }
static uint32_t nami_display_enabled_mods() { return 0; }
static int nami_display_mod_set(uint32_t, bool) { return 0; }
static int sweet_ubwc_disp;
static void PE_parse_boot_argn(const char *, void *, int) {}
#define SWEET_SCAN_SLOTS 7u
static struct { IOMemoryDescriptor *md; uint64_t pa; void *owner; } sweet_scan_slot[SWEET_SCAN_SLOTS];
static IOLock *sweet_scan_lock;
static int sweet_scan_lock_ready(void) { sweet_scan_lock = &the_lock; return 1; }
static bool sweet_scan_ram_failed, sweet_scan_no_pool;
static uint32_t sweet_scan_want;
@SURFACE@

/* the pool: `room` RAM slots */
static int room = 100, allocs;
static int pool_alloc(uint64_t, uint64_t *pa)
{
	if (allocs >= room) { *pa = 0; return -1; }
	*pa = 0xc0000000ULL + 0xc00000ULL * allocs++;
	return 0;
}
static const struct nami_gpu_surface_ops ops = { pool_alloc };

static int slots(void) { int n = 0; for (unsigned i = 0; i < SWEET_SCAN_SLOTS; i++) n += sweet_scan_slot[i].md != NULL; return n; }
static void *display_thread(void *) { sweet_surface_scan_reserve(); return NULL; }
static void *gpu_thread(void *) { nami_gpu_surface_register(&ops); return NULL; }

int main(int argc, char **argv)
{
	const char *order = argv[1];
	if (!strcmp(order, "gpu-first")) {
		gpu_thread(NULL); display_thread(NULL);
	} else if (!strcmp(order, "display-first")) {
		display_thread(NULL); printf("between=%d\n", slots()); gpu_thread(NULL);
	} else if (!strcmp(order, "no-gpu")) {
		display_thread(NULL); display_thread(NULL);
	} else if (!strcmp(order, "out-of-memory")) {
		room = 2; display_thread(NULL); gpu_thread(NULL); room = 100;
		uint64_t pa; (void)pa;
		sweet_scan_make_locked(5);      /* a later claim: the refusal is final */
	} else if (!strcmp(order, "at-once")) {
		pthread_t a, b;
		pthread_create(&a, NULL, display_thread, NULL); pthread_create(&b, NULL, gpu_thread, NULL);
		pthread_join(a, NULL); pthread_join(b, NULL);
	}
	printf("slots=%d allocs=%d zeroed=%d failed=%d\n", slots(), allocs, zeroed, sweet_scan_ram_failed);
	return 0;
}
"""


@unittest.skipUnless(shutil.which("clang++") or shutil.which("g++"), "no host C++ compiler")
class ScanReserve(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        core = "\n".join(function(NAMI / "core" / "nami_gpu.c", n)
                         for n in ("nami_gpu_surface_register", "nami_gpu_pool_on_ready"))
        surface = "\n".join(function(SURFACE, n) for n in
                            ("sweet_scan_make_locked", "sweet_scan_fill_locked", "sweet_scan_pool_ready",
                             "sweet_surface_scan_reserve"))
        surface = re.sub(r"__asm__ volatile \([^;]*\);", "", surface)
        (d / "t.cpp").write_text(HARNESS.replace("@CORE@", core).replace("@SURFACE@", surface))
        cls.exe = d / "t"
        cxx = shutil.which("clang++") or shutil.which("g++")
        r = subprocess.run([cxx, "-std=c++17", "-pthread", "-o", str(cls.exe), str(d / "t.cpp")],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_order(self, order):
        out = subprocess.run([str(self.exe), order], capture_output=True, text=True, check=True, timeout=30).stdout
        last = dict(x.split("=") for x in out.splitlines()[-1].split())
        return out, {k: int(v) for k, v in last.items()}

    def test_either_order_gives_every_slot(self):
        for order in ("gpu-first", "display-first"):
            with self.subTest(order):
                out, r = self.run_order(order)
                self.assertEqual((r["slots"], r["allocs"], r["zeroed"], r["failed"]), (7, 6, 6, 0), out)
                self.assertEqual(out.count("scanout: 7 slots at boot"), 1, out)
        out, _ = self.run_order("display-first")
        self.assertIn("between=1", out)
        self.assertIn("deferred to its driver", out)
        self.assertIn("deferred reservation complete", out)

    def test_both_at_once(self):
        for _ in range(50):
            out, r = self.run_order("at-once")
            self.assertEqual((r["slots"], r["allocs"], r["zeroed"], r["failed"]), (7, 6, 6, 0), out)

    def test_without_a_gpu_driver(self):
        out, r = self.run_order("no-gpu")
        self.assertEqual((r["slots"], r["allocs"], r["failed"]), (1, 0, 0), out)

    def test_out_of_memory_is_final(self):
        out, r = self.run_order("out-of-memory")
        self.assertEqual((r["slots"], r["allocs"], r["failed"]), (3, 2, 1), out)
        self.assertEqual(out.count("no more RAM slots"), 1, out)

    def test_provider_is_complete_when_it_wakes_waiters(self):
        start = function(NAMI / "qcom" / "nami_qcom_gpu.c", "sweet_gpu_startup")
        self.assertLess(start.index("nami_gpu_pm_register"), start.index("nami_gpu_surface_register"),
                        "pool_free must be there before the waiters allocate")


if __name__ == "__main__":
    unittest.main()
