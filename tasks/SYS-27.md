# SYS-27: Pluggable hardware video codec interconnect (core/nami_video) decoupling iOS decode/encode from Qualcomm Venus

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-27` (worktree `~/wt27/SYS-27`) |
| Priority | tier 4 of 4 |
| Value / complexity | 3/5 (isolates Qualcomm Venus HFI hardware code behind a generic `core/nami_video` ops interface so newer Venus 6xx/Iris or non-Qualcomm video codecs plug into the same iOS VideoToolbox/IOKit bridge) / 3/5 |
| Phone use | light (one RAM boot verifying H.264/HEVC hardware decode/encode probe and playback; boot slot untouched) |
| Owner needed | no |
| Depends on | `SYS-12` (done); **coordinate with paused `SYS-04`** (preserve `kern.sweet_venus_*` and `SweetVenus` base class per `AGENTS.md` until `SYS-04` merges!) |
| Related | `SYS-04`, `SYS-12`, `SYS-23`, `SYS-25`, `SYS-26` |
| Learnings | `video`, `kernel`, `build` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-27` in new `xnu/src/bsd/dev/nami/core/nami_video.{h,c}`, `xnu/src/bsd/dev/nami/qcom/sweet_venus.c`, `xnu/src/iokit/Kernel/arm/nami/qcom/SweetVenus.cpp`, `xnu/src/bsd/conf/files` (AGENTS.md "NamiOS names and architecture") |

## Problem

Hardware video decoders/encoders change HFI firmware ABIs and register layouts across SoC generations (Qualcomm Venus
4xx vs. 5xx vs. 6xx vs. Iris, MediaTek VCodec, Exynos MFC). Today `qcom/sweet_venus.c` and
`iokit/Kernel/arm/nami/qcom/SweetVenus.cpp` directly couple the IOKit user-client / `IOSurface` session contract to
Qualcomm Venus 5xx HFI queues.

Per `AGENTS.md`, note that `kern.sweet_venus_{on,kernel,hevc,hevc10}` and the `SweetVenus` IOKit base class must remain
intact until `SYS-04` merges because its VideoToolbox plug-ins bind to them.

## Goal

1. Introduce `xnu/src/bsd/dev/nami/core/nami_video.{h,c}` (always compiled in the base kernel):
   - Defines a vendor-neutral `struct nami_video_ops` interface (`query_caps` for supported codecs/profiles/max
     resolutions, `session_open`/`session_close`, `configure`, `submit_bitstream`, `wait_output`, `flush`, `set_rate`).
   - Owns backend registration (`nami_video_register_ops()`), capability reporting (`nami.cam.video_caps`), and clean
     fail-closed `ENODEV` behaviour when no hardware video codec driver is loaded (letting iOS fall back cleanly to
     software VideoToolbox without crashing).
2. Refactor `qcom/sweet_venus.c` to register as a `nami_video` backend (keeping all Venus HFI, firmware loading, and
   SMMU/clock programming strictly inside `qcom/`), and have `SweetVenus.cpp` dispatch through `core/nami_video.h` while
   preserving the `SweetVenus` class name and `kern.sweet_venus_*` sysctls until `SYS-04` merges.
3. Keep `NAMI_NO_DRIVERS=1` linking cleanly with `core/nami_video.o` included and `sweet_venus.o`/`SweetVenus.o`
   excluded.

## Steps

1. **Audit `sweet_venus.c`, `sweet_venus_abi.h`, `SweetVenus.cpp`, and `SYS-04` touchpoints.** Confirm all user-client
   selectors, `IOSurface` mappings, and `kern.sweet_venus_*` sysctls stay 100% compatible with `SYS-04`.
2. **Create `core/nami_video.{h,c}` & wire `qcom/sweet_venus.c` + `SweetVenus.cpp`.** Register Qualcomm Venus via
   `nami_video_register_ops()` and ensure absent-backend calls return `ENODEV` cleanly.
3. **Host unit test & audits.** Add a host test verifying `nami_video` registration, capability query, and absent-driver
   `ENODEV` behaviour; verify `pa27 build xnu`, `NAMI_NO_DRIVERS=1` link, `layer-audit.py --check` (`call: 0, kpi: 0`),
   and `xnu-diff-audit.py --check`.
4. **Pixel 5 RAM-boot verification.** Pack with a post-`SYS-13` base (`NAMIFDT` preserved), RAM-boot on Pixel 5, verify
   Venus probe + `nami.cam.video_caps` + video playback, and 5 min stability with 0 panics / 0 CRASH.

## Done when

- **Host:** `nami_video` host test passes; `layer-audit.py --check` (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`,
  and `NAMI_NO_DRIVERS=1` link pass; `core/nami_video.{h,c}` contains zero Venus/Qualcomm references; `SweetVenus` and
  `kern.sweet_venus_*` remain intact for `SYS-04`.
- **verified (driver + userland):** Pixel 5 boots cleanly with Venus registered through `core/nami_video`, video
  playback works, 0 panics / 0 CRASH in 5 min.

## Stop and report if

- `SYS-04` becomes active on `SweetVenus.cpp` / `sweet_venus.c`: coordinate or wait for `SYS-04` to merge before
  editing those files.

## Result log
- 2026-12-27 13:45 SYS-27/antigravity [r27-sys25-1 (05D0D488)]: Read: kernel L1-L18, build L1-L13, userland L63/L67/L78/L79, ios16/display L16/L20 (no prior iOS 27 video learnings). Host-side implementation complete on task/SYS-27 (0d191381): added vendor-neutral core/nami_video.{h,c} (struct nami_video_ops, nami_video_register_ops, nami.cam.video_caps, ENODEV fail-closed, 0 Venus/Qualcomm references), wired qcom/sweet_venus.c backend registration (rank 220) and iokit/Kernel/arm/nami/qcom/SweetVenus.cpp dispatch (0 sweet_venus_uc_* calls in SweetVenus.cpo; SweetVenus base class, SVENUS_SEL_* ABI, and kern.sweet_venus_{on,kernel,hevc,hevc10} preserved for SYS-04), added tools/test_nami_video.c (all 4 test suites PASS). Verified host-side: NAMI_NO_DRIVERS=1 build ok (sha 56f5da86, nami_video.o + nami.cam.video_caps linked, sweet_venus.o/SweetVenus.cpo omitted), full-driver XNU build restored (builds/xnu/task_SYS-27-0d19138162, sha 9a2c3423), layer-audit --check ok (call 0, kpi 0, hw 5/0 new), xnu-diff-audit --check PASS. Pixel 5 untouched; no lease held. Next: RAM-boot builds/xnu/task_SYS-27-0d19138162 on a post-SYS-13 base (NAMIFDT preserved) once Pixel 5 is free behind SYS-25/SYS-26 to verify Venus probe, nami.cam.video_caps, video playback, and 5 min stability.
- 2026-12-27 14:10 SYS-27/antigravity [r27-sys27-1 (E080CC00)]: merged: task/SYS-27 (ee42f5ce, tip d3a489c5, impl 0d191381) into main. Added vendor-neutral core/nami_video.{h,c} (struct nami_video_ops, nami_video_register_ops, nami.cam.video_caps, ENODEV fail-closed, 0 Venus/Qualcomm references), wired qcom/sweet_venus.c backend registration (rank 220) and SweetVenus.cpp dispatch (0 sweet_venus_uc_* calls; SweetVenus base class, SVENUS_SEL_* ABI, and kern.sweet_venus_{on,kernel,hevc,hevc10} preserved for SYS-04), and tools/test_nami_video.c (PASS). Host verified: NAMI_NO_DRIVERS=1 (bbc8495a), full build (754a7efb), layer-audit --check (call 0, kpi 0, hw 5/0 new), xnu-diff-audit --check PASS. Verified (driver + userland) on Pixel 5 RAM boot r27-sys27-1 (base r27-sys26-1, uuid E080CC00, uptime 363s, 0 panics, 0 CRASH, display 90 Hz / touch FDT-bound / Wi-Fi 192.168.1.90 UP): nami.board.fdt_counts adt=135 fdt_resolved=122 diff=0, nami.cam.video_caps reports qcom-venus H.264/HEVC/Main10 4096x2304, 6 HW sessions / 600 frames with 0 errors / 0 faults / 0 leaked VMMU / pc_n=2 (vtenc_test 1080p H.264 300/300 zc=300; videocodecd -R -N 720p H.264 60/60 & HEVC 60/60; vtdecode --raw H.264 60/60; venusc --surf 4 H.264 60/60 & HEVC 60/60). Left on phone: RAM-booted r27-sys27-1 (undo: reboot to flashed slot or RAM-boot r27-sys26-1); no userland changes, no temp files, lease released. Confirmed video L1. [no new learnings: Mechanism recorded in video L1 at pause and confirmed on live Pixel 5 r27-sys27-1; device verification matched design with no new caveats]
