# SYS-36: namios report: one command that explains a failed first boot, private data removed

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-36` (worktree `~/wt27/SYS-36`) |
| Priority | - |
| Value / complexity | 4/5 (outside contributors can say why a boot failed) / 3/5 |
| Phone use | light (three RAM boots, TWRP from RAM) |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | `kernel`, `stability`, `tooling` |
| Visual check | no (yes: screenshots / pixel checks are needed; AGENTS.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/SYS-36` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

Someone who tries NamiOS on another phone and gets a black screen has no way to say why. The logs exist (shim log, kernel
ring and crash record at the end of the partition), but only `pa27 crashdump` reads them, and that is tied to the owner's PC.

## Goal

`./installer/ios27-installer report` reads a phone (TWRP, rooted Android, running NamiOS) or existing log files and writes one
file: how far the boot got, the crash message, hardware match, drivers, versions, logs. Private data is removed before the
file is saved, and nothing is sent.

## Steps

1. `installer/report.py`: read the logs, decide which belong to the last boot, work out the stage reached, remove private data.
2. Kernel: one klog line at boot with the iOS build and the kernel UUID.
3. Tests with made-up logs, GitHub issue form, docs.
4. Try it on failed and good boots in QEMU and on the Pixel 5.

## Done when

- Reports on real saved logs contain no address, serial number or app name from the raw log (host check).
- In QEMU, a driver that crashes, one that hangs, an image without a kernel and missing storage are each named correctly.
- On the Pixel 5, a crash and a hang before iOS starts are explained through fastboot and TWRP, and a good boot over SSH.

## Stop and report if

- Reading a phone would need a write to it.

## Result log

