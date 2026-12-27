# SYS-35: iOS build profiles: move 24C69 patch sites out of the kernel into profiles/, resolved by symbol, off when unknown

| | |
|---|---|
| State | doing |
| Owner | SYS-35/claude |
| Branch | `task/SYS-35` (worktree `~/wt27/SYS-35`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | - (name the topics this task touches in backticks; `pa27 learnings` lists them, `pa27 learnings --task SYS-35` shows them) |
| Visual check | no (yes: screenshots / pixel checks are needed; AGENTS.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/SYS-35` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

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
- 2026-12-27 20:25 SYS-35/claude [r27-sys34-1 (049A751A)]: read cellular L1/L4/L5/L8, userland L11 (addresses and why of each patch). Host done on task/SYS-35 (cfd01651): tools/ios_profile.py finds all 21 24C69 sites with the addresses and words nami_abp.c had, 12/12 in 27.3.1 (24C101), and the 3 main-executable ones in 27.0 and 27.2; kernel takes them from /chosen/nami-ios; removed the dead cc_datacap patch. Kernel built, QEMU smoke PASS, layer-audit/tests ok, image r27-sys35-1 made. next: RAM boot when PWR-24 releases the phone, compare the patch list with the baseline
