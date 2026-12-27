# SYS-31: Full driver-bundle drop-in kext boot on NAMI_NO_DRIVERS=1 and OSS release packager

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-31` (worktree `~/wt27/SYS-31`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (proves Pixel 5 boots full iOS 27.3 purely from the zero-driver `NAMI_NO_DRIVERS=1` base kernel + precompiled drop-in `.kext` bundles including C++ IOKit classes, and builds a clean, reproducible OSS release pack for GitHub Releases so users can run `installer --kexts` without compiling XNU) / 4/5 |
| Phone use | medium (RAM-boot Pixel 5 with `NAMI_NO_DRIVERS=1` + drop-in driver `.kext` bundle(s), verifying 90 Hz display, Metal/GPU, UFS, touch, Wi-Fi, BT, audio/haptics, battery, NFC, Touch ID, and 5-min clean uptime; boot slot untouched) |
| Owner needed | no (publishing a GitHub Release itself is owner-only; this task builds & verifies the local release tarball + manifest) |
| Depends on | `SYS-29` (done — drop-in kext prelinker, W^X in-kernel loader, `installer --kexts`, proven with standalone `nami_panel_s6e3hc2.kext`) |
| Related | `SYS-12`, `SYS-23`, `SYS-24`, `SYS-29`, `SYS-32` |
| Learnings | `kernel`, `build`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-31` in `xnu/src/bsd/dev/nami/core/nami_kext.{h,c}` (if C++/multi-kext refinements are needed), `tools/mk-nami-kext.py`, `tools/nami-kext-link.py`, `tools/mk-release.py` (or `installer/oss_pack.py`), `installer/tests/`, and `docs/building-and-releasing-kexts.md` (`AGENTS.md` "NamiOS names and architecture") |

## Problem

`SYS-29` proved the drop-in kext prelinker, W^X in-kernel activation (`core/nami_kext.{h,c}`), QEMU `virt` kext boot,
`installer --kexts` bundling, and a real standalone C peripheral driver (`nami_panel_s6e3hc2.kext`) running live on
Pixel 5 at 90 Hz.

To finish the end-to-end **Hackintosh-style drop-in kext & community release loop**, two big gaps remain:
1. **Full driver-bundle + C++ IOKit kext proof on top of `NAMI_NO_DRIVERS=1`:** we have not yet proved booting the
   **entire** Pixel 5 / SM7250 hardware driver set (all `qcom/`, `periph/`, and C++ `iokit/Kernel/arm/nami/qcom/*.cpp`
   `OSMetaClass` drivers) purely as drop-in `.kext` bundles on top of the zero-driver `NAMI_NO_DRIVERS=1` base kernel!
   Multi-kext symbol resolution (e.g., `periph-redfin.kext` calling `qcom-sm7250.kext` helpers like GENI/TLMM/SPMI) and
   C++ IOKit `OSMetaClass` / vtable / `__mod_init_func` relocations need to be tested at full scale.
2. **One-command reproducible OSS release pack:** there is not yet a single command that produces a clean, verified
   GitHub Release artifact bundle containing:
   - board-agnostic `shim-Image.lz4`
   - generic zero-driver base kernel (`kernel.development.nami`, `NAMI_NO_DRIVERS=1`)
   - standalone `nami-kext-sdk.tar.gz` (for out-of-tree kext authors)
   - precompiled drop-in `.kext` bundles (`qcom-sm7250.kext` + `periph-redfin.kext` or equivalent)
   - `NamiMetal.bundle` + open-source phone binaries + `SHA256SUMS` + release manifest JSON (strictly passing
     `PROPRIETARY_DENY_RE` with zero Apple/Qualcomm files).

## Goal

1. **Multi-kext & C++ IOKit kext support in `tools/mk-nami-kext.py` & `tools/nami-kext-link.py`:**
   - Support compiling and prelinking **multi-file C + C++ IOKit `.kext` bundles** (including `OSMetaClass` ctors in
     `__DATA,__mod_init_func`, C++ vtables/RTTI relocations, and inter-kext dependency resolution when bundling multiple
     `.kext` files in one `mkpayload.py --kext ...` invocation, e.g. `qcom-sm7250.kext` followed by `periph-redfin.kext`).
   - Add automated host unit tests in `tools/tests/test_nami_kext.py` covering inter-kext symbol resolution and C++
     `__mod_init_func` relocation.
2. **Build & boot Pixel 5 purely from `NAMI_NO_DRIVERS=1` + drop-in `.kext` bundles:**
   - Add clean build targets (in `tools/mk-nami-kext.py` or a small manifest like `devices/redfin/kexts.toml` /
     `tools/build-device-kexts.py`) to compile the full SM7250 + Pixel 5 driver stack (`qcom/`, `periph/`,
     `iokit/Kernel/arm/nami/qcom/`) into standalone drop-in `.kext` bundle(s).
   - Prelink those `.kext` bundle(s) onto the **`NAMI_NO_DRIVERS=1` zero-driver base kernel** via `mkpayload.py --kext`
     and RAM-boot on Pixel 5 (`pa27`).
   - Confirm `nami.board.kexts` lists the loaded bundle(s), `NAMIFDT` + `nami_qcom_fdt` resolves 122/135 keys, and full
     iOS 27.3 desktop comes up with **90 Hz display, Adreno 620 Metal (`NamiMetal`), UFS APFS rootfs, touch, Wi-Fi,
     Bluetooth, audio/haptics, battery/charger, NFC, Touch ID, and 0 panics / 0 CRASH over 5 min uptime**!
3. **One-command OSS Release Packager (`pack-oss --release-pack` / `tools/mk-release.py`):**
   - Package the generic `shim-Image.lz4`, `NAMI_NO_DRIVERS=1` generic base kernel, `nami-kext-sdk.tar.gz`, prebuilt
     drop-in `.kext` packs, `NamiMetal.bundle`, and open-source phone binaries into a clean release output directory +
     tarball with `SHA256SUMS` and `release-manifest.json` (strictly checked by `PROPRIETARY_DENY_RE` + `secret-scan`).
   - Prove in an automated host test (`installer/tests/test_installer.py`) that `installer` consumes the generated
     release pack + `--kexts` cleanly end-to-end (with ABI validation passing and mismatch rejecting).

## Steps

1. **Audit C++ IOKit & inter-kext relocation requirements on host.**
   - Inspect all objects excluded by `NAMI_NO_DRIVERS=1` (`qcom/`, `periph/`, `iokit/Kernel/arm/nami/qcom/`).
   - Test compiling a C++ IOKit driver (`iokit/Kernel/arm/nami/qcom/*.cpp`) via `tools/mk-nami-kext.py` and check
     `llvm-objdump -r` for any relocation types, GOT/vtable symbols, or `OSMetaClass` constructor ordering requirements.
   - Extend `tools/nami-kext-link.py` for inter-kext symbol export/resolution (so `periph-redfin.kext` resolves symbols
     exported by `qcom-sm7250.kext` cleanly in dependency order) and any needed C++ IOKit relocations.
   - Verify with new unit tests in `tools/tests/test_nami_kext.py` + a QEMU `virt` multi-kext test (`tools/qemu-smoke.py`).

2. **Compile the full SM7250 + Pixel 5 driver stack into drop-in `.kext` bundles.**
   - Add a clean builder (`tools/build-device-kexts.py` or `tools/mk-nami-kext.py --bundle ...`) producing:
     - `qcom-sm7250.kext` (Qualcomm SoC `qcom/` + `iokit/Kernel/arm/nami/qcom/` drivers)
     - `periph-redfin.kext` (Pixel 5 board peripheral drivers in `periph/`)
     *(or a single validated split that keeps `qcom` reusable for `bramble`/`barbet` and `periph` board-specific!)*
   - Verify `tools/nami-kext-link.py check --kernel <NAMI_NO_DRIVERS_kernel> qcom-sm7250.kext periph-redfin.kext` passes
     with **0 unresolved symbols** and **0 disallowed private XNU symbols**!

3. **RAM-boot Pixel 5 purely from `NAMI_NO_DRIVERS=1` + drop-in `.kext` bundles (`pa27`).**
   - Pack `r27-sys31-1` using `NAMI_NO_DRIVERS=1` base kernel + `qcom-sm7250.kext` + `periph-redfin.kext` (base
     `r27-sys30-1` or `r27-sys29-2`, post-`SYS-13`).
   - Acquire Pixel 5 lease, RAM-boot `r27-sys31-1`, and verify:
     - `nami.board.kexts` lists the loaded kext bundle(s)
     - `nami.board.fdt_counts` shows `122` FDT-resolved keys (`diff=0`)
     - 90 Hz OLED display, Adreno 620 Metal (`NamiMetal`), UFS APFS rootfs, touch, Wi-Fi (`en0`), Bluetooth, audio,
       haptics, battery/charger, NFC, Touch ID all come up cleanly
     - `0` panics / `0` CRASH over 5+ min uptime!
   - Also verify full-driver kernel build in `xnu-slot-0` (`40814549`) so `layer-audit.py --check` (`call: 0, kpi: 0`),
     `check-nami-abi.py --check`, `xnu-diff-audit.py --check`, and `pa27 merge-check SYS-31` all pass.

4. **Build & test the OSS Release Packager (`installer/oss_pack.py` / `tools/mk-release.py`).**
   - Produce a clean release bundle (generic `shim-Image.lz4` + generic `NAMI_NO_DRIVERS=1` kernel + `nami-kext-sdk.tar.gz`
     + `kexts/{qcom-sm7250,periph-redfin}.kext` + `NamiMetal.bundle` + OSS phone binaries + `SHA256SUMS` +
     `release-manifest.json`), strictly enforcing `PROPRIETARY_DENY_RE` and zero PII/secrets.
   - Add pytest coverage in `installer/tests/test_installer.py` verifying release-pack assembly and `installer`
     consumption with `--kexts`.
   - Update `docs/building-and-releasing-kexts.md` and `installer/README.md` with the exact release-pack commands.

## Done when

- **Host:** `tools/tests/test_nami_kext.py` (including inter-kext + C++ tests), `tools/qemu-smoke.py`,
  `tools/layer-audit.py --check` (`call: 0, kpi: 0`), `tools/check-nami-abi.py --check`, `tools/xnu-diff-audit.py --check`,
  `pytest -q installer/tests`, and `tools/validate-repo.py` all pass; `nami-kext-link.py check` passes on the full
  `qcom-sm7250.kext` + `periph-redfin.kext` bundle against `NAMI_NO_DRIVERS=1`.
- **verified (driver + userland):** Pixel 5 RAM-boots **purely from `NAMI_NO_DRIVERS=1` + drop-in `.kext` bundles**
  to full iOS 27.3 desktop (90 Hz display, Metal/GPU, UFS, touch, Wi-Fi, BT, audio, haptics, battery, NFC, Touch ID)
  with **0 panics / 0 CRASH** over 5+ min uptime (boot slot untouched).

## Stop and report if

- A specific C++ IOKit class (e.g. `SweetVenus` / `SweetFramebuffer`) hits an unexpected XNU `OSMetaClass` runtime
  constraint (e.g. `OSKext` ownership pointer or `vtable` patcher assumption): document the exact crash/symbol, fix it
  cleanly in `core/nami_kext.c` if small, or report clearly if a deeper XNU libkern change is needed.
- Never flash the boot slot, push to GitHub, or publish a GitHub Release without explicit owner approval.

## Result log
- 2026-12-27 17:11 SYS-31/antigravity [r27-sys29-2 (8BAF278E)]: Started SYS-31; read learnings kernel L14-L22 (L22 W^X arm_vm_physmap_init, L17 early FDT resolvers, L19 ABI headers), build L12-L14 (L12 post-SYS-13 base, L13 NAMI_NO_DRIVERS xnu-slot-0 overwrite, L14 flat .o dir), tooling L71-L73 (L71 MKPAYLOAD_DIR, L72 QEMU -display none, L73 host kext prelinker). Audited 55 config_nami_drivers files (40 qcom, 11 periph, 4 C++ IOKit) and spotted NAMI_KEXT_MAX_XNU_INIT=256 vs ~435 STARTUP/SYSCTL/LCK declarations plus unconditional NAMI_KEXT_META in nami_panel_s6e3hc2.c. Next: test-compile C++ IOKit + qcom/periph objects and inspect relocations, symbols, and sections.
- 2026-12-27 17:33 SYS-31/antigravity [r27-sys31-1 (6A7ACE94)]: merged: task/SYS-31 (63a5db1d, commits 0be0054a + 4312d755). Full Pixel 5/SM7250 driver stack (55 sources: qcom-sm7250.kext 81695 relocs + periph-redfin.kext 12409 relocs, incl. 4 C++ IOKit OSMetaClass drivers) built & verified (driver + userland) on QEMU virt (2.34s, 0 panics) and live Pixel 5 RAM-boot r27-sys31-1 (kern.uuid 6A7ACE94, NAMI_NO_DRIVERS=1 base kernel, nami.board.kexts=periph-redfin@1.0.0,qcom-sm7250@1.0.0, fdt_resolved=122 diff=0, 90 Hz display, Adreno 620 Metal hakios-metal-probe 625 MHz 0 faults, UFS APFS rootfs, touch, Wi-Fi HTTP 200, BT, ADSP/audio, haptics, battery/charger, NFC id=4, Touch ID, 331s+ / 5.5 min uptime, 0 panics, 0 CRASH). Reproducible one-command OSS release packager (tools/mk-release.py + installer pack-oss --release-pack) verified bit-for-bit reproducible with SHA256SUMS, release-manifest.json, PROPRIETARY_DENY_RE, and secret-scan clean. All host audits & tests pass (layer-audit call:0 kpi:0, check-nami-abi 31/31, xnu-diff-audit, validate-repo, 33/33 tools/tests, 22/22 installer/tests); xnu-slot-0 restored to full-driver build. Left r27-sys31-1 RAM-running on Pixel 5 (boot slot untouched; undo via 'pa27 to-fastboot && pa27 boot r27-sys29-2'), lease released, commits left local on main (not pushed).
