# KRN-22: Mark the boot slot successful so an installed NamiOS keeps booting without a PC

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/KRN-22` (worktree `~/wt27/KRN-22`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (an installed phone may stop starting after a few power-ons) / 3/5 |
| Phone use | medium (read-only first; the write test needs the owner) |
| Owner needed | yes: approval for the partition-table write, and for the flashed-boot test |
| Depends on | nothing (step 4 needs the owner) |
| Related | INS-03 (Restart), HK-05 (slot reset in `pa27`), INS-01, SYS-24 (storage guards), FS-07 |
| Learnings | `boot` (iOS 16: `ios16/boot` L3), `apfs`, `kernel`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/KRN-22` in `xnu/src` (`core/nami_blkdev.c`, `qcom/nami_ufs.c`; new switch `nami.storage.<leaf>`) |

## Problem

The Pixel bootloader takes one try from the active slot at each boot until the system reports the slot successful; at 0 the slot
counts as unbootable. NamiOS never reports it.

- On the maintainer's phone `pa27` hides this: it runs `fastboot --set-active` when 2 or fewer tries are left, 212 times in
  `logs/journal.jsonl` up to 2026-12-28 (RAM boots use up tries too, `ios16/boot` L3).
- `installer/` never resets or marks the slot.
- CowiOS (iOS 16 on the same phone) reports that phones stopped booting without the PC after a few power-ons, and fixed it in
  `xnu/src/bsd/dev/cow_slot.inc` (github.com/mubixbyte/cowios, `ac5be2bf`; APSL 2.0). We have not seen it happen on an installed NamiOS.

## Goal

An installed NamiOS keeps starting by itself, however often it is switched on. No other partition data can change.

## Steps

1. Confirm it: with the owner's flashed image, read `slot-retry-count`, `slot-successful` and `slot-unbootable` in fastboot before
   and after normal power-ons. No reset by `pa27` in between. Do not run the count down to 0.
2. Read only: find `boot_a`/`boot_b` in the GPT and log their attributes. CowiOS uses bit 50 active, 51-53 tries, 54 successful,
   55 unbootable; compare with fastboot's answers. It assumes LUN 0 for `boot_*`: check, do not assume.
3. Write path, off by default. `nami_blkdev` and `ufs_write_blocks_locked` refuse every write outside the root partition on
   purpose. Do not loosen them: add one separate function that can only change those bits of the active `boot_X` entry. It checks
   signature, header CRC, table CRC and entry size first, does nothing unless exactly one slot is active, updates entries and
   header CRCs, flushes, reads back and compares. One GPT copy at a time, and the second only if the first verified, so a power
   cut always leaves one good copy. Host tests on a GPT image, including a cut after every write.
4. **Owner's yes needed** for the first write on the phone. Back up both GPT copies first (outside git).
5. When to mark: only for a boot from the slot, not a RAM boot (find out how to tell them apart; if that is impossible, say so),
   and only once iOS is up and stable, for example 60 s after the first frame.
6. Installer: also reset the tries when it flashes over fastboot (`--set-active` of the slot it wrote), so a new install starts with
   all tries. Find out what TWRP installs can do.

### Trade-off to put to the owner

Once a slot is marked, the bootloader probably no longer falls back to fastboot by itself when a flashed kernel hangs; holding
Volume Down still gets there. Ask whether flashing a new build should clear the mark (`--set-active` does) so that each new
build has to prove itself.

## Done when

- **host-only:** GPT tests pass, and the ordinary write guards still refuse every block outside the root partition.
- **verified (driver):** klog shows the bits written and read back, and fastboot reports the slot successful.
- **verified (userland):** more normal power-ons in a row than there are tries, without `pa27` resetting the slot, all reach iOS.

## Stop and report if

- The two GPT copies disagree, a CRC is wrong, or the attribute bits do not match what fastboot says.
- Anything but the active boot entry's attribute bits and the CRCs would have to change.

## Result log

