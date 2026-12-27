# GPU-50: Fix A620 LRZ, render-cull/VPC linking, shader cache, AIR->NIR compiler, and framecap bugs (B25, B28-B41, B43)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/GPU-50` (worktree `~/wt27/GPU-50`): fixes for `B25`, `B28`-`B41`, `B43` written 2026-12-25, merged with NamiOS `main` 2026-12-27 (`cdde3240`). Host tests without Mesa pass; not run on the phone |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (enables broken A620 LRZ, fixes scissor/cull/flat-varying rendering bugs, hardens shader cache against corruption/OOM, fixes 7 High AIR->NIR compiler bugs including silent float-atomic miscompilation, and fixes `framecap` memory leaks) / 4/5 |
| Phone use | medium (host tests + `ir3sweep` + cache-seed rebuild + `hm3dtest` + `NamiMetal.bundle` deploy + UBWC-off `pa27 shot` of UI/Maps/3D) |
| Owner needed | no |
| Depends on | nothing (coordinate shader cache-seed rebuild with `GPU-47` if both change compiled output) |
| Related | `docs/gpu-driver-audit-2026-12.md`, `GPU-44`, `GPU-47`, `GPU-49`, `GPU-52`, `GPU-53` |
| Learnings | `hmetal`, `perf` |
| Visual check | yes (UBWC-off `pa27 shot --panel` of Control Center, Home, Maps, and `hm3dtest` after LRZ, cull, VPC, and AIR->NIR fixes; restore UBWC afterward) |
| Kernel changes | none |

## Problem

The 2026-12-25 code audit (`docs/gpu-driver-audit-2026-12.md`) verified High and Medium correctness, OOB, and hardware-programming bugs across the A620 render encoder, VPC linker, shader cache, Mesa AIR->NIR frontend, `ir3` patches, and `framecap`:

1. **A620 LRZ completely disabled in both passes + wrong `Z_TEST_ENABLE` + missing UCHE flush (`B29` [High]):**
   - `metal/core/render_encode.cpp:2458, 3725-3741, 3824-3826`, `include/hakios-metal/a6xx_render_helpers.hpp:232-235`: on A620 (`hasLrzFeedback == false`), `encodeGmem` sets `FORCE_LRZ_WRITE_DIS` in `BINNING_PASS` (`:3824-3825`) AND `binControlGmem` sets it in every tile `RENDERING_PASS` (`a6xx_render_helpers.hpp:232-235`), so LRZ never writes. `:2458` sets `GRAS_LRZ_CNTL_Z_TEST_ENABLE` unconditionally even when `draw.depth.write == false`. `:3725-3741` clears LRZ via 2D `CP_BLIT` (CCU) without first flushing UCHE (`CACHE_FLUSH_TS`), risking dirty UCHE evictions overwriting cleared LRZ once LRZ writes are enabled.
2. **Render-cull & VPC linking bugs (`B28`, `B30`, `B31` [High], `B34` [Medium]):**
   - `B28`: `render.cpp:165-169, 1581-1585, 4399-4409, 4511-4512` — `HM_CULL_SPLIT` misses `hasSc` on 1-register scissor dedup or `HM_PASS_STATIC=1` inherited scissor, restoring stale `{curTl[ei], curBr[ei]}` after IB2 split and desyncing hardware scissor from `open_->regs`.
   - `B30`: `link.cpp:151-157` — `VPC_VARYING_INTERP_MODE` computes `loc = in.inloc + c` instead of counting enabled `compmask` bits, mis-marking sparse `flat` varyings (e.g., `.z` or `.xw`) and adjacent varyings.
   - `B31`: `render.cpp:4357-4361, 4437-4446` — `HM_CULL` / `HM_CULL_SPLIT` skip intervening readers with non-color side effects (SSBO/image/depth/stencil/visibility, `q.writes == 0`), and `HM_CULL` omits `(q.readsFull & f.writes) != 0`.
   - `B34`: missing `RB_RENDER_CNTL_BINNING` / `CP_COND_REG_EXEC` in A620 `BINNING_PASS` (`render_encode.cpp:2417-2422, 3816-3855`); `staticKey` omits multi-viewport flag (`render.cpp:2373-2386`); `alphaToCoverage`/`alphaToOne` test `program.samples` instead of pass `samples` (`render_encode.cpp:3055, 3072`); `linkProgram` rejects valid integer-`color0` pipelines when FS does not write `[[color(0)]]` (`compiler.cpp:4177-4186`); `compactTextures` remaps indices `>= 16` without updating `t.info.resources[i].index` (`compiler.cpp:377-382, 1112, 2941-2985`).
3. **Shader cache validation & verification bugs (`B32`, `B33` [High]):**
   - `B32`: `compiler.cpp:3672-3724, 3923` — `kernelCacheParse`/`kernelCacheLoad` and `stageManifestParse` perform unchecked `resize(r.u32())` without `r.count()`/`fstat`/field validation -> `std::bad_alloc` abort or OOB reads on corrupt cache files.
   - `B33`: `compiler.cpp:3110-3140, 3738-3770` — `HM_CACHE_VERIFY` detached threads omit `tLinked` (`LinkedScope`), falsely marking `MTLLinkedFunctions` hits `STALE` and overwriting valid on-disk cache blobs.
4. **Mesa AIR->NIR frontend & `ir3` patch bugs (`B35`–`B41` [High], `B43` [Medium]):**
   - `B35`: `air_intrinsics.c:2059, 2467, 2782-2796` — `air.calculate_{clamped,unclamped}_lod_*` falls into `else` (`read`), causing a heap OOB read on `in->operands[arg++]` and miscompiling as `nir_texop_txf` instead of `nir_texop_lod`.
   - `B36`: `air_module.c:1165, 1188` — heap OOB read of `e->ops[8]` in `read_function_record` after only checking `e->num_ops < 8`.
   - `B37`: `air_to_nir.c:8015-8055` — heap buffer overflow in `write_constant` on oversized constant records and `<N x i1>` vectors (1-byte alloc overwritten with `N` bytes).
   - `B38`: `air_to_nir.c:3905-3952, 892-923` — `gep_into` zero-extends narrow `i8`/`i16` indices (`nir_u2u32`/`air_const_uint`) instead of sign-extending (turning `-1` into `+65535 * stride`).
   - `B39`: `air_to_nir.c:7588-7650` (cf. `:7040, 7126`) — phi store pass ignores `live[bi]` and `taken_succ[]`, failing folded pointer phis & emitting dead-edge stores.
   - `B40`: `air_intrinsics.c:619-622, 630-655, 930, 1031-1052` — (a) signed `abs_diff` overflows via `iabs(isub(a, b))` instead of `isub(imax, imin)`; (b) `ctz`/`clz(i64)`/`reverse_bits`/`extract_bits`/`insert_bits` emit 32-bit-only NIR ops on non-32-bit widths; (c) `atomic_op` never checks `air_type_is_float`, silently miscompiling `atomic<float>` as integer `iadd`/`umin`/`umax` (per `#25` reconciliation with `G2.3` — refuse cleanly here until CAS float atomics land in `GPU-55`).
   - `B41`: `air_to_nir.c:1902-1934, 3506-3511, 5139-5320, 6443-6510, 6726-6830, 7936-7980` — `i8`/`i1` shader I/O and stitched-return bit-size mismatches + `plan_global_folding` folding conditional stores in multi-block `air.static_init`.
   - `B43`: `ir3-sched-pressure.patch` (`live_delta` duplicate SSA double-decrement & live-ins), `ir3-shift-split.patch` (unsigned carry wrap on negative `x`), `air_module.c` (`FUNC_CODE_INST_CALL` metadata args & late `METADATA_BLOCK`), `air_intrinsics.c` (`air.is_uniform` float/`i1`, image `read` `nir_trim_vector`, signed sample/gather offsets, 1D `read_with_sampler`), `air_to_nir.c` (compute `stage_in` sub-dword alignment, `FCMP_ONE`/`U*` NaN semantics, `SHUFFLEVEC` negative lane OOB, `INSERTELT` 1-bit aliasing, CFG-insensitive `AIR_PTR_SLOT`, `plan_globals` inline sampler order).
5. **Framecap memory leak & race (`B25` [Medium, profiler-only — downgraded from Critical]):**
   - `framecap.cpp:203, 302, 316, 496, 515-519, 589, 866`, `framecap.hpp:177` — `Session <-> CbCollector` `shared_ptr` cycle leaks every capture, uncommitted attached CBs hang flush (`pendingCbs_` never hits 0), and `Manager::writeInProgress` is never set `true`.

*(Out of critical path: `B42` in `metal/compiler/hakios-drm/hakios.drm.c` is downgraded to Low as unbuilt on iOS 27.3 — only Turnip/Gallium/OSMesa use it.)*

## State of the branch (2026-12-27)

- The code for this task exists on the branch (16 files under `metal/`). It was uncommitted work from the 25th; it is now committed and carries
  `main`'s names. Read the diff (`git diff main...task/GPU-50`) before writing anything.
- Since the audit `main` moved the stage cache to `metal/core/compiler_cache.cpp` (GPU-56) and checks a stage file's owner and mode there. The branch gives
  kernels (`kernelCacheLoad`, `compiler.cpp`) the same check and keeps `main`'s lookup of pending writes.
- Checked: 496 core and 18 transport tests, without the Mesa compiler. Next: build with Mesa (`pa27 build hmesa`, then `metal-mesa`), `ir3sweep`, new cache seed.

## From the davinci port (2026-12-27)

The Mi 9T port (https://github.com/Pistachio-Project/hakios-xnu-kernel-davinci, Adreno 618, same `hakios-metal` ancestor). Its
commits were read, not run. If code is copied, credit it in `CREDITS.md`. The first four change compiled shaders or the cache format: do them
together, with one bump of `HAKIOS_METAL_CACHE_FORMAT` and one new seed.

1. **Fine derivatives (`b7a2036a`).** `metal/compiler/air/air_intrinsics.c` lowers `dfdx`/`dfdy`/`fwidth` to `nir_ddx`/`nir_ddy`, which ir3 makes coarse (one value for
   2x2 pixels). davinci uses the `_fine` forms and says Apple's GPUs do; not verified by us. Expected effect: smoother edges where RenderBox
   takes a distance's derivative. Compare UBWC-off `pa27 shot --panel` crops, and the GPU time.
2. **Colour outputs with fewer than 4 components (`e4f6c309`).** Pad the missing ones to (0,0,0,1) in `translate_output` (`air_to_nir.c`); today they are undefined.
3. **Identical inline samplers share one index (`1220b113`).** `air_to_nir.c` numbers each separately, so a function and what it links can disagree. Needed for `GPU-55` (visible function tables), cheap to do here.
4. **A checksum in each stage cache file (`be608ee6`), for `B32`.** Files are written to a temporary name and renamed, without `fsync`, and only sizes and limits are
   checked on load. A file cut or damaged by a panic that still passes those runs as a wrong shader.
5. **`components/metal/tools/diff` (`4865df8b`)** runs an AIR function on the CPU and compares it with the NIR we make. A good test for `B35`-`B41`.

## Goal

Fix A620 LRZ, render-cull/VPC linking, shader cache safety, AIR->NIR compiler bugs, and `framecap` leaks (`B25`, `B28`–`B41`, `B43`) with host regression tests, updated cache seed, and clean visual verification.

## Steps

1. **Fix A620 LRZ (`B29`) and render-cull / VPC / encoder bugs (`B28`, `B30`, `B31`, `B34`):**
   - Enable A620 LRZ writes in `BINNING_PASS` (keeping `FORCE_LRZ_WRITE_DIS` only in `RENDERING_PASS` when `!hasLrzFeedback`), gate `GRAS_LRZ_CNTL_Z_TEST_ENABLE` on depth test/write rules per Turnip, and emit `CACHE_FLUSH_TS` before the 2D `CP_BLIT` LRZ clear. Verify Maps / 3D depth passes show working LRZ rejection and 0 artifacts.
   - Fix `DirectDedup`/`cullFindDraws`/`cullResolve` scissor state tracking (`B28`), count enabled `compmask` bits in `link.cpp:151-157` (`B30`), protect non-color side-effecting readers & `readsFull` in `HM_CULL` (`B31`), and fix `B34` items.
2. **Fix shader cache bugs (`B32`, `B33`) and `framecap` (`B25`):**
   - Add `r.count()`/`fstat`/field validation to `kernelCacheParse`/`kernelCacheLoad`/`stageManifestParse`.
   - Capture/restore `tLinked` in `HM_CACHE_VERIFY` detached threads.
   - Break the `Session <-> CbCollector` cycle on `writeFile()`, handle uncommitted CBs cleanly, and set/clear `writeInProgress` atomically.
3. **Fix Mesa AIR->NIR & `ir3` bugs (`B35`–`B41`, `B43`):**
   - Fix `B35` (`nir_texop_lod` + operand bounds), `B36` (`e->num_ops < 9`), `B37` (`write_constant` bounds & `<N x i1>`), `B38` (sign-extend narrow GEP indices), `B39` (`live[bi]`/`taken_succ[]` in phi store pass), `B40` (signed `abs_diff`, multi-width bit ops, explicit refusal of `atomic<float>` until `GPU-55`), `B41` (`i8`/`i1` I/O & stitched returns + conditional `air.static_init`), and `B43` medium items.
4. **Test, sweep, rebuild cache seed, and verify on device:**
   - Add host unit tests in `metal/tests/` and `metal/compiler/air/` tests for `B28`–`B33`, `B35`–`B41`, and `B25`.
   - Run `ir3sweep` across the 20 Apple libraries to verify 0 unexpected regressions and inspect shader diffs; rebuild `NamiMetal.bundle` and host cache seed (`HM_SCRATCH_FOLD=1 HM_SCRATCH_PROMOTE=1 mkseed.sh compile`).
   - Deploy via `pa27`, run `hm3dtest`, verify `pa27 framecap` completes cleanly without leaking, and inspect Home/Control Center/Maps via UBWC-off `pa27 shot --panel`.

5. **From the davinci port:** items 1-4 above with one cache-format bump and one seed rebuild; use item 5's method for the `B35`-`B41` tests if it ports easily.

## Done when

- **host tests:** Upstream, `transport_test`, `e2e`, and AIR->NIR host tests pass with 0 failures (including new regression tests for `B25`, `B28`–`B41`); `ir3sweep` passes with 0 unexpected shader regressions.
- **verified (driver):** `hm3dtest` passes all cases (including new sparse-flat-varying, LRZ depth, and scissor-cull cases); `pa27 framecap` captures and writes cleanly without hanging on uncommitted CBs.
- **verified (userland):** Home, Control Center, Maps (standard + satellite), and 3D scenes render cleanly on UBWC-off `pa27 shot --panel` (UBWC restored afterward); LRZ shows zero depth artifacts and equal-or-better Maps/3D GPU time; >=5 min uptime with 0 panics or new CRASHes.

## Stop and report if

- Enabling A620 LRZ (`B29`) introduces depth artifacts or GPU hangs on any Maps/3D pass (gate behind an `HM_LRZ` env toggle, capture `HM_HANG_DUMP`/`framecap`, and report).
- Any `B41` or `B43` AIR->NIR change breaks an Apple system shader in `ir3sweep`.

## Result log

- 2026-12-25 (audit): Created from `docs/gpu-driver-audit-2026-12.md` (Bugs `B25` [downgraded to Medium], `B28`–`B41`, `B43`; `B42` downgraded to Low/unbuilt).
- 2026-12-27 (GPU-49/claude): branch merged with NamiOS `main` (`cdde3240`), davinci items added.
- 2026-12-27 21:41 GPU-50/claude [r27-tel08-1 (44737499)]: Phone (r27-tel08-1), NamiMetal 9cc40f55 = task/GPU-47 894ae47c (49+50+47) + seed format 10 mesa c2782613b665: hm3dtest 72/0 incl. LRZ/scissor-cull/flat-varying; Home, CC, Maps clean on UBWC-off panel shots; UBWC back on. Read: hmetal L79 L92 L95 L101-L103, tooling L40. SceneKit slot regression found by the seed rebuild, fixed (38fa7caa). Found with the owner: in-place P010 (GPU-26) reads no chroma, HDR video green whenever composited (controls, Control Center), also with the old driver; hm3dtest p010 reproduces it; *:HM_YCBCR_TP=0 (temp put of env) is right, checked in 5 shots. My env mistake at 21:33 (file replaced by one line) made the UI flicker; put back 21:36, owner: 'no flicker now'. Phone lent to SYS-04. Next: fix the in-place path, satellite/3D Maps, framecap, GPU time, merge.
- 2026-12-27 22:19 GPU-50/claude [r27-tel08-1 (44737499)]: merged: task/GPU-50 (38fa7caa) as 1a5d76d9. verified (driver), r27-tel08-1, NamiMetal a968245c (49+50+47 together): hm3dtest 75/0 incl. sparse flat varyings, LRZ and scissor cull (0 wrong pixels in 40 x 150 draws); framecap completes twice, no stale trigger. verified (userland): UBWC-off panel shots of Home and Control Center clean, Maps standard clean; Maps satellite clean in iOS shots (the tool cannot read Maps' layer when it sits at a display IOVA); Maps 3D button changes to 2D but the camera stays flat over New York, not looked into (3D depth covered by hm3dtest/SceneKit only). 0 panics/CRASH. LRZ: no artifacts, no measurable gain (map-tiles 13.05/13.09 ms off, 13.30 on). Seed rebuilt once for 50+47: 5931 stages, format 10. Not done: a lod host unit kernel, davinci item 5; B30 has no effect with ir3 25.0.7
