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

1. **Gate first; this can merge on its own.** Each block checks chip or hardware version before its first write, and declines
   with one log line if it is not known. The Pixel 5, 4a 5G and 5a keep working as now. Until then, consider
   removing `QcomCameraVenus` from the sunfish and flame packs.
2. List every SM7250 fact per block (clock offsets, register layout, firmware, stream IDs), and compare it with the public
   Linux sources for the SM7150 and SM8150. Mark each as the same, different data, or different logic. Licence rules:
   `AGENTS.md`, `CREDITS.md`.
3. Write the comparison and a recommendation per block in this file. Then `pa27 checkpoint SYS-60 "OWNER ACTION: ..." --state blocked`.
4. After the owner's choice, do it for one block as a proof, starting with the display, since a phone without a screen is
   of little use. Make new tasks for the rest.

5. **Boot shim** (added in review of step 1, 2026-12-28). `shim/sde.c` also touches the display block and runs before the kernel, so
   the kernel's gate does not cover it. Check what it does on an SM7150 and SM8150, and gate it if it writes registers there.
6. **Sister phones.** No device tree dump of a 4a 5G or 5a was available, so only the image's `soc` value was checked for them. Get the
   root `compatible` from a tester; `nami_qcom_chip.h` accepts exactly `qcom,sm7250` or `qcom,lito`.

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
