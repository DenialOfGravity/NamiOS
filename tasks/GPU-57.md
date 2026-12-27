# GPU-57: Workload-adaptive GPU DCVS, interactive poster pacing, A008/l10r FourCCs, XR opt-out, and RB xr_encode

| | |
|---|---|
| State | done |
| Owner | GPU-57/antigravity |
| Branch | `task/GPU-57` (worktree `~/wt27/GPU-57`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | - (name the topics this task touches in backticks; `pa27 learnings` lists them, `pa27 learnings --task GPU-57` shows them) |
| Visual check | no (yes: screenshots / pixel checks are needed; AGENTS.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/GPU-57` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

(say how each item is checked: human-verified = the owner confirmed it; verified (userland) = seen working from iOS;
verified (driver) = probe/sysctl/klog only. AGENTS.md "Verification levels")

## Stop and report if

## Result log
- 2026-12-27 00:39 GPU-57/antigravity [r27-pwr27-1 (D881C646)]: Read learnings hmetal L68 L69 L78, perf L6 L12 L27 L54, surface L4, stability L2. Baseline traced on r27-pwr27-1 (earth3d-swipe p90 200.5 ms, AegirPoster GPU_SUBMIT p90 252 ms, xr_encode 5.87 ms, 1346 Earth cloud/atmo draws refused from missing A008). Next: NamiMetal fixes + kernel DCVS/poster pacing
- 2026-12-27 01:11 GPU-57/antigravity [r27-gpu57-1 (8CA14EF0)]: Verified (userland) on r27-gpu57-1 (10d695f9, kern.uuid 8CA14EF0) + NamiMetal.bundle (sha d05eb8a9deacb576): 3D Astronomy swipe p90 200.46 -> 55.72 ms (227 vs 124 frames/10s), DCVS holds 625 MHz on workload with boosts=0 and idles cleanly at 275 MHz, xr_rb_enc_fs cuts XR10 writeback 5.87 -> 2.74 ms (2.14x, HM_XR_VERIFY 0/343125 diffs x4), A008/l10r accepted with 0 refusals restoring Earth clouds & atmosphere (confirmed via UBWC-off pa27 shot --panel gpu57-earth-real-panel-1227-011102.png; UBWC restored to 1), Home paging unregressed (11.14/11.51 ms), 21 min uptime 0 panic/CRASH, merge-check ok. Left r27-gpu57-1 (RAM boot; undo: reboot to flashed r27-pwr27-1) and new NamiMetal.bundle (undo: restore .st-prev) live on phone for owner hands-on check; /var/local/hmetal/env restored to a792c9f2, awake off, lease released. Next: owner hands-on check & merge task/GPU-57 to main.
- 2026-12-27 01:45 GPU-57/antigravity [r27-gpu57-1 (8CA14EF0)]: merged: task/GPU-57 (29b722c4). Human-verified (~40 fps, very smooth) and verified (userland) on r27-gpu57-1 (8CA14EF0) + NamiMetal.bundle (277bd90531ece33d): 3D Astronomy swipe on-screen med 22.31 ms (44.8 fps, 50/192 frames at 90 Hz, p90 55.74 vs 200.46 ms baseline), GPU med 12.38/p90 13.65 ms (vs 22.00/28.14 ms), starfield 7.54->1.47 ms, xr_rb_enc 5.87->1.83 ms, total GPU busy 109%->47%, 0 A008/l10r/color(1) refusals, Earth clouds & atmosphere confirmed on UBWC-off --panel shot, 502+18+252 host tests pass, 54 min uptime 0 panic/CRASH. Left r27-gpu57-1, NamiMetal.bundle (277bd90531ece33d), and AegirPoster env (1d7f8ae468fef392) live on phone; lease released.
