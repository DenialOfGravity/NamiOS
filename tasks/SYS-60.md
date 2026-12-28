# SYS-60: Camera and display kexts on other phones: decide between per-chip kexts and one general kext, and gate them until then

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-60` (worktree `~/wt27/SYS-60`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | - (name the topics this task touches in backticks; `pa27 learnings` lists them, `pa27 learnings --task SYS-60` shows them) |
| Visual check | no (yes: screenshots / pixel checks are needed; MAINTAINER.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/SYS-60` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

(say how each item is checked: human-verified = the owner confirmed it; verified (userland) = seen working from iOS;
verified (driver) = probe/sysctl/klog only. MAINTAINER.md "Verification levels")

## Stop and report if

## Result log

