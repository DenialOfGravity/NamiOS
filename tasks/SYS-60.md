# SYS-60: Camera and display kexts on other phones: decide between per-chip kexts and one general kext, and gate them until then

| | |
|---|---|
| State | paused |
| Owner | unassigned |
| Branch | `task/SYS-60` (worktree `~/wt27/SYS-60`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (stops SM7250 register writes on other chips, and settles how these two kexts reach other phones) / 2/5 for the gate and the decision, 4/5 for full support |
| Phone use | light (one Pixel 5 RAM boot to check for regressions; no other phone is available for tests unless a tester helps) |
| Owner needed | yes: choose the direction after step 3 |
| Depends on | nothing |
| Related | SYS-58, SYS-59, SYS-61 (same review), SYS-62 (also changes the display code: step 4 here after its step 4), SYS-53 (profile registry), SYS-40 (camera hardware path, paused), INS-04 |
| Learnings | `camera`, `display`, `video`, `boot` |
| Visual check | yes for display changes on the Pixel 5 (MAINTAINER.md "Visual checks") |
| Kernel changes | `qcom/nami_{icp,cam,ife,venus}.c`, `iokit/Kernel/arm/nami/qcom/{NamiFramebuffer,NamiM2Scaler}.cpp`; perhaps `kexts/data/qcom/*Profile` and `devices/{flame,sunfish}/kexts.toml` |

Line numbers are from `main` at `51db5926` (v27.3-alpha5). Found by reading the source; nothing was run on these phones.

## Problem

`QcomCameraVenus` and `QcomDisplayMDSS` are in every phone's pack, but contain facts about one chip, the SM7250. The Pixel 5,
4a 5G (`bramble`) and 5a (`barbet`) have that chip. The Pixel 4a (`sunfish`, SM7150) and Pixel 4 (`flame`, SM8150) do not.

1. **The camera processor (ICP) starts by default on any chip.** `icp_mode` is 1 (`nami_icp.c:234`). `sweet_icp_init` only
   needs the GCC, `cam_icp_sierra` and `cam_icp_cpas` addresses, which `nami_qcom_fdt.c` can find in the phone's own device
   tree. `icp_power_up` then writes GCC + 0x7d000 and many camera clock offsets that are right only for the SM7250. On
   another chip those writes can hit unrelated clocks. Not checked: whether the sunfish and flame trees supply all three.
2. **The other camera code has the same offsets** (`nami_cam.c`, `nami_ife.c`), but runs only with the `sweetcam` boot-arg.
3. **Venus has SM7250 offsets too.** It should decline on sunfish and flame, because three addresses it needs
   (`VENUS_QBLK`, `VENUS_SMMU_TBL`, `VENUS_NP_SLOT`) have no device tree lookup and are not in their `device.toml`. That is
   luck, not a check.
4. **Display assumes the SM7250 display block** (DPU 6.x). `NamiFramebuffer.cpp:2525` picks the Qualcomm path when an MDSS
   address exists; it does not read the hardware version. `NamiM2Scaler.cpp` makes the same assumption.

## Goal

No kext writes to a chip it does not know, and there is a decision, with reasons, on how each of the two kexts supports other
chips.

## The decision

| Option | For | Against |
|---|---|---|
| A. Per-chip kexts: name the SM7250, drop it from other packs | honest and quick; no guesses about other chips | driver logic is copied for each new chip |
| B. One general driver with per-chip data in the `Qcom*Profile` kexts | one driver to maintain; `nami_profile` (SYS-53) already does this for the GPU and PMIC | needs correct tables for each chip and a phone to test them on |
| C. Split: general driver logic, plus separate kexts for blocks that differ too much | fits blocks that change between chips | more kexts and more calls between them (see SYS-62) |

The answer may differ per block: ICP, IFE, Venus, display and scaler. Suggested starting point, to be tested by step 2:
B for clocks and display, with a kext declining when it finds no profile for its chip.

## Steps

1. **Gate first; this can merge on its own.** *(Done, merged in `7a6ef990`.)* Each block checks chip or hardware version before its first write, and declines
   with one log line if it is not known. The Pixel 5, 4a 5G and 5a keep working as now.
2. **Comparison (done 2026-12-28, host-only).** Every SM7250 fact per block (ICP, IFE/Camera, Venus, Display/DPU, Scaler) compared against SM7150 (`sunfish`) and SM8150 (`flame`) from `torvalds/linux` (`v6.14` `38fec10eb60d`, `master` `ec4bfec84a86`) and `LineageOS/android_kernel_google_msm-4.14` (`lineage-20` `fe61ffb52659`). Full verified table and citations: [docs/sys60-soc-comparison.md](../docs/sys60-soc-comparison.md).
   - **Display / DPU & Scaler (`QcomDisplayMDSS`):** ~95% identical across DPU 5.0 (SM8150), 5.2 (SM7150), and 6.1 (SM7250). Same bases (`MDSS`, `DSI0`, `CTL`, `VIG`, `DMA`, `LM`, `DSPP`, `DS`, `PP`, `PP_DITHER`, `DSC`, `WB2`, `CDM0`, `INTF1`, `INTF1_TEAR_INTR`, `WB2_DONE`, `VIG_CSC_10`, `SmartDMA v2.5`). Differs only in UBWC version/HBB (dec 2.0/HBB14 vs dec 3.0/HBB15 vs dec 4.0/HBB14), MDP SMMU SIDs + ABL CB discovery (`nami_vmmu.c` hardcodes CB2), QSEED3 vs QSEED3LITE (same bilinear register offsets; confirm SM8150 on silicon), and board splash/panel state.
   - **Venus (`nami_venus.c`):** ~3,800-line HFI v4 / PAS 9 / codec engine is identical across all three chips. Differs in VideoCC PLL0 family (Lucid vs Fabia vs Trion), GCC/VideoCC clock lists (SM8150 moves AXI clocks to GCC), `VIDEO_CC_XO` (`0x980` vs `0x984`), TBU vote (`0x7d054` vs `0x7d044`), efuse, SMMU SID count/values, FW PA, and board RAM carve-outs (TBU PA and RPMh BCM names unknown without live `cmd-db`/FDT).
   - **Camera (ICP, IFE, `nami_cam.c`):** Mixes SoC differences (4 Alpha-PLL families: Lucid/Zonda vs Fabia/Agera vs Trion/Regera; shifted SM8150 CAMCC offsets; CSIPHY v1.2 vs v1.1 base/stride/tables; `refgen-kona` vs legacy `refgen`; SM8150 `vfe175` internal IQ offsets **unknown** from public sources) with hardcoded Pixel 5 board hardware (IMX363/481/355, Dialog SLG51000 @ SE9, PM8150L GPIOs, LC898129 VCM/OIS).
3. **Recommendations (written 2026-12-28; awaiting owner's choice):**
   - **Display / DPU & Scaler → Option B** (one general `QcomDisplayMDSS` driver + per-chip data in `QcomSM*Profile` + dynamic MDP SMMU CB discovery; decline when no profile matches). Low–medium effort (1–2 days after SYS-62 step 4).
   - **Venus → Option B** (one general Venus driver + per-chip data in `QcomSM*Profile` + shared Lucid/Fabia/Trion PLL helper; split `QcomVenus` from Camera so other chips can enable video without Pixel 5 camera code). Medium effort (2–3 days).
   - **Camera (ICP, IFE, `nami_cam.c`) → Option A for now (SM7250-only; drop camera from `sunfish`/`flame` packs), moving to Option C (split board sensor/PMIC/VCM from SoC Titan 175 tables) only when a tester brings up a phone's camera.** Zero risk now; avoids guessing untested PMIC/sensor/ISP registers.
4. *(Waits for SYS-62 step 4; NOT started yet.)* Implement the owner's chosen direction in stages:
   - **Proof block (this task, after SYS-62 step 4):** convert `QcomDisplayMDSS` (Display/DPU + `NamiM2Scaler`) to **Option B** — register a `"display.mdss"` profile in `QcomSM{7250,7150,8150}Profile` (UBWC enc/dec/HBB/static, MDP SMMU stream IDs, QSEED kind), replace hardcoded `MDP_SMMU_CB = 2` in `nami_vmmu.c` with dynamic SMR-to-CB lookup, and decline cleanly when no profile matches.
   - **Follow-up tasks:** (a) split `QcomVenus` out of `QcomCameraVenus` and convert it to **Option B** (`"video.venus"` profile + shared Lucid/Fabia/Trion Alpha-PLL helper); (b) keep Camera (`nami_cam.c`, `nami_ife.c`, `nami_icp.c`) **SM7250-only (Option A)** and drop it from `sunfish`/`flame` packs until a tester brings up a phone's sensors, at which point split board sensor/PMIC/VCM wiring from SoC Titan 175 tables (**Option C**).

5. **Boot shim** (added in review of step 1, 2026-12-28; **analysis done 2026-12-28, host-only, awaiting owner's choice**):
   - **What `shim/` touches for the display:**
     - `shim/shim.c:198-199` finds `qcom,sde-kms` / `mdp_phys` (matches `0x0ae00000` on SM7250, SM7150 `sdmmagpie-sde.dtsi:16-23`, and SM8150 `sm8150-sde.dtsi:15-22`).
     - `shim/sde.c` `sde_probe()` reads `MDSS_HW_VERSION` (`+0x000`), `CTL0..5` (`0x2000+0x200*n`, incl. `CTL_INTF_ACTIVE +0xf4`), `VIG0..3` (`0x5000+0x2000*n`), `DMA0..3` (`0x25000+0x2000*n`), `LM0..1` (`0x45000/46000`), `PP0..1` (`0x71000/71800`), `DSC0` (`0x81000`), active `INTF` (`0x6b000+0x800*k`, `INTF_TEAR_EN +0x284`, `INTF_TEAR_AUTOREFRESH +0x2b4`).
     - In a normal boot, `shim/sde.c` performs **one register write**: `sde_autorefresh(1)` (`shim/shim.c:696`) writes `(1u << 31) | 1` to `sde.intf + 0x2b4` (`INTF_TEAR_AUTOREFRESH`), guarded by `if (!sde.intf || !sde.tear_en) return;`.
     - `shim/disptest.c` (only built with `-DSHIM_DISPTEST`) writes `VIG0`/`VIG1`, `CTL_FLUSH`, `CTL_START`, `INTF_TEAR_AUTOREFRESH` assuming dual-pipe `VIG0+VIG1` and `1125x2436`. `shim/console.c`, `shim/bootscreen.c`, and `shim/mmu.c` touch only framebuffer RAM, no display registers.
   - **SM7150 (DPU 5.2) and SM8150 (DPU 5.0) compatibility (verified in `torvalds/linux v6.14` `dpu_5_{0,2}_*.h`, `dpu_hw_{ctl,intf}.c`, `LOS-msm4.14` `*-sde.dtsi`):** every register `shim/sde.c` reads and writes is at the **exact same offset** on DPU 5.0 (SM8150), DPU 5.2 (SM7150), and DPU 6.1 (SM7250).
   - **Risk on other chips:** `sde_probe()` reads `MDSS_HW_VERSION` at `+0x000` (`hw >> 28` = major version: `5` on SM7150/SM8150, `6` on SM7250) and **never checks it** (and loops `k < 6` on `CTL_INTF_ACTIVE` instead of `k < 4`). On **DPU >= 7.x** (e.g., SM8350/SM7325), `INTF` moved to `0x35000+0x1000*n`, so `sde_probe()` reads unrelated registers and `sde_autorefresh(1)` could write to the wrong offset if `+0x284` reads non-zero. On **DPU < 5.0** (SDM845), `CTL_INTF_ACTIVE` and `INTF_TEAR_*` do not exist.
   - **Chosen fix (to implement later; NOT implemented in this job):** check `uint32_t major = hw >> 28;` right after `rd32(mdp_base)` in `sde_probe()` — decline with one log line if `major != 5 && major != 6` (rejecting DPU < 5.0, DPU >= 7.0, and `0x0`/`0xffffffff` reads), and cap `CTL_INTF_ACTIVE` scan at `k < 4`. Test: host unit test on `sde_hw_supported(hw)` + `qemu-smoke.py` + one Pixel 5 RAM boot confirming `hw 6001xxxx`, bootfish, and Home Screen.
6. **Sister phones.** No device tree dump of a 4a 5G or 5a was available, so only the image's `soc` value was checked for them. Get the
   root `compatible` from a tester; `nami_qcom_chip.h` accepts exactly `qcom,sm7250` or `qcom,lito`.

## Owner decisions

- **2026-12-28 — Camera, video, and display direction (step 3):** Owner chose Option 1: *"Shared + profiles (B) for Display/Scaler & Venus (split Venus from Camera); Camera SM7250-only (A) until ported, then split (C)"*.
- **2026-12-28 — Boot shim gate (step 5):** Owner chose Option 1: *"Gate shim/sde.c to DPU 5.x and 6.x (allows SM7250, SM7150, SM8150; blocks DPU 4.x and 7.x+)"*.

## Done when

- Host: a test shows that each block declines for an unknown chip and starts for the SM7250; all device packs build.
- verified (userland) on a Pixel 5: screen, Camera and video playback work as before.
- The decision per block is recorded here, with the owner's choice.
- Other phones: say "host-only" unless a tester has run it on that phone.

## Stop and report if

- The gate changes behaviour on a Pixel 5.
- A step needs register values that no public source or phone can confirm. Do not guess them.

## Result log
- 2026-12-28 19:56 SYS-60/claude [r27-alpha5-1 (F3C4511B)]: step 1 gate committed; host test passes; next: audits, pack builds, one Pixel 5 RAM boot. Learnings read: camera L1-L11, display L22-L42, video L1, boot L1-L11 (display L41, boot L5 relevant).
- 2026-12-28 20:33 SYS-60/claude [r27-sys60-1 (F3C4511B)]: step 1 (gate) done, not merged: task/SYS-60 d4f543c2. Host: chip-gate test, layer/ABI/sync audits, full kernel+layer audit, 5 device packs verified. RAM boot r27-sys60-1 (alpha5 nodrivers kernel 51db5926 + these kexts, F3C4511B): no gate declined, no panic; verified (userland) home screen (panel shot, ubwc_disp 0 then restored), injected touch, Camera rear stream + front preview, VideoToolbox HW decode h264+hevc. Left: phone RAM-running r27-sys60-1, free for SYS-58; slot fallback untouched. Unchecked: finger touch, on-screen video, bramble/barbet live FDT strings, sunfish/flame. merge-check refuses (new qcom header counts as base file): needs a full-kernel boot before merge. Next: coordinator review; steps 2-4 open. Learnings read: camera, display, kernel, build entries named by pa27 start.
- 2026-12-28 21:17 SYS-60/coord [r27-sys58-3 (E5AA49AD)]: step 1 merged into main with SYS-58 (7a6ef990); merge-check ok on r27-sys58-3. Coordinator review: no way round the gate found. Next: steps 2-6 (display part after SYS-62 step 4). [no new learnings: coordinator merge only; learnings were recorded at the last close-out]
- 2026-12-28 23:47 SYS-60/antigravity [r27-sys62-5 (A9AC7C6D)]: steps 2-3 (host-only) committed in b9e52929 (docs/sys60-soc-comparison.md + tasks/SYS-60.md). OWNER ACTION: choose approach (A/B/C) for Display+Scaler, Venus, and Camera on SM7150/SM8150. Learnings read: camera L1-L11, display L22-L43, video L1, boot L1-L11 (camera L10-L11, display L41-L42 relevant). Note: pa27 start deferred because SYS-62 holds an exclusive phone lease; no phone commands run.
- 2026-12-28 23:59 SYS-60/antigravity [r27-sys62-5 (A9AC7C6D)]: step 3 decision recorded (Option 1: B for Display/Scaler & Venus split, A->C for Camera); step 5 shim/sde.c analysis committed (host-only). OWNER ACTION: decide whether/how to gate shim/sde.c now.
- 2026-12-29 00:01 SYS-60/antigravity [r27-sys62-5 (A9AC7C6D)]: step 5 decision recorded (Option 1: gate shim/sde.c to DPU 5.x-6.x). Steps 2, 3, 5 analysis and owner choices complete; steps 4 and 5 implementation wait for SYS-62 step 4. [no new learnings: owner decision recorded; shim/sde.c mechanism learning already recorded on previous checkpoint]
- 2026-12-29 00:54 SYS-60/antigravity [r27-sys64-1 (11506D06)]: step 4 (Display/DPU & Scaler Option B proof block) host-verified on branch task/SYS-60-step4 (b6e570c6): added display.mdss profile schema (qcom/nami_mdss_profile.h) + SM7250/SM7150/SM8150 profiles in QcomSM{7250,7150,8150}Profile (bumped to 2.0.1), replaced hardcoded MDP_SMMU_CB=2 in nami_vmmu.c with dynamic SMR-to-CB discovery, converted NamiFramebuffer.cpp and NamiM2Scaler.cpp to profile-driven init/UBWC/scaler/SMMU config declining cleanly on missing/mismatched profiles. Host audits & tests pass: 182/182 tools/tests (incl. new test_sys60_mdss_profile.py + updated test_sys60_chip_gate.py), build-device-kexts --all-devices --check-sync/--check-versions, all 5 device packs (redfin/bramble/barbet/sunfish/flame) built & prelink-verified against NAMI_NO_DRIVERS=1, layer-audit --check --kexts (0 violations across all 5 packs), check-nami-abi --check --kexts, xnu-diff-audit --check, secret-scan clean. Learnings read: display L37-L45, build L20-L33, kernel L1-L7 (display L44/L45, build L31 relevant). Phone untouched (SYS-64 holds exclusive lease / r27-sys64-1 awaiting review + owner finger test). Next: rebase onto SYS-64 after merge and run Pixel 5 RAM-boot regression + UBWC-off pa27 shot --panel visual check (note: new qcom/nami_mdss_profile.h needs full-kernel boot per build L31 before merge).
- 2026-12-29 01:13 SYS-60/antigravity [r27-sys60-2 (11506D06)]: steps 4+5 combined on task/SYS-60-steps4-5 (23126632 = 04a02b5c step 5 + 23126632 step 4 over SYS-64 bd80558d), host+Pixel 5 RAM-boot verified, ready to merge after SYS-64. Host: 9/9 unit tests (test_shim_sde, test_sys60_mdss_profile, test_sys60_chip_gate), --all-devices --check-sync, --check-versions, check-nami-abi, xnu-diff-audit, full layer-audit (0 violations), shim build, NAMI_NO_DRIVERS=1 + monolithic xnu builds (ISA check ok), qemu-smoke (11/11, 2.81s), all 5 device kext packs (redfin/bramble/barbet/sunfish/flame). Pixel 5 RAM boot r27-sys60-2 (kern.uuid 11506D06, 5.6+ min uptime, 0 panics, 0 CRASH, merge-check --ref task/SYS-60-steps4-5 ok): verified (driver) shimlog sde hw 60010000 + bootfish redfin + display ready, 18/18 kexts loaded (QcomSM7250Profile@2.0.1, QcomDisplayMDSS@2.0.2, QcomSoC@2.0.2), display.mdss profile bound (SM7250 DPU 6.1, qseed3lite, UBWC dec4/enc3 hbb14, sid 0xb40/0x402), dynamic MDP SMMU CB2 discovered via SMR3 (0 faults), 0 gate declines; verified (userland) UBWC-off pa27 shot --panel Home Screen clean (sys60-panel-1229-011232.png, ubwc_disp restored 1 and verified UBWC 0 errors), injected touch unlock+page swipe, M2Scaler HW jobs (hw=12, avg 1287us, 0 smmu_flt), VideoToolbox HW H.264 encode+decode (15/15 frames, 0 errors). Left phone RAM-running r27-sys60-2 (slot fallback r27-sys62-2 untouched, UBWC restored). Learnings read: display L42-L46, boot L4-L12, build L1-L26 (display L44/L46, boot L12 relevant).
- 2026-12-29 01:18 SYS-60/antigravity [r27-sys60-2 (11506D06)]: merged: task/SYS-60-steps4-5 (23126632, merge 10d74cdf) into main on owner approval. Steps 4 (Display/DPU & Scaler Option B proof block + dynamic MDP SMMU CB) and 5 (shim/sde.c DPU 5.x/6.x gate) live on main; pre-merge-commit hooks (layer-audit, check-nami-abi, build-device-kexts --check-sync) passed; merge-check SYS-60 --ref task/SYS-60-steps4-5 ok on r27-sys60-2 (kern.uuid 11506D06). Remaining in SYS-60: follow-up Option B split for Venus, Camera Option A pack cleanup for sunfish/flame, and sister phones (step 6).
