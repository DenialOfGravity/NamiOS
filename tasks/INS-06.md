# INS-06: Self-contained installer program for Windows, macOS and Linux with a kext manager

| | |
|---|---|
| State | paused |
| Owner | unassigned |
| Branch | `task/INS-06` (worktree `~/wt27/INS-06`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | - (name the topics this task touches in backticks; `pa27 learnings` lists them, `pa27 learnings --task INS-06` shows them) |
| Visual check | no (yes: screenshots / pixel checks are needed; MAINTAINER.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/INS-06` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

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
- 2026-12-28 13:23 INS-06/claude [r27-sys52-3 (A98E20A7)]: Packaged installer done on task/INS-06 (4221bf10), contains INS-05 and main up to fce4c6a7. Host-only: old and new code build the same iOS tree (254,261 files, 1 differs by its ad-hoc signature only), APFS image and TWRP ZIP read back equal; Windows 11 program: selftest, bring-up build, window, file dialogs, quit; Linux program: selftest. Learnings read: build, tooling, apfs. Side effects on shared things: one UDP datagram to phone port 5142 (refused) from an early UI run, a few read-only adb/fastboot 'devices' calls from Windows; no pa27 lease used. Name check test_nami_names fails on main as well (.gitignore:31, test_report.py:30). C: is at 13 GB free after the comparison builds. NEXT: owner: merge+push, Pages setting, run installer.yml with the release tag; then an image built this way on the phone (not started yet), macOS untested, workflow never run, SYS-54 phone side.
- 2026-12-28 13:32 INS-06/claude [r27-sys52-3 (A98E20A7)]: task/INS-06 now 2c3754e6: main merged in (cleanly mergeable), self-test covers LZBITMAP. Host-only: 107 installer tests pass, Windows and Linux programs rebuilt and self-tested 5/5 (~/redfin27-work/scratch/ins06/pack). Not checked: macOS, the workflows, a full IPSW build on Windows, an image on the phone. Next: owner decides on merge + push, Pages source = GitHub Actions, installer.yml with the release tag; then SYS-54. [no new learnings: learnings of this task were recorded before the previous close-out; this only merges main and extends the self-test]
