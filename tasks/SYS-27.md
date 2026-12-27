# SYS-27: Pluggable hardware video codec interconnect (core/nami_video) decoupling iOS decode/encode from Qualcomm Venus

| | |
|---|---|
| State | todo |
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
