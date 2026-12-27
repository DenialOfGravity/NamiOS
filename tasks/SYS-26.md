# SYS-26: Pluggable display panel and DPU interconnect (core/nami_panel) separating OLED DCS and DPU from AppleCLCD

| | |
|---|---|
| State | paused |
| Owner | unassigned |
| Branch | `task/SYS-26` (worktree `~/wt27/SYS-26`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (separates Pixel 5's `S6E3HC2` OLED DCS commands and Qualcomm SDE/DPU programming from the generic `AppleCLCD` / linear warm-scanout IOKit shell so new phones only drop in a small panel + display-controller driver) / 4/5 |
| Phone use | medium (one RAM boot verifying 60/90 Hz, brightness/AAB, sleep/wake blanking, UBWC + linear `pa27 shot --panel`, and short scroll bench; boot slot untouched) |
| Owner needed | optional (visual sanity check of brightness/90 Hz/wake if desired) |
| Depends on | `SYS-12`, `SYS-18`, `SYS-22` (wait for `SYS-22` to merge `nami_display_caps` / `SweetFramebuffer.cpp` first) |
| Related | `SYS-12`, `SYS-18`, `SYS-22`, `SYS-23`, `DSP-22` |
| Learnings | `display`, `kernel`, `power`, `build` |
| Visual check | yes (turn `nami.display.ubwc_disp` off, `namictl kill backboardd`, run `pa27 shot --panel`, then turn UBWC back on) |
| Kernel changes | commits on `task/SYS-26` in `xnu/src/bsd/dev/nami/core/nami_display.{h,c}`, new `xnu/src/bsd/dev/nami/core/nami_panel.h`, new `xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c`, `xnu/src/iokit/Kernel/arm/nami/qcom/SweetFramebuffer.cpp`, `xnu/src/bsd/conf/files` (AGENTS.md "NamiOS names and architecture") |

## Problem

Today `xnu/src/iokit/Kernel/arm/nami/qcom/SweetFramebuffer.cpp` combines three distinct hardware/software layers into
one large C++ file:
1. **Generic iOS display shell (`AppleCLCD` / `IOMobileFramebuffer`):** swapchain management, IOSurface presentation,
   vsync delivery, and bootloader linear warm-scanout fallback (which can work on *any* phone with an ABL framebuffer).
2. **Qualcomm SDE/DPU + DSI controller programming:** MDP pipe setup, UBWC scanout configuration, TE/vsync IRQ handling,
   and DSI command transport.
3. **Pixel 5 `S6E3HC2` OLED panel DCS commands:** brightness mapping (`500 nits <-> level 1023`), 60/90 Hz mode
   switching, sleep/wake DCS sequences, and `S6E3HC2`-specific AAB backlight curves.

Because those three layers live together, porting a phone with a different OLED panel (even on the *same* Snapdragon
765G!) or a non-Qualcomm display controller requires editing `SweetFramebuffer.cpp`.

## Goal

1. **Extract panel ops (`core/nami_panel.h` + `periph/nami_panel_s6e3hc2.c`):**
   - Define `struct nami_panel_ops` (`probe`, `set_brightness`, `set_refresh_hz`, `blank`/`unblank`, `get_modes`,
     `get_backlight_caps`) + `nami_panel_register_ops()` (matched by FDT panel `compatible` or `device.toml`
     `[display].panel`).
   - Move Pixel 5's `S6E3HC2` DCS sequences and brightness/refresh tables into
     `xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c` (gated by `optional config_nami_drivers`), using a thin
     DSI-command transport callback supplied by the display controller.
2. **Define clean DPU / display-controller backend boundary (`core/nami_display.{h,c}`):**
   - Define `struct nami_dpu_ops` (`present_surface`, `wait_vsync`, `set_power`, `send_dsi_cmd`, `get_caps` using
     `SYS-22`'s `NAMI_DISP_MOD_*` linear/UBWC/AFBC modifiers) so a future non-Qualcomm display controller (or pure
     warm-framebuffer fallback when no DPU/panel driver is loaded!) plugs into the same `AppleCLCD` shell.
3. **Zero Pixel 5 regression:** 90 Hz vsync lock, brightness/AAB, sleep/wake instant display-on latency, and UBWC
   scanout stay identical (keep swap/vsync hot paths lock-light and zero-alloc!).

## Steps

1. **Audit `SweetFramebuffer.cpp` & `SweetDisplayMask.h`.** Separate `S6E3HC2` DCS logic, Qualcomm SDE/DPU/DSI logic,
   and generic `AppleCLCD`/warm-framebuffer logic cleanly.
2. **Extract `periph/nami_panel_s6e3hc2.c` behind `core/nami_panel.h`.** Gate under `optional config_nami_drivers`;
   keep clean fallback (warm bootloader panel state, no panic) if no panel driver matches.
3. **Clean up DPU backend boundary (`core/nami_display.{h,c}` + `SweetFramebuffer.cpp`).** Ensure a generic warm
   linear framebuffer works when no DPU/panel driver registers, while Qualcomm SDE/DPU registers full vsync + UBWC
   + DSI transport.
4. **Host audits & Pixel 5 RAM-boot verification.** Verify `pa27 build xnu`, `NAMI_NO_DRIVERS=1` link (confirming
   `nami_panel_s6e3hc2.o` is excluded), `layer-audit.py --check` (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`;
   RAM-boot on Pixel 5, verify 90 Hz vsync lock, brightness slider, sleep/wake (`key->display on` latency), UBWC-off
   `pa27 shot --panel` (then re-enable UBWC), short `transition-bench.py --rounds 2` parity, and 0 panics / 0 CRASH.

## Done when

- **Host:** `periph/nami_panel_s6e3hc2.c` owns Pixel 5's panel DCS logic; `NAMI_NO_DRIVERS=1` links cleanly without
  it; `layer-audit.py --check` (`call: 0, kpi: 0`) and `xnu-diff-audit.py --check` pass.
- **verified (driver + userland + visual):** Pixel 5 90 Hz, brightness, sleep/wake, UBWC-off `pa27 shot --panel`, and
  `transition-bench.py` match baseline with 0 panics / 0 CRASH.

## Stop and report if

- Any indirection regresses `swap->latch`, `key->display on` wake latency, or 90 Hz vsync pacing on Pixel 5: keep hot
  paths cached/atomic and benchmark before merging.

## Result log
- 2026-12-27 13:48 SYS-26/antigravity [r27-sys25-1 (05D0D488)]: Host implementation complete on task/SYS-26 (d344f157, base 373b347b). Learnings read: display L33-L40, kernel L16-L18, power L31-L33, build L1-L13. Extracted Pixel 5 S6E3HC2 OLED DCS sequences (brightness 0x51, 60/90 Hz 0x53, TE2 scanlines, DSP-17 sleep/wake blank/unblank, DSP-20 AAB curves, 101-entry marketing table) into periph/nami_panel_s6e3hc2.c (gated by optional config_nami_drivers) registering via new core/nami_panel.h at STARTUP(TUNABLES). Added struct nami_dpu_ops + warm linear framebuffer fallback ('warm-linear-fb', NAMI_DISP_MOD_LINEAR) + nami.display.panel sysctl in core/nami_display.{h,c}, and wired SweetFramebuffer.cpp to cached fPanel/fDsiHost/fBlCaps and qcom-sde-dpu registration with zero hot-path overhead. Host checks pass: tools/tests/test_sys26_panel_dpu.py (3/3 ok, incl. real Pixel 5 merged DTB), full XNU build ok (builds/xnu/task_SYS-26-d344f15703/kernel.development.nami.gz, 7367069 B, sha 4b935895, ISA ok), NAMI_NO_DRIVERS=1 link ok (builds/xnu/task_SYS-26-d344f15703-nodrivers, 6272067 B, sha 76814e7f, nami_panel_s6e3hc2.o confirmed excluded), layer-audit.py --check ok (call: 0, kpi: 0, hw: 5/0 new), xnu-diff-audit.py --check PASS. Phone untouched. Next: await Pixel 5 access (after SYS-25 merges) for RAM-boot verification (90/60 Hz, brightness/AAB, sleep/wake blanking, UBWC-off pa27 shot --panel + restore UBWC, short transition-bench.py, 0 panics/CRASH).
