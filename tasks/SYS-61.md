# SYS-61: Limits of KPI v2: tie kexts to the kernel build they need, close the export list, and check dependencies at boot

| | |
|---|---|
| State | blocked |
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

1. **Policy first (proposal written 2026-12-28, host-only; awaiting owner's choices).** Full 20-kext source + binary import audit, `XNU_KERNEL_PRIVATE` check, UUID vs. header-hash comparison, and stakeholder analysis: [docs/sys61-kext-policy.md](../docs/sys61-kext-policy.md).
   - **Two classes (KPI ABI stays `2`):**
     - **Portable** (`class = "portable"`): public XNU headers + NamiOS `core/` headers only, **no** `XNU_KERNEL_PRIVATE`/`KERNEL_PRIVATE`, closed KPI export list; tied only to `NAMI_KPI_ABI_VERSION = 2` (never needs rebuilding across KPI v2 kernel updates).
     - **Build-bound** (`class = "build-bound"`): allowed `XNU_KERNEL_PRIVATE` and private XNU headers; tied to one kernel build via an optional `__DATA_CONST,__nami_build_id` section (keeping `nami_kext_meta` at 96 bytes).
   - **Sorting of all 20 registry kexts (verified against sources and built `.kext` imports):**
     - **5 portable today** (0 private struct uses): `QcomSM7150Profile`, `QcomSM8150Profile`, `QcomSM7250Profile`, `NamiPanelS6E3HC2`, `NamiRT5514`.
     - **5 peripheral kexts convertible to portable with small cleanup** (no private struct derefs; only `LCK_MTX_DECLARE`/`SYSCTL_*`/`sched_prim`/`kalloc_type`): `NamiTouchSecTS`, `NamiAmpCS35L41`, `NamiHapticDRV2624`, `NamiNFCST54J`, `NamiFPC` (`depends = []` after SYS-64).
     - **10 genuinely build-bound** (private XNU struct/header/vtable deps): `NamiCoreCrypto`, `NamiAMFI`, `NamiPMICQcom`, `QcomSoC`, `QcomAdrenoA6xx`, `QcomDisplayMDSS`, `QcomAudioADSP`, `QcomCameraVenus`, `QcomModemIPA`, `QcomWCN399x`.
   - **Owner decision (2026-12-29, kext class policy):** Chose Option 1 — *"Two classes: 5 ready kexts portable now + migrate 5 convertible peripheral kexts to portable (10 portable, 10 build-bound); SDK defaults to portable"*.
   - **Open owner decision (remaining):** choose Kernel `LC_UUID` vs. private-header hash (which decides whether users re-download build-bound kexts on every kernel update) and how to handle unstamped `v27.3-alpha5` kexts.
2. *(Waits for owner's choice + SYS-62 & SYS-64; NOT started yet.)* **Build check.** Record the chosen build stamp (kernel UUID or private-header hash) in each build-bound kext's `__nami_build_id` section and manifest entry; compare it in the linker, `mkimage.py` and the installer. Keep the fast loop of SYS-39 working: a kext rebuilt alone must still fit the cached kernel it was built for.
3. *(Waits for SYS-62 & SYS-64.)* **Export list.** Allow only `_nami_*` symbols that are listed, and list the ones in use.
4. *(Waits for SYS-62 & SYS-64.)* **Dependencies at boot.** Put each kext's dependencies in the boot manifest. If a kext is refused, do not start the ones that need it, and log one line for each.
5. *(Waits for SYS-62 & SYS-64.)* **Interface list at boot.** Record for each `core/` interface whether a driver registered, which kext it came from, and whether a table was rejected and why. Show it in one read-only `nami.debug.*` switch and one klog summary. Each kext says in its `kext.toml` which interfaces it provides; a tool compares that with the list from the phone and names what is missing. A driver that declined because its chip is absent must show as "declined", not as an error.
6. *(Waits for steps 2–5.)* Update `docs/building-and-releasing-kexts.md` and the SDK.

## Owner decisions

- **2026-12-29 — Kext class policy & 20-kext sorting:** *"Two classes: 5 ready kexts portable now + migrate 5 convertible peripheral kexts to portable (10 portable, 10 build-bound); SDK defaults to portable"*.
  - **Portable now (5):** `QcomSM7150Profile`, `QcomSM8150Profile`, `QcomSM7250Profile`, `NamiPanelS6E3HC2`, `NamiRT5514`.
  - **Migrate to portable in follow-up cleanup (5):** `NamiTouchSecTS`, `NamiAmpCS35L41`, `NamiHapticDRV2624`, `NamiNFCST54J`, `NamiFPC`.
  - **Stay build-bound (10):** `NamiCoreCrypto`, `NamiAMFI`, `NamiPMICQcom`, `QcomSoC`, `QcomAdrenoA6xx`, `QcomDisplayMDSS`, `QcomAudioADSP`, `QcomCameraVenus`, `QcomModemIPA`, `QcomWCN399x`.
- *(Pending: Kernel `LC_UUID` vs. private-header hash / kernel-update re-downloads, and `v27.3-alpha5` transition rule.)*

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
