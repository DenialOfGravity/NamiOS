# SYS-39: Kext-aware merge gate and fast kext-only edit-boot-merge loop

| | |
|---|---|
| State | done |
| Owner | SYS-39/antigravity |
| Branch | `task/SYS-39` (worktree `~/wt27/SYS-39`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (drops the driver/kext edit -> boot -> merge loop from full ~45 s XNU recompiles down to ~2–5 s drop-in `.kext` rebuilds while preserving the exact same boot-verified and KPI/layer-audited merge guarantees) / 2/5 |
| Phone use | none (100% host-only tooling + unit tests in `tools/`; zero `xnu/src/` edits; optional live Pixel 5 smoke test only if idle, not required) |
| Owner needed | optional (only if applying the final 5-line guarded `tools/hooks/pre-merge-commit` update; prepare an exact verified patch/one-liner for the owner if guarded) |
| Depends on | `SYS-38` (central `kexts/` registry & updated `tools/build-device-kexts.py`) |
| Related | `SYS-29`, `SYS-31`, `SYS-33`, `SYS-34`, `SYS-38` |
| Learnings | `tooling`, `build` |
| Visual check | no |
| Kernel changes | none (zero changes to `xnu/src/`) |

## Problem

Even though NamiOS now runs all 17 modular drivers as drop-in `.kext` bundles on top of a cached zero-driver
`NAMI_NO_DRIVERS=1` base kernel (and individual kexts compile in 0.2–4.0 s via `pa27 kexts --only <Name>`), the
current merge gate still forces a full monolithic XNU build in two places:

1. **`pa27 merge-check` (`tools/agent/track.py:verified_images()` / `merge_check()`):**
   - Only reads the base kernel's `build source <sha>` from the booted image's `README.txt`.
   - If a branch edits only a driver kext (e.g. `xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c`), rebuilds the
     `.kext` in <1 s, packs it onto the cached `NAMI_NO_DRIVERS=1` base kernel via `MKIMAGE_KEXTS`, and boots it
     `verified` on the Pixel 5, `README.txt` has the older base kernel `source` SHA and no `kexts_source` SHA — so
     `merge-check` refuses the merge unless XNU itself is recompiled.

2. **`tools/layer-audit.py --check` (invoked by `tools/hooks/pre-merge-commit`):**
   - Always reads `.o` files from `~/redfin27-build/work/xnu-slot-*/` (a monolithic full-driver XNU build).
   - Even when a branch only changed kext-owned files (which cannot introduce a `core -> driver` `call` edge because
     `core/` was untouched), agents currently have to rebuild full-driver XNU in `xnu-slot-0` just to satisfy
     `layer-audit.py --check`.

## Goal

Keep the merge rule 100% strict — **zero unbooted kernel/kext changes and zero unaudited KPI/layer violations** — while
making both `merge-check` and `layer-audit.py` cleanly kext-aware:

1. **Provenance in `kexts-manifest.json` (`tools/build-device-kexts.py`):**
   - Record `git_sha` (full 40-char HEAD SHA of the repo/worktree used to build), `dirty` (`bool` — whether any
     tracked source in the built kexts had uncommitted edits at build time), and `kext_sources` (`{kext_name: [repo_rel_paths...]}`)
     in `kexts-manifest.json`.
   - Keep `--only <KextName>` incremental rebuilds fast: when updating an existing `--out` directory containing the
     other `.kext`s, preserve the existing unmodified kext entries in `kexts-manifest.json` (or mark per-kext
     `git_sha` + `dirty` cleanly so `mkimage.py` knows the exact commit SHA of every bundled `.kext`!).

2. **Kext provenance in boot image `README.txt` (`tools/agent/mkimage.py`):**
   - When `MKIMAGE_KEXTS` is set, read `kexts-manifest.json` (if present alongside the `.kext`s) and write a structured
     `kexts_meta` (or `kexts_source <sha> clean|dirty` + `kexts_files ...` or copy `KEXTS-MANIFEST.json` into the
     image directory, parallel to `TRAIN-MANIFEST.json`) into `P/NAME/` so `track.py` can inspect exact per-kext commit
     SHAs and covered source paths!
   - Never accept `dirty: true` kext builds as satisfying `merge-check` (uncommitted edits must be committed and rebuilt
     cleanly, matching `build.sh xnu`'s committed-ref guarantee).

3. **Kext-aware `merge_check()` (`tools/agent/track.py`):**
   - Partition a task's changed `xnu/src/` files (`task_kernel_files(tid, sha)`) into:
     - **Base-kernel files:** any file NOT belonging to an external kext in the booted image's `KEXTS-MANIFEST.json`
       (e.g. `core/`, `osfmk/`, general `iokit/`, Apple files). These MUST match the booted image's base kernel
       `source <base_sha>` (`git diff --quiet base_sha sha -- <base_files>`).
     - **Kext-covered files:** any file belonging to a clean (`dirty == false`) `.kext` recorded in the booted image's
       `KEXTS-MANIFEST.json`. These pass if they match EITHER the booted image's base kernel `source` (monolithic boot)
       OR that kext's recorded `git_sha` (`git diff --quiet kext_sha sha -- <kext_files>`)!
   - Preserve 100% backward compatibility with monolithic boots (`KEXTS-MANIFEST.json` absent -> behaves identically
     to today).
   - Clear diagnostic output explaining which files were verified via the base kernel vs. via drop-in kexts (and which
     specific base or kext files still lack a verified boot if refused).

4. **Kext-only audit mode in `tools/layer-audit.py`:**
   - Add `--kexts DIR` (and/or `--kext-only` check mode) to `tools/layer-audit.py` so when a branch only changed
     external-kext files (zero changes to `core/`, `osfmk/`, general `iokit/`, or Apple files):
     - `hw` runs source-only on all changed driver sources,
     - `kpi` + `qcom -> periph` cross-import checks run directly on the compiled `.kext` Mach-Os using `nami-kext-link.py`
       (zero unresolved symbols, zero disallowed private XNU symbols, zero `qcom -> periph` calls),
     - `call` is verified trivially clean (no base-kernel files changed).
   - When any base-kernel file changed, full `layer-audit.py --check` against `xnu-slot-*` remains required as today.

5. **Fast agent helper + hook patch (without touching guarded files):**
   - Add `pa27 kexts --check-merge` or document the fast kext-only workflow in `AGENTS.md` / `tools/agent/pa` once
     verified (`pa27 kexts --only <Kext>` -> `MKIMAGE_KEXTS=... pa27 mkimage ...` -> `pa27 boot ...` -> `pa27 merge-check`).
   - Do **not** directly edit guarded `tools/hooks/pre-merge-commit`; instead, print/attach a tiny verified patch for
     the owner to apply if they want `pre-merge-commit` to automatically use `layer-audit.py --kexts` on kext-only
     branches.

## Steps

1. **Extend `tools/build-device-kexts.py` `kexts-manifest.json`:**
   - Capture per-kext `{name, filename, sha256, git_sha, dirty, sources}` cleanly (handling `--only` updates into an
     existing directory without losing sibling kexts' metadata).
2. **Record `KEXTS-MANIFEST.json` in `tools/agent/mkimage.py`:**
   - Copy/write verified `KEXTS-MANIFEST.json` into `P/NAME/` whenever `MKIMAGE_KEXTS` is used (and verify each listed
     `.kext` SHA-256 matches the actual `.kext` packed by `mkpayload.py`, preventing stale manifest spoofing).
3. **Update `verified_images()` and `merge_check()` in `tools/agent/track.py`:**
   - Support hybrid/kext-only verification using `KEXTS-MANIFEST.json` (rejecting `dirty: true` kexts, refusing if any
     base-kernel file differs from the booted kernel's `source`, and accepting clean kext-only boots).
   - Add thorough unit tests in `tools/agent/test_track_kext_merge.py` (or `tools/tests/test_nami_kext.py`) covering:
     - monolithic boot pass & stale-file refuse (regression check),
     - kext-only change booted via `KEXTS-MANIFEST.json` on an older `NAMI_NO_DRIVERS=1` base kernel -> PASS,
     - kext-only change with `dirty: true` -> REFUSED,
     - kext-only change with a further commit after the kext boot -> REFUSED,
     - mixed base-kernel + kext change where only the kext was rebuilt (old base kernel) -> REFUSED.
4. **Add `--kexts DIR` audit mode to `tools/layer-audit.py`:**
   - Audit `.kext` Mach-Os directly for `kpi` (via `nami-kext-link.py`) + `qcom -> periph` + source-only `hw`, with
     unit tests in `tools/tests/test_nami_kext.py`.
5. **Run all host audits & tests, update `AGENTS.md` (if needed), prepare optional `pre-merge-commit` owner patch, merge & close.**

## Done when

- `tools/build-device-kexts.py`, `tools/agent/mkimage.py`, and `tools/agent/track.py` implement and pass unit tests for
  tamper-checked, dirty-refusing, kext-aware `merge-check` (accepting clean kext-only boots on an older
  `NAMI_NO_DRIVERS=1` base kernel, refusing stale/dirty/base-kernel mismatches).
- `tools/layer-audit.py --check --kexts DIR` verifies kext-only changes directly against `.kext` Mach-Os without
  needing a full monolithic `xnu-slot-0` rebuild.
- All existing host tests (`tools/tests`, `tools/agent/test_*.py`, `installer/tests`, `validate-repo.py`,
  `check-nami-abi.py --check`, `build-device-kexts.py --all-devices --check-sync`) pass with zero changes to
  `xnu/src/` or guarded `tools/hooks/*`.

## Stop and report if

- `SYS-38` has not yet merged into `main`: wait for `SYS-38` to merge before editing `tools/build-device-kexts.py` so
  there is no merge conflict.
- Never edit guarded `tools/hooks/*` directly; never flash the phone or push to GitHub without owner approval.

## Result log
- 2026-12-27 22:32 SYS-39/antigravity [r27-sys04-6 (1E01442F)]: started host-only work in ~/wt27/SYS-39 on task/SYS-39; read learnings tooling L73-L75, L77, L79 and build L9 (SYS-04 holds exclusive phone lease so using PA_ACTOR until idle); inspected build-device-kexts.py, mkimage.py, track.py, layer-audit.py, nami-kext-link.py; next: implement kext provenance in build-device-kexts.py and mkimage.py
- 2026-12-27 22:42 SYS-39/antigravity [r27-sys04-7 (1E01442F)]: merged: task/SYS-39 (2c15a619, merge 8af26544); host-only verified: build-device-kexts.py --all-devices --check-sync (17 registry kexts, 5 devices), validate-repo.py (160 py / 47 sh), check-nami-abi.py --check, layer-audit.py --check --source-only and --kexts, xnu-diff-audit.py --check, tools/tests (52/52), tools/agent/test_*.py (80/80 incl. test_track_kext_merge.py 11/11 and test_layer_audit.py 12/12), installer/tests (24/24); zero xnu/src or tools/hooks edits; optional pre-merge-commit patch verified for owner
