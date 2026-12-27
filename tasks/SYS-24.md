# SYS-24: Zero-hardware-driver minimal safe boot proof (NAMI_NO_DRIVERS=1 on QEMU)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-24` (worktree `~/wt27/SYS-24`) |
| Priority | tier 4 of 4 |
| Value / complexity | 5/5 (proves the generic NamiOS base kernel actually *boots* without panicking when all 52 hardware drivers are absent — turning generic-kernel health into a repeatable host-only QEMU smoke test with zero phone time) / 3/5 |
| Phone use | none (runs purely on host `qemu-system-aarch64`, zero Pixel 5 time; optional 1-boot check if any `core/` null-guard fix also touches Pixel 5 paths) |
| Owner needed | yes, once at start if `qemu-system-aarch64` is not installed yet (`sudo apt install qemu-system-arm`) |
| Depends on | `SYS-12` (done), `SYS-19` (vendor-neutral `core/nami_fdt.c`), `SYS-21` (generic ARMv8 early boot) |
| Related | `SYS-12`, `SYS-19`, `SYS-20`, `SYS-21`, `SYS-23` |
| Learnings | `kernel`, `build` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-24` in `tools/qemu-smoke.py` (or `.sh`) and any missing-driver null-guard fixes in `xnu/src/bsd/dev/nami/core/`, `osfmk/platform/nami/`, `iokit/Kernel/arm/nami/` (AGENTS.md "NamiOS names and architecture") |

## Problem

`SYS-12` proved that `NAMI_NO_DRIVERS=1` **links** `kernel.development.nami` cleanly with `0/52` hardware driver
objects (`qcom/`, `periph/`, `iokit/Kernel/arm/nami/qcom/`). Linking proves zero compile-time symbol dependencies,
but it does *not* prove runtime safety: a `core/`, `osfmk/`, or `iokit/` init path could still panic, hang, or
dereference `NULL` when every hardware driver is absent on a brand-new, unseen ARM64 device.

## Goal

1. Boot a real **`NAMI_NO_DRIVERS=1` kernel** on **`qemu-system-aarch64 -M virt`** (standard ARMv8 CPU + GICv3 + ARM
   Generic Timer + PSCI + PL011 serial + minimal ADT/FDT from `mkadt.py --qemu`) until BSD `bsd_init` / root-mount
   wait (or minimal ramdisk `launchd`/shell) with **zero panics, zero `NULL` dereferences, and zero hangs**!
2. Fix any real missing-driver crash or hang uncovered in `core/`, `osfmk/platform/nami/`, or `iokit/Kernel/arm/nami/`
   so every optional subsystem (PMIC, battery, charger, thermal, display, GPU, touch, audio, Wi-Fi, BT, cellular,
   storage) degrades to a clean one-line log when absent.
3. Package a repeatable host smoke test script (`tools/qemu-smoke.py`) that builds/boots `NAMI_NO_DRIVERS=1` under a
   30-second timeout and asserts expected boot milestones on serial console (early `PE_init_platform`, `nami_board`,
   `nami_fdt`, `IOKit` start, `NAMI STARTUP` completion, clean root-device wait with `0` panics).

## Steps

1. **Check host QEMU availability.** Check `which qemu-system-aarch64` (note: as of 2026-12-27 it is not installed on
   the WSL host; ask the owner once to install `qemu-system-arm` if missing, or use an existing binary).
2. **Build & boot `NAMI_NO_DRIVERS=1` on QEMU `virt`.** Use `mkadt.py --qemu` + minimal loader/boot_args to launch
   `kernel.development.nami` on `qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 4 -m 2048 -nographic`
   and capture the serial console log.
3. **Fix any missing-driver panics or hangs.** Walk through every panic/hang until the driverless kernel cleanly
   reaches BSD init / root-mount wait (or minimal initramfs) with every absent driver logging cleanly and zero crashes.
4. **Automate `tools/qemu-smoke.py` & verify.** Add a fast (<30 s) host smoke test verifying the driverless boot
   milestones; run `layer-audit.py --check` (`call: 0, kpi: 0`) and `xnu-diff-audit.py --check`. If any `core/` or
   `osfmk/` files were modified, run one quick Pixel 5 RAM-boot sanity check to prove Pixel 5 is unaffected.

## Done when

- **Host:** `python3 tools/qemu-smoke.py` boots a `NAMI_NO_DRIVERS=1` (`0/52` drivers) kernel on QEMU `virt` past
  `IOKit` start and `NAMI STARTUP` to BSD root-wait with **0 panics** in <30 s; `layer-audit.py --check` (`call: 0, kpi: 0`)
  and `xnu-diff-audit.py --check` pass.
- **verified (driver):** if any kernel code was modified, one Pixel 5 RAM-boot confirms zero regressions.

## Stop and report if

- `qemu-system-aarch64` is not installed and needs `sudo apt install qemu-system-arm`: stop and ask the owner (never
  bypass `sudo` or environment boundaries).
- Booting on QEMU requires modifying `xnu/src/` in a way that compromises real hardware boot: keep QEMU-specific
  setup inside `mkadt.py --qemu` / `tools/qemu-smoke.py`, not hacks in `xnu/src/`.

## Result log
- 2026-12-27 14:42 SYS-24/antigravity [r27-sys23-1 (7DC08685)]: Started SYS-24. Read learnings: kernel L1-L3, L7-L9, L12-L19; build L1-L13 (esp. L12 FDT-shim base, L13 NAMI_NO_DRIVERS xnu-slot-0); tooling L53-L56. Confirmed qemu-system-aarch64 10.2.1 installed. Next: enable PL011_UART in NAMI.h, build shim + NAMI_NO_DRIVERS=1 kernel, wire QEMU virt ADT, and boot on QEMU.
- 2026-12-27 15:05 SYS-24/antigravity [r27-sys24-1 (B873E126)]: merged: task/SYS-24 (779039d9, impl 1bc8e7cc). Proved NAMI_NO_DRIVERS=1 (0/52 hardware drivers) boots cleanly on QEMU virt (4-CPU SMP 2.24s, 1-CPU UP 2.15s, rd=namiroot0 2.26s) through generic FDT shim -> PE_init_platform -> nami_board/nami_fdt -> IOKit NamiPlatformExpert + 4-core PSCI CPU_ON -> BSD APFS + NAMI STARTUP (9 entries) -> root-device wait with 0 panics. Fixed 5 real generic ARM64/driverless bugs: symmetric SMP cluster_type under __ARM_AMP__ (machine_routines.c), headless PE_init_iokit progress loop (pe_init.c), FDT /psci hvc-vs-smc conduit (shim + nami_fdt + sweet_power + SweetCPU + SweetPlatformExpert), generic ARMv8 MPIDR validation (SweetCPU.cpp), 30s IORTC stall without PMIC RTC (SweetPlatformExpert.cpp), and nami_startup_run() on non-namiroot/driverless boots (IOKitBSDInit.cpp), plus PL011_UART in NAMI.h and repeatable tools/qemu-smoke.py. Host audits: layer-audit call=0 kpi=0 hw=5(0 new), check-nami-abi 31/31 PASS, xnu-diff-audit PASS, 25/25 unit tests PASS. Verified (driver/userland): full-driver r27-sys24-1 (kern.uuid B873E126, base r27-sys23-1) RAM-booted on Pixel 5 and ran >314s (>5 min) with 0 panics, 0 CRASH, 90 Hz display (fb_frames=1659), touch (SECTS), Wi-Fi (en0 192.168.1.90), and PSCI idle m2 intact; left r27-sys24-1 RAM-running (undo: reboot or pa27 boot r27-sys23-1).
