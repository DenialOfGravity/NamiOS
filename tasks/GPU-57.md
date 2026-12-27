# GPU-57: Workload-adaptive GPU DCVS, interactive poster pacing, A008/l10r FourCCs, XR opt-out, and RB xr_encode

| | |
|---|---|
| State | doing |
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
