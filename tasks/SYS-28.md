# SYS-28: Generic FDT-driven ARM64 boot shim and per-device bootfish animations

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-28` (worktree `~/wt27/SYS-28`) |
| Priority | tier 4 of 4 |
| Value / complexity | 4/5 (makes the pre-XNU ARM64 boot shim a single board-agnostic binary across Android phones while giving each NamiOS device its own little bootfish animation and unknown devices a default NamiOS fish) / 3/5 |
| Phone use | light (one RAM boot on Pixel 5 with the new generic shim + updated `sweet_bootfish.c` verifying `NAMIFDT`, `SWEETSHL`, redfin fish visual parity, and clean iOS 27.3 boot; boot slot untouched) |
| Owner needed | optional (visual glance at the Pixel 5 boot screen to confirm the classic redfin fish animation looks identical) |
| Depends on | `SYS-11` (done), `SYS-13` (done) |
| Related | `SYS-11`, `SYS-13`, `SYS-18`, `SYS-24` |
| Learnings | `kernel`, `build`, `display` |
| Visual check | yes (verify Pixel 5 `redfin` bootfish pixel parity via `tools/tests/bootfish-render.c` on host and clean handoff on Pixel 5) |
| Kernel changes | commits on `task/SYS-28` in `shim/`, `xnu/src/bsd/dev/nami/core/sweet_bootfish*.{c,h}`, `devices/redfin/device.toml`, `tools/mkadt.py`, and `tools/tests/bootfish-render.c` (`AGENTS.md` "NamiOS names and architecture") |

## Problem

While the NamiOS kernel (`SYS-11`..`SYS-27`) is now FDT-driven and device-decoupled, the pre-XNU ARM64 boot shim
(`shim/`) and the early bootfish animation (`shim/bootscreen.c` + `xnu/src/bsd/dev/nami/core/sweet_bootfish.{c,h}`)
still hardcode Pixel 5 (`redfin` / SM7250) hardware and geometry:

1. **Unconditional SM7250 MMIO pokes in `shim/`:**
   - `shim/shim.c` hardcodes `IMEM_RESTART_REASON` (`0x146ab65c`), `WDT_BASE` (`0x17c10000`), `GICD_BASE` (`0x17a00000`),
     `GICR_BASE` (`0x17a60000`), `PS_HOLD` (`0x0c264000`), `VOLUP_SID=4` / `VOLUP_GPIO=0xc400`, RAM probe addresses
     (`0x100000000`, `0x200000000`, `0x27ebfc000`), and `19200` ticks/ms (also in `shim/util.c`, `shim/spmi.c`, `shim/ufs.c`).
   - `shim/sde.c` unconditionally reads Qualcomm MDSS/SDE at `0x0ae00000`.
   - `shim/spmi.c` unconditionally reads Qualcomm SPMI arbiter v5 at `0x0c440000` / `0x0c600000` / `0x0e600000` / `0x0c40a000`.
   - `shim/ufs.c` unconditionally reads UFSHCI at `0x01d84000`.
   - `shim/ramlog.c` hardcodes `MAILBOX_PA=0x27f800000`, `MIRROR_PA=0x27f200000`, and `0x100000000..0x27ec00000` RAM bounds.
   - On another SoC (or a non-Qualcomm ARM64 device), those reads will fault/SError before `loader_boot()` even runs.
2. **Hardcoded framebuffer geometry and boot image packaging:**
   - `shim/console.{h,c}` and `shim/mmu.{h,c}` hardcode `FB_SPLASH_BASE=0xa0000000`, `FB_SPLASH_SIZE=0x02300000`,
     `FB_W=1080`, `FB_H=2340`, `CON_TOP=120`.
   - `shim/build.sh` hardcodes Pixel 5 `redbull` boot header v3 (`--header_version 3`, `--os_version 14.0.0`,
     `--os_patch_level 2023-11`, `--partition_size 100663296`).
3. **Single hardcoded Redfin bootfish at `1080x2340`:**
   - `shim/bootscreen.c` and `xnu/src/bsd/dev/nami/core/sweet_bootfish.{c,h}` duplicate the fish glyphs/colors and
     hardcode `1080x2340` (`BOOTFISH_X`, `BOOTFISH_Y=1010`, `stride >= 1080 * 4 && v_height >= 2340`).
   - Other devices either get no animation (different resolution) or always see the Pixel 5 redfin fish.

## Goal

1. **One board-agnostic ARM64 shim binary (`shim/out/Image`):**
   - `shim/fdt.c` parses the live bootloader FDT (`x0`) at runtime for device identity, RAM ranges, framebuffer, and
     optional platform blocks.
   - Every Qualcomm-specific block (SDE/MDSS, SPMI PMIC arbiter, UFSHCI scratch/rescue, MSM WDT, IMEM restart reason,
     PS_HOLD, PMIC vol-up key) is strictly opt-in via FDT node discovery and skipped cleanly when absent — never
     touching hardcoded physical addresses.
   - Standard ARM64 paths work everywhere: `cntfrq_el0` timing, `PSCI_SYSTEM_RESET`, FDT `simple-framebuffer` /
     `cont_splash_region` console, dynamic `boot_args.Video`, `NAMIFDT` handoff, `SWEETSHL` shimlog, and `-v` verbose boot.
   - `shim/build.sh` reads `[boot]` packaging parameters from `devices/${NAMI_DEVICE:-redfin}/device.toml` (supporting
     header v2/v3/v4, partition size, OS version/patch level, cmdline, optional AVB footer).
2. **Per-device bootfish animations + default NamiOS fish (keeping Redfin identical):**
   - **Keep Pixel 5 (`redfin`) 100% pixel-identical:** classic red-finned `><(((o>` (`FIN=0xffff3b30`, `BODY=0xffff9f8f`,
     same 4-frame tail-to-head wave, dead `'x'` eye on boot error, `"NamiOS"` caption) at the exact same pixels on `1080x2340`.
   - **Model-based fish selection with default fallback:** each NamiOS device model can have its own little fish (distinct
     ASCII/glyph silhouette and/or palette, keyed by device codename / `device.toml` `[boot] fish` / FDT root `compatible`
     or `model`), and **any device not yet part of NamiOS automatically gets a clean default NamiOS fish** (e.g., a
     wave-blue/cyan fish distinct from Redfin).
   - **Single shared fish catalog + dynamic resolution scaling** used by both `shim/bootscreen.c` (still frame + error
     screen) and `xnu/src/bsd/dev/nami/core/sweet_bootfish.c` (swimming animation thread) so the handoff from shim to XNU
     is seamless and flicker-free on any screen resolution.

## Steps

1. **Expand freestanding FDT discovery (`shim/fdt.{h,c}` + `shim/util.c`).**
   - Add zero-allocation, Device-memory-safe helpers in `shim/fdt.c` to read:
     - Root `compatible` list and `model` string.
     - `/memory` `reg` base/size ranges.
     - Framebuffer discovery: `/chosen/framebuffer` or `simple-framebuffer` node (`reg`, `width`, `height`, `stride`,
       `format`), and `/reserved-memory` `cont_splash_region` (`reg`).
     - Optional node-by-compatible `reg` lookup (`fdt_find_compat_reg()`) for: `qcom,mdss_mdp` / `qcom,sde-kms`,
       `qcom,spmi-pmic-arb` (`core`, `chnls`, `obsrvr`, `cnfg` via `reg-names`), `qcom,ufshc` / `jedec,ufs-2.0`,
       `qcom,msm-watchdog` / `qcom,apss-wdt`, `qcom,msm-imem-restart_reason`, `qcom,pshold`, and `arm,gic-v3`.
   - Replace hardcoded `19200` / `19200000` tick conversions in `shim/util.c`, `shim/shim.c`, `shim/spmi.c`, and
     `shim/ufs.c` with `cntfrq_el0` (guarding against `cntfrq_el0 == 0`).
   - Add a host unit test for `shim/fdt.c` against both Pixel 5's live DTB (if present) and synthetic minimal/non-Qualcomm
     DTBs (`simple-framebuffer` only, no Qualcomm nodes).

2. **Make all shim hardware probes strictly FDT-gated and dynamic.**
   - `shim/sde.c`: accept runtime `mdp_base` from FDT; skip `sde_probe()`/`sde_autorefresh()` when absent; read active
     pipe `width`/`height`/`stride`/`fb_pa` from SSPP instead of hardcoded `FB_W`/`FB_H`.
   - `shim/spmi.c`: accept runtime `core`/`chnls`/`obsrvr`/`cnfg` bases from FDT (supporting v5 and v7 layouts as in
     `SYS-14`); skip cleanly when absent.
   - `shim/ufs.c`: accept runtime `ufs_base` from FDT; skip cleanly when absent.
   - `shim/console.{h,c}` & `shim/mmu.{h,c}`: store runtime `fb_base`, `fb_size`, `fb_w`, `fb_h`, `fb_stride` (no
     compile-time `0xa0000000` or `1080x2340` assumptions); scale `CON_TOP`, console text scale, and MMU NC framebuffer
     block mapping dynamically from the discovered framebuffer.
   - `shim/ramlog.c`: derive mailbox/mirror addresses above `payload->phys_base + payload->mem_size` (or from an optional
     reserved region) validated against FDT `/memory`, skipping safely when no safe stash address exists; keep Pixel 5's
     existing layout working seamlessly.
   - `shim/shim.c`: gate WDT, IMEM restart reason, PS_HOLD fallback (after `PSCI_SYSTEM_RESET`), GIC diagnostic dump,
     and PMIC vol-up key check strictly on FDT presence (and match PMIC vol-up only for known board/FDT `gpio-keys`,
     leaving `-v` boot-arg universally active). Preserve the `R_AARCH64_ABS64` zero-absolute-relocation check in
     `shim/build.sh`.

3. **Design and wire the shared per-device bootfish catalog + dynamic layout.**
   - Create a single plain-C shared header (e.g. `xnu/src/bsd/dev/nami/core/nami_bootfish_art.h`, included by
     `shim/bootscreen.c`, `xnu/src/bsd/dev/nami/core/sweet_bootfish.c`, and `tools/tests/bootfish-render.c`, keeping
     `sweet_bootfish_art.h` as a thin compatibility wrapper or replacing its internal definitions cleanly).
   - Define `struct nami_bootfish_spec` (codename/id, FDT `compatible` match substrings, ASCII/glyph cells, alive & dead
     eye glyphs, per-cell colors or fin/body/accent palette, wave `dy[BOOTFISH_FRAMES][max_cells]`):
     - **`redfin`** (Pixel 5): **exact** existing `><(((o>`, `FIN=0xffff3b30`, `BODY=0xffff9f8f`, exact `bootfish_dy`,
       exact `scale=8, y=1010` on `1080x2340` — zero visual drift on Pixel 5!
     - **Additional device species** for sibling/example NamiOS codenames (e.g. `sunfish`, `bramble`, `barbet`, `flame`)
       so each model gets its own recognizable little fish (distinct fin/body/stripe colors and/or silhouette).
     - **`default`** (fallback for any device not yet in NamiOS): a clean, unmistakable default NamiOS fish (e.g. wave
       blue/cyan palette, distinct from Redfin) used whenever neither `device.toml`/ADT nor live FDT matches a named
       model.
   - Compute `(scale, fish_x, fish_y, text_y)` dynamically from `(fb_w, fb_h)` in a single shared inline layout helper
     used by both `shim/bootscreen.c` and `sweet_bootfish.c` (guaranteeing `scale=8, fish_x=316, fish_y=1010` at `1080x2340`
     and clean proportional scaling on smaller/larger/landscape panels).
   - Pass optional `fish` selector via `devices/<codename>/device.toml` (`[boot] fish = "redfin"`, optional — defaults
     to `[device].codename`) -> `/chosen/nami-board` in `tools/mkadt.py` (for XNU) and match the exact same rule in
     `shim/bootscreen.c` (from ADT/payload if inspected or live FDT root `compatible`/`model`, falling back to `"default"`),
     so shim still frame and XNU animation always pick the same fish at the exact same pixels.

4. **Make `shim/build.sh` device.toml-driven and verify on host.**
   - Update `shim/build.sh` to read `[boot]` settings from `devices/${NAMI_DEVICE:-redfin}/device.toml` (falling back to
     safe defaults when packing a standalone probe image) while producing the same board-agnostic `shim/out/Image`.
   - Extend `tools/tests/bootfish-render.c` to render `redfin`, alternate species, and `default` across multiple screen
     resolutions (`1080x2340`, `720x1600`, `1440x3120`) and assert **byte-for-byte identical pixels** for `redfin` at
     `1080x2340` vs. the pre-`SYS-28` output.
   - Verify `shim/build.sh` compiles cleanly with zero `R_AARCH64_ABS64` relocations, plus host XNU full build,
     `NAMI_NO_DRIVERS=1` link, `tools/layer-audit.py --check` (`call: 0, kpi: 0`), and `tools/xnu-diff-audit.py --check`.

5. **Verify on Pixel 5 (`pa27`).**
   - Build and pack a RAM-boot image (`pa27 mkimage` using the new `shim/out/Image.lz4` and a post-`SYS-13` base).
   - RAM-boot on Pixel 5 via `pa27`; confirm:
     - Shim log (`SWEETSHL` / `nami.board` / `nami.fdt`) shows FDT-discovered MDP, SPMI, UFS, WDT, IMEM, splash FB, and
       selected fish `redfin` (no hardcoded fallbacks triggered).
     - `SWEET FISH` animates and stops cleanly on first iOS frame (`AppleCLCD::present()`).
     - `NAMIFDT` handoff intact (`nami.fdt.present=1`), display/touch/Wi-Fi/GPU normal, 0 panics / 0 new CRASH lines.
     - Optional: visually verify on host-rendered PPMs (or owner glance on boot) that `redfin` is unchanged and `default`
       / other species render cleanly.

## Done when

- **Host:** `shim/build.sh` builds a single board-agnostic `shim/out/Image` with zero `R_AARCH64_ABS64` relocations;
  FDT unit tests pass on both Pixel 5 DTB and synthetic non-Qualcomm (`simple-framebuffer`-only) DTBs with zero hardcoded
  MMIO dereferences; `tools/tests/bootfish-render.c` passes and proves byte-for-byte pixel parity for `redfin` at
  `1080x2340` plus clean rendering of alternate device species and the `default` fish across multiple resolutions;
  `tools/layer-audit.py --check` (`call: 0, kpi: 0`) and `tools/xnu-diff-audit.py --check` pass.
- **verified (driver + userland):** Pixel 5 RAM-boot with the new generic shim + updated `sweet_bootfish.c` succeeds
  with FDT-discovered shim peripherals, `NAMIFDT` handoff, `SWEETSHL` intact, `SWEET FISH` clean start/stop, and
  interactive iOS 27.3 desktop with 0 panics / 0 CRASH.

## Stop and report if

- A Pixel 5 ABL quirk requires a fallback that cannot be read from the live FDT (e.g. a PMIC vol-up GPIO not described
  in `gpio-keys`): keep it scoped to a matched `google,redfin` FDT compatible table entry rather than running it
  unconditionally on unknown devices.
- Flashing the boot slot is NOT part of this task (RAM-boot only via `pa27`).

## Result log
- 2026-12-27 14:06 SYS-28/antigravity [r27-sys27-1 (E080CC00)]: audited shim, bootfish, mkadt, and Pixel 5 DTS (read kernel L7/L8/L9/L12/L13/L15/L16/L17/L18, build L11/L12/L13, display L41); captured pre-SYS-28 bootfish golden PPMs / next: Step 1 freestanding FDT discovery + cntfrq_el0 timing
- 2026-12-27 14:20 SYS-28/antigravity [r27-sys28-1 (A8628D51)]: merged: task/SYS-28 (74d88ac2) — generic FDT-driven ARM64 shim (zero hardcoded SM7250 MMIO, zero R_AARCH64_ABS64, cntfrq_el0 timing, device.toml packaging) + shared per-device bootfish catalog (nami_bootfish_art.h, 6 species incl. pixel-identical redfin and wave-blue default). Host: test_shim_fdt.py (5/5), bootfish-render.c --test (exact byte parity on redfin 1080x2340 frames 0-3 + 6x4 resolutions), NAMI_NO_DRIVERS=1 + full XNU build, layer-audit (call:0, kpi:0), xnu-diff-audit PASS. Verified (driver+userland) on Pixel 5 RAM-boot r27-sys28-1 (kern.uuid A8628D51-3456-3C00-B94D-3E3817873F05, left RAM-running, boot slot untouched, undo via reboot/pa27 boot r27-sys27-1): SWEETSHL shows all FDT-discovered blocks (mdp/spmi/ufs/wdt/imem/pshold/gic/cont_splash/volup, ramlog 27f200000/27f800000, bootfish redfin), NAMIFDT 669424B diff=0, SWEET FISH species=redfin 1080x2340 scale=8 pos=(316,1010) stopped cleanly after 96 frames, iOS 27.3 desktop + Wi-Fi + GPU healthy, 0 panics / 0 CRASH.
