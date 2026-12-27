# SYS-29: Drop-in kext prelinker, in-kernel kext activation, and installer kext-bundling pipeline

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-29` (worktree `~/wt27/SYS-29`) |
| Priority | tier 3 of 4 |
| Value / complexity | 5/5 (turns NamiOS into a true drop-in kext platform: users assemble a bootable image + TWRP ZIP in `installer/` from a generic NamiOS base kernel + generic shim + user-dropped `.kext` driver packs + `device.toml` + Apple IPSW without ever compiling XNU) / 4/5 |
| Phone use | medium (early stages run purely on host + QEMU `virt` via `tools/qemu-smoke.py`; final verification RAM-boots Pixel 5 with a separately compiled driver `.kext` bundled onto a generic base kernel; boot slot untouched) |
| Owner needed | no (optional hands-on test if testing full `redfin-drivers.kext` bundle on Pixel 5) |
| Depends on | `SYS-12` (done), `SYS-19` (done), `SYS-23` (done — versioned `NAMI_ABI_HEADER` + `nami_kpi_abi_version()`), `SYS-24` (done — `NAMI_NO_DRIVERS=1` QEMU `virt` boot proof), `SYS-28` (done — generic ARM64 boot shim) |
| Related | `SYS-12`, `SYS-18`, `SYS-23`, `SYS-24`, `SYS-28` |
| Learnings | `kernel`, `build`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-29` in `xnu/src/bsd/dev/nami/core/nami_kext.{h,c}`, `xnu/src/bsd/dev/nami/core/nami_startup.{h,c}`, `xnu/src/bsd/dev/nami/core/nami_fdt.{h,c}`, minimal early-VM mapping hook in `xnu/src/osfmk/arm64/arm_vm_init.c`, plus host tooling (`tools/nami-kext-link.py`, `tools/mkpayload.py`, `tools/mk-nami-kext.py`) and `installer/` (`cli.py`, `builder.py`, `oss_pack.py`, `server.py`, `web/`, `tests/`) (`AGENTS.md` "NamiOS names and architecture") |

## Problem

`SYS-11`–`SYS-28` completed every prerequisite for a modular, kext-based NamiOS:
- `NAMI_NO_DRIVERS=1` compiles and boots cleanly on QEMU `virt` in 2.26 s (`0/52` hardware drivers, 0 panics).
- Reverse calls and unexported KPI calls are `0` (`tools/layer-audit.py`: `call: 0, kpi: 0`).
- All `31/31` `core/nami_*.h` registration structs carry versioned `NAMI_ABI_HEADER` (`abi_version` + `struct_size`)
  paired with `nami_kpi_abi_version()` (`tools/check-nami-abi.py`).
- `shim/out/Image` is a single board-agnostic ARM64 boot binary.
- `ld64 -arch arm64 -kext` already links standalone driver objects cleanly.

However, **all drivers are still statically linked into `kernel.development.nami` at XNU build time.** There is no way
yet for a device porter to ship a precompiled `.kext` (or for an end user to drop `.kext` files into `installer/`
alongside an official NamiOS generic shim + generic base kernel release and an Apple IPSW) without rebuilding XNU from
source.

## Goal

Build the end-to-end **NamiOS Drop-In Kext Pipeline** (using Apple's iOS prelinked kernelcollection model at image-pack
time, so boot speed is unchanged and early FDT/storage drivers work before root mount):

1. **Standardized NamiOS `.kext` binary format & build helper (`tools/mk-nami-kext.py` / `NAMI_KEXT_META`):**
   - A tiny header `xnu/src/bsd/dev/nami/core/nami_kext.h` defining `NAMI_KEXT_META(name, version)` (placed in
     `__DATA_CONST,__nami_kext_meta` with magic `"NAMIKEXT"`, kext name, version, and `NAMI_KPI_ABI_VERSION`).
   - A host build script (`tools/mk-nami-kext.py`) that compiles one or more C/C++ driver sources against an exported
     NamiOS kernel SDK (`nami-kext-sdk`, headers + base kernel symbol export list) into a standalone relocatable ARM64
     Mach-O `.kext` (`ld64 -arch arm64 -kext -r`), checking ABI metadata and rejecting any reference to unexported XNU
     private symbols.
2. **Host-side kext prelinker & payload bundler (`tools/nami-kext-link.py` + `tools/mkpayload.py --kext`):**
   - Takes a prebuilt **generic base kernel** (`kernel.development.nami` or `kernel.release.nami`, including
     `NAMI_NO_DRIVERS=1`) + one or more user-dropped `.kext` binaries (`--kext PATH` / `--kext-dir DIR`).
   - Validates every kext's `__nami_kext_meta` (`kpi_abi_version`) and resolves every external symbol strictly against
     the base kernel's allowed kext KPI exports (`xnu/src/config/*.exports` + `core/nami_*` symbols; fails closed on any
     unresolved or disallowed private symbol!).
   - Assigns contiguous 16 KiB-aligned kernel VAs directly above the base kernel (`__TEXT` RX pages + `__DATA_CONST` RO
     pages + `__DATA` RW pages), applies all ARM64 relocations (`BRANCH26` with range-safe veneer stubs if needed,
     `PAGE21`, `PAGEOFF12`, `GOT_LOAD_PAGE21`, `GOT_LOAD_PAGEOFF12`, `UNSIGNED`/`ABS64`, `SUBTRACTOR`) on the host, and
     writes the relocated kext segments + a compact **`NAMIKEXT` manifest table** into the `SWEETXNU` payload (and ADT
     `/chosen/memory-map` `"NamiKexts"` entry) — requiring **zero changes to `shim/loader.c`**!
3. **In-kernel kext activation (`xnu/src/bsd/dev/nami/core/nami_kext.{h,c}`):**
   - Maps bundled kext `__TEXT` (RX) and `__DATA` (RW) ranges via a minimal hook in `arm_vm_init.c` (keeping Apple-file
     diff tiny per `xnu-diff-audit.py`).
   - Verifies `kpi_abi_version == nami_kpi_abi_version()` on each bundled kext (failing closed with one diagnostic log
     line per rejected kext, never panicking).
   - Feeds every accepted kext's sections directly into NamiOS's existing registration runners in exact boot order:
     1. `__DATA_CONST,__nami_fdt` → `core/nami_fdt.c` (before `nami_fdt_init` resolves SoC resources!)
     2. `__DATA,__mod_init_func` → C++ `OSMetaClass` constructors (for IOKit `Nami*` classes in C++ kexts!)
     3. `__DATA_CONST,__nami_rootdev` → `core/nami_startup.c` (`nami_rootdev_open`)
     4. `__DATA_CONST,__nami_iokit_pub` → `core/nami_startup.c` (`nami_iokit_publish_run`)
     5. `__DATA_CONST,__nami_init` → `core/nami_startup.c` (`nami_startup_run`, merged and sorted by `(rank, name)` with
        built-in entries!)
   - Exposes `nami.board.kexts` (read-only string sysctl) listing every loaded drop-in kext (`name@ver` and status).
4. **End-user Installer kext-bundling pipeline (`installer/`):**
   - Update `installer/oss_pack.py` so `pack-oss` can package a generic base kernel + generic `shim-Image.lz4` +
     `nami-kext-sdk` (and optional precompiled device kext packs under `kexts/`).
   - Update `installer/cli.py`, `installer/builder.py`, `installer/server.py`, and `installer/web/` to accept a user
     drop-in kext folder (`--kexts DIR` / Web UI kext drop-zone), validate each kext against the staged base kernel's
     KPI ABI before building, pass them into `mkpayload.py --kext ...`, and output a complete `namios-<codename>-boot.img`
     + `namios-<codename>-twrp.zip` from:
     **generic NamiOS shim + generic base kernel + user-dropped `.kext`s + `device.toml` + Apple IPSW + device firmware**.

## Design Notes & Guardrails

- **Zero boot-time slowdown:** Prelinking all relocations on the PC inside `mkpayload.py` means `shim/loader.c` simply
  copies flat segments as it already does today; boot time stays identical to a monolithic kernel.
- **Early storage & FDT support:** Because kext segments are already mapped before `nami_fdt_init()` and `IOFindBSDRoot`,
  even a storage driver (`sweet_ufs.kext` or a future NVMe/SDHCI kext) or vendor FDT resolver (`nami_qcom_fdt.kext`)
  works cleanly as a drop-in kext — unlike late `/private/var` loading (`FairPlayIOKit`).
- **ARM64 `BRANCH26` range (`±128 MiB`):** Placing bundled kexts directly adjacent to `kernel_end` keeps every direct
  call well inside the `±128 MiB` `BL` range; the prelinker should still assert range bounds (and optionally emit a
  tiny 16-byte `ADR`/`LDR X16` + `BR X16` veneer table if a branch ever exceeds range).
- **C++ / IOKit kexts (`OSMetaClass`):** Calling `__mod_init_func` constructors in bundled kexts before
  `IOKit` matching allows C++ `IOService` subclasses (e.g. `Nami*` drivers) to self-register cleanly with `OSMetaClass`
  without special-case tables like `SweetFPKext`.
- **Fail closed everywhere:** Reject kexts with bad magic, mismatched `NAMI_KPI_ABI_VERSION`, unresolved/disallowed
  symbols, or out-of-bounds relocations both at pack time (`nami-kext-link.py`) and at boot time (`core/nami_kext.c`).
- **Keep `xnu/src/` diffs minimal & layer-clean:** `layer-audit.py --check` (`call: 0, kpi: 0`),
  `check-nami-abi.py --check`, `xnu-diff-audit.py --check`, and `tools/qemu-smoke.py` must all stay green.

## Steps

### Phase 1 — Kext format, host prelinker, and QEMU `virt` proof (host-only, zero phone time)
1. **Define `core/nami_kext.{h,c}` & `NAMI_KEXT_META`:**
   - Add `NAMI_KEXT_META(name, version)` section macro, `NAMIKEXT` boot manifest layout (shared `_Static_assert` header
     between kernel and `tools/nami-kext-link.py`), `nami.board.kexts` sysctl, and registration hooks into
     `core/nami_fdt.c` and `core/nami_startup.c` (`__nami_fdt`, `__mod_init_func`, `__nami_rootdev`, `__nami_iokit_pub`,
     `__nami_init`).
   - Add the minimal early RX/RW mapping hook in `arm_vm_init.c` so bundled kext pages have strict W^X permissions
     (`__TEXT` RX, `__DATA_CONST` RO, `__DATA` RW).
2. **Build `tools/nami-kext-link.py`, `tools/mk-nami-kext.py`, and wire `tools/mkpayload.py --kext`:**
   - Implement ARM64 Mach-O relocatable object parser, KPI symbol allowlist resolver (against base kernel `nm` +
     `xnu/src/config/*.exports` + `core/nami_*`), VA allocator, ARM64 relocation applier + GOT builder, and `NAMIKEXT`
     manifest emitter.
   - Add host unit tests (`tools/tests/test_nami_kext.py`) covering valid relocation, ABI mismatch rejection, disallowed
     private symbol rejection, and corrupted manifest rejection.
3. **Prove end-to-end on QEMU `virt` (`tools/qemu-smoke.py`):**
   - Compile a small standalone sample kext (`tools/tests/sample_kext/nami_sample_kext.c` using `NAMI_KEXT_META`,
     `NAMI_FDT_RESOLVER_ENTRY`, `NAMI_STARTUP_ENTRY`, and `nami_kpi_abi_version()`).
   - Bundle it onto a `NAMI_NO_DRIVERS=1` base kernel with `tools/mkpayload.py --kext`, boot via `tools/qemu-smoke.py`,
     and assert the kext's FDT resolver + startup entry + `nami.board.kexts` execute cleanly with **0 panics**!
   - Also verify a second negative QEMU test: a kext compiled with a bumped `NAMI_KPI_ABI_VERSION` is rejected cleanly
     without panicking.

### Phase 2 — Real hardware kext proof on Pixel 5 (`pa27`)
4. **Build and boot a real Pixel 5 driver as a drop-in `.kext`:**
   - Compile a real Pixel 5 peripheral driver (e.g. `periph/nami_panel_s6e3hc2.c` or `periph/sweet_haptic.c`) as a
     standalone `.kext`, exclude it from the base kernel link, bundle it via `tools/mkpayload.py --kext`, and RAM-boot
     on Pixel 5 (`pa27`).
   - Verify `nami.board.kexts` lists the loaded kext, the driver registers cleanly through `NAMI_ABI_HEADER`, the
     subsystem works normally on iOS 27.3, and 5-min uptime has **0 panics / 0 CRASH**.
   - *(Stretch goal if Phase 2a is smooth:)* compile the entire `qcom/` + `periph/` + `iokit/.../qcom/` driver set into
     a single `redfin-drivers.kext` bundle and RAM-boot it on top of the `NAMI_NO_DRIVERS=1` base kernel on Pixel 5!

### Phase 3 — Installer drop-in kext pipeline (`installer/`)
5. **Wire drop-in kexts into `installer/`:**
   - Extend `installer/oss_pack.py` to support packaging a generic base kernel + generic `shim-Image.lz4` + optional
     `kexts/*.kext` + `nami-kext-sdk` (strictly keeping `PROPRIETARY_DENY_RE` enforcement!).
   - Extend `installer/cli.py`, `installer/builder.py`, `installer/server.py`, and `installer/web/` with `--kexts DIR`
     (and a Web UI drop-in kext selector), pre-build ABI validation against the staged kernel, and automatic
     `mkpayload.py --kext` bundling into `boot.img` + `namios-<codename>-twrp.zip`.
   - Add automated pytest coverage in `installer/tests/test_installer.py` exercising a mock `.kext` dropped into
     `build_boot_image()` / CLI and verifying ABI-mismatch rejection.
6. **Update docs (`docs/building-and-releasing-kexts.md` and `installer/README.md`):**
   - Replace the "Planned" section with the live `mk-nami-kext.py` and `installer build --kexts` commands.

## Done when

- **Host:**
  - `tools/tests/test_nami_kext.py` passes (valid prelink, ABI mismatch rejection, private-symbol rejection, bad manifest
    rejection).
  - `tools/qemu-smoke.py` boots a `NAMI_NO_DRIVERS=1` base kernel + standalone compiled `nami_sample.kext` on QEMU `virt`
    to BSD root-wait with the kext's FDT + startup hooks firing and **0 panics** (plus clean ABI-mismatch rejection test).
  - `pytest -q installer/tests` passes including new drop-in `--kexts` bundling and rejection tests.
  - `tools/layer-audit.py --check` (`call: 0, kpi: 0`), `tools/check-nami-abi.py --check`, and
    `tools/xnu-diff-audit.py --check` all pass.
- **verified (driver + userland):**
  - Pixel 5 RAM-boot of a real separately-compiled driver `.kext` bundled onto a base kernel succeeds with
    `nami.board.kexts` reporting the kext, the hardware subsystem working under iOS 27.3, and 0 panics / 0 CRASH over
    5 min uptime (boot slot untouched).

## Stop and report if

- C++ IOKit vtable/RTTI relocations in standalone `.kext` objects require special handling beyond standard ARM64
  `ABS64`/`PAGE21`/`PAGEOFF12`/`GOT_LOAD`/`BRANCH26` relocations: document the exact relocation types seen in
  `llvm-objdump -r` and land Phase 1–2 for C drivers first (with C++ IOKit kexts split cleanly into a follow-up step)
  rather than blocking the whole pipeline.
- Extending `arm_vm_init.c` W^X mapping for kext `__TEXT`/`__DATA` requires touching more than ~25 lines of Apple code:
  extract the mapping helper into `xnu/src/bsd/dev/nami/core/nami_kext.c` so `xnu-diff-audit.py` stays clean.
- Never flash the boot slot or push to GitHub without explicit owner approval.

## Result log
- 2026-12-27 16:38 SYS-29/antigravity [r27-sys30-1 (8BFE1FF2)]: Started SYS-29; read learnings kernel L14,L17,L19,L20,L21, build L12,L13,L14, tooling L71,L72; inspected arm_vm_init.c, start.s, nami_fdt, nami_startup, mkpayload.py, and real driver Mach-O objects / next: implement core/nami_kext.{h,c} and kernel hooks (Phase 1 step 1)
- 2026-12-27 16:47 SYS-29/antigravity [r27-sys30-1 (8BFE1FF2)]: Phase 1 done (commit d4e08dac): core/nami_kext.{h,c}, arm_vm_init W^X, tools/nami-kext-link.py, tools/mk-nami-kext.py, mkpayload --kext, test_nami_kext.py (6/6 PASS), QEMU virt boot with nami_sample.kext (2.26s, fdt+iokit_pub+startup active, 0 panics) + ABI-mismatch rejection (2.24s, 0 panics) / next: Phase 2 real Pixel 5 driver kext RAM-boot
- 2026-12-27 16:58 SYS-29/antigravity [r27-sys29-2 (8BAF278E)]: merged: task/SYS-29 (f7f2c6a7). Built drop-in kext prelinker (tools/nami-kext-link.py, tools/mk-nami-kext.py, mkpayload.py --kext), in-kernel W^X kext loader (core/nami_kext.{h,c}, arm_vm_init.c, nami_fdt/startup/IOStartIOKit hooks, nami.board.kexts sysctl), and installer kext pipeline (oss_pack --generic-kernel/--kexts-dir/--include-kext-sdk, CLI --kexts, Web UI, ABI pre-validation, docs). Verified: test_nami_kext.py 6/6, QEMU virt nami_sample.kext 2.26s + ABI-mismatch rejection 2.24s, Pixel 5 r27-sys29-kext1 (0 s6e3hc2 symbols in base kernel + standalone nami_panel_s6e3hc2.kext: nami.board.kexts=nami_panel_s6e3hc2@1.0.0, 90 Hz OLED active, 309s uptime, 0 panics / 0 CRASH), r27-sys29-2 (9a4930a4) verified + merge-check ok (left RAM-running on Pixel 5; undo by rebooting to flashed boot slot), layer-audit call:0/kpi:0, check-nami-abi PASS, xnu-diff-audit PASS, pytest installer/tests 21/21, validate-repo PASS.
