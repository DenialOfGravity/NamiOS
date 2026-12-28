# KRN-21: Keep the clock across reboots on any phone: save the RTC offset in the kernel

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/KRN-21` (worktree `~/wt27/KRN-21`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (installed phones start in January 1970 on every boot: heavy `dasd` load and a wrong clock until there is network) / 3/5 |
| Phone use | light (two or three RAM boots, one of them without network) |
| Owner needed | no |
| Depends on | nothing |
| Related | DSP-05 (`sweetrtcoff`), USR-18 (post-boot CPU), SYS-44 (plans `nami_rtc_ops`: agree on where this code goes), PWR-21 (battery record) |
| Learnings | `perf` (L14), `power`, `apfs`, `kernel` |
| Visual check | no |
| Kernel changes | commits on `task/KRN-21` in `xnu/src` (`core/`, `NamiPlatformExpert.cpp`; new switch `nami.power.<leaf>` only if needed for an A/B) |

## Problem

The PM8150 clock chip cannot be written; it counts seconds from its last reset. Real time = chip + an offset, and the only
source of the offset is boot-arg `sweetrtcoff`. `tools/agent/mkimage.py` adds it from the maintainer's own klogs; the
installer does not, and could not know the value for somebody else's phone. `setGMTTimeOfDay()` logs the offset and drops it
("not kept").

Without it a boot starts in 1970 until `timed` has network time (5-10 min in DSP-05's boots), and the 56-year jump kept
`dasd` at 57-81% CPU for over 20 minutes (`perf` L14: idle cpu_avg 22.7 -> 14.6% with the offset). Without network the clock stays
wrong. Seen on the maintainer's phone without the boot-arg; on other phones it follows from the code.

CowiOS solves this with a userland daemon (`cowios/apps/time/cowtime.c`, github.com/mubixbyte/cowios). Do it in the kernel
here: no userland change, and the clock is right before launchd starts.

## Goal

After the clock has been right once, every later boot starts with the right time, on any phone and without network.

## Steps

1. Read `perf` L14 and `clock.c` (`clock_set_calendar_microtime`, `clock_initialize_calendar`).
2. Save: when the time is set, keep the offset and the chip value it was taken at in one small file under `/private/var/local/`.
   `PESetUTCTimeOfDay` is called from `clock.c:828` while the calendar is being set, so do the file write later, from a
   thread call. Write only if the offset moved by more than 2 s; temp file, sync, rename. `core/nami_passcode.c` already writes
   a small file that way.
3. Restore: once root is mounted read/write and before launchd runs, read the file and set the calendar. Refuse it when the
   chip now reads less than the saved chip value (it was reset, the offset is worthless), or when the result is before 2026 or
   absurdly late. Decide and write down how it ranks against `sweetrtcoff` (suggestion: a valid file wins, the boot-arg is the
   fallback, as it can be older).
4. The spare battery-gauge bytes are not free: PWR-21's record is 2 x 11 bytes and fills 0xb1a5..0xb1ba.
5. Keep the chip access where it is now or behind SYS-44's `nami_rtc_ops`; the file logic belongs in `core/`. Keep the klog
   line format `time set to T (RTC r, offset O)`: `mkimage.py` parses it.

## Done when

- **host-only:** a unit test covers the checks in step 3 (missing, damaged, stale file, chip reset).
- **verified (userland):** booted with `MKIMAGE_RTCOFF=0`, network once, then rebooted with Wi-Fi off: `date -u` is right within
  a few seconds from the first process on, and no process has a decades-long etime.
- **verified (userland):** the first boot without a file behaves as today.

## Stop and report if

- Setting the clock between root mount and launchd upsets APFS or iOS timers (`mach_absolute_time` must not move).

## Result log

