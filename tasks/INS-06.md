# INS-06: Self-contained installer program for Windows, macOS and Linux with a kext manager

| | |
|---|---|
| State | in progress |
| Owner | claude |
| Branch | `task/INS-06` (worktree `~/wt27/INS-06`) |
| Priority | high |
| Value / complexity | 5/5 / 4/5 |
| Phone use | light (one start of an image it built; not done yet) |
| Owner needed | yes: merge and push, GitHub Pages setting, a test on the phone |
| Depends on | INS-05 (the website; this branch contains it) |
| Related | SYS-54 (phone side of the kext query), INS-04 (other phones) |
| Learnings | `build`, `tooling`, `apfs` |
| Visual check | no (the installer's own window, not the phone) |
| Kernel changes | none |

## Problem

The installer needed Linux or WSL2 and eleven tools (`apfs-fuse`, `ipsw`, `debugfs`, `mtools`, `ldid`, ...). Swapping one kext meant the
command line. Owner, 28 December 2026: make it one self-contained program for every system, in the website's design, small enough to come from the
newest release, with the kext swapper in it and ready for a phone that tells which kexts it runs.

## Goal

One file per system (Windows, macOS arm64 and x64, Linux) that builds, installs and changes a NamiOS image with nothing else installed.

## Steps

1. Read AEA, APFS, ext4 and FAT in our own code; put the system together in memory; helper `tools/namitool`. Done.
2. Boot image reader and writer, kext manager, query client (UDP 5142, protocol in `tasks/SYS-54.md`). Done.
3. Window in the website's design, downloads of releases and platform-tools. Done.
4. Packaging, `selftest`, workflow `installer.yml`, website and guides. Done; the workflow has not run on GitHub yet.
5. Start an image built this way on the Pixel 5, then install it once from Windows.
6. After the merge: run `installer.yml` with the tag of the newest release, and open the macOS programs on a Mac.

## Done when

- A system built by the new code equals one by the old code, file by file (host-only: done, see the log).
- The packaged programs pass `selftest` on Windows, Linux and both kinds of Mac (macOS: only through the workflow).
- An image built by it starts on the phone and iOS works as before: verified (userland).
- The owner installed or swapped a kext with the program: human-verified.

## Stop and report if

- iOS misbehaves on the new image: the one deliberate difference is that Apple's 5,277 groups of hard links stay links.

## Result log

- **28 December 2026, host-only.** Old and new code built the same system from the same IPSWs: 254,261 files, one content difference
  (`libBKDM1.dylib`, only its ad-hoc signature), same owners; modes differ for 17 directories the old code made 0775 and 96 firmware files.
  The old image also had 14,459 empty folders left in `private/var/staged_system_apps`. The finished APFS image reads back with 517,719 of 517,719
  entries equal, and all 88 pieces of the TWRP ZIP match it. 33 minutes on a busy PC, 2.2 GB of memory at most.
- The Linux (12.4 MB) and Windows (10.4 MB) programs build a bring-up image from the v27.3-alpha4 pack. Not tried: macOS, the phone.
