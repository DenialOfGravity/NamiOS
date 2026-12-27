# SYS-35: iOS build profiles: move 24C69 patch sites out of the kernel into profiles/, resolved by symbol, off when unknown

| | |
|---|---|
| State | done |
| Owner | SYS-35/claude |
| Branch | `task/SYS-35` (worktree `~/wt27/SYS-35`) |
| Priority | medium |
| Value / complexity | 4/5 / 3/5 |
| Phone use | light (one RAM boot) |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | `cellular`, `userland`, `build` (name the topics this task touches in backticks; `pa27 learnings` lists them, `pa27 learnings --task SYS-35` shows them) |
| Visual check | no (yes: screenshots / pixel checks are needed; AGENTS.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/SYS-35` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

`core/nami_abp.c` held about 20 fixed addresses and instruction words of iOS 27.3 (`24C69`) for its in-memory patches of iOS
userland. Any cache that was not the iPhone14,6 one was taken for the iPhone12,3 one. On another build every patch would be
refused by the word compare: no crash, but no cellular, and someone has to find each address again by hand.

## Goal

The addresses are data per iOS build, found by a tool; the kernel has none and leaves a feature off when it has no site.

## Steps

1. `profiles/sites.toml` (how to find) and `tools/ios_profile.py` (find, check, pack).
2. `core/nami_ios_profile.{h,c}`: profile from `/chosen/nami-ios`, site by image UUID, one patch function.
3. `mkimage.py` and `installer/builder.py` pack the profile of `device.toml` `[ios]`.
4. Try the next iOS build.

## Done when

- The resolver finds the 21 old sites of `24C69` with the same addresses and words (host).
- It finds every site of 27.3.1 (host).
- On the phone with the new kernel: `nami.board.ios_profile` lists the same patches as before as on, cellular registers,
  location and battery health work (userland).

## Stop and report if

A patch that worked before is refused on the phone.

## Not in this task

The FairPlayIOKit layout (`NamiFPKext.cpp`, `nami_fp_*.h`) and user-client struct sizes; running the resolver inside the
installer.

## Result log

- 2026-12-27 20:25 SYS-35/claude [r27-sys34-1 (049A751A)]: read cellular L1/L4/L5/L8, userland L11 (addresses and why of each patch). Host done on task/SYS-35 (cfd01651): tools/ios_profile.py finds all 21 24C69 sites with the addresses and words nami_abp.c had, 12/12 in 27.3.1 (24C101), and the 3 main-executable ones in 27.0 and 27.2; kernel takes them from /chosen/nami-ios; removed the dead cc_datacap patch. Kernel built, QEMU smoke PASS, layer-audit/tests ok, image r27-sys35-1 made. next: RAM boot when PWR-24 releases the phone, compare the patch list with the baseline
- 2026-12-27 20:36 SYS-35/claude [r27-sys35-1 (5DF10C8E)]: merged: task/SYS-35 (e1e46fc7, merge 4f33316a) into local main, not pushed. Verified (userland) on r27-sys35-1 (5DF10C8E, full-driver kernel of cfd01651): nami.board.ios_profile 24C69 21 sites, all 19 process/patch pairs of the r27-sys34-1 baseline on, none refused; cellular registered with pdp_ip0 up, a current location in the weather widget, Settings Battery shows Maximum Capacity 100 %; 5 min up, 0 panic 0 CRASH; bluetoothd SIGABRT is the same as on r27-sys34-1. Not exercised: gnss-ice off path, gnss-qmi (default off), sweetdsc=1 cache. 27.3.1 sites found on the host only, never booted. Left running: r27-sys35-1 (RAM boot; a power cycle returns to the flashed image); no temp state. Later: FairPlay kext layout, resolver in the installer
