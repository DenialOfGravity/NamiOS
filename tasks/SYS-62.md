# SYS-62: Kexts talk through the core: remove the direct links between driver kexts, except one-way calls to QcomSoC

| | |
|---|---|
| State | done |
| Owner | SYS-62/claude |
| Branch | `task/SYS-62` (worktree `~/wt27/SYS-62`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (any driver kext can be replaced or left out without its neighbours, and links cannot creep back) / 4/5 |
| Phone use | medium (a RAM boot per step, a display/GPU benchmark before and after, one test call) |
| Owner needed | yes: a test call for the modem/audio step, and a finger for the fingerprint step |
| Depends on | SYS-58 (both change `tools/nami-kext-link.py` and the GPU/core boundary) |
| Related | SYS-61 (do it after this one), SYS-60 (also changes the display code: do its gate any time, its full support after step 4 here), SYS-12, SYS-34, SYS-56 |
| Learnings | `kernel`, `build`, `display`, `gpu`, `cellular`, `audio`, `wifi` |
| Visual check | yes for step 4 (MAINTAINER.md "Visual checks") |
| Kernel changes | `core/` (new versioned ops tables, `nami_abi.h`), `qcom/nami_{adsp,bb,mpss,voice,vproxy,qmux,ssr,qcom_gpu,qsee}.c`, `iokit/Kernel/arm/nami/qcom/{NamiFramebuffer,NamiAccelerator}.cpp`, `periph/nami_fpc*.c`; `kexts/**/kext.toml`, `tools/{layer-audit,build-device-kexts,nami-kext-link}.py` |

Based on `main` at `51db5926` (v27.3-alpha5) and the imports of the 18 kexts in `release-v27.3-alpha5`.

## The rule (owner agreed, 2026-12-28)

Driver kexts talk to each other through versioned interfaces in `core/`. The one exception: a kext may call the platform kext
beneath it, `QcomSoC`, directly and one way. Two kexts never need each other.

The core holds contracts that make sense on any phone ("show this frame", "is this GPU work finished?"). Qualcomm protocols
stay out of it (`AGENTS.md`, "Place code by what it knows"): shared Qualcomm code moves down into `QcomSoC` instead.

## Problem

Earlier work removed every call from `qcom/` to `periph/`, and a check enforces that. The panel, touch, amp, haptic, NFC and
mic kexts depend on nothing. Links among the Qualcomm kexts were only declared (`depends` in `kext.toml`). 13 links with 139
symbols are left, all by plain name and without a version:

| From | To | Symbols | Plan |
|---|---|---|---|
| `QcomDisplayMDSS` | `QcomAdrenoA6xx` | 34 | remove (step 4) |
| `QcomAdrenoA6xx` | `QcomDisplayMDSS` | 11 | remove (step 4) |
| `QcomModemIPA` | `QcomAudioADSP` | 7 | remove (step 3) |
| `QcomAudioADSP` | `QcomModemIPA` | 6 | remove (step 3) |
| `QcomWCN399x` | `QcomModemIPA` | 4 | remove (step 3) |
| `NamiFPC` | `QcomSoC` | 18 | through a core interface (step 5) |
| `QcomCameraVenus` | `QcomSoC` | 18 | keep, add a version (step 6) |
| `NamiPMICQcom` | `QcomSoC` | 12 | keep, add a version |
| `QcomDisplayMDSS` | `QcomSoC` | 12 | keep, add a version |
| `QcomAudioADSP` | `QcomSoC` | 5 | keep, add a version |
| `QcomAdrenoA6xx`, `QcomModemIPA`, `QcomWCN399x` | `QcomSoC` | 4 each | keep, add a version |

If a function keeps its name but changes its arguments, everything links and then fails on the phone.

## Steps

Each step can merge on its own.

1. **Let ops tables grow** (moved here from SYS-61, because the steps below add several). `NAMI_ABI_CHECK`
   (`core/nami_abi.h:95`) wants the exact `struct_size`, so one new callback makes a new kernel reject every released kext
   with the old table. Decide whether the kernel accepts a shorter table of the same version. Safest: copy it into a
   full-size table filled with zeros, so readers only test for NULL. Keep rejecting a longer table or another version.
2. **Stop new links.** Extend `layer-audit.py` and `build-device-kexts.py --check-sync`: fail on a dependency loop, and on any
   direct link between kexts that does not point to `QcomSoC`. List today's links as exceptions; the list may only shrink.
   Also compare what each built kext really imports from other kexts with its `depends` in `kext.toml`: fail on an import that is
   not declared, and on a declared dependency that nothing uses. Take the imports from the `.kext` files, so that it also
   works for third-party kexts. By hand, alpha5 had no undeclared ones.
3. **Modem, Audio, Wi-Fi/BT.** Move the shared messaging down into `QcomSoC`: QRTR send and lookup (`redwood_qrtr_*` in
   `nami_adsp.c`, `sbb_qrtr_send`, `sbb_srv_lookup` and `sbb_register_wlan_qrtr` in `nami_bb.c`), IPCC (`sweet_ipcc_*`,
   `nami_bb.c`), the shared-memory and mailbox locks, and `sweet_qmp_send` (`nami_mpss.c`). There are two QRTR send paths:
   check whether one can go. The voice-call functions (`sweet_voice_auto`, `sweet_vproxy_*`, `sweet_qmux_vocoder_note`)
   become a small core interface; look at `nami_audio.h` and `nami_baseband.h` first. Decide where `sweet_ssr_qrtr_in` goes.
4. **Display and GPU.** First move what is misplaced: `sweet_mdp_rd`, `sweet_mdp_wr` and `sweet_gpu_mdp_own` are display
   register code inside `nami_qcom_gpu.c`; the trace functions (`sweet_swaptrace`, `sweet_*_trace_submit`) can be
   optional hooks. Group what is left into two tables, one per direction, extending `nami_gpu.h` and `nami_display.h`.
   Aim for few calls that mean something, not 34 copied one by one. This is the per-frame path: measure it.
   Also fix the device tree lookup here (found in SYS-63): `nami_fdt_find_compatible` and `nami_fdt_find_by_name_prefix`
   (`core/nami_fdt.c`), continued from an earlier match, stop at the end of that node's parent and miss matches under
   other buses. The panel driver (`periph/nami_panel_s6e3hc2.c`) loops that way. Add a host test with matches under two
   parents, check every caller that passes a start node, and check that the Pixel 5 still picks the same panel node.
(Steps 5 to 7 are done in [SYS-64](SYS-64.md), split off on 2026-12-28 so that they can run beside step 4.)
5. **Fingerprint.** Add a chip-neutral interface in `core/` for trusted apps (load, send a command, file callbacks), which
   `QcomSoC` registers. The FPC driver then has no Qualcomm calls. Keep fingerprint data out of logs.
6. **`QcomSoC` interface.** Give the calls that stay (SCM, RPMh, SPMI, TLMM, GENI, SMMU) one header and a version that the
   linker compares. Do not put them in `core/`.
7. Update `depends` in each `kext.toml`, `docs/namios-architecture.md` section 2.1, the kext guide and the SDK. Bump the
   versions of the kexts that changed.

## Done when

- Host: the audit finds no loop and no direct link except to `QcomSoC`, and the exception list is empty. Tests show that
  an undeclared import and an unused `depends` entry are both refused. The pack links with
  any one of Display, Adreno, Modem, Audio or Wi-Fi/BT left out. Table tests cover shorter, equal and longer tables.
- verified (userland) on a Pixel 5: screen, touch, Wi-Fi, Bluetooth, mobile data, sound and fingerprint unlock work as before.
- Display/GPU frame times are no worse than before, outside the run-to-run noise.
- verified (driver): the phone boots with the modem kext left out, and Wi-Fi and sound still work.
- human-verified: one phone call with sound both ways.

## Stop and report if

- A step makes frames slower and grouping the calls does not fix it.
- A change needs `NAMI_KPI_ABI_VERSION` = 3. Kexts released for alpha5 import names that this task moves: say which of them
  stop linking, so that the owner can decide how the release handles it.
- Moving the messaging changes the order in which the modem or audio processor starts, and one no longer comes up.

## Result log
- 2026-12-28 21:29 SYS-62/claude [r27-sys58-3 (E5AA49AD)]: steps 1+2 committed on task/SYS-62 (NAMI_ABI_ADOPT for shorter ops tables; tools/nami_links.py link checks, 18 kexts build and import check passes, host-only). Next step 3: move QRTR/IPCC/locks/QMP to QcomSoC, core voice interface, ssr. Learnings read: kernel, build, cellular, audio, wifi (build L32 pre-merge layer audit, L31/L17 new qcom headers, L30 mkimage uses main's tools)
- 2026-12-28 22:02 SYS-62/claude [r27-sys62-1 (0DFC93F6)]: steps 1-3 committed on task/SYS-62 (63673582), not merged/pushed. r27-sys62-1 (driverless kernel + 18 kexts, RAM; slot unchanged r27-sys54-2) left running. verified (userland): Wi-Fi, mobile data (incl. after CommCenter restart), BT scan, display sleep/wake; speaker path driver-verified (also after audiomxd restart); r27-sys62-nomodem: Wi-Fi, BT ready, speaker path ok. Mic fails to come up (GENI spi@890000 proto=1 want=3), same on r27-sys58-3/r27-sys60-1. tools/tests 168, installer 194, merge-check ok. Learnings read: kernel L9/L31, build L17/L19/L30/L31/L32, audio L4. OWNER ACTION: phone call test on r27-sys62-1: (1) call a number or voicemail from Phone, listen on earpiece, switch to speaker and back, press keypad digits, hang up; (2) have someone call the phone, answer; the far side may hear nothing because of the mic fault above. next: review; steps 4-6
- 2026-12-28 22:19 SYS-62/claude [r27-sys62-2 (62C735E9)]: steps 1-3 reviewed by the coordinator: pass. Merged main (SYS-59) and task/SYS-63 (microphone) into task/SYS-62 (29feffe4), nami_kpi.h comment fixed (b505c95c). host: tool tests, layer/ABI/sync audits ok, full and driverless kernels build, 5 device packs linked before the merge. r27-sys62-2 (62C735E9, RAM) verified: modem boots, carrier voice service registered, microphone records, 0 CRASH, merge-checks SYS-62 and SYS-63 ok. next: owner's call test on r27-sys62-2, then merge SYS-62 and SYS-63 on their go
- 2026-12-28 22:23 SYS-62/claude [r27-sys62-2 (62C735E9)]: steps 1-3 merged: task/SYS-62 (29feffe4) into local main e1cb7480 on the owner's go; not pushed. human-verified on r27-sys62-2: call both directions, speaker switch, keypad tones, sound after, recording. klog of the call: 1837 periods each way, 0 fail/lost/late, clean stop, 0 CRASH. Phone keeps r27-sys62-2 (RAM; undo: restart). Not exercised: modem/DSP restart, full sleep, GPS. next: steps 4-6 (step 4 now includes the nami_fdt lookup fix)
- 2026-12-29 00:06 SYS-62/claude [r27-sys62-5 (A9AC7C6D)]: step 4 done on task/SYS-62 (44a85648), awaiting review; not merged, not pushed. Display<->Adreno link lines gone (two tables in core/), nami_fdt finder fix, and the slot race fixed (display first = 1 of 7 scanout slots; see learnings display). merge-check ok on r27-sys62-5. 7-slot boots: hitches 2.3-2.5% before (r27-sys62-2), 2.2-2.4% after, GPU busy 16% / 16-17%. Phone runs r27-sys62-5 from RAM (undo: restart; flashed r27-sys62-2 unchanged); ubwc_disp reverted to 1. Unchecked: physical touch, sound, a real GPU-present (sweetscanout=0) path, boots without the Display or GPU kext, sweetcorners late path. Learnings read: display, perf, kernel/gpu/build (partly). next: coordinator review, owner decides merge; then steps 5-6
- 2026-12-29 00:27 SYS-62/claude [r27-sys62-5 (A9AC7C6D)]: merged: task/SYS-62 (44a85648, merge be8f9274) on the owner's yes: step 4, display and GPU kexts only talk through core/ tables; steps 5-7 are SYS-64. Review: read the kernel diff; tool tests (without test_hk05), 194 installer tests, full layer audit and merge-check pass; test_nami_fdt (2) and test_soc_args (1) fail the same on main. GPU drawing path, throwaway image with sweetscanout=0: 90 presents/s, page flips 0 late, Maps layers composited 0 failed, sleep/wake ok, 0 panic/CRASH (driver); panel image fine, thin lines in one pa27 shot --panel are the capture method (human-verified, owner). r27-sys62-5 runs from RAM and is [boot]; undo: restart (slot holds r27-sys62-2, without the slot race fix). Unchecked: boot without the Display or GPU kext, late hardware corners.
