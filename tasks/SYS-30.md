# SYS-30: Clean up remaining sweet filenames, folders, ADT strings, and dual nami boot-args/magic

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-30` (worktree `~/wt27/SYS-30`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (completes the NamiOS rename across 250+ legacy `sweet_*`/`Sweet*` files, folders, ADT strings, and dual `nami*=` boot-args/magic headers while keeping git history, paused branches, live phone userland, and the flashed fallback image 100% compatible) / 3/5 |
| Phone use | light (one RAM boot on Pixel 5 confirming full kernel + generic shim + all subsystems come up cleanly with 0 panics / 0 CRASH; boot slot untouched) |
| Owner needed | no |
| Depends on | nothing (run *before* `SYS-29` so `SYS-29` builds cleanly on the renamed tree without merge conflicts in `bsd/conf/files`, `mkpayload.py`, and `shim/loader.c`) |
| Related | `SYS-10` (done), `SYS-28` (done), `SYS-29` |
| Learnings | `kernel`, `build`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-30` renaming `xnu/src` `sweet_*`/`Sweet*` files (pure `git mv` commit first!), updating `conf/files*`, `#include`s, `ARM64_BOARD_CONFIG_NAMI`, dual `nami*=`/`sweet*=` boot-arg & `NAMIXNU`/`SWEETXNU` magic acceptance, plus `phone/sweetctl` → `phone/namictl`, `tools/agent/sweet-*` → `nami-*`, `tools/mkadt.py`, `tools/validate-repo.py`, `tools/layer-audit.allow`, and `AGENTS.md` |

## Problem

`SYS-10` renamed user-facing switches (`nami.*`), IOKit classes (`Nami*`), `NamiMetal.bundle`, and on-phone daemons
(`namictl`, `namifpcd`, `NamiFPS.dylib`, `NamiHaptics.dylib`), leaving `pa27 names --check` clean — but **254 legacy
files** still carry `sweet` in their path (`220` in `xnu/src`, `12` in `tools/agent`, `8` in `phone/sweetctl`, etc.),
`tools/validate-repo.py` prints `"ios-sweet"`, `tools/mkadt.py` emits `"redfin27-shim"` / `sweet-io` / `sweet,display`,
and `shim/` + `mkpayload.py` + `core/` only recognize `SWEETXNU`/`SWEETSHL`/`SWEETRAM` and `sweet*=` boot-args.

## Goal

Complete **Tier 1 + Tier 2** of the `sweet` → `nami` cleanup cleanly with **zero breakage** to:
- paused open branches (`SYS-04`, `SYS-06`, `GPU-47`, `GPU-49`, `GPU-50`, `FS-07`),
- the flashed boot-slot fallback (`r27-pwr27-1`),
- live on-phone userland paths (`/var/local/sweetctl/`, `sweet_*_shim.dylib`), and
- `pa27` / trace klog parsers (`SWEET ...` log prefixes).

### Explicitly IN scope
1. **Pure `git mv` commit for filenames & folders (Step 1 — ZERO content edits in this commit so git rename detection
   preserves history and lets paused branches merge cleanly!):**
   - Rename `xnu/src/bsd/dev/nami/{core,qcom,periph}/sweet_*.{c,h}` → `nami_*.{c,h}` (skipping any collision with an
     existing `nami_*.{c,h}` — e.g. check `sweet_audio.c` vs `nami_audio.h`, `sweet_battery.c` vs `nami_battery.c`,
     `sweet_fdt` etc. carefully and pick clean non-colliding `nami_*` names such as `nami_battery_drv.c` or
     `nami_qcom_gpu.c` where a `core/nami_<subsys>.c` already exists!).
   - Rename `xnu/src/osfmk/platform/nami/sweet_*.{c,h}` → `nami_*.{c,h}`.
   - Rename `xnu/src/iokit/Kernel/arm/nami/**/Sweet*.{cpp,h}` → `Nami*.{cpp,h}` (keeping the `SweetVenus` base class
     *symbol* inside `NamiVenus.cpp` until `SYS-04` merges!).
   - Rename `phone/sweetctl/` → `phone/namictl/` (keep on-phone runtime dir `/var/local/sweetctl/` intact so nothing on
     the phone breaks).
   - Rename `tools/agent/sweet-*.py` / `tools/agent/sweet*.sh` → `nami-*.py` / `nami*.sh` (leaving tiny exec wrappers or
     updating every caller across `tools/` and `docs/` cleanly).
2. **Update build files, `#include`s, audits, and `#ifdef` guards (Step 2):**
   - Update `xnu/src/bsd/conf/files`, `iokit/conf/files.arm64`, `osfmk/conf/files*`, `libkern/conf/files`, `#include`
     directives, `tools/layer-audit.allow` (update the 5 `hw` file paths — keeping `call: 0, kpi: 0`!),
     `tools/check-nami-abi.py`, `tools/tests/*`, `installer/*`, and `tools/agent/nami-names.tsv`.
   - Switch `#if defined(ARM64_BOARD_CONFIG_SWEET)` in our own `nami/` files to `#if defined(ARM64_BOARD_CONFIG_NAMI)`
     (keep `ARM64_BOARD_CONFIG_SWEET` defined as an alias in `board_config.h` so paused branches still compile cleanly).
3. **Visible legacy strings, ADT compat, and dual `nami` / `sweet` compatibility (Step 3):**
   - `tools/validate-repo.py`: replace `"ios-sweet"` banner with `"NamiOS"`.
   - `tools/mkadt.py`: emit `nami-shim` (instead of `redfin27-shim`) and add `nami-io`, `nami,display`, `nami-fbcon`,
     `nami-ufs` (keeping legacy `xiaomi,sweet` / `sweet-io` / `sweet,display` fallback matches in `NamiPlatformExpert` /
     early boot so older ADTs and newer ADTs both work!).
   - `shim/loader.c`, `shim/ramlog.c`, `tools/mkpayload.py`, and `core/nami_shimlog.c` / `core/nami_blkdev.c`: accept
     **both** `NAMIXNU`/`NAMIEND`/`NAMISHL`/`NAMIRAM`/`NAMIMIR` and legacy `SWEETXNU`/`SWEETEND`/`SWEETSHL`/`SWEETRAM`/`SWEETMIR`
     magic headers (keep emitting `SWEET*` or switch shim+kernel together while reading both so the flashed `r27-pwr27-1`
     shim and new generic shim stay 100% interoperable!).
   - Boot-args: add a clean helper (e.g. `nami_parse_boot_argn("namigpu", "sweetgpu", ...)` or equivalent) so key
     boot-args accept both `nami*=` and legacy `sweet*=` spellings without breaking existing `device.toml` / `state/`.
4. **Update `AGENTS.md`:** trim the now-completed filename/folder items from "Old names that are still right" while
   explicitly documenting what intentionally remains (`SWEET ...` klog prefixes, internal `sweet_*()` symbols,
   `/var/local/sweetctl/`, `sweet_*_shim.dylib`, `kern.sweet_venus_*` + `SweetVenus` until `SYS-04` merges).

### Explicitly OUT of scope (DO NOT break these!)
- Do **not** rename `kern.sweet_venus_{on,kernel,hevc,hevc10}` or the `SweetVenus` C++ base class symbol (`SYS-04`
  VideoToolbox plugins still look them up).
- Do **not** change `SWEET ...` klog prefixes (parsed by `pa27` and trace scripts).
- Do **not** rename internal `sweet_*()` C function/variable symbols unless touching a file anyway (avoids needless
  30k-line diff churn and merge conflicts with paused branches).
- Do **not** rename on-phone paths `/var/local/sweetctl/` or `sweet_*_shim.dylib` (would require userland redeploy on
  Pixel 5).
- Do **not** edit historical records (`tasks/archive/`, `docs/learnings/`, `docs/history/`).

## Steps

1. **Inventory collisions & execute pure `git mv` commit.**
   - Check every `sweet_*`/`Sweet*` path for any collision with an existing `nami_*`/`Nami*` path (especially in
     `bsd/dev/nami/core/` where `nami_battery.c` / `sweet_battery.c`, `nami_display.c`, `nami_gpu.c`, `nami_haptic.c`,
     `nami_log.c`, `nami_fdt.c`, etc. already exist). Document the exact mapping and commit ONLY `git mv` renames in
     commit #1 so git tracks every rename cleanly at 100% similarity.
2. **Fix all `#include`s, build tables, audit allowlists, scripts, and `#ifdef` guards.**
   - Update `conf/files*`, `#include`s, `tools/layer-audit.allow`, `tools/check-nami-abi.py`, `tools/tests/*`,
     `phone/namictl/`, `tools/agent/`, `installer/`, and `AGENTS.md`.
   - Switch `#if defined(ARM64_BOARD_CONFIG_SWEET)` → `ARM64_BOARD_CONFIG_NAMI` in our own `nami/` files (keeping the
     compatibility `#define` in `board_config.h`).
3. **Update visible strings, ADT compat, and dual `nami`/`sweet` boot-arg & wire-magic acceptance.**
   - Update `tools/validate-repo.py`, `tools/mkadt.py`, `shim/loader.c`, `shim/ramlog.c`, `tools/mkpayload.py`, and
     dual boot-arg / magic parsing in `core/`.
4. **Full host verification:**
   - Full-driver XNU build + `NAMI_NO_DRIVERS=1` link check (restore full-driver build in `xnu-slot-0` afterward per
     learning `40814549`!).
   - Rebuild generic `shim/out/Image` (zero `R_AARCH64_ABS64` relocations).
   - Run ALL audits & tests:
     - `python3 tools/layer-audit.py --check` (`call: 0, kpi: 0, hw: 5/0 new`)
     - `python3 tools/check-nami-abi.py --check` (`31/31` PASS)
     - `python3 tools/xnu-diff-audit.py --check` (PASS)
     - `python3 tools/qemu-smoke.py` (PASS, ~2.2 s, 0 panics)
     - `python3 -m pytest -q installer/tests` (PASS)
     - `python3 -m unittest discover -s tools/tests -p 'test_*.py'` (PASS)
     - `python3 tools/agent/test_sys11_board_adt.py` (PASS)
     - `python3 tools/validate-repo.py` (PASS)
     - `pa27 names --check` (no old names left)
5. **Pixel 5 RAM-boot verification (`pa27`) & merge:**
   - Acquire Pixel 5 lease, pack `r27-sys30-1` on top of `r27-sys24-1` (post-`SYS-13` base + new shim), RAM-boot on
     Pixel 5, verify `verified` boot, `nami.board.source=adt`, `nami.fdt.present=1`, display 90 Hz / touch / Wi-Fi /
     all subsystems up, 0 panics / 0 CRASH over ~5 min uptime, release lease, and merge into local `main` (do NOT push).

## Done when

- **Host:** zero `sweet_*`/`Sweet*` filenames remain under `xnu/src/bsd/dev/nami/`, `xnu/src/osfmk/platform/nami/`,
  `xnu/src/iokit/Kernel/arm/nami/`, `phone/namictl/`, and `tools/agent/` (excluding historical archives/learnings and
  intentionally retained on-phone `sweet_*_shim.dylib` sources); all 9 host audits/test suites above pass (including
  `tools/qemu-smoke.py` and `layer-audit.py --check` at `call: 0, kpi: 0`).
- **verified (driver + userland):** Pixel 5 RAM-boot of `r27-sys30-1` reaches iOS 27.3 desktop with all subsystems up
  and 0 panics / 0 CRASH over 5 min uptime (boot slot untouched).

## Stop and report if

- A `git mv` would break an external script or `state/redfin.toml` reference on the phone: keep a compatibility wrapper
  or leave the on-phone runtime path untouched and document why.
- Any `xnu/src` Apple-file diff grows unnecessarily (e.g. `bsd/conf/files` or `iokit/conf/files.arm64` should only
  change filenames in-place, adding 0 net lines).
- Never flash the boot slot or push to GitHub without explicit owner approval.

## Result log
- 2026-12-27 15:51 SYS-30/antigravity [r27-sys24-1 (B873E126)]: Step 1 done: pure git mv commit of 135 files (xnu/src/{bsd/dev,osfmk/platform,iokit/Kernel/arm}/nami, phone/namictl, tools/agent/nami-*); 6 flat-.o collisions resolved via qcom/nami_qcom_* and periph/nami_periph_*. Read learnings: build L10, L11, L12, L13; kernel L19, L20; tooling L70, L71, L72. Next: Step 2 build tables, includes, audits, and ARM64_BOARD_CONFIG_NAMI guards.
- 2026-12-27 15:54 SYS-30/antigravity [r27-sys24-1 (B873E126)]: Step 2 done: committed build tables (0 net lines), #includes, ARM64_BOARD_CONFIG_NAMI guards in nami/, layer-audit.allow, nami-names.tsv, phone/namictl, tools/agent/nami-* callers, AGENTS.md; host unit tests + layer-audit --source-only + check-nami-abi + test_nami_names all PASS. Next: Step 3 visible strings, ADT compat, and dual nami/sweet boot-arg & wire-magic compatibility.
- 2026-12-27 15:56 SYS-30/antigravity [r27-sys24-1 (B873E126)]: Step 3 done: updated validate-repo banner, mkadt.py (nami-shim, nami,board, nami,display, nami-io, /nami-fbcon, /nami-ufs + legacy fallbacks), dual NAMI*/SWEET* wire magic across shim/kernel/tools, and dual nami*=/sweet*= boot-arg resolution in bootargs.c + nami_board_dt.c. Next: Step 4 full host builds (NAMI_NO_DRIVERS=1 + full XNU + shim/out/Image) and all 9 host audits/tests.
- 2026-12-27 15:58 SYS-30/antigravity [r27-sys24-1 (B873E126)]: Step 4 done: NAMI_NO_DRIVERS=1 (37s) + full XNU_CLEAN=1 (51s, builds/xnu/task_SYS-30-0457f70789) + shim (builds/shim/task_SYS-30-0457f70789) all ok; layer-audit --check PASS (call:0, kpi:0, hw:5/0 new), check-nami-abi 31/31 PASS, xnu-diff-audit PASS, qemu-smoke PASS (2.39s driverless + 2.29s full-driver, 0 panics), installer/tests 18/18, tools/tests 25/25, test_sys11_board_adt 3/3, validate-repo PASS, pa27 names --check clean. Next: Step 5 Pixel 5 RAM-boot of r27-sys30-1 on base r27-sys24-1 + 5-min uptime check + merge.
- 2026-12-27 16:05 SYS-30/antigravity [r27-sys30-1 (8BFE1FF2)]: merged: task/SYS-30 (ee8fb9d9). Pure git mv of 135 legacy sweet*/Sweet* files/folders (222e9d4e), build tables/includes/guards/scripts/audits/AGENTS.md (0f2aecdf), visible strings/ADT compat/dual NAMI*+SWEET* wire magic/dual nami*+sweet* boot-args (0457f707). Verified (host): NAMI_NO_DRIVERS=1 + full XNU_CLEAN=1 + generic shim builds ok, layer-audit --check (call:0, kpi:0, hw:5/0), check-nami-abi 31/31, xnu-diff-audit PASS, qemu-smoke PASS (2.39s/2.29s, 0 panics), installer/tests 18/18, tools/tests 25/25, test_sys11_board_adt 3/3, validate-repo PASS, pa27 names --check clean. Verified (driver + userland): Pixel 5 RAM-boot of r27-sys30-1 (8BFE1FF2, base r27-sys24-1 + rebuilt generic shim) reached iOS 27.3 desktop with 335s uptime, 0 panics / 0 CRASH, nami.board.source=adt, nami.board.fdt_size=669424 (diff=0), 90 Hz display, Wi-Fi (192.168.1.90), Metal (NamiMetal), UFS, touch, audio/haptics, BT, NFC, Mesa all up; left r27-sys30-1 running on phone (undo: pa27 to-fastboot && pa27 boot r27-sys24-1), lease released, boot slot untouched, local main not pushed.
