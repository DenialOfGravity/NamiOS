# SYS-34: Granular subsystem & per-IC drop-in kext split and optional peripheral decoupling

| | |
|---|---|
| State | done |
| Owner | SYS-34/antigravity |
| Branch | `task/SYS-34` (worktree `~/wt27/SYS-34`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (splits monolithic `qcom-sm7250.kext` + `periph-redfin.kext` into ~7 Qualcomm IP subsystem kexts and ~8 individual peripheral-IC kexts, and removes all 20 `qcom -> periph` hard symbol links so any board peripheral or optional SoC subsystem can be swapped or omitted without recompiling — true Hackintosh-style mix-and-match for sibling Android phones and instant bring-up bisecting) / 3/5 |
| Phone use | medium (host + QEMU `virt` subset/full proofs first; then one clean Pixel 5 RAM-boot verifying the full granular kext pack with >=5 min uptime; boot slot untouched; coordinate with `FS-07` and `SYS-33` via `pa27 holder`) |
| Owner needed | no |
| Depends on | `SYS-31` (done — multi-kext C + C++ `OSMetaClass` drop-in kext boot + `NAMI_KEXT_MAX_BUNDLED = 64`); coordinate merge order with `SYS-33` (both touch `devices/redfin/kexts.toml`) |
| Related | `SYS-23`, `SYS-31`, `SYS-33` |
| Learnings | `kernel`, `build`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-34` in `xnu/src` |

## Problem

Today `devices/redfin/kexts.toml` bundles all 55 hardware drivers into just two large kexts:
- `qcom-sm7250.kext` (44 sources: SoC foundation, GPU, Display, Wi-Fi/BT, Audio/ADSP, Modem/IPA, Camera/Venus)
- `periph-redfin.kext` (11 sources: OLED panel, touch, keys, charger, haptics, CS35L41 amps, RT5514, FPC Touch ID, NFC, torch)

This limits cross-device reuse and bring-up bisecting:
1. A sibling phone (`sunfish`, `bramble`, `flame`, or a non-Pixel Qualcomm phone) that shares our `CS35L41` speaker amps,
   `SecTS` touchscreen, `DRV2624` haptics, or `QcomAdrenoA6xx` GPU cannot swap out *only* its OLED panel, fingerprint IC,
   Wi-Fi chip (e.g. WCN6850 vs WCN399x), or external modem without rebuilding the whole bundle.
2. Direct `qcom -> periph` symbol calls (**20 symbols across 4 boundaries**, measured via `llvm-nm` on `v27.3-alpha1`)
   currently prevent omitting optional peripheral kexts cleanly:
   - **Speaker amps (11 symbols, `nami_cs35l41.c`):** `_sweet_amp_{dsp_active,healthy,prepare,ready,reprobe,select,set_dsp,start,status,stop,volume}`
   - **Charger / BCL (4 symbols, `nami_charger.c`):** `_sweet_bcl_tick`, `_sweet_charger_{apsd,dump,tick}`
   - **Touch ID IRQ/edge (3 symbols, `nami_fpc.c`):** `_sweet_fpc_{irq_count,level,wait_edge}_kern`
   - **Camera torch/flash (2 symbols, `nami_torch.c`):** `_sweet_torch_flash`, `_sweet_torch_flash_off`
3. Also check inter-subsystem links inside `qcom/` (e.g. `nami_cs35l41.c` / `nami_rt5514.c` calling `_redwood_adsp_fw_file` /
   `_redwood_adsp_fw_free`, or `qcom/` subsystems calling each other across subsystem boundaries) so optional subsystems
   (`QcomModemIPA`, `QcomWCN399x`, `QcomCameraVenus`, `QcomAudioADSP`, and every `Nami*` peripheral IC kext) can be
   omitted without unresolved prelink symbols!

## Goal

1. **Zero `qcom -> periph` direct symbol imports (20 -> 0):**
   Route all 4 peripheral boundaries through versioned `NAMI_ABI_HEADER` ops tables in `core/` (following `SYS-23`
   `NAMI_OPS_INIT` + fail-closed registration checks verified by `tools/check-nami-abi.py --check`):
   - Speaker amp ops in `core/nami_audio.h` (or `core/nami_amp.h`)
   - Charger / BCL ops in `core/nami_pmic.h` (or `core/nami_battery.h`)
   - Touch ID IRQ/GPIO ops in `core/nami_touchid.h`
   - Torch/flash ops in `core/nami_camera.h`
   Every caller in `qcom/` must handle "no peripheral kext loaded" gracefully (return safe default / `-ENODEV` / no-op,
   never panic and never fail prelinking).

2. **Granular modular kext split in `devices/redfin/kexts.toml` (and `tools/build-device-kexts.py`):**
   Split the 55 hardware drivers into clean, reusable IP-block & per-IC kexts (keeping total kext count comfortably
   within `NAMI_KEXT_MAX_BUNDLED = 64` and ~0.8 MB total alignment overhead):
   - **7 Qualcomm IP subsystem kexts:**
     1. `QcomSoC.kext` — `nami_rpmh.c`, `nami_spmi.c`, `nami_tlmm.c`, `nami_geni.c`, `nami_qcom_fdt.c`, `nami_ufs.c`,
        `nami_usb.c`, `nami_qcom_cpufreq.c`, `nami_thermal.c`, `nami_qsee.c`, `nami_llcc.c`, `nami_qcom_pmu.c`
     2. `QcomAdrenoA6xx.kext` — `nami_qcom_gpu.c`, `nami_gpu_perf.c`, `nami_a6xx.c`, `nami_gpool.c`, `NamiAccelerator.cpp`
     3. `QcomDisplayMDSS.kext` — `nami_fb_sysctl.c`, `NamiFramebuffer.cpp`, `NamiM2Scaler.cpp`
     4. `QcomWCN399x.kext` — `nami_geniuart.c`, `nami_bt.c`, `flame_sta.c`, `flame_wlan.c`, `nami_wlan.c`
     5. `QcomAudioADSP.kext` — `nami_sound.c`, `nami_mic.c`, `nami_adsp.c`, `nami_qcom_sensors.c`, `nami_voice.c`, `nami_vproxy.c`
     6. `QcomModemIPA.kext` — `nami_bb.c`, `nami_qmux.c`, `nami_ssr.c`, `nami_ipa.c`, `nami_efs.c`, `nami_ims.c`, `nami_loc.c`, `nami_mpss.c`
     7. `QcomCameraVenus.kext` — `nami_cam.c`, `nami_icp.c`, `nami_vmmu.c`, `nami_venus.c`, `NamiVenus.cpp`
   - **8 Peripheral IC kexts:**
     8. `NamiPanelS6E3HC2.kext` — `nami_panel_s6e3hc2.c`
     9. `NamiTouchSecTS.kext` — `nami_sects.c`
     10. `NamiAmpCS35L41.kext` — `nami_cs35l41.c`
     11. `NamiHapticDRV2624.kext` — `nami_periph_haptic.c`
     12. `NamiNFCST54J.kext` — `nami_periph_nfc.c`
     13. `NamiFPC.kext` — `nami_fpc.c`, `nami_fpcd.c`
     14. `NamiPMICQcom.kext` — `nami_charger.c`, `nami_keys.c`, `nami_torch.c`
     15. `NamiRT5514.kext` — `nami_rt5514.c`
   *(Adjust grouping only if a concrete intra-qcom symbol link makes a slight adjustment cleaner — document any
   inter-kext dependency graph explicitly in `devices/redfin/kexts.toml` and `docs/building-and-releasing-kexts.md`.)*

3. **Prove true optionality (subset prelink + QEMU `virt` boot):**
   - Prove `QcomSoC.kext` alone prelinks and boots on `NAMI_NO_DRIVERS=1` (0 unresolved symbols).
   - Prove `QcomSoC.kext` + `QcomAdrenoA6xx.kext` + `QcomDisplayMDSS.kext` + `NamiPanelS6E3HC2.kext` (no modem, no
     Wi-Fi, no audio, no camera, no NFC, no Touch ID) prelinks cleanly with 0 unresolved symbols and boots on QEMU `virt`.
   - Prove ALL 15 hardware kexts together (plus `NamiCoreCrypto`/`NamiAMFI` once `SYS-33` merges) prelink cleanly with
     0 unresolved / 0 disallowed symbols and boot cleanly on QEMU `virt` and live Pixel 5!

## Steps

1. **Audit exact inter-subsystem symbol graph:**
   - Measure all cross-imports between the 7 planned `Qcom*` subsystem kexts and 8 `Nami*` peripheral kexts using
     `llvm-nm` on built objects.
   - Identify every hard cross-import that blocks omitting an optional kext (the 20 `qcom -> periph` symbols above plus
     any upward/sideways `qcom <-> qcom` or `periph -> QcomAudioADSP` imports like `redwood_adsp_fw_file`).

2. **Decouple `qcom -> periph` (and any non-foundation sideways links) through `core/` versioned ops:**
   - Add versioned `NAMI_ABI_HEADER` ops structs + fail-closed registrars to `core/` (`nami_audio.h` / `nami_pmic.h` /
     `nami_touchid.h` / `nami_camera.h` / `nami_fw.h`), export any new `core/` registration helpers in
     `tools/nami-core.exports`, and update `qcom/` callers + `periph/` registrants.
   - Verify `python3 tools/check-nami-abi.py --check` and `python3 tools/layer-audit.py --check --source-only` pass.
   - Ensure `core/nami_kext.c` `nami.board.kexts` sysctl buffer is large enough to display all 15–17 loaded kext names
     without truncation!

3. **Split `devices/redfin/kexts.toml` and verify subset + full prelink & QEMU `virt` boots:**
   - Update `devices/redfin/kexts.toml` (and `tools/build-device-kexts.py` / `tools/tests/test_nami_kext.py` /
     `installer/tests/test_installer.py` / `docs/building-and-releasing-kexts.md`).
   - Add a host unit test verifying: (a) 0 unresolved symbols for minimal subset (`QcomSoC` only), (b) 0 unresolved
     symbols for UI-only subset (`QcomSoC + QcomAdrenoA6xx + QcomDisplayMDSS + NamiPanelS6E3HC2`), (c) 0 `qcom -> periph`
     imports, and (d) full 15-kext pack builds & prelinks cleanly.
   - Boot minimal subset and full 15-kext pack on QEMU `virt` (`NAMI_NO_DRIVERS=1`), 0 panics.
   - Run `tools/mk-release.py` to confirm release packaging works smoothly with the granular kext pack.

4. **Coordinate with `SYS-33` & `FS-07`, then live Pixel 5 RAM-boot verification:**
   - Check `pa27 holder` (and check whether `SYS-33` has merged into `main`). If `FS-07` holds the Pixel 5 or `SYS-33`
     is pending Pixel 5 verification first, commit verified host + QEMU work on `task/SYS-34`, restore full-driver
     `xnu-slot-0` (`40814549`), run full host audits, checkpoint `--state paused`, and wait for coordinator handoff.
   - Once `SYS-33` has merged and the Pixel 5 is free: merge `main` into `task/SYS-34` (keeping `NamiCoreCrypto` +
     `NamiAMFI` alongside the 15 split hardware kexts -> 17 modular kexts total!), RAM-boot `r27-sys34-1` on Pixel 5
     (base: post-SYS-13 image per `f194fb68`, `MKPAYLOAD_DIR=/home/rory/wt27/SYS-34/tools`), verify `nami.board.kexts`
     lists every kext, verify 90 Hz display, Adreno 620 Metal, UFS, touch, Wi-Fi, BT, cellular/IPA, audio/amps, haptics,
     charger, NFC, Touch ID, and >=5 min clean uptime with **0 panics / 0 CRASH**.

5. **Merge & close:**
   - Restore full-driver `xnu-slot-0` (`40814549`), verify `layer-audit.py --check`, `check-nami-abi.py --check`,
     `xnu-diff-audit.py --check`, `validate-repo.py`, `tools/tests`, and `pytest -q installer/tests`.
   - Record genuine mechanism learnings via `pa27 learn`, merge `task/SYS-34` into local `main`, close with
     `pa27 checkpoint SYS-34 ... --state done` and `pa27 end SYS-34`, and remove `~/wt27/SYS-34`.

## Done when

- `qcom -> periph` direct symbol imports reduced from **20 to 0**, routed through versioned `NAMI_ABI_HEADER` ops in
  `core/` (`tools/check-nami-abi.py --check` PASS).
- `devices/redfin/kexts.toml` builds the granular ~7 `Qcom*` subsystem + ~8 `Nami*` per-IC kexts (plus generic base
  kexts after `SYS-33`), with minimal/UI-only subset prelink + QEMU `virt` boot verified and 0 unresolved symbols.
- Live Pixel 5 RAM-boot (`r27-sys34-1`) verified (`driver + userland`, >=5 min uptime, 0 panics / 0 CRASH) with all
  granular kexts loaded on `NAMI_NO_DRIVERS=1`.
- All host audits & tests pass with full-driver `xnu-slot-0` restored.

## Stop and report if

- Another session (`FS-07` Pixel 5 maintenance or `SYS-33`) holds the Pixel 5 or needs to merge `SYS-33` first: finish
  all host + QEMU work, restore full-driver `xnu-slot-0`, checkpoint `--state paused`, and stop cleanly.
- Never flash the boot slot, push to GitHub, or publish a GitHub Release without explicit owner approval.

## Result log
- 2026-12-27 19:18 SYS-34/antigravity [r27-pwr27-userdata (D881C646)]: audit done: read kernel L17/L19/L20/L22/L23/L24, build L4/L10/L11/L12/L13/L14/L15, tooling L71/L72/L73/L74; mapped full 15-kext llvm-nm symbol graph (20 qcom->periph imports, 1 periph->periph, 4 periph/cam->adsp_fw, plus geniuart/vmmu/llcc/gpu-pm/sensors cross-subsystem edges); next: decouple boundaries via core/ NAMI_ABI_HEADER ops
- 2026-12-27 19:31 SYS-34/antigravity [r27-sys33-1 (F4D37094)]: host+QEMU complete on task/SYS-34 (0d5e1320): decoupled 20->0 qcom->periph imports (plus periph->periph, fw, gpu-pm, sensors, bb->wlan) via versioned core/ NAMI_ABI_HEADER ops (36/36 check-nami-abi PASS), raised NAMI_KEXT_SUMMARY_MAX=4096 with <=160B chunked printf, split devices/redfin/kexts.toml into 15 modular kexts (7 Qcom* + 8 Nami*); verified QcomSoC-only (0 peer imports, QEMU 2.49s), 4-kext UI-only subset (QEMU 2.35s), full 15-kext pack (QEMU 2.67s, 0 panics), and tools/mk-release.py (5 artifacts); restored full-driver xnu-slot-0 (40814549) with all audits PASS (layer-audit call:0 kpi:0 hw:5/0, check-nami-abi 36/36, xnu-diff-audit, validate-repo, tools/tests 37/37, installer/tests 23/23); paused awaiting SYS-33 merge into main before Pixel 5 live RAM-boot
- 2026-12-27 19:47 SYS-34/antigravity [r27-sys34-1 (049A751A)]: merged: task/SYS-34 (c81dbce1, branch tip 77ac47ef) into local main. Verified (userland + driver + QEMU + host): decoupled 20->0 qcom->periph direct symbol imports (plus periph->periph, fw, gpu-pm, sensors, bb->wlan) through versioned core/ NAMI_ABI_HEADER ops (36/36 check-nami-abi PASS), bumped NAMI_KEXT_SUMMARY_MAX=4096 with <=160B chunked summary printf, and split devices/redfin/kexts.toml into 17 modular drop-in kexts (2 generic NamiCoreCrypto/NamiAMFI + 7 Qcom* + 8 Nami*). QEMU virt PASS (0 panics: 3-kext 2.44s, 6-kext UI 2.31s, 17-kext 2.34s); mk-release.py 17-kext OSS pack PASS; Pixel 5 RAM-boot r27-sys34-1 (kern.uuid 049A751A-E0E6-377B-9D6D-6D38E7ACEC7A, base r27-sys33-1, ufsroot=userdata) ran 306.2s+ (klog 333.2s) with panic 0 / CRASH 0, crashes=[]; nami.board.kexts lists all 17 kexts cleanly without truncation; NAMI CRYPTO selftest OK, AppleMobileFileIntegrity active, 90 Hz display (8603 frames, 0 dropped), Adreno 620 Metal (all on hm), UFS 108G userdata, SecTS touch, Wi-Fi en0 192.168.1.90, BT 3MBd, cellular IPA pdp_ip0 10.36.76.23, CS35L41 stereo amps active via nami_amp_ops, DRV2624 haptics, SMB5 charger + QPNP torch, ST54J NFC, FPC Touch ID KFPCD catacomb loaded, Spectra355 camera + Venus; SpringBoard/backboardd/PosterBoard/lsd/securityd/biometrickitd/wifid/CommCenter stable on boot PIDs. Full-driver xnu-slot-0 restored (builds/xnu/task_SYS-34-77ac47efe6); layer-audit call:0 kpi:0 hw:5/0, check-nami-abi 36/36, xnu-diff-audit PASS, validate-repo PASS, tools/tests 38/38, installer/tests 23/23. Left RAM-booted r27-sys34-1 running on phone (0 temp overrides added; boot slot untouched at r27-pwr27-userdata).
