# SYS-61: Limits of KPI v2: tie kexts to the kernel build they need, close the export list, and check dependencies at boot

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-61` (worktree `~/wt27/SYS-61`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (a mismatched kext is refused with a clear message, not a crash) / 3/5 |
| Phone use | light (one or two RAM boots) |
| Owner needed | yes: agree the policy after step 1 |
| Depends on | SYS-62 (it settles which kexts depend on which, and which `_nami_*` symbols exist). The build check, step 2, does not need it and can go earlier |
| Related | SYS-58, SYS-59, SYS-60 (same review), SYS-56 (KPI v2), SYS-34, SYS-39, INS-06, SYS-54 |
| Learnings | `build`, `kernel`, `tooling` |
| Visual check | no |
| Kernel changes | `core/nami_kext.{h,c}`; tools: `tools/nami-kext-link.py`, `tools/build-device-kexts.py`, `tools/agent/mkimage.py`, `installer/{bootimg,kexts}.py` |

Based on `main` at `51db5926` (v27.3-alpha5) and the 18 kexts of `release-v27.3-alpha5`.

## Problem

`NAMI_KPI_ABI_VERSION` = 2 covers one boundary: the core kernel and a driver. Four things are outside it.

1. **Our kexts depend on the exact kernel build, and nothing checks it.** They are compiled with `XNU_KERNEL_PRIVATE` and read
   private structures (for example `vp->v_type` at `nami_adsp.c:5351`). The linker compares only the KPI number. I found no
   kernel UUID check in `nami-kext-link.py` or `mkimage.py`.
2. **Every `_nami_*` symbol is allowed**, listed in `tools/nami-core.exports` or not (`load_kpi_allowlist`,
   `nami-kext-link.py:510`). So an internal helper becomes KPI by accident.
3. **The kernel does not know dependencies at boot.** If it refuses one kext, kexts already linked to it still run and call
   into a driver that never started. The installer does stop a user from removing a kext that others call.
4. **An interface without a driver is silent.** If a driver forgets to register its ops table, or `NAMI_ABI_CHECK` rejects it, the
   feature is just off. That is right when the phone lacks the chip, so no build check can tell the two apart.

Links between kexts and ops tables that cannot grow were part of this task; they moved to SYS-62 on 2026-12-28.

## Goal

A kext that does not fit its kernel or its neighbours is refused with a clear message, and third-party kexts have
a stated, checked promise about what stays stable.

## Steps

1. **Policy first (DONE 2026-12-29, host-only — all owner decisions settled).** Full 20-kext source + binary import audit, `XNU_KERNEL_PRIVATE` check, UUID vs. header-hash comparison, and stakeholder analysis: [docs/sys61-kext-policy.md](../docs/sys61-kext-policy.md).
   - **Two classes (KPI ABI stays `2`):**
     - **Portable** (`class = "portable"`): public XNU headers + NamiOS `core/` headers only, **no** `XNU_KERNEL_PRIVATE`/`KERNEL_PRIVATE` or `PrivateHeaders`, closed KPI export list; tied only to `NAMI_KPI_ABI_VERSION = 2` (never needs rebuilding across KPI v2 kernel updates). Default for third-party SDK kexts.
     - **Build-bound** (`class = "build-bound"`): allowed `XNU_KERNEL_PRIVATE` and private XNU headers; tied to one kernel build's `LC_UUID` via a separate `__DATA_CONST,__nami_build_id` section (with a 1-byte stamp-kind tag so a header hash can be added later without bumping KPI v2) + `NAMI_KEXT_F_BUILD_BOUND` bit in `nami_kext_meta.flags` (keeping `nami_kext_meta` at 96 bytes).
   - **Sorting of all 20 registry kexts (verified against sources and built `.kext` imports):**
     - **5 portable now** (0 private struct uses): `QcomSM7150Profile`, `QcomSM8150Profile`, `QcomSM7250Profile`, `NamiPanelS6E3HC2`, `NamiRT5514` (swap `_delay_for_interval` on the last two and list their `core/` exports).
     - **5 peripheral kexts to migrate to portable in follow-up cleanup** (no private struct derefs; only `LCK_MTX_DECLARE`/`SYSCTL_*`/`sched_prim`/`kalloc_type`/`PE_parse_boot_argn`): `NamiTouchSecTS`, `NamiAmpCS35L41`, `NamiHapticDRV2624`, `NamiNFCST54J`, `NamiFPC` (`depends = []` after SYS-64).
     - **10 genuinely build-bound** (private XNU struct/header/vtable deps): `NamiCoreCrypto`, `NamiAMFI`, `NamiPMICQcom`, `QcomSoC`, `QcomAdrenoA6xx`, `QcomDisplayMDSS`, `QcomAudioADSP`, `QcomCameraVenus`, `QcomModemIPA`, `QcomWCN399x`.
2. **Build check & two-class enforcement (DONE 2026-12-29, host-only + verified (driver) on Pixel 5).**
   - Added `class = "portable" | "build-bound"` to all 20 `kexts/**/kext.toml` (10 portable, 10 build-bound; SDK default: `portable`).
   - Stripped `-DXNU_KERNEL_PRIVATE`, `-DKERNEL_PRIVATE`, `-DPRIVATE`, `-I Kernel.framework/PrivateHeaders`, and `EXPORT_HDRS` from `portable` builds in `tools/mk-nami-kext.py`.
   - Added `NAMI_KEXT_F_BUILD_BOUND`/`NAMI_KEXT_F_PORTABLE` and 48-byte `struct nami_build_id_record` (`__DATA_CONST,__nami_build_id`, 1-byte `kind=1` for 16-byte kernel `LC_UUID`, keeping `nami_kext_meta` at 96 bytes and KPI ABI v2) plus `nami_kext_kernel_build_policy = 1` in `core/nami_kext.{h,c}` and `class` + `kernel_uuid` in `kexts-manifest.json`.
   - Enforced `LC_UUID` matching and the alpha5 transition rule (strict on post-SYS-61 kernels, compatible on unstamped alpha5 kernels) in `tools/nami-kext-link.py`, `tools/agent/mkimage.py`, and `installer/{bootimg,kexts}.py`, preserving the `SYS-39` `--only` fast loop.
3. **Export list & portable peripheral migration (DONE 2026-12-29, host-only + verified (driver) on Pixel 5).** Removed the `_nami_*` and `_sysctl__nami_*` wildcards from `load_kpi_allowlist()` in `tools/nami-kext-link.py`, added portable-only public Apple export enforcement, explicitly listed all legitimate `core/` exports in `tools/nami-core.exports`, added small public `core/nami_kpi` helpers (`nami_kpi_sleep_ms`, `nami_kpi_delay_us`, `NAMI_SYSCTL_REGISTER`), and migrated all 10 portable kexts (the 3 SoC profiles + `NamiPanelS6E3HC2`, `NamiRT5514`, `NamiTouchSecTS`, `NamiAmpCS35L41`, `NamiHapticDRV2624`, `NamiNFCST54J`, `NamiFPC`) to build cleanly as `class = "portable"`.
4. **Dependencies at boot (DONE 2026-12-29, host-only + verified (driver) on Pixel 5).** Added `NAMI_KEXT_MANIFEST_F_DEPS` (`uint64_t dep_mask[count]` following `entries[count]`, covered by `manifest_crc32`, keeping `nami_kext_manifest == 64 B` and `nami_kext_entry == 240 B`, legacy `flags=0` for alpha5 kernels), transitive dependency-refusal skipping before FDT/W^X/startup in `core/nami_kext.c` (`NAMI KEXT: skipped <name>@<ver> (dependency <dep> was refused)`), and `namikextrefuse=` boot-arg test hook.
5. **Interface list at boot (DONE 2026-12-29, host-only + verified (driver) on Pixel 5).** Added `core/nami_iface.{h,c}`, hooked `NAMI_ABI_ADOPT` / `nami_amfi_register_policy_init` / `nami_dpu_register` / `nami_startup_run`, added tail-call-safe `nami_iface_decline()` (`nami_iface_decline_at`) for chip-absent declines, exposed read-only `nami.debug.ifaces` and klog `NAMI IFACE: summary`, declared `provides = [...]` in all 20 `kext.toml` manifests, and added `tools/check-kext-ifaces.py`.
6. **Docs & SDK (DONE 2026-12-29, host-only).** Updated `docs/building-and-releasing-kexts.md` and `tools/kext-sdk/README.md` (`default_class = "portable"`, closed public `kpi-exports.txt`, `LC_UUID` build-binding, boot deps, and interface auditing).

## Owner decisions

- **2026-12-29 — Kext class policy & 20-kext sorting:** *"Two classes: 5 ready kexts portable now + migrate 5 convertible peripheral kexts to portable (10 portable, 10 build-bound); SDK defaults to portable"*.
  - **Portable now (5):** `QcomSM7150Profile`, `QcomSM8150Profile`, `QcomSM7250Profile`, `NamiPanelS6E3HC2`, `NamiRT5514`.
  - **Migrate to portable in follow-up cleanup (5):** `NamiTouchSecTS`, `NamiAmpCS35L41`, `NamiHapticDRV2624`, `NamiNFCST54J`, `NamiFPC`.
  - **Stay build-bound (10):** `NamiCoreCrypto`, `NamiAMFI`, `NamiPMICQcom`, `QcomSoC`, `QcomAdrenoA6xx`, `QcomDisplayMDSS`, `QcomAudioADSP`, `QcomCameraVenus`, `QcomModemIPA`, `QcomWCN399x`.
- **2026-12-29 — Build-bound check & kernel-update re-downloads:** *"Tie build-bound kexts to Kernel LC_UUID (users re-download matching 10 build-bound kexts with each kernel update; portable kexts stay unchanged)"*.
- **2026-12-29 — `v27.3-alpha5` unstamped kexts:** *"Strict on new post-SYS-61 kernels, compatible on existing alpha5 kernels"*.

## Done when

- Host: tests show a refusal for the wrong kernel build, an unlisted `_nami_*` symbol, and a
  missing dependency. All device packs build and link.
- verified (driver) on a Pixel 5: the 18 kexts load; with one kext refused on purpose, those that need it do not start and the
  phone does not panic.
- verified (driver) on a Pixel 5: the interface list matches what the 18 kexts say they provide. With one registration removed on
  purpose, the tool names that interface and kext.

## Stop and report if

- A change needs `NAMI_KPI_ABI_VERSION` = 3 or breaks kexts already released for alpha5.
- The build check would force users to download every kext again for each kernel update: that is the owner's choice.

## Result log
- 2026-12-29 00:05 SYS-61/antigravity [r27-sys62-5 (A9AC7C6D)]: step 1 proposal committed (docs/sys61-kext-policy.md + tasks/SYS-61.md, host-only). OWNER ACTION: decide two-class kext policy + 20-kext sorting, then kernel UUID vs header-hash and alpha5 transition. Learnings read: build L24-L33 (L29 weak stubs, L30-L31 mkimage/merge-check), kernel, tooling L1-L8.
- 2026-12-29 00:15 SYS-61/antigravity [r27-sys62-noscan (A9AC7C6D)]: step 1 settled (host-only): owner approved two-class policy (5 portable now + migrate 5 peripheral kexts to portable, 10 build-bound, SDK default portable), Kernel LC_UUID build stamp, and strict-on-new/compatible-on-alpha5 transition. Steps 2-6 wait for SYS-62 and SYS-64. [no new learnings: owner decisions recorded; kernel mechanism learning already logged on previous checkpoint]
- 2026-12-29 01:52 SYS-61/antigravity [r27-sys61-2 (09E92C44)]: Steps 2-6 implemented and verified (host-only + verified (driver) on Pixel 5, branch task/SYS-61 at 284f0298). Two-class kexts (10 portable, 10 build-bound; __nami_build_id LC_UUID + alpha5 transition), closed export list (535 core symbols in tools/nami-core.exports, zero _nami_* wildcards), boot dependency refusal (NAMI_KEXT_MANIFEST_F_DEPS + namikextrefuse=), boot interface registry (nami.debug.ifaces + NAMI IFACE summary + tools/check-kext-ifaces.py), docs & SDK updated. Host: 71/71 tools/tests, 194/194 installer/tests, all 5 device packs built & prelink-verified, check-nami-abi/layer-audit/check-sync/xnu-diff-audit PASS, QEMU virt normal + namikextrefuse=QcomSoC (7 dependents skipped) PASS. Pixel 5 RAM boots (verified (driver), 0 panics/CRASH): r27-sys61-2 (09E92C44, 18/18 kexts loaded, check-kext-ifaces --live 55 ok / 0 missing, left running on phone); r27-sys61-3-dep (refused NamiDepP -> NamiDepC skipped:dep:NamiDepP, 0 startup runs, 0 panics); r27-sys61-4-iface (removed nami_haptic_register -> check-kext-ifaces --live exit 1, MISSING nami_haptic_ops from NamiHapticDRV2624). Ready for owner review/merge to main (not merged, not pushed).
- 2026-12-29 01:59 SYS-61/antigravity [r27-sys61-2 (09E92C44)]: merged: task/SYS-61 (6a49bc41, merge 3080bd55) into main on owner approval. Steps 1-6 complete: two-class kexts (10 portable, 10 build-bound, __nami_build_id LC_UUID + alpha5 transition), closed core/ export list (535 symbols, zero _nami_* wildcards), boot dependency refusal (NAMI_KEXT_MANIFEST_F_DEPS + namikextrefuse=), boot interface list (nami.debug.ifaces + NAMI IFACE summary + tools/check-kext-ifaces.py), docs & SDK updated. Verified (host-only + verified (driver) on Pixel 5 r27-sys61-2/3-dep/4-iface; full monolithic layer-audit 0 violations, check-nami-abi, all-devices check-sync/check-versions, 71/71 tools/tests, 194/194 installer/tests). Left local on main (not pushed); Pixel 5 running clean r27-sys61-2. [no new learnings: Merge commit only; kernel mechanism learning already recorded at close-out before owner review.]
