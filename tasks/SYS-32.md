# SYS-32: Sibling Snapdragon GPU (NamiMetal A618/A640) and IPA (v4.1/v4.2) catalog support

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-32` (worktree `~/wt27/SYS-32`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (unblocks `sunfish` / Pixel 4a and `flame` / Pixel 4 testers on both `NamiMetal.bundle` GPU acceleration and Qualcomm IPA cellular data without touching `redfin`'s verified A620 / IPA 4.7 paths) / 2/5 |
| Phone use | light (host Metal + kernel unit tests first, then one quick Pixel 5 regression sanity check to confirm A620 + IPA v4.7 are 100% unchanged; boot slot untouched) |
| Owner needed | no |
| Depends on | `SYS-15` (done — version-keyed `nami_ipa_table[]`), `SYS-16` (done — `nami_a6xx_catalog.h` already has A618 & A640 rows) |
| Related | `SYS-15`, `SYS-16`, `SYS-18`, `SYS-31` |
| Learnings | `gpu`, `kernel`, `cellular`, `build` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-32` in `metal/include/hakios-metal/a6xx_compute.hpp` (plus `metal/tests/`), `xnu/src/bsd/dev/nami/qcom/nami_ipa.c`, and host tests (`tools/tests/`) (`AGENTS.md` "NamiOS names and architecture") |

## Problem

We just added FDT-first experimental starter device packs for sibling Snapdragon Pixels (`devices/bramble`,
`devices/barbet`, `devices/sunfish`, `devices/flame`) and solicited community testers. While `bramble` and `barbet`
share SM7250 / Adreno 620 / IPA v4.7 with `redfin`, two concrete gaps still block `sunfish` (Pixel 4a, SM7150 / Adreno
618 / IPA v4.2) and `flame` (Pixel 4, SM8150 / Adreno 640 / IPA v4.1):

1. **`NamiMetal` (`metal/include/hakios-metal/a6xx_compute.hpp`):** While the kernel's `qcom/nami_a6xx_catalog.h`
   already includes structural rows for **A618, A619, A620, A640, and A650**, `NamiMetal`'s `kChips[]` table only
   defines `kChipA635` and `kChipA620`. Any `sunfish` (`0x06010800`) or `flame` (`0x06040001`) device fails `chipFor()`.
2. **Qualcomm IPA cellular data (`xnu/src/bsd/dev/nami/qcom/nami_ipa.c`):** `nami_ipa_table[]` currently contains only
   the `IPA v4.7` (`0x40070000`, SM7250) SRAM layout row, so IPA v4.1 (SM8150 / `flame`) and IPA v4.2 (SM7150 /
   `sunfish`) bail out on version lookup.

## Goal

1. **Add `kChipA618` and `kChipA640` to `NamiMetal` (`metal/include/hakios-metal/a6xx_compute.hpp`):**
   - Ground every hardware field (chip ID / mask, GMEM size, SP/cluster count, max waves/fibers, CCU color/depth
     offsets, UBWC bank/bit layout, register differences) directly in upstream Mesa 25.0.7 Freedreno `fd_dev_info`
     already present in this workspace (or `metal/`'s Mesa sources — cite exact source in comments!).
   - Keep `kChipA620` and `kChipA635` **100% bit-for-bit identical** (preserve all existing `static_assert`s and add new
     `static_assert`s verifying `chipFor(0x06010800)` -> `&kChipA618` and `chipFor(0x06040001)` -> `&kChipA640`, plus
     honest `silicon_verified` comment noting A618/A640 await real hardware testing).
2. **Add IPA v4.1 and IPA v4.2 rows to `nami_ipa_table[]` (`xnu/src/bsd/dev/nami/qcom/nami_ipa.c`):**
   - Add structural `struct nami_ipa_data` entries for IPA v4.1 (`0x40010000`, SM8150 / `flame`) and IPA v4.2
     (`0x40020000`, SM7150 / `sunfish`) grounded in upstream Linux `drivers/net/ipa/data/ipa_data-v4.{1,2}.c` (SRAM
     memory regions, canary offsets, channel/event indices, `smem_expect_base`/`size`), logging clearly when an
     unverified-on-silicon IPA version is matched, while keeping `IPA v4.7` **100% identical**.
   - Add a small host unit test (`tools/tests/test_sys32_catalogs.py` or C/C++ test) verifying `nami_ipa_lookup()` for
     v4.1 / v4.2 / v4.7 / unknown and verifying `NamiMetal`'s `chipFor()` / `rbCcuCntl*()` for A618 / A620 / A635 /
     A640.
3. **Verify zero regressions on Pixel 5 & all host audits:**
   - Run Metal host tests, kernel `NAMI_NO_DRIVERS=1` + full-driver build, `layer-audit.py --check` (`call: 0, kpi: 0`),
     `check-nami-abi.py --check`, `xnu-diff-audit.py --check`, `tools/qemu-smoke.py`, and one quick Pixel 5 RAM-boot
     sanity check confirming Adreno 620 + IPA v4.7 work identically (0 panics / 0 CRASH).

## Steps

1. **Inspect Mesa 25.0.7 Freedreno `a6xx` device tables & `a6xx_compute.hpp` / `a6xx_render_helpers.hpp`.**
   - Extract exact verified A618 (SM7150) and A640 (SM8150) geometry (GMEM size, CCU offsets, UBWC highest_bank_bit,
     SP/fiber/register limits, static state diffs) from the local Mesa 25.0.7 tree (never guess hardware constants!).
   - Add `kChipA618` and `kChipA640` to `kChips[]`, add `static_assert`s and host tests, and verify `metal/` builds
     and passes all Metal host tests.
2. **Add IPA v4.1 (SM8150) and IPA v4.2 (SM7150) rows to `qcom/nami_ipa.c`.**
   - Verify exact upstream Linux IPA v4.1/v4.2 SRAM offsets and channel counts (check `~/ref/` or upstream Linux IPA
     definitions); add rows to `nami_ipa_table[]` with clear `silicon_verified` logging and zero changes to `v4.7`.
   - Add host unit test verifying IPA table bounds, non-overlapping SRAM regions, and lookup behavior.
3. **Full host verification & Pixel 5 regression check.**
   - Coordinate with `SYS-31` if both are active (`pgrep -af build.sh`, `pa27 holder`) so `xnu-slot-0` and Pixel 5
     leases never collide! If `SYS-31` currently holds the Pixel 5, checkpoint `--state paused` once host-side passes
     and wait for the coordinator to hand over the phone.
   - Once Pixel 5 is free: refresh full-driver build in `xnu-slot-0` (`40814549`), verify all host audits +
     `tools/qemu-smoke.py`, RAM-boot on Pixel 5 (post-`SYS-13` base), confirm Adreno 620 + IPA v4.7 + 5-min clean
     uptime (0 panics / 0 CRASH), release lease, merge into local `main`, and close `SYS-32`.

## Done when

- **Host:** `metal/` compiles and passes all Metal host tests (`kChipA618` & `kChipA640` `static_assert`s passing,
  `kChipA620` & `kChipA635` unchanged); new IPA + Metal catalog host test passes; `layer-audit.py --check`
  (`call: 0, kpi: 0`), `check-nami-abi.py --check`, `xnu-diff-audit.py --check`, and `tools/qemu-smoke.py` all pass.
- **verified (driver + userland):** Pixel 5 RAM-boot confirms zero regression on Adreno 620 (`NamiMetal`) and IPA v4.7
  with 0 panics / 0 CRASH over 5 min uptime (boot slot untouched).

## Stop and report if

- Exact upstream IPA v4.1/v4.2 SRAM region offsets cannot be verified from local reference trees or reliable upstream
  sources: never fabricate SRAM offsets — keep `v4.1`/`v4.2` gated or ask the owner before guessing.
- Never flash the boot slot or push to GitHub without explicit owner approval.

## Result log
- 2026-12-27 17:22 SYS-32/antigravity [r27-sys29-2 (8BAF278E)]: host-side complete; waiting for xnu-slot-0 and Pixel 5 from SYS-31. Read learnings: gpu L1-L3, kernel L20-L22, cellular L25-L37, build L11-L14. Committed 3b30ba4c on task/SYS-32: added kChipA618 (SM7150/sunfish, Mesa 25.0.7 FD618 __info7, 512K GMEM, 32x32 tiles) and kChipA640 (SM8150/flame, Mesa 25.0.7 FD640 __info11, 1M GMEM, 32x16 tiles) to NamiMetal (a6xx_compute.hpp, a6xx_render_helpers.hpp, c_api_resources.cpp, a6xx_test.cpp, c_api_test.cpp) with kChipA620/kChipA635 unchanged; added structural IPA v4.1 (0x40010000, SM8150) and IPA v4.2 (0x40020000, SM7150, no-hash/no-drop) rows grounded in upstream Linux ipa_data-v4.{1,2}.c + GSI v4.0 EE0 base rebasing + unverified-silicon logging to qcom/nami_ipa.{h,c} and qcom/nami_mpss.c with IPA v4.7 100% identical; added tools/tests/test_sys32_catalogs.py. Host-verified: metal make test 503/503 pass, tools/tests 34/34 pass (incl. test_sys32_catalogs.py 3/3), layer-audit.py --check --source-only ok (hw 5/0 new), check-nami-abi.py --check PASS, xnu-diff-audit.py --check PASS, validate-repo.py PASS, pa27 names --check clean. No XNU build or Pixel 5 contact made because SYS-31/antigravity is still active in pa27 holder. Next: once SYS-31 hands over xnu-slot-0 and Pixel 5, merge main if SYS-31 merged, run NAMI_NO_DRIVERS=1 + full XNU build, full layer-audit.py --check, tools/qemu-smoke.py, and Pixel 5 RAM-boot regression check (post-SYS-13 base).
- 2026-12-27 17:43 SYS-32/antigravity [r27-sys32-1 (BCCC7018)]: merged: task/SYS-32 (fce3ae43). Verified (host + driver + userland): NamiMetal kChipA618 (SM7150/sunfish, Mesa 25.0.7 FD618 __info7) and kChipA640 (SM8150/flame, Mesa 25.0.7 FD640 __info11) added with kChipA620/kChipA635 bit-for-bit unchanged (make -C metal test 503/503 pass); structural IPA v4.1 (0x40010000) and IPA v4.2 (0x40020000, no-hash/no-drop) rows + GSI v4.0 EE0 rebasing + unverified-silicon logging added in qcom/nami_ipa.{h,c} and qcom/nami_mpss.c with IPA v4.7 unchanged; tools/tests/test_sys32_catalogs.py (3/3) + tools/tests (36/36) + installer/tests (22/22) + NAMI_NO_DRIVERS=1 tools/qemu-smoke.py (PASS 2.44s, all 11 milestones) + full-driver build task_SYS-32-c4d048e984 + full layer-audit.py --check (call:0 hw:5/0 new kpi:0) + check-nami-abi.py --check + xnu-diff-audit.py --check + validate-repo.py all PASS. Pixel 5 RAM-boot r27-sys32-1 (UUID BCCC7018-DD24-3A62-AD82-0EB8D22B4ED6, base r27-sys31-1, boot slot untouched) verified 321s+ (347s klog) clean uptime with 0 panics / 0 CRASH: Adreno 620 (0x06020000, GPU ready 50 ms, NamiMetal active, 90 Hz s6e3hc2 display, Wi-Fi en0 192.168.1.90) and IPA v4.7 (0x40070000, p2early 5/5, INIT_DRIVER accepted, DPM ok, state 3, data plane joined ch2+ch7/ev2, pdp_ip0 up 10.28.122.41) 100% unchanged. Left r27-sys32-1 running in RAM (undo: reboot to fallback). [no new learnings: Both SYS-32 learnings (IPA v4.1/4.2 GSI v4.0 + no-hash layout in cellular.md and NamiMetal chipFor mask + makeCompiler Mesa fd_dev_info contract in gpu.md) were recorded at the prior pause close-out; this session only merged main and ran build/QEMU/Pixel 5 regression verification with no new surprises.]
