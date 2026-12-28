# SYS-61: Limits of KPI v2: calls between kexts have no version, and kexts are not tied to the kernel build they need

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-61` (worktree `~/wt27/SYS-61`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (a mismatched kext is refused with a clear message, not a crash) / 2/5 for the build check, 4/5 for versioned calls between kexts |
| Phone use | light (one or two RAM boots) |
| Owner needed | yes: agree the policy after step 1 |
| Depends on | SYS-58 (both change `tools/nami-kext-link.py`) |
| Related | SYS-58, SYS-59, SYS-60 (same review), SYS-56 (KPI v2), SYS-34, SYS-39, INS-06, SYS-54 |
| Learnings | `build`, `kernel`, `tooling` |
| Visual check | no |
| Kernel changes | `core/nami_kext.{h,c}`, new or extended ops tables in `core/`; tools: `tools/nami-kext-link.py`, `tools/build-device-kexts.py`, `tools/agent/mkimage.py`, `installer/{bootimg,kexts}.py` |

Based on `main` at `51db5926` (v27.3-alpha5) and the 18 kexts of `release-v27.3-alpha5`.

## Problem

`NAMI_KPI_ABI_VERSION` = 2 covers one boundary: the core kernel and a driver. Four things are outside it, and a fifth
makes it stiffer than it needs to be.

1. **Calls between kexts have no version.** They are plain symbols. `QcomDisplayMDSS` and `QcomAdrenoA6xx` need each other
   (34 and 11 symbols), as do `QcomModemIPA` and `QcomAudioADSP` (7 and 6). Neither half of a pair can be replaced or left
   out alone. `NamiFPC` (18) and `NamiPMICQcom` (12) call `QcomSoC` directly, which is documented as intended. If a function
   keeps its name but changes its arguments, everything links and then fails on the phone.
2. **Our kexts depend on the exact kernel build, and nothing checks it.** They are compiled with `XNU_KERNEL_PRIVATE` and read
   private structures (for example `vp->v_type` at `nami_adsp.c:5351`). The linker compares only the KPI number. I found no
   kernel UUID check in `nami-kext-link.py` or `mkimage.py`.
3. **Every `_nami_*` symbol is allowed**, listed in `tools/nami-core.exports` or not (`load_kpi_allowlist`,
   `nami-kext-link.py:510`). So an internal helper becomes KPI by accident.
4. **The kernel does not know dependencies at boot.** If it refuses one kext, kexts already linked to it still run and call
   into a driver that never started. The installer does stop a user from removing a kext that others call.
5. **An ops table cannot grow.** `NAMI_ABI_CHECK` (`core/nami_abi.h:95`) wants the exact `struct_size`. One new callback at the
   end of a table makes a new kernel reject every released kext that registers the old one, so each addition needs a new table.

## Goal

A kext that does not fit its kernel or its neighbours is refused before boot with a clear message, and third-party kexts have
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
5. **Calls between kexts.** Start with a check that records each pair's symbols and versions and refuses a mismatch. Then
   replace the mutual pairs, Display/Adreno and then Modem/Audio, with versioned `NAMI_ABI_HEADER` ops tables in `core/`.
   Watch the cost on hot display and GPU paths. Split this into its own task if it grows.
6. **Growing tables.** Decide whether the kernel accepts a shorter table of the same version and treats the missing callbacks as
   absent. Every reader must then check the size, or the kernel copies the table into a full-size one filled with zeros.
7. Update `docs/building-and-releasing-kexts.md` and the SDK.

## Done when

- Host: tests show a refusal for the wrong kernel build, an unlisted `_nami_*` symbol, a missing dependency, and a
  mismatched pair of kexts. All device packs build and link.
- verified (driver) on a Pixel 5: the 18 kexts load; with one kext refused on purpose, those that need it do not start and the
  phone does not panic.
- After step 5: the display works without the GPU kext as far as the hardware allows, or the reason why not is written down.

## Stop and report if

- A change needs `NAMI_KPI_ABI_VERSION` = 3 or breaks kexts already released for alpha5.
- The build check would force users to download every kext again for each kernel update: that is the owner's choice.

## Result log

