# SYS-43: Standardize drivers on consolidated nami_kpi & surface ABI (v1-compatible, v2-ready)

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-43` (worktree `~/wt27/SYS-43`) |
| Priority | P2 |
| Value / complexity | 4/5 / 3/5 |
| Phone use | light (one live RAM-boot pass at the end with rebuilt 17-kext bundle) |
| Owner needed | no |
| Depends on | SYS-42 |
| Related | SYS-23, SYS-29, SYS-33, SYS-34, SYS-38, SYS-39, SYS-42 |
| Learnings | `kernel`, `build`, `surface`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-43` in `xnu/src`, `tools/`, `docs/` (stays `NAMI_KPI_ABI_VERSION = 1`; adds consolidated v2-standard APIs, migrates all 17 kexts, isolates legacy v1 shims behind `#if NAMI_KPI_ABI_V1_COMPAT`) |

## Problem

Our modular kext boundary (`core/nami_kpi.{h,c}`, `tools/nami-core.exports`) grew organically across `SYS-12` through `SYS-34`. A live audit on `main` (`01c34826`) against `xnu/src/config/*.exports` and all 17 compiled `.kext` bundles found redundant wrappers, Apple-export duplicates, and dead/mangled exports:

1. **Unused symbols (0 callers across all 17 `.kext`s):**
   - `nami_kpi_kernel_uuid_string()` in `core/nami_kpi.{h,c}` (0 callers).
   - `_sweet_files_start` and `_sweet_poke_run` in `tools/nami-core.exports` (0 kext imports across all 17 kexts).
2. **Wrappers duplicating Apple's already-exported kext KPIs (`xnu/src/config/*.exports`):**
   - `nami_kpi_kmem_alloc` (1 caller: `qcom/nami_adsp.c`) and `nami_kpi_kmem_free` (8 callers) — Apple already exports `_kmem_alloc` / `_kmem_free` (and `IOMallocData` / `IOFreeData` in `IOKit.exports`).
   - `nami_kpi_vnode_size` (1 caller: `qcom/nami_efs.c`) and `nami_kpi_vnode_setsize` (4 callers) — Apple already exports `vnode_getattr()` / `vnode_setattr()` in `BSDKernel.exports`.
   - `nami_kpi_cpu_broadcast_xcall_simple` (1 caller: `qcom/nami_qcom_pmu.c`) — Apple already exports `cpu_broadcast_xcall()`.
   - `nami_kpi_hwclock` (1 caller: `periph/nami_keys.c`) — verify whether Apple's exported `mach_absolute_time()` or `clock_get_uptime()` has identical semantics for that caller; keep only if a raw hardware counter read is genuinely required.
3. **Mutually redundant wrappers inside `core/nami_kpi.h`:**
   - 4 dcache wrappers (`nami_kpi_clean_dcache`, `nami_kpi_clean_dcache64`, `nami_kpi_clean_poc_dcache`, `nami_kpi_flush_poc_dcache` — 7 total call sites) → unify behind **1** `nami_kpi_dcache_op(uint64_t addr, size_t len, uint32_t flags)`.
   - 2 MMIO map wrappers (`nami_kpi_io_map_unmappable` with 14 callers, `nami_kpi_io_map_wcomb` with 1 caller) → unify behind **1** `nami_kpi_io_map(vm_offset_t phys_addr, vm_size_t size, uint32_t flags)`.
4. **C++ mangled export cluster in `tools/nami-core.exports`:**
   - 18 C++-mangled `sweet_surface_*` symbols are exported individually in `tools/nami-core.exports` for GPU/display/camera/video kexts. Evaluate consolidating them behind a single versioned `NAMI_ABI_HEADER` ops table (`nami_surface_ops`) or clean `extern "C"` boundary.

However, the owner wants to **defer the actual `NAMI_KPI_ABI_VERSION` break (`1 → 2`) until later** so existing `v1` kexts (such as `v27.3-alpha2` releases and external ports) remain binary-compatible for now, while ensuring **all in-tree drivers and all future work adopt the consolidated standard immediately** so that flipping to `NAMI_KPI_ABI_VERSION = 2` later is a trivial single-commit deletion of the isolated v1 compat shim block.

## Goal

Standardize the entire repo on the leaner, v2-ready KPI surface **without breaking `NAMI_KPI_ABI_VERSION = 1`**:
- **Add** the consolidated v2-standard APIs (`nami_kpi_dcache_op`, `nami_kpi_io_map`, and — if clean/zero-overhead — versioned `nami_surface_ops`).
- **Migrate 100% of in-tree drivers (all 17 `.kext`s)** off every deprecated wrapper and onto Apple's exported KPIs or the new consolidated `nami_kpi_*` / `nami_surface_ops` standard.
- **Keep `NAMI_KPI_ABI_VERSION = 1u` intact:** isolate every superseded v1 wrapper in a single clearly-delimited `#if NAMI_KPI_ABI_V1_COMPAT` section of `core/nami_kpi.{h,c}` (marked `__attribute__((deprecated("use ...; removed in NAMI_KPI_ABI_VERSION 2")))` for driver compilations) and a dedicated `# === DEPRECATED v1 compat (drop on ABI v2) ===` section of `tools/nami-core.exports`, so existing prebuilt v1 kexts keep prelinking and booting cleanly today while removing them later takes one tiny commit with zero driver edits.
- **Enforce the standard for all future work:** zero in-tree kexts may import any deprecated v1 symbol (verified by a check in `tools/layer-audit.py` or `tools/check-nami-abi.py` and documented in `docs/building-and-releasing-kexts.md`).

## Steps

1. **Wait for `SYS-42` to merge to `main` first** (do not start before `SYS-42` is on `main`).
2. **Full symbol-usage audit on `main`:**
   - Run an audit comparing every symbol in `core/nami_kpi.h` and `tools/nami-core.exports` against `nm -u` of all 17 `.kext` binaries (`build-device-kexts.py --device redfin`) and `xnu/src/config/*.exports`.
   - Confirm exact semantics for every candidate Apple-KPI migration (`kmem_alloc`/`kmem_free` flags & tags, `vnode_getattr`/`vnode_setattr` locking, `cpu_broadcast_xcall` completion semantics, `hwclock` vs `mach_absolute_time`, dcache clean vs flush semantics).
3. **Add the consolidated v2-standard KPIs (additive, ABI v1 compatible):**
   - Add `nami_kpi_dcache_op(uint64_t addr, size_t len, uint32_t flags)` with clean `NAMI_DCACHE_*` flags (`CLEAN`, `FLUSH`, `POC`, `PHYS`) in `core/nami_kpi.{h,c}` and `tools/nami-core.exports`.
   - Add `nami_kpi_io_map(vm_offset_t phys_addr, vm_size_t size, uint32_t flags)` with clean `NAMI_IO_MAP_*` flags (`DEFAULT` / `DEVICE`, `WCOMB`) in `core/nami_kpi.{h,c}` and `tools/nami-core.exports`.
   - Audit the 18 C++-mangled `sweet_surface_*` exports: where clean and zero-overhead on the GPU/display hot path, introduce a versioned `nami_surface_ops` (`NAMI_ABI_HEADER`, registered by `NamiSurface.cpp`, checked by `check-nami-abi.py`) or clean `extern "C"` entrypoints, keeping the legacy mangled symbols strictly inside the v1-compat section.
4. **Migrate all 17 in-tree `.kext`s to the new standard:**
   - Update callers of `nami_kpi_kmem_alloc` / `nami_kpi_kmem_free` (where semantics match cleanly), `nami_kpi_vnode_size` / `nami_kpi_vnode_setsize`, `nami_kpi_cpu_broadcast_xcall_simple`, and (if identical) `nami_kpi_hwclock` to call Apple's exported kext KPIs directly. Document any retained wrapper with a comment explaining why Apple's export cannot substitute.
   - Update all ~7 dcache call sites to `nami_kpi_dcache_op(...)` and all ~15 MMIO map call sites to `nami_kpi_io_map(...)`.
   - Update in-tree `sweet_surface_*` kext callers to the new `nami_surface_ops` / C ABI (if adopted).
5. **Isolate legacy v1 shims cleanly for effortless future ABI-v2 cutover:**
   - Define `#ifndef NAMI_KPI_ABI_V1_COMPAT` / `#define NAMI_KPI_ABI_V1_COMPAT 1` in `core/nami_kpi.h`.
   - Group all superseded v1 functions (`nami_kpi_clean_dcache*`, `nami_kpi_flush_poc_dcache`, `nami_kpi_io_map_unmappable`, `nami_kpi_io_map_wcomb`, `nami_kpi_vnode_size`, `nami_kpi_vnode_setsize`, `nami_kpi_kmem_alloc/free`, `nami_kpi_cpu_broadcast_xcall_simple`, `nami_kpi_kernel_uuid_string`, and any superseded `sweet_surface_*` shims) cleanly inside `#if NAMI_KPI_ABI_V1_COMPAT`, annotated with `__attribute__((deprecated(...)))` so any new driver code touching them immediately triggers a clear compiler warning (and in-tree kexts compile with **0** deprecation warnings).
   - Keep `NAMI_KPI_ABI_VERSION` at **`1u`**.
   - Organize `tools/nami-core.exports` into two clearly labeled sections:
     - Active v2-standard exports (verified **0 unused** across the 17 freshly built `.kext`s and **0 overlap** with `xnu/src/config/*.exports`).
     - `# --- DEPRECATED v1 compat (kept for NAMI_KPI_ABI_VERSION=1; drop together on v2 bump) ---` containing the legacy shims (also keeping `_sweet_files_start` / `_sweet_poke_run` dropped or clearly marked if unused by all released v1 kexts).
   - Add a lightweight check (in `tools/check-nami-abi.py` or `tools/layer-audit.py` / unit test) verifying that **none** of the 17 in-tree `.kext`s import any symbol from the `# --- DEPRECATED v1 compat ---` section, and test-compile the kernel with `-DNAMI_KPI_ABI_V1_COMPAT=0` (host-only compile check) to prove that cutting over to ABI v2 later builds cleanly with zero driver edits!
6. **Document the standard for contributors & future work:**
   - Update `docs/building-and-releasing-kexts.md` (and `AGENTS.md` only if needed, concisely) to document the consolidated KPI standard (`nami_kpi_dcache_op`, `nami_kpi_io_map`, Apple KPIs first, and never calling `NAMI_KPI_ABI_V1_COMPAT` symbols in new/modified kexts) plus the exact 2-step checklist for flipping `NAMI_KPI_ABI_V1_COMPAT=0` + `NAMI_KPI_ABI_VERSION=2` when ready.
7. **Host builds, unit tests, audits, and QEMU `virt`:**
   - Check `pgrep -af build.sh` before compiling XNU.
   - Build `NAMI_NO_DRIVERS=1` (`LB_SUFFIX=-nodrivers`), verify QEMU `virt` smoke test (`tools/qemu-smoke.py`), rebuild all 17 `.kext`s (`pa27 kexts`), and verify backwards compatibility by confirming prelinking succeeds cleanly with `NAMI_KPI_ABI_VERSION = 1`.
   - Build full-driver `xnu-slot-0` so `layer-audit.py --check` passes cleanly.
   - Run all audits & tests:
     - `python3 tools/layer-audit.py --check` (`call: 0`, `kpi: 0`, `hw: <=5` allowlisted).
     - `python3 tools/check-nami-abi.py --check`.
     - `python3 tools/build-device-kexts.py --all-devices --check-sync`.
     - `python3 -m unittest` on `tools/tests/` and `installer/tests/`.
     - Verify 0 deprecated-v1 imports across all 17 newly built `.kext`s and 0 overlap with `xnu/src/config/*.exports`.
8. **Live Pixel 5 RAM-boot verification (`ufsroot=userdata`):**
   - Check `pa27 holder` first; pack `NAMI_NO_DRIVERS=1` + all 17 rebuilt `.kext`s onto a post-SYS-13 `userdata` base (e.g. `r27-sys34-1`), RAM-boot via `pa27 boot`, and verify:
     - SpringBoard up, SSH responsive, all 17 `.kext`s activated (`NAMI KEXT: summary`), display/GPU (`NamiSurface`), UFS/EFS (`vnode` size ops), ADSP/modem (`kmem` / `dcache_op` / `io_map`), PMU (`xcall`), and keys (`hwclock` / `mach_absolute_time`) all functioning cleanly with zero panics.
   - Do **not** flash, do **not** push to GitHub, do **not** publish a release.
9. Record exact before/after metrics (active non-deprecated `nami_kpi.h` count vs v1-compat count, active `tools/nami-core.exports` count vs v1-compat count, `-DNAMI_KPI_ABI_V1_COMPAT=0` proof, audit/test results, live boot evidence) in the Result log.

## Done when

- **host-only:** `NAMI_KPI_ABI_VERSION` remains **`1u`** (zero ABI break for existing v1 kexts); active non-deprecated `core/nami_kpi.h` surface reduced from **34** wrappers to **<= 22**; all superseded v1 shims isolated under `#if NAMI_KPI_ABI_V1_COMPAT` + clearly marked `tools/nami-core.exports` section; **0** of the 17 in-tree `.kext`s import any deprecated v1 symbol (enforced automatically); host check confirms compiling with `NAMI_KPI_ABI_V1_COMPAT=0` succeeds cleanly with zero driver edits.
- **host-only:** `layer-audit.py --check`, `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`, `tools/qemu-smoke.py`, and Python unit tests all pass.
- **verified (userland):** Pixel 5 (`redfin`, `ufsroot=userdata`) RAM-boots the `NAMI_NO_DRIVERS=1` kernel + all 17 rebuilt `.kext`s to SpringBoard/SSH with all 17 kexts active and GPU/display/ADSP/storage/PMU/keys healthy (zero panics or regressions).

## Stop and report if

- `SYS-42` has not yet merged to `main`.
- Replacing an Apple-exported twin (`kmem_alloc`, `vnode_getattr/setattr`, `cpu_broadcast_xcall`, `mach_absolute_time`) uncovers a subtle XNU locking, tag, or header incompatibility — document it and keep that wrapper in the active v2-standard surface rather than hacking around it.
- Consolidating `sweet_surface_*` degrades display/GPU frame submission or creates awkward cross-language glue in `NamiSurface.cpp` — keep only the clean subset and report the trade-off.

## Result log
