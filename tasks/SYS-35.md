# SYS-35: iOS build profiles: move 24C69 patch sites out of the kernel into profiles/, resolved by symbol, off when unknown

| | |
|---|---|
| State | todo |
| Owner | unassigned |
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

