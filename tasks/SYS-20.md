# SYS-20: Generic block-storage registration (core/nami_blkdev) decoupling root mount from UFS

| | |
|---|---|
| State | todo |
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
