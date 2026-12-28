# SYS-61: Limits of KPI v2: tie kexts to the kernel build they need, close the export list, and check dependencies at boot

| | |
|---|---|
| State | todo |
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

1. **Policy first.** Propose two classes: *portable* kexts (public KPI only, tied to the KPI number) and *build-bound* kexts
   (private headers, tied to the kernel build). Decide which of the 20 registry kexts are which. Get the owner's agreement.
2. **Build check.** Record the kernel UUID, or a hash of the private headers if that proves better, in each build-bound kext's
   manifest entry; compare it in the linker, `mkimage.py` and the installer. Keep the fast loop of SYS-39 working: a kext
   rebuilt alone must still fit the cached kernel it was built for.
3. **Export list.** Allow only `_nami_*` symbols that are listed, and list the ones in use.
4. **Dependencies at boot.** Put each kext's dependencies in the boot manifest. If a kext is refused, do not start the ones
   that need it, and log one line for each.
5. **Interface list at boot.** Record for each `core/` interface whether a driver registered, which kext it came from, and whether a
   table was rejected and why. Show it in one read-only `nami.debug.*` switch and one klog summary. Each kext says in its
   `kext.toml` which interfaces it provides; a tool compares that with the list from the phone and names what is missing. A driver
   that declined because its chip is absent must show as "declined", not as an error.
6. Update `docs/building-and-releasing-kexts.md` and the SDK.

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

