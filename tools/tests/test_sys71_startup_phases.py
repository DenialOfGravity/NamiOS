#!/usr/bin/env python3
"""Host unit & SDK integration tests for SYS-71:
  - Pre-root dispatch of NAMI_STARTUP_ENTRY (rank <= NAMI_PHASE_PREROOT_MAX,
    covering PROFILE/IRQ/BUS/PMIC/IOMMU/STORAGE before StartIOKitMatching/IOFindBSDRoot)
  - Named semantic phases (NAMI_PHASE_*) with backwards-compatible NAMI_STARTUP_RANK_* aliases
  - Opt-in NAMI_STARTUP_PROBABLE_ENTRY (-EPROBE_DEFER / -EAGAIN) retried on
    core/ ops provider registration with bounded retry and unresolved diagnostics
  - Full KPI ABI v2 binary compatibility with legacy void (*fn)(void) kexts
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

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
NAMI_STARTUP_C = CORE_DIR / "nami_startup.c"
NAMI_STARTUP_H = CORE_DIR / "nami_startup.h"
NAMI_KPI_H = CORE_DIR / "nami_kpi.h"
NAMI_KEXT_H = CORE_DIR / "nami_kext.h"


def _load_mod(name: str, path: Path):
    if name in sys.modules:
        return sys.modules[name]
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


mk_kext = _load_mod("mk_nami_kext_sys71", TOOLS_DIR / "mk-nami-kext.py")


STARTUP_C11_HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nami_startup.h"
#include "nami_kext.h"

/* =========================================================================
 * Trace helper
 * ========================================================================= */
static const char *g_trace[64];
static size_t g_trace_n;

static void trace_reset(void) { g_trace_n = 0; }
static void trace_push(const char *tag) {
    assert(g_trace_n < 64);
    g_trace[g_trace_n++] = tag;
}

/* =========================================================================
 * Test 1: Pre-root vs post-root phase ordering & legacy v2 compat
 * ========================================================================= */
static void fn_profile(void)  { trace_push("profile"); }
static void fn_irq(void)      { trace_push("irq"); }
static void fn_bus_a(void)    { trace_push("bus-a"); }
static void fn_bus_b(void)    { trace_push("bus-b"); }
static void fn_pmic(void)     { trace_push("pmic"); }
static void fn_iommu(void)    { trace_push("iommu"); }
static void fn_storage(void)  { trace_push("storage"); }
static void fn_platform(void) { trace_push("platform"); }
static void fn_graphics(void) { trace_push("graphics"); }
static void fn_legacy45(void) { trace_push("legacy-45"); }
static void fn_comms(void)    { trace_push("comms"); }
static void fn_late(void)     { trace_push("late"); }

static void test_phase_constants_and_abi_layout(void) {
    assert(sizeof(struct nami_startup_entry) == 32);
    assert(offsetof(struct nami_startup_entry, rank) == 0);
    assert(offsetof(struct nami_startup_entry, flags) == 4);
    assert(offsetof(struct nami_startup_entry, name) == 8);
    assert(offsetof(struct nami_startup_entry, fn) == 16);
    assert(offsetof(struct nami_startup_entry, probe_fn) == 16);
    assert(offsetof(struct nami_startup_entry, pad) == 24);
    assert(sizeof(struct nami_kext_meta) == 96);
    assert(NAMI_KPI_ABI_VERSION == 2u);

    /* Backwards-compatible legacy aliases */
    assert(NAMI_STARTUP_RANK_PROFILE == NAMI_PHASE_PROFILE);
    assert(NAMI_STARTUP_RANK_PROFILE == 1u);
    assert(NAMI_STARTUP_RANK_PROFILE_MAX == 3u);

    /* Strict ascending phase ordering across pre-root and post-root bands */
    assert(NAMI_PHASE_PROFILE < NAMI_PHASE_IRQ);
    assert(NAMI_PHASE_IRQ < NAMI_PHASE_BUS);
    assert(NAMI_PHASE_BUS < NAMI_PHASE_PMIC);
    assert(NAMI_PHASE_PMIC < NAMI_PHASE_IOMMU);
    assert(NAMI_PHASE_IOMMU < NAMI_PHASE_STORAGE);
    assert(NAMI_PHASE_STORAGE <= NAMI_PHASE_PREROOT_MAX);
    assert(NAMI_PHASE_PREROOT_MAX < 10u);
    assert(NAMI_PHASE_PREROOT_MAX < NAMI_PHASE_PLATFORM);
    assert(NAMI_PHASE_PLATFORM < NAMI_PHASE_GRAPHICS);
    assert(NAMI_PHASE_GRAPHICS < NAMI_PHASE_COMMS);
    assert(NAMI_PHASE_COMMS < NAMI_PHASE_LATE);
}

static void test_preroot_and_postroot_dispatch(void) {
    nami_startup_test_reset();
    trace_reset();

    /* Deliberately out of order; includes legacy v2 numeric rank 45 with flags=0 */
    static const struct nami_startup_entry e_late     = { .rank = NAMI_PHASE_LATE,     .flags = 0u, .name = "late",      .fn = fn_late };
    static const struct nami_startup_entry e_storage  = { .rank = NAMI_PHASE_STORAGE,  .flags = 0u, .name = "storage",   .fn = fn_storage };
    static const struct nami_startup_entry e_comms    = { .rank = NAMI_PHASE_COMMS,    .flags = 0u, .name = "comms",     .fn = fn_comms };
    static const struct nami_startup_entry e_bus_b    = { .rank = NAMI_PHASE_BUS,      .flags = 0u, .name = "bus-b",     .fn = fn_bus_b };
    static const struct nami_startup_entry e_legacy45 = { .rank = 45u,                 .flags = 0u, .name = "legacy-45", .fn = fn_legacy45 };
    static const struct nami_startup_entry e_iommu    = { .rank = NAMI_PHASE_IOMMU,    .flags = 0u, .name = "iommu",     .fn = fn_iommu };
    static const struct nami_startup_entry e_irq      = { .rank = NAMI_PHASE_IRQ,      .flags = 0u, .name = "irq",       .fn = fn_irq };
    static const struct nami_startup_entry e_graphics = { .rank = NAMI_PHASE_GRAPHICS, .flags = 0u, .name = "graphics",  .fn = fn_graphics };
    static const struct nami_startup_entry e_pmic     = { .rank = NAMI_PHASE_PMIC,     .flags = 0u, .name = "pmic",      .fn = fn_pmic };
    static const struct nami_startup_entry e_profile  = { .rank = NAMI_PHASE_PROFILE,  .flags = 0u, .name = "profile",   .fn = fn_profile };
    static const struct nami_startup_entry e_platform = { .rank = NAMI_PHASE_PLATFORM, .flags = 0u, .name = "platform",  .fn = fn_platform };
    static const struct nami_startup_entry e_bus_a    = { .rank = NAMI_PHASE_BUS,      .flags = 0u, .name = "bus-a",     .fn = fn_bus_a };

    const struct nami_startup_entry *all[] = {
        &e_late, &e_storage, &e_comms, &e_bus_b, &e_legacy45, &e_iommu,
        &e_irq, &e_graphics, &e_pmic, &e_profile, &e_platform, &e_bus_a,
    };
    nami_startup_test_set_entries(all, sizeof(all) / sizeof(all[0]));

    /* Step 1: Pre-root only (ranks <= NAMI_PHASE_PREROOT_MAX, including 4..8) */
    nami_startup_run_early();
    assert(g_trace_n == 7);
    assert(strcmp(g_trace[0], "profile") == 0);
    assert(strcmp(g_trace[1], "irq") == 0);
    assert(strcmp(g_trace[2], "bus-a") == 0);
    assert(strcmp(g_trace[3], "bus-b") == 0);
    assert(strcmp(g_trace[4], "pmic") == 0);
    assert(strcmp(g_trace[5], "iommu") == 0);
    assert(strcmp(g_trace[6], "storage") == 0);

    /* Idempotency check */
    nami_startup_run_early();
    assert(g_trace_n == 7);

    /* Step 2: Post-root only (ranks > NAMI_PHASE_PREROOT_MAX) */
    nami_startup_run();
    assert(g_trace_n == 12);
    assert(strcmp(g_trace[7],  "platform") == 0);
    assert(strcmp(g_trace[8],  "graphics") == 0);
    assert(strcmp(g_trace[9],  "legacy-45") == 0);
    assert(strcmp(g_trace[10], "comms") == 0);
    assert(strcmp(g_trace[11], "late") == 0);

    /* Idempotency check */
    nami_startup_run();
    assert(g_trace_n == 12);

    struct nami_startup_stats st;
    nami_startup_get_stats(&st);
    assert(st.early_ran == 7u);
    assert(st.post_ran == 5u);
    assert(st.deferred_total == 0u);
    assert(st.deferred_pending == 0u);
}

/* =========================================================================
 * Test 2: Chained deferred probes during boot sweep + bb_modem pattern
 * ========================================================================= */
static bool g_prov_a_ready;
static bool g_prov_b_ready;
static bool g_modem_ready;
static int  g_bb_mode; /* 0=none, 1=link-only, 2=full-modem */

static int probe_c(void) {
    if (!g_prov_b_ready) {
        return -EPROBE_DEFER;
    }
    trace_push("C-ok");
    return 0;
}

static int probe_b(void) {
    if (!g_prov_a_ready) {
        return -EAGAIN;
    }
    g_prov_b_ready = true;
    trace_push("B-ok");
    nami_startup_notify_provider("nami_prov_b_ops");
    return 0;
}

static void fn_prov_a(void) {
    g_prov_a_ready = true;
    trace_push("A-reg");
    nami_startup_notify_provider("nami_prov_a_ops");
}

static int probe_bb(void) {
    if (!g_modem_ready && !nami_startup_boot_pass_done()) {
        return -NAMI_PROBE_DEFER;
    }
    g_bb_mode = g_modem_ready ? 2 : 1;
    trace_push(g_modem_ready ? "bb-full" : "bb-link-only");
    return 0;
}

static void fn_bb_modem(void) {
    g_modem_ready = true;
    trace_push("bb_modem-reg");
    nami_startup_notify_provider("sbb_modem_ops");
}

static void fn_loc_after_bb(void) {
    assert(g_bb_mode == 2);
    trace_push("loc-ok");
}

static void test_chained_deferred_and_bb_modem(void) {
    nami_startup_test_reset();
    trace_reset();
    g_prov_a_ready = false;
    g_prov_b_ready = false;
    g_modem_ready = false;
    g_bb_mode = 0;

    /* Note alphabetical ordering within NAMI_PHASE_COMMS:
     * "bb" < "bb_modem" < "c_consumer" < "d_middle" < "z_provider_a" */
    static const struct nami_startup_entry e_bb   = { .rank = NAMI_PHASE_COMMS, .flags = NAMI_STARTUP_F_PROBABLE, .name = "bb",           .probe_fn = probe_bb };
    static const struct nami_startup_entry e_mod  = { .rank = NAMI_PHASE_COMMS, .flags = 0u,                      .name = "bb_modem",     .fn = fn_bb_modem };
    static const struct nami_startup_entry e_c    = { .rank = NAMI_PHASE_COMMS, .flags = NAMI_STARTUP_F_PROBABLE, .name = "c_consumer",   .probe_fn = probe_c };
    static const struct nami_startup_entry e_b    = { .rank = NAMI_PHASE_COMMS, .flags = NAMI_STARTUP_F_PROBABLE, .name = "d_middle",     .probe_fn = probe_b };
    static const struct nami_startup_entry e_a    = { .rank = NAMI_PHASE_COMMS, .flags = 0u,                      .name = "z_provider_a", .fn = fn_prov_a };
    static const struct nami_startup_entry e_loc  = { .rank = NAMI_PHASE_LATE,  .flags = 0u,                      .name = "loc",          .fn = fn_loc_after_bb };

    const struct nami_startup_entry *all[] = { &e_loc, &e_a, &e_b, &e_c, &e_mod, &e_bb };
    nami_startup_test_set_entries(all, sizeof(all) / sizeof(all[0]));

    nami_startup_run();

    /* Verify exact resolution sequence:
     * bb defers -> bb_modem runs -> bb resolves immediately (full!) ->
     * c_consumer defers -> d_middle defers -> z_provider_a runs ->
     * d_middle resolves & notifies -> c_consumer resolves -> loc runs in LATE! */
    assert(g_trace_n == 6);
    assert(strcmp(g_trace[0], "bb_modem-reg") == 0);
    assert(strcmp(g_trace[1], "bb-full") == 0);
    assert(strcmp(g_trace[2], "A-reg") == 0);
    assert(strcmp(g_trace[3], "B-ok") == 0);
    assert(strcmp(g_trace[4], "C-ok") == 0);
    assert(strcmp(g_trace[5], "loc-ok") == 0);

    struct nami_startup_stats st;
    nami_startup_get_stats(&st);
    assert(st.deferred_total == 3u);
    assert(st.deferred_resolved == 3u);
    assert(st.deferred_pending == 0u);
    assert(st.deferred_exhausted == 0u);
    assert(st.deferred_failed == 0u);
}

static void test_optional_peer_degrades_on_boot_pass_done(void) {
    nami_startup_test_reset();
    trace_reset();
    g_modem_ready = false;
    g_bb_mode = 0;

    /* No bb_modem kext bundled: bb should defer once, then fall back cleanly at boot-pass-done */
    static const struct nami_startup_entry e_bb = {
        .rank = NAMI_PHASE_COMMS, .flags = NAMI_STARTUP_F_PROBABLE, .name = "bb", .probe_fn = probe_bb
    };
    const struct nami_startup_entry *all[] = { &e_bb };
    nami_startup_test_set_entries(all, 1);

    nami_startup_run();
    assert(g_bb_mode == 1);
    assert(g_trace_n == 1 && strcmp(g_trace[0], "bb-link-only") == 0);

    struct nami_startup_stats st;
    nami_startup_get_stats(&st);
    assert(st.deferred_total == 1u);
    assert(st.deferred_resolved == 1u);
    assert(st.deferred_pending == 0u);
}

/* =========================================================================
 * Test 3: Late post-boot provider registration + pre-root deferral
 * ========================================================================= */
static bool g_late_iokit_ready;
static bool g_preroot_iommu_ready;

static int probe_late_consumer(void) {
    if (!g_late_iokit_ready) {
        return -NAMI_PROBE_DEFER;
    }
    trace_push("late-consumer-ok");
    return 0;
}

static int probe_preroot_storage(void) {
    if (!g_preroot_iommu_ready) {
        return -EPROBE_DEFER;
    }
    trace_push("preroot-storage-ok");
    return 0;
}

static void fn_preroot_iommu(void) {
    g_preroot_iommu_ready = true;
    trace_push("preroot-iommu-ok");
    nami_startup_notify_provider("nami_iommu_ops");
}

static void test_late_provider_and_preroot_deferral(void) {
    nami_startup_test_reset();
    trace_reset();
    g_late_iokit_ready = false;
    g_preroot_iommu_ready = false;

    /* Pre-root storage consumer deliberately placed alphabetically before iommu in same rank */
    static const struct nami_startup_entry e_stor = {
        .rank = NAMI_PHASE_IOMMU, .flags = NAMI_STARTUP_F_PROBABLE, .name = "a_storage", .probe_fn = probe_preroot_storage
    };
    static const struct nami_startup_entry e_iommu = {
        .rank = NAMI_PHASE_IOMMU, .flags = 0u, .name = "z_iommu", .fn = fn_preroot_iommu
    };
    static const struct nami_startup_entry e_late = {
        .rank = NAMI_PHASE_LATE, .flags = NAMI_STARTUP_F_PROBABLE, .name = "disp_consumer", .probe_fn = probe_late_consumer
    };
    const struct nami_startup_entry *all[] = { &e_stor, &e_iommu, &e_late };
    nami_startup_test_set_entries(all, 3);

    /* Pre-root resolves a_storage right after z_iommu registers */
    nami_startup_run_early();
    assert(g_trace_n == 2);
    assert(strcmp(g_trace[0], "preroot-iommu-ok") == 0);
    assert(strcmp(g_trace[1], "preroot-storage-ok") == 0);

    /* Post-root leaves disp_consumer pending */
    nami_startup_run();
    struct nami_startup_stats st;
    nami_startup_get_stats(&st);
    assert(st.deferred_resolved == 1u);
    assert(st.deferred_pending == 1u);

    char status[512];
    nami_startup_test_format_status(status, sizeof(status));
    assert(strstr(status, "entry=disp_consumer") != NULL);
    assert(strstr(status, "state=pending") != NULL);

    /* Late IOKit provider registers after boot -> disp_consumer automatically resolves */
    g_late_iokit_ready = true;
    nami_startup_notify_provider("nami_display_ops");
    assert(g_trace_n == 3);
    assert(strcmp(g_trace[2], "late-consumer-ok") == 0);

    nami_startup_get_stats(&st);
    assert(st.deferred_resolved == 2u);
    assert(st.deferred_pending == 0u);
}

/* =========================================================================
 * Test 4: Bounded retry exhaustion, hard failure, and unresolved diagnostics
 * ========================================================================= */
static uint32_t g_stuck_calls;
static uint32_t g_fail_calls;

static int probe_forever_stuck(void) {
    g_stuck_calls++;
    return -EPROBE_DEFER;
}

static int probe_hard_fail(void) {
    g_fail_calls++;
    return -ENODEV;
}

static void test_bounded_retry_exhaustion_and_hard_fail(void) {
    nami_startup_test_reset();
    g_stuck_calls = 0;
    g_fail_calls = 0;

    static const struct nami_startup_entry e_stuck = {
        .rank = NAMI_PHASE_COMMS, .flags = NAMI_STARTUP_F_PROBABLE, .name = "stuck_drv", .probe_fn = probe_forever_stuck
    };
    static const struct nami_startup_entry e_fail = {
        .rank = NAMI_PHASE_COMMS, .flags = NAMI_STARTUP_F_PROBABLE, .name = "bad_hw_drv", .probe_fn = probe_hard_fail
    };
    const struct nami_startup_entry *all[] = { &e_stuck, &e_fail };
    nami_startup_test_set_entries(all, 2);

    nami_startup_run();
    /* Hard failure ran once and is never retried */
    assert(g_fail_calls == 1u);

    /* Fire 30 unrelated provider notifications; retries MUST stop at NAMI_STARTUP_DEFER_MAX_RETRIES */
    for (int i = 0; i < 30; i++) {
        nami_startup_notify_provider("nami_unrelated_ops");
    }
    assert(g_stuck_calls == NAMI_STARTUP_DEFER_MAX_RETRIES);
    assert(g_fail_calls == 1u);

    struct nami_startup_stats st;
    nami_startup_get_stats(&st);
    assert(st.deferred_pending == 0u);
    assert(st.deferred_exhausted == 1u);
    assert(st.deferred_failed == 1u);

    char status[1024];
    nami_startup_test_format_status(status, sizeof(status));
    assert(strstr(status, "exhausted=1") != NULL);
    assert(strstr(status, "failed=1") != NULL);
    assert(strstr(status, "entry=stuck_drv") != NULL);
    assert(strstr(status, "state=exhausted") != NULL);
    assert(strstr(status, "entry=bad_hw_drv") != NULL);
    assert(strstr(status, "state=failed") != NULL);

    /* Exercise post-boot unresolved diagnostic logger */
    nami_startup_test_log_unresolved();
}

int main(void) {
    test_phase_constants_and_abi_layout();
    test_preroot_and_postroot_dispatch();
    test_chained_deferred_and_bb_modem();
    test_optional_peer_degrades_on_boot_pass_done();
    test_late_provider_and_preroot_deferral();
    test_bounded_retry_exhaustion_and_hard_fail();
    printf("SYS-71 STARTUP PHASES & DEFERRED PROBE C11 TESTS PASS\n");
    return 0;
}
"""


CPP20_COMPILE_CHECK = r"""
#include <cassert>
#include "nami_startup.h"

static void cpp_legacy_fn(void) {}
static int  cpp_probable_fn(void) { return -NAMI_PROBE_DEFER; }

NAMI_STARTUP_ENTRY(NAMI_PHASE_GRAPHICS, "cpp-legacy", cpp_legacy_fn);
NAMI_STARTUP_PROBABLE_ENTRY(NAMI_PHASE_COMMS, "cpp-probable", cpp_probable_fn);

int main() {
    static_assert(sizeof(struct nami_startup_entry) == 32);
    static_assert(NAMI_PHASE_PROFILE == NAMI_STARTUP_RANK_PROFILE);
    static_assert(NAMI_PHASE_STORAGE <= NAMI_PHASE_PREROOT_MAX);
    return 0;
}
"""


OUT_OF_TREE_PORTABLE_KEXT_C = r"""
#include <stdint.h>
#include <stdbool.h>
#include "nami_kpi.h"
#include "nami_kext.h"
#include "nami_startup.h"

NAMI_KEXT_META("nami_sys71_portable_probe", "2.0.0");

static bool g_preroot_storage_ready;

static void
sys71_preroot_storage_init(void)
{
	g_preroot_storage_ready = true;
	nami_startup_notify_provider("nami_sys71_storage");
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_STORAGE, "sys71-storage", sys71_preroot_storage_init);

static int
sys71_deferred_consumer_probe(void)
{
	if (!g_preroot_storage_ready && !nami_startup_boot_pass_done()) {
		return -EPROBE_DEFER;
	}
	return 0;
}
NAMI_STARTUP_PROBABLE_ENTRY(NAMI_PHASE_COMMS, "sys71-consumer", sys71_deferred_consumer_probe);

static void
sys71_legacy_compat_init(void)
{
	(void)nami_kpi_abi_version();
}
NAMI_STARTUP_ENTRY(95, "sys71-legacy", sys71_legacy_compat_init);
"""


class TestSys71StartupPhases(unittest.TestCase):
    def test_c11_startup_phases_and_deferred_probe(self):
        cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
        if not cc:
            self.skipTest("no host C compiler")
        with tempfile.TemporaryDirectory(prefix="sys71-c11-") as td:
            src = Path(td) / "test_startup.c"
            exe = Path(td) / "test_startup"
            src.write_text(STARTUP_C11_HARNESS, encoding="utf-8")
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-DNAMI_STARTUP_HOST_LOG",
                f"-I{CORE_DIR}",
                str(NAMI_STARTUP_C), str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, f"compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, f"test failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("SYS-71 STARTUP PHASES & DEFERRED PROBE C11 TESTS PASS", run.stdout)
            # Confirm bounded-retry exhaustion & unresolved diagnostics were logged
            self.assertIn("deferred EXHAUSTED after 16 attempts", run.stderr)
            self.assertIn("unresolved [150] stuck_drv state=exhausted", run.stderr)
            self.assertIn("unresolved [150] bad_hw_drv state=failed", run.stderr)

    def test_cpp20_startup_header_compiles(self):
        cxx = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory(prefix="sys71-cpp20-") as td:
            src = Path(td) / "test_startup_cpp.cpp"
            exe = Path(td) / "test_startup_cpp"
            src.write_text(CPP20_COMPILE_CHECK, encoding="utf-8")
            cmd = [
                cxx, "-std=gnu++20", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}",
                str(src), "-o", str(exe),
            ]
            res = subprocess.run(cmd, capture_output=True, text=True, check=False)
            self.assertEqual(res.returncode, 0, f"C++20 compile failed:\n{res.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0)

    def test_source_tree_phase_migration_and_abi_v2_preserved(self):
        # KPI ABI remains v2 and nami_kext_meta stays 96 bytes
        kpi_h = NAMI_KPI_H.read_text(encoding="utf-8")
        self.assertRegex(kpi_h, r"#define\s+NAMI_KPI_ABI_VERSION\s+2u")
        kext_h = NAMI_KEXT_H.read_text(encoding="utf-8")
        self.assertIn("sizeof(struct nami_kext_meta) == 96", kext_h)

        # nami_startup_run_early dispatches through NAMI_PHASE_PREROOT_MAX
        startup_c = NAMI_STARTUP_C.read_text(encoding="utf-8")
        self.assertIn("0u, NAMI_PHASE_PREROOT_MAX, true", startup_c)
        self.assertIn("NAMI_PHASE_PREROOT_MAX + 1u, 0xffffffffu, false", startup_c)

        # Crowded magic integer bands (160/163/164/165, 184/185/187, 270/271) are gone
        crowded_ranks = {160, 163, 164, 165, 184, 185, 187, 270, 271}
        xnu_nami = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami"
        pat = re.compile(r"NAMI_STARTUP_(?:PROBABLE_)?ENTRY\(\s*(\d+)\s*,")
        found_crowded = []
        for path in xnu_nami.rglob("*.c"):
            txt = path.read_text(encoding="utf-8", errors="replace")
            for m in pat.finditer(txt):
                r = int(m.group(1))
                if r in crowded_ranks:
                    found_crowded.append(f"{path.relative_to(REPO_ROOT)}:{r}")
        self.assertEqual(found_crowded, [], f"crowded magic ranks still present: {found_crowded}")

    def test_out_of_tree_portable_kext_preroot_and_deferred_sdk_smoke(self):
        try:
            mk_kext.find_toolchain()
        except FileNotFoundError:
            self.skipTest("XNU cross-toolchain not installed")
        if not mk_kext.default_xnu_sdk().is_dir():
            self.skipTest("xnu-sdk not built")

        with tempfile.TemporaryDirectory(prefix="sys71-sdk-") as td:
            tmp = Path(td)
            sdk_dir = tmp / "nami-kext-sdk"
            sdk_manifest = mk_kext.export_nami_kext_sdk(sdk_dir, repo_root=REPO_ROOT)
            self.assertEqual(sdk_manifest["kpi_abi_version"], 2)
            self.assertTrue((sdk_dir / "include" / "nami" / "core" / "nami_startup.h").is_file())

            src = tmp / "nami_sys71_portable_probe.c"
            out_kext = tmp / "NamiSys71PortableProbe.kext"
            src.write_text(OUT_OF_TREE_PORTABLE_KEXT_C, encoding="utf-8")

            info = mk_kext.compile_kext([src], out_kext, sdk_dir=sdk_dir, in_tree=False)
            meta = info["meta"]
            self.assertEqual(meta["name"], "nami_sys71_portable_probe")
            self.assertEqual(meta["kpi_abi_version"], 2)
            # NAMI_KEXT_F_PORTABLE (0x4) must be set
            self.assertTrue(meta["flags"] & 0x4, f"expected portable flag in {meta}")
            undefs = set(meta["undef_symbols"])
            self.assertIn("_nami_startup_notify_provider", undefs)
            self.assertIn("_nami_startup_boot_pass_done", undefs)
            self.assertIn("_nami_kpi_abi_version", undefs)


if __name__ == "__main__":
    unittest.main()
