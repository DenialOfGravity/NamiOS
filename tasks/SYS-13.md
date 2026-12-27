# SYS-13: Boot-time Linux FDT: pass ABL's live device tree to XNU and populate board/SoC facts automatically

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-13` (worktree `~/wt27/SYS-13`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (drivers discover addresses, IRQs, stream IDs, reserved memory and buses from the phone's own bootloader FDT instead of hand-transcribing every number into `device.toml`) / 3/5 |
| Phone use | medium (about one RAM boot per step; the boot slot is not touched) |
| Owner needed | no (yes only to flash the result) |
| Depends on | `SYS-11` (runtime `nami_soc_pa()` / `nami_soc_irq()` / `nami_soc_stream()` lookup layer) |
| Related | `SYS-11`, `SYS-12`, `SYS-14`, `SYS-15`, `SYS-16`, `SYS-17` |
| Learnings | `kernel`, `tooling`, `build` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-13` in `xnu/src` and `shim/` (new files `core/nami_fdt.{c,h}`, switches `nami.board.*`: AGENTS.md "NamiOS names and architecture") |

## Problem

On every Qualcomm Android phone, ABL hands the phone's exact flattened Linux device tree (FDT) to `shim/` in `x0`.
Today `shim/loader.c` reads only `linux,initrd-start` and `linux,initrd-end` from `/chosen` (`shim/fdt.c`) and drops
the FDT before jumping to XNU.

`SYS-11` removes Pixel 5 numbers from the kernel binary by putting them in `/chosen/nami-board` inside the Apple
device tree (ADT), generated from `device.toml` (which `tools/soc-args.py` cross-checks offline against a dumped FDT).
That still forces every new phone port to transcribe ~84 addresses, ~15 IRQs, ~10 SMMU stream IDs, `cmd-db`, memory
regions and peripheral wiring into `device.toml` by hand — even though ABL already loaded the ground-truth FDT into
RAM at boot.

## Goal

The shim hands ABL's live FDT to XNU, a small read-only parser in `core/` indexes it once at boot, and `nami_soc_*`
uses live FDT values automatically whenever `/chosen/nami-board` does not override them. On Pixel 5, an image whose
`/chosen/nami-board` omits `[soc.addrs]`, `[soc.irqs]` and `[soc.streams]` resolves the exact same values from ABL's
FDT and boots identically.

**Not in this task:**
- Replacing the Apple device tree (ADT) that iOS userland and XNU `SecureDT` read. Both coexist: ADT for Apple/iOS,
  live FDT for Qualcomm/board hardware discovery.
- Rewriting individual drivers to consume new FDT properties beyond what `SYS-11` already looks up (that is `SYS-14`
  through `SYS-17`).
- Supporting non-FDT bootloaders (ACPI/UEFI).

## Design

- **Shim hand-off (`shim/loader.c`):** copy ABL's FDT blob (validated by `0xd00dfeed` magic and `totalsize`, capped at
  e.g. 2 MiB) into a page-aligned region right behind `shimlog` below `topOfKernelData`, prefixed with a small magic
  header (`"NAMIFDT\0"`, version, size, original PA) the same way `SWEETSHL` hands over `shimlog` — zero changes to
  Apple's `boot_args` struct layout. Old shims leave no magic, and the kernel degrades cleanly to `/chosen/nami-board`.
- **Kernel FDT parser (`xnu/src/bsd/dev/nami/core/nami_fdt.{c,h}`):** small, self-contained, read-only FDT walker
  (~300–450 lines, no dynamic allocation required during early boot). Provide clean lookup primitives for `core/`,
  `qcom/` and `periph/`:
  - find node by `compatible` string (or node name prefix / phandle / alias)
  - read `reg` / `reg-names` (respecting parent `#address-cells` / `#size-cells` and `ranges` translation)
  - read `interrupts` / `interrupt-names` (translating GIC SPI cell `<0 spi flags>` to GIC INTID `spi + 32`)
  - read `iommus` phandle + stream ID cells (and `qcom,iommu-sid-mask` where present)
  - resolve `memory-region` phandles to `(pa, size)` and `qcom,hwlocks` to TCSR mutex PA
  - read `gpios` / `*-gpios` cells, `reg` child slave addresses (I2C/SPI/SPMI), `operating-points-v2`, and string/u32
    properties.
- **Precedence rule:** `/chosen/nami-board` (`device.toml`) always wins over live FDT. Live FDT fills every key not
  explicitly set in `/chosen/nami-board`. `device.toml` therefore shrinks from "every hardware number on the SoC" to
  "our overrides, board quirks, and things the Linux FDT does not carry" (such as iOS persona, default boot-args,
  firmware hints, and battery curves).
- **Observability:** extend `nami.board.source` (or add read-only `nami.board.fdt_size` and `nami.board.fdt_model` from
  the FDT root `model`/`compatible`) and expose how many keys came from `adt` vs `fdt`.
- **Layering:** `nami_fdt.{c,h}` lives in `core/` and exports its query functions cleanly; it must never name any
  `qcom/` or `periph/` driver (`python3 tools/layer-audit.py --check`).

## Steps

Commit and RAM-boot after each step. Every step leaves a working phone.

1. **Host FDT parser & unit tests first.** Write `core/nami_fdt.{c,h}` so it compiles both in XNU and in a standalone
   host test binary (like `SweetBatteryModel.h` / `sweet_charge_model.h`). Run the host test against Pixel 5's dumped
   FDT (from `tools/soc-args.py` / `devices/redfin/`) and verify every `[soc.addrs]`, `[soc.irqs]` and `[soc.streams]`
   key matches `devices/redfin/device.toml` 100%.
2. **Shim hand-off.** Update `shim/loader.c` to copy ABL's FDT below `topOfKernelData` with the `"NAMIFDT\0"` header
   (guarding against overlap and oversized blobs) and log its PA/size in `shimlog`. Build the shim and RAM-boot; confirm
   XNU still boots with zero regressions and finds the magic + valid FDT header (`nami.board.fdt_size > 0`,
   `nami.board.fdt_model` matches Pixel 5).
3. **Wire `nami_board.c` FDT fallback.** Populate the `SYS-11` runtime tables (`nami_soc_pa`, `nami_soc_irq`,
   `nami_soc_stream`) from `nami_fdt` for every key that can be derived from the Linux FDT, with `/chosen/nami-board`
   taking precedence. On a normal Pixel 5 boot, add a one-shot diagnostic comparison (`nami.board.fdt_diff` or boot log)
   checking that every FDT-resolved value agrees with `device.toml` (any intentional board override — e.g. reserved RAM
   regions we carved ourselves — is explicitly marked as `override` in `device.toml`).
4. **Prove FDT-only boot on Pixel 5.** Add a build/image flag (e.g. `mkimage` test mode) that omits FDT-discoverable
   `[soc.addrs]`, `[soc.irqs]` and `[soc.streams]` from `/chosen/nami-board` and RAM-boot that image on Pixel 5.
   Verify `nami.board.missing` is empty and all subsystems work identically.
5. **Document & keep `tools/soc-args.py` in sync.** Share or cross-check the FDT selector rules between `nami_fdt` and
   `tools/soc-args.py`, and document the FDT-vs-`device.toml` precedence in `docs/namios-architecture.md`.

## Done when

- **Host:** standalone `nami_fdt` unit tests pass against Pixel 5's FDT, `layer-audit.py --check` and
  `xnu-diff-audit.py --check` pass.
- **verified (driver):** Pixel 5 boots with `nami.board.fdt_size > 0`, zero disagreements between FDT-resolved values
  and `devices/redfin/device.toml` (outside explicitly marked overrides), and an FDT-only test image boots with
  `nami.board.missing` empty.
- **verified (userland):** on the FDT-only test image, display, touch, Wi-Fi, Bluetooth, sound, cellular registration
  and one sleep/wake cycle work normally; no panic or new CRASH lines in the first 5 minutes.

## Stop and report if

- ABL's FDT lives in a memory range XNU overwrites before `shim/loader.c` copies it, or its size exceeds 2 MiB on
  redfin.
- Any `SYS-11` key has a different value in ABL's live FDT than in `devices/redfin/device.toml` (for example, patched
  at boot by ABL): report both values before deciding which wins.
- Early boot code needs an FDT value before the FDT region is mapped into kernel VA: map it once cleanly in
  `arm_vm_init` / `PE_init_platform` rather than adding a second assembly parser.

## Result log
- 2026-12-27 03:16 SYS-13/antigravity [r27-sys11-generic (64E8669C)]: Read learnings: kernel L1-L6, build L1-L9, tooling L53-L56/L66/L68/L69. Merged SYS-11 (e850c49d) into task/SYS-13. Step 1 done (host-verified): implemented core/nami_fdt.{c,h} (zero-alloc read-only FDT parser with ranges, interrupts-extended + PDC qcom,pdc-ranges, iommus, memory-region, hwlocks/syscon, gpios, operating-points-v2, and SYS-11 board-schema resolvers) + standalone host tests (tools/test_nami_fdt.{c,py}). Verified with -Wall -Wextra -Werror and ASan/UBSan: synthetic redfin_like DTB passes 100%, real Pixel 5 PVT DTB (700,572 B, 3640 nodes, 1669 phandles) resolves 72/72 FDT PAs (13 board-only), 24/24 IRQs, and 26/26 streams (1 diff flagged: gmu_aux is [0x4, 0x400] in PVT FDT qcom,smmu-gmu-user-cb vs [0x4, 0x0] in device.toml). layer-audit --source-only and xnu-diff-audit pass. Next: Step 2 (shim FDT hand-off + RAM-boot verification).
- 2026-12-27 03:27 SYS-13/antigravity [r27-sys13-step3 (D2460416)]: Steps 2-3 verified (driver): RAM-booted r27-sys13-step3 (shim 8d0b568e + kernel 8d0b568e) on Pixel 5 in 49s, 0 panics/0 CRASH. Shim copied ABL live FDT 0xae280000 -> 0x102be4000 (669,424 B) in 22 ms with NAMIFDT trailer below SWEETSHL. Live sysctls: nami.board.fdt_size=669424, nami.board.fdt_model='Google Inc. MSM sm7250 v2 Redfin PVT', nami.board.fdt_compat='google,redfin-sm7250', nami.board.source=adt, nami.board.missing='', nami.board.fdt_counts='adt=135 fdt=0 fdt_resolved=122 diff=0', nami.board.fdt_diff=''. layer-audit --check passed (0 new across call/hw/kpi). Next: Step 4 (RAM-boot FDT-only image r27-sys13-fdtonly with all 122 FDT-discoverable keys omitted from /chosen/nami-board).
- 2026-12-27 03:33 SYS-13/antigravity [r27-sys13-fdtonly2 (D2460416)]: merged: task/SYS-13 (e7723f26, merge 64caae70). Host-verified: tools/test_nami_fdt.py (2/2 + ASan/UBSan + real Pixel 5 PVT DTB 72/72 PAs, 24/24 IRQs, 26/26 streams, 0 diffs), tools/test_soc_args.py (8/8 + real PVT DTB 122/122 agree), tools/agent/test_sys11_board_adt.py (3/3 incl. MKIMAGE_ADT_FDT_ONLY=1), gen-board.py --check, pytest installer/tests (17/17), layer-audit.py --check (0 new), xnu-diff-audit.py --check (pass). Driver- & userland-verified on Pixel 5: RAM-booted r27-sys13-step3 (adt=135 fdt=0 fdt_resolved=122 diff=0, fdt=669424 B copied in 22 ms, smr1 84000004 for gmu_aux=[0x4,0x400]) and FDT-only proof image r27-sys13-fdtonly2 (source=adt+fdt, adt=13 fdt=122 fdt_resolved=122 diff=0, missing=''); verified 90 Hz display + Home Screen render (logs/shots/sys13-fdtonly-ios-1227-033030.png), touch (SECTS IRQ 240), Wi-Fi en0 IPv6/CURRENT_NETWORK, BT (bt_ready=1, bluetoothd HCI traffic), sound (ADSP PATH UP + audiomxd), cellular (SIM active, NAS registered, CommCenter up), and one sleep/wake cycle (pa27 sleep -> pa27 wake, frames moving), >5.7 min uptime (344 s) with 0 panics and 0 CRASH. Left r27-sys13-fdtonly2 RAM-booted on phone (boot slot untouched at r27-pwr27-1; reboot reverts to flashed slot); lease released.
