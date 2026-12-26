# PWR-27: Idle CPU and heat: APFS dirty-file list, GMU HFI sequence wrap, shorter GPU boost

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/PWR-27` (worktree `~/wt27/PWR-27`) |
| Priority | tier 1 of 4 |
| Value / complexity | 4/5 / 2/5 |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Related | CPU-01, PWR-02, GPU-36 |
| Learnings | `apfs`, `perf`, `power` |
| Visual check | no (yes: screenshots / pixel checks are needed; AGENTS.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/PWR-27` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

Measured on r27-usr19-1 (0907B69D), 2026-12-26, screen on:

1. `hfi_send_us` compared the GMU's 12-bit reply sequence with an unmasked counter. From message 4096 (1 h 53 min into
   that boot) every GPU level vote waited seconds for a reply it could not recognise, with `sweet_gpu_lock` held: 921
   failed votes in an hour, 28,800 kernel_task wakeups/s, one traced frame about 0.6 s late.
2. Each APFS commit took an iocount on all ~46,000 vnodes to push ~680 files: 4736 walks, 124 ms each.
3. The GPU held 625 MHz for 1 s after the last touch or frame: half the time there while often 7-17 % busy.

## Goal

GPU votes acknowledged past message 4096, commit walks that cost what the changed files cost, a shorter boost tail,
with smoothness unchanged.

## Done when

- [ ] votes acknowledged past message 4096 (driver)
- [ ] `kern.apfs_push_stats` missed 0 in modes 4 and 2, and a walk several times shorter (driver)
- [ ] Home paging pacing the same with a 250 and a 1000 ms boost (`leg-ab.py`)

## Stop and report if

`kern.apfs_push_stats` shows missed > 0: `kern.apfs_push_mode` 1, and report.

## Result log

