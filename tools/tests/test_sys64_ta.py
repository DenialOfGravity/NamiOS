#!/usr/bin/env python3
"""SYS-64 Step 1 host tests: chip-neutral Trusted App interface (core/nami_touchid.{h,c})
and NamiFPC decoupling + start-order safety.
"""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
PERIPH_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "periph"
QCOM_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"


def _find_host_compiler(cpp: bool = False) -> str | None:
    names = ("clang++", "g++", "c++") if cpp else ("clang", "gcc", "cc")
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    return None


class TestSys64TaCoreContract(unittest.TestCase):
    def test_fpc_kext_has_no_qcom_dependency(self):
        cfg = tomllib.loads((REPO_ROOT / "kexts/periph/bio/NamiFPC/kext.toml").read_text(encoding="utf-8"))
        kd = cfg["kext"]
        self.assertEqual(kd["depends"], [])
        self.assertNotEqual(kd["version"], "2.0.0")

    def test_fpc_sources_have_no_qcom_or_qsee_calls(self):
        for fname in ("nami_fpc.c", "nami_fpcd.c"):
            raw = (PERIPH_DIR / fname).read_text(encoding="utf-8")
            src = re.sub(r"/\*.*?\*/", " ", raw, flags=re.S)
            src = re.sub(r"//[^\n]*", "", src)
            self.assertNotIn("nami_qsee.h", src, f"{fname} must not include nami_qsee.h")
            # Only the legacy sysctl names sweet_qsee_state / sweet_qsee_kernel may remain.
            self.assertNotRegex(src, r"\bsweet_qsee_(?!state\b|kernel\b)", f"{fname} must not call sweet_qsee_*")
            self.assertNotRegex(src, r"\bnami_qcom_", f"{fname} must not reference nami_qcom_*")

    def test_ta_header_is_chip_neutral(self):
        hdr = (CORE_DIR / "nami_touchid.h").read_text(encoding="utf-8")
        # Check the Trusted App structs and nami_ta_* declarations (excluding the pre-existing nami_qsee_fs_* lines)
        s1 = hdr.find("struct nami_ta_fs_cb {")
        e1 = hdr.find("int      nami_fpcd_register")
        s2 = hdr.find("bool     nami_ta_available")
        self.assertNotEqual(s1, -1)
        self.assertNotEqual(e1, -1)
        self.assertNotEqual(s2, -1)
        ta_section = hdr[s1:e1] + "\n" + hdr[s2:]
        for forbidden in ("qsee", "QSEE", "smcinvoke", "SMCINVOKE", "qcom", "QCOM", "tz_", "TZ_", "scm"):
            self.assertNotIn(forbidden, ta_section, f"TA interface must stay chip-neutral (found {forbidden!r})")

    def test_fpc_start_order_does_not_latch_gpio_or_ta_absence(self):
        fpc_src = (PERIPH_DIR / "nami_fpc.c").read_text(encoding="utf-8")
        # fpc_map must split FDT probe from GPIO controller resolution so an early call does not latch permanent failure.
        self.assertIn("fpc_fdt_done", fpc_src)
        self.assertIn("fpc_resolve_gpio_ctrl(", fpc_src)
        self.assertIn("nami_gpio_find_by_phandle(", fpc_src)
        self.assertIn("nami_gpio_default()", fpc_src)
        fpcd_src = (PERIPH_DIR / "nami_fpcd.c").read_text(encoding="utf-8")
        # Bridge thread must wait on nami_ta_wait_provider instead of exiting permanently on ENODEV.
        self.assertIn("nami_ta_wait_provider(", fpcd_src)
        self.assertIn("nami_ta_available()", fpcd_src)

    def test_touchid_c_handles_fpcd_boot_start_before_register(self):
        src = (CORE_DIR / "nami_touchid.c").read_text(encoding="utf-8")
        self.assertIn("nami_fpcd_boot_pending", src)
        self.assertIn("nami_ta_wait_provider", src)
        self.assertIn("NAMI_ABI_ADOPT", src)


class TestSys64TaHostCompileAndRun(unittest.TestCase):
    def setUp(self):
        self.cc = _find_host_compiler(cpp=False)
        self.cxx = _find_host_compiler(cpp=True)
        if not self.cc:
            self.skipTest("no host C compiler found")
        self.tmp = tempfile.TemporaryDirectory(prefix="sys64-ta-")
        self.dir = Path(self.tmp.name)
        self.addCleanup(self.tmp.cleanup)

    def _run_c_test(self, code: str, *, cpp: bool = False) -> str:
        compiler = self.cxx if cpp else self.cc
        assert compiler is not None
        src = self.dir / ("test.cpp" if cpp else "test.c")
        exe = self.dir / ("test_cpp" if cpp else "test_c")
        src.write_text(code, encoding="utf-8")
        std = "-std=c++20" if cpp else "-std=c11"
        r = subprocess.run(
            [compiler, std, "-Wall", "-Wextra", "-Werror", f"-I{CORE_DIR}", str(src), "-o", str(exe)],
            capture_output=True,
            text=True,
        )
        self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
        run = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, f"test binary failed:\nstdout={run.stdout}\nstderr={run.stderr}")
        return run.stdout

    def test_header_compiles_c11_and_cpp20_and_abi_adoption(self):
        code = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nami_abi.h"
#include "nami_touchid.h"

struct nami_ta_ops_v1_short {
    NAMI_ABI_HEADER;
    int (*lookup)(const char *app_name, uint32_t *app_id_out);
    int (*load)(const char *app_name, const char *path, uint32_t *app_id_out);
    int (*unload)(uint32_t app_id);
    int (*send)(uint32_t app_id, struct nami_ta_cmd *cmd);
};

static int dummy_lookup(const char *n, uint32_t *id) { (void)n; *id = 42; return 0; }
static int dummy_load(const char *n, const char *p, uint32_t *id) { (void)n; (void)p; *id = 43; return 0; }
static int dummy_unload(uint32_t id) { (void)id; return 0; }
static int dummy_send(uint32_t id, struct nami_ta_cmd *cmd) { (void)id; (void)cmd; return 0; }

int main(void) {
    struct nami_ta_ops_v1_short older = {
        NAMI_OPS_INIT(NAMI_TA_OPS_ABI_VERSION, struct nami_ta_ops_v1_short),
        .lookup = dummy_lookup,
        .load   = dummy_load,
        .unload = dummy_unload,
        .send   = dummy_send,
    };
    const struct nami_ta_ops *adopted = NAMI_ABI_ADOPT("test_ta",
        (const struct nami_ta_ops *)(const void *)&older, NAMI_TA_OPS_ABI_VERSION);
    assert(adopted != NULL);
    assert(adopted->lookup == dummy_lookup);
    assert(adopted->get_stats == NULL); /* trailing omitted member zero-filled */

    /* Wrong ABI version must be refused */
    older.abi_version = NAMI_TA_OPS_ABI_VERSION + 1u;
    assert(NAMI_ABI_ADOPT("test_ta_badver",
        (const struct nami_ta_ops *)(const void *)&older, NAMI_TA_OPS_ABI_VERSION) == NULL);

    /* Oversized struct must be refused */
    older.abi_version = NAMI_TA_OPS_ABI_VERSION;
    older.struct_size = (uint32_t)(sizeof(struct nami_ta_ops) + 8u);
    assert(NAMI_ABI_ADOPT("test_ta_big",
        (const struct nami_ta_ops *)(const void *)&older, NAMI_TA_OPS_ABI_VERSION) == NULL);

    /* Full nami_ta_fs_cb adoption */
    struct nami_ta_fs_cb fs_full = {
        NAMI_OPS_INIT(NAMI_TA_FS_CB_ABI_VERSION, struct nami_ta_fs_cb),
        .owns_path = NULL,
        .stat      = NULL,
        .read      = NULL,
        .write     = NULL,
        .unlink    = NULL,
        .rename    = NULL,
    };
    const struct nami_ta_fs_cb *fs_adopted = NAMI_ABI_ADOPT("test_fs", &fs_full, NAMI_TA_FS_CB_ABI_VERSION);
    assert(fs_adopted == &fs_full);
    printf("OK\n");
    return 0;
}
"""
        self.assertEqual(self._run_c_test(code, cpp=False).strip(), "OK")
        if self.cxx:
            self.assertEqual(self._run_c_test(code, cpp=True).strip(), "OK")

    def test_start_order_and_send_validation_behavior(self):
        """Compile a minimal shim around core/nami_touchid.c logic to verify both start orders and send checks."""
        # Extract the pure TA + fpcd registration/dispatch body by compiling core/nami_touchid.c with tiny host stubs
        stub_dir = self.dir / "stubs"
        (stub_dir / "sys").mkdir(parents=True)
        (stub_dir / "kern").mkdir(parents=True)
        (stub_dir / "sys" / "errno.h").write_text("#include <errno.h>\n", encoding="utf-8")
        (stub_dir / "sys" / "systm.h").write_text(
            "#include <stdio.h>\n#include <string.h>\n"
            "#ifndef bzero\n#define bzero(p, n) memset((p), 0, (n))\n#endif\n",
            encoding="utf-8",
        )
        (stub_dir / "kern" / "locks.h").write_text(
            "#pragma once\n"
            "typedef int lck_grp_t;\n"
            "typedef int lck_mtx_t;\n"
            "#define LCK_GRP_DECLARE(g, n) int g = 0\n"
            "#define LCK_MTX_DECLARE(m, g) int m = 0\n"
            "static inline void lck_mtx_lock(lck_mtx_t *m) { (void)m; }\n"
            "static inline void lck_mtx_unlock(lck_mtx_t *m) { (void)m; }\n"
            "extern int host_msleep_calls;\n"
            "extern int host_wakeup_calls;\n"
            "static inline int msleep(void *c, lck_mtx_t *m, int p, const char *w, struct timespec *ts) {\n"
            "    (void)c; (void)m; (void)p; (void)w; (void)ts; host_msleep_calls++; return EWOULDBLOCK;\n"
            "}\n"
            "static inline void wakeup(void *c) { (void)c; host_wakeup_calls++; }\n",
            encoding="utf-8",
        )
        (stub_dir / "sys" / "proc.h").write_text(
            "#pragma once\n#include <time.h>\n#define PWAIT 0\n#define PZERO 0\n#define PCATCH 0x100\n",
            encoding="utf-8",
        )
        (stub_dir / "libkern").mkdir(parents=True)
        (stub_dir / "libkern" / "libkern.h").write_text("#pragma once\n#include <string.h>\n", encoding="utf-8")
        (stub_dir / "kern" / "sched_prim.h").write_text("#pragma once\n", encoding="utf-8")
        (stub_dir / "os").mkdir(parents=True)
        (stub_dir / "os" / "atomic_private.h").write_text(
            "#pragma once\n"
            "#include <stdatomic.h>\n"
            "#define acquire memory_order_acquire\n"
            "#define release memory_order_release\n"
            "#define acq_rel memory_order_acq_rel\n"
            "#define relaxed memory_order_relaxed\n"
            "#define os_atomic_load(p, m) atomic_load_explicit((p), m)\n"
            "#define os_atomic_store(p, v, m) atomic_store_explicit((p), (v), m)\n"
            "#define os_atomic_xchg(p, v, m) atomic_exchange_explicit((p), (v), m)\n",
            encoding="utf-8",
        )

        harness = self.dir / "harness.c"
        harness.write_text(
            r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

int host_msleep_calls = 0;
int host_wakeup_calls = 0;

#include "nami_touchid.c"

static int g_boot_starts = 0;
static int g_send_calls = 0;
static int g_fs_owns_calls = 0;

static void mock_fpcd_boot_start(void) { g_boot_starts++; }
static const struct nami_fpcd_ops mock_fpcd = {
    NAMI_OPS_INIT(NAMI_FPCD_OPS_ABI_VERSION, struct nami_fpcd_ops),
    .boot_start = mock_fpcd_boot_start,
};

static int mock_ta_lookup(const char *app, uint32_t *id) {
    if (!strcmp(app, "fpctzapp")) { *id = 7; return 0; }
    return ENOENT;
}
static int mock_ta_load(const char *app, const char *path, uint32_t *id) {
    (void)app; (void)path; *id = 9; return 0;
}
static int mock_ta_unload(uint32_t id) { return id == 9 ? 0 : EINVAL; }
static int mock_ta_send(uint32_t id, struct nami_ta_cmd *cmd) {
    g_send_calls++;
    if (cmd->fs && cmd->fs->owns_path) {
        bool is_dir = false;
        g_fs_owns_calls += cmd->fs->owns_path(cmd->fs_ctx, "/data/vendor/fpc/user.db", &is_dir) ? 1 : 0;
    }
    if (cmd->resp && cmd->resp_len >= 4) {
        uint32_t v = id + 100u;
        memcpy(cmd->resp, &v, 4);
        cmd->resp_actual = 4;
    }
    return 0;
}
static void mock_ta_stats(struct nami_ta_stats *out) {
    out->calls = (uint32_t)g_send_calls;
    out->service_reqs = 2;
    out->errors = 0;
}
static bool mock_fs_owns(void *ctx, const char *path, bool *is_dir_out) {
    (void)ctx;
    if (is_dir_out) *is_dir_out = false;
    return strncmp(path, "/data/vendor/fpc/", 17) == 0;
}

static const struct nami_ta_ops mock_ta = {
    NAMI_OPS_INIT(NAMI_TA_OPS_ABI_VERSION, struct nami_ta_ops),
    .lookup    = mock_ta_lookup,
    .load      = mock_ta_load,
    .unload    = mock_ta_unload,
    .send      = mock_ta_send,
    .get_stats = mock_ta_stats,
};

int main(void) {
    /* 1. Start order: consumer calls BEFORE provider registers -> ENODEV, no permanent latch. */
    uint32_t id = 0;
    assert(!nami_ta_available());
    assert(nami_ta_lookup("fpctzapp", &id) == ENODEV);
    assert(nami_ta_load("fpctzapp", "/path", &id) == ENODEV);
    assert(nami_ta_unload(7) == ENODEV);

    uint8_t buf[16] = {0};
    struct nami_ta_cmd cmd = {
        .flags = NAMI_TA_CMD_INPLACE,
        .req = buf, .req_len = sizeof(buf),
        .resp = buf, .resp_len = sizeof(buf),
    };
    assert(nami_ta_send(7, &cmd) == ENODEV);

    /* Wait returns ETIMEDOUT when timeout elapses without provider */
    assert(nami_ta_wait_provider(10) == ETIMEDOUT);
    assert(host_msleep_calls == 1);

    /* 2. fpcd boot_start BEFORE register -> remembered and replayed on register */
    nami_fpcd_boot_start();
    assert(g_boot_starts == 0);
    assert(nami_fpcd_register(&mock_fpcd) == 0);
    assert(g_boot_starts == 1);
    /* Subsequent boot_start invokes directly */
    nami_fpcd_boot_start();
    assert(g_boot_starts == 2);

    /* 3. Register TA provider -> wakes waiters, calls now succeed */
    assert(nami_ta_register(&mock_ta) == 0);
    assert(nami_ta_available());
    assert(host_wakeup_calls >= 1);
    assert(nami_ta_wait_provider(0) == 0); /* returns immediately without sleeping */
    assert(host_msleep_calls == 1);

    assert(nami_ta_lookup("fpctzapp", &id) == 0 && id == 7);
    assert(nami_ta_load("fpctzapp", "/p", &id) == 0 && id == 9);
    assert(nami_ta_unload(9) == 0);

    /* 4. nami_ta_send validates INPLACE and fs ABI header */
    uint8_t other[16] = {0};
    struct nami_ta_cmd bad_inplace = {
        .flags = NAMI_TA_CMD_INPLACE,
        .req = buf, .req_len = 16,
        .resp = other, .resp_len = 16,
    };
    assert(nami_ta_send(7, &bad_inplace) == EINVAL);

    struct nami_ta_fs_cb bad_fs = {
        .abi_version = 99u,
        .struct_size = sizeof(struct nami_ta_fs_cb),
    };
    struct nami_ta_cmd bad_fs_cmd = {
        .flags = NAMI_TA_CMD_INPLACE | NAMI_TA_CMD_SERVICES,
        .req = buf, .req_len = 16,
        .resp = buf, .resp_len = 16,
        .fs = &bad_fs,
    };
    assert(nami_ta_send(7, &bad_fs_cmd) == EINVAL);

    struct nami_ta_fs_cb good_fs = {
        NAMI_OPS_INIT(NAMI_TA_FS_CB_ABI_VERSION, struct nami_ta_fs_cb),
        .owns_path = mock_fs_owns,
    };
    cmd.flags = NAMI_TA_CMD_INPLACE | NAMI_TA_CMD_SERVICES;
    cmd.fs = &good_fs;
    assert(nami_ta_send(7, &cmd) == 0);
    assert(g_send_calls == 1 && g_fs_owns_calls == 1 && cmd.resp_actual == 4);

    struct nami_ta_stats st = {0};
    nami_ta_get_stats(&st);
    assert(st.calls == 1 && st.service_reqs == 2);

    printf("ALL_OK\n");
    return 0;
}
""",
            encoding="utf-8",
        )
        exe = self.dir / "harness"
        r = subprocess.run(
            [
                self.cc,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-DARM64_BOARD_CONFIG_NAMI=1",
                f"-I{stub_dir}",
                f"-I{CORE_DIR}",
                str(harness),
                "-o",
                str(exe),
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(r.returncode, 0, f"harness compile failed:\n{r.stderr}")
        run = subprocess.run([str(exe)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, f"harness failed:\nstdout={run.stdout}\nstderr={run.stderr}")
        self.assertEqual(run.stdout.strip(), "ALL_OK")


if __name__ == "__main__":
    unittest.main()
