# SYS-20: Generic block-storage registration (core/nami_blkdev) decoupling root mount from UFS

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-20` (worktree `~/wt27/SYS-20`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (decouples APFS root mounting, GPT partition discovery, BSD `/dev/` disk registration, and write-guard safety from UFSHCI so eMMC, NVMe, SD, or virtio-blk drivers plug into the exact same root stack) / 3/5 |
| Phone use | light (one RAM boot verifying UFS root mount, APFS read/write, write-guard, and sustained I/O; boot slot untouched) |
| Owner needed | no |
| Depends on | `SYS-11`, `SYS-12`, `SYS-13` (all done) |
| Related | `SYS-12`, `SYS-19`, `SYS-24` |
| Learnings | `storage`, `kernel`, `build` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-20` in new `xnu/src/bsd/dev/nami/core/nami_blkdev.{h,c}`, `xnu/src/bsd/dev/nami/qcom/sweet_ufs.c`, `xnu/src/bsd/conf/files` (AGENTS.md "NamiOS names and architecture") |

## Problem

Today `qcom/sweet_ufs.c` mixes two distinct layers in one file:
1. **Generic NamiOS storage & root-disk plumbing:** GPT partition discovery (`ios27` / `userdata`), logical 512-byte
   sector translation over native 4 KiB blocks, BSD block/char device registration (`ufsroot0` / `rufsroot0` for
   `rd=ufsroot0`), `uiomove` character-device I/O, and the partition write-guard safety interlock (`nami.ufs.guard` /
   `sweet_ufs_guard`) protecting Android partitions from accidental writes.
2. **UFSHCI hardware transport:** Qualcomm UFS controller initialization, UTRD command rings, DMA bounce/prdt setup,
   error recovery, and UIC link management.

A future phone with **NVMe**, **eMMC/SDHCI**, or **QEMU `virtio-blk`** shouldn't have to duplicate GPT parsing, BSD
`bdevsw`/`cdevsw` plumbing, or the partition write-guard — it should just implement a tiny `read_blocks` /
`write_blocks` / `flush` backend and register with `core/`.

## Goal

1. Introduce `xnu/src/bsd/dev/nami/core/nami_blkdev.{h,c}` providing a clean, storage-agnostic block-device layer:
   - `struct nami_blkdev_ops` (`read_blocks`, `write_blocks`, `flush`, optional `get_info` / `recover`, native block
     size, total blocks, max transfer size, flags).
   - Generic GPT partition lookup (`root_part=` / `ufsroot=` boot-arg compatibility), 512-byte logical sector framing,
     BSD `bdevsw`/`cdevsw` + `devfs` node creation (exposing `namiroot0` and backwards-compatible alias `ufsroot0` so
     existing `rd=ufsroot0` boot-args keep working seamlessly!), and the generic partition write-guard (`nami.storage.*`
     with legacy `sweet_ufs_guard` alias if tools still read it).
2. Refactor `qcom/sweet_ufs.c` to become a clean UFSHCI transport driver that registers its LUN(s) with
   `nami_blkdev_register()`, removing duplicated BSD disk/GPT/write-guard boilerplate from `qcom/`.
3. Keep `NAMI_NO_DRIVERS=1` linking cleanly with `core/nami_blkdev.c` compiled in and zero block backends registered
   (logging cleanly when no root device attaches, no panic).

## Steps

1. **Design `core/nami_blkdev.{h,c}`.** Audit every BSD disk, GPT, devfs, and write-guard symbol in `qcom/sweet_ufs.c`
   (including `sweet_pmem.c` / `sweet_ssr.c` touchpoints — preserve existing `nami.ufs.*` / `kern.sweet_ufs_*` sysctl
   contracts cleanly!).
2. **Extract generic layer & adapt `qcom/sweet_ufs.c`.** Add `core/nami_blkdev.{h,c}` to `xnu/src/bsd/conf/files`
   (always compiled in base kernel); wire `sweet_ufs.c` as a registered `nami_blkdev` backend.
3. **Host unit test & audits.** Add a small host unit test for `nami_blkdev` GPT parsing + write-guard boundary checks
   (testing out-of-range and protected-partition writes are refused); verify `pa27 build xnu`, `NAMI_NO_DRIVERS=1` link,
   `layer-audit.py --check` (`call: 0, kpi: 0`), and `xnu-diff-audit.py --check`.
4. **Pixel 5 RAM-boot verification.** Pack with a post-`SYS-13` base (`NAMIFDT` preserved), RAM-boot on Pixel 5, confirm
   APFS root mount (`rd=ufsroot0`), read/write file test on `/private/var/tmp`, write-guard intact, zero UFS errors,
   and 5 min uptime with 0 panics / 0 CRASH.

## Done when

- **Host:** `nami_blkdev` host unit tests pass; `layer-audit.py --check` (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`,
  and `NAMI_NO_DRIVERS=1` link all pass; `sweet_ufs.c` no longer owns `bdevsw`/`cdevsw` or GPT partition parsing.
- **verified (driver + userland):** Pixel 5 boots cleanly into iOS with `rd=ufsroot0`, APFS R/W works, `pa27` SSH and
  apps run normally, 0 panics / 0 CRASH in 5 min.

## Stop and report if

- Any change risks writing outside the iOS root partition (`ios27` / `userdata` GPT bounds): verify the write-guard
  bounds on host tests FIRST before booting on the Pixel 5!

## Result log
- 2026-12-27 11:49 SYS-20/antigravity [r27-sys17-1 (5C2A3C8F)]: Host implementation, unit tests, builds, and audits complete on task/SYS-20 (commit be7b9e9b; read learnings: kernel L1-L16, build L1-L12, perf L12/L15/L28/L29/L36, storage: none prior; host-only, Pixel 5 untouched). Added core/nami_blkdev.{h,c} (dual-compiling in XNU + host tests) owning struct nami_blkdev_ops registry, GPT discovery (root_part=/ufsroot=), HFS+/APFS volume probing, 512 B <-> native-block RMW + aligned fast-path framing, bdevsw/cdevsw/devfs (namiroot0 + ufsroot0 alias), partition write-guard (nami.storage.{guard,guard_hits,info} + nami.ufs.{guard,guard_hits}), FS-04 async worker, and SWEETLOG/SWEETCR1 persistent log flusher. Refactored qcom/sweet_ufs.c into a pure UFSHCI 2.1 transport backend registered via STARTUP(TUNABLES, ...) while keeping sweet_ufs_recover, RPMB, UFS IRQ/diag/pwr, and a second hardware-level partition-bounds interlock before SCSI WRITE(10). Checks (host-verified): tools/test_nami_blkdev.c PASS (ASan+UBSan, -Wall -Wextra -Werror: registration, 4K+512B GPT, chunked reads, overflow rejection, hard/inner write-guard, RMW & Android canary integrity); builds/xnu/task_SYS-20-be7b9e9bd8 ok (full 7.34 MB SHA 3444b0a8 + NAMI_NO_DRIVERS=1 6.27 MB with nami_blkdev.o linked & sweet_ufs.o omitted, ISA ok); layer-audit.py --check call:0 kpi:0 hw:5(0 new); xnu-diff-audit.py --check PASS; pa27 names --check clean; zero bdevsw/cdevsw/devfs/GPT symbols in sweet_ufs.o. Next: awaiting Pixel 5 access for Step 4 RAM-boot verification (pack on post-SYS-13 base with NAMIFDT, rd=ufsroot0 APFS R/W, write-guard check, 5 min 0 panic / 0 CRASH).
- 2026-12-27 12:23 SYS-20/antigravity [r27-sys20-1 (6D945E52)]: merged: task/SYS-20 (302b3c5b, tip f104edb5) into main. Extracted generic core/nami_blkdev.{h,c} (struct nami_blkdev_ops registry, GPT discovery, HFS+/APFS volume probe, 512 B <-> native-block framing, bdevsw/cdevsw/devfs namiroot0+ufsroot0, partition write-guard nami.storage.*+nami.ufs.*, FS-04 async worker, SWEETLOG/SWEETCR1 flusher) and refactored qcom/sweet_ufs.c into a clean UFSHCI 2.1 transport backend with belt-and-suspenders hardware partition-bounds check. Host-verified: tools/test_nami_blkdev.c PASS (ASan+UBSan), builds/xnu/task_SYS-20-f104edb5a1 ok (full 7.35 MB + NAMI_NO_DRIVERS=1 6.26 MB with nami_blkdev.o linked & sweet_ufs.o omitted), layer-audit --check call:0 kpi:0 hw:5(0 new), xnu-diff-audit --check PASS. Verified (driver + userland) on Pixel 5 RAM-boot r27-sys20-1 (UUID 6D945E52-7164-3E4A-AE31-25C2C707D737, packed on post-SYS-13 base r27-sys19-1): rd=ufsroot0 APFS root mount clean, /dev/{r,}namiroot0 & /dev/{r,}ufsroot0 identical NXSB 512 B reads, 1 MiB & 8 MiB /private/var/tmp R/W SHA256-verified, nami.storage.info (backend=ufs part=ios27 bs=4096 sec=512 first=0x127d000 nblocks=11825147 vol=9437184 rw=1 guard=1 hits=0), 239,350 UFS cmds / 86,845 async ops with 0 errors/timeouts/guard hits, Wi-Fi en0 + cellular pdp_ip0 + display/touch SpringBoard (23 targets) + IOAudio2 speaker/haptic all working, 308.4 s uptime with 0 panics / 0 CRASH. Left r27-sys20-1 RAM-running (no temp overrides added; undo: pa27 boot r27-sys19-1), lease released. [no new learnings: mechanism already recorded in storage L1 during paused close-out; Pixel 5 RAM-boot r27-sys20-1 confirmed all recorded behaviors verbatim]
