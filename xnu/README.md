# xnu/src: the NamiOS kernel source

`xnu/src/` is seeded directly from Apple's open-source **`xnu-12377.121.6`** (macOS 26 / Darwin 25–26,
APSL-2.0), tagged at `xnu-12377.121.6-base`.

All port changes live as regular git commits in `xnu/src/` (no `.patch` series checked into git).
Keep the `xnu-12377.121.6-base` tag intact so the full kernel delta against stock Apple XNU can
always be audited and exported cleanly:

```sh
git diff --stat xnu-12377.121.6-base -- xnu/src/
python3 tools/xnu-diff-audit.py --check
```

## Where our code lives

| Folder in `xnu/src/` | What |
|---|---|
| `bsd/dev/nami/core/` | works on any phone: APFS and iOS 27 compatibility, file and exec hooks, telephony/audio/sensor bridges, `nami_sysctl.{c,h}` (the `nami.*` tree) |
| `bsd/dev/nami/qcom/` | blocks of the Qualcomm chip: GPU, UFS, USB, Wi-Fi/Bluetooth/modem, camera, video, power |
| `bsd/dev/nami/periph/` | separate chips on the board: charger, amplifiers, haptics, NFC, touch, torch |
| `iokit/Kernel/arm/nami/` | IOKit classes (`Nami*`, and Apple's own names where iOS looks one up) |
| `osfmk/platform/nami/` | early boot, scheduling, idle, stall and profiling code |
| `pexpert/pexpert/arm64/NAMI.h`, `config/MASTER.arm64.nami.MacOSX` | the machine configuration (`MACHINE_CONFIG=NAMI`) |
| `pexpert/pexpert/arm64/nami_board_gen.h` | generated from `devices/<codename>/device.toml` by `tools/gen-board.py`: do not edit it |

Most files keep their older `sweet_*.c` / `Sweet*.cpp` names, and so do C symbols. New files are `nami_*.c` / `Nami*.cpp`
(AGENTS.md "NamiOS names and architecture"; `pa27 names NAME` finds where an old path went).

## Size of the delta

`python3 tools/xnu-diff-audit.py --summary` prints the current numbers. On `main`, 26 December 2026, against
`xnu-12377.121.6-base`: 319 files added (+233,117 lines, BearSSL and external headers included), 108 of Apple's files modified
(+3,353 / -129), none deleted.

The tool puts every modified Apple file into one of 8 topics (0 files in `other`):

| Topic | Files | +Ins | -Del | Scope |
|---|---:|---:|---:|---|
| `build` | 20 | +269 | -28 | Makefiles, `makedefs/`, `config/MASTER`, `*/conf/files*`, host/toolchain portability |
| `arm64-platform` | 25 | +949 | -26 | `pexpert/`, `osfmk/arm*`, `osfmk/console/`, `bsd/dev/arm/` (bring-up, GICv3, traps, pmap, serial) |
| `iokit-hooks` | 10 | +515 | -8 | IOKit matching, init, platform driver hooks, libkern C++ runtime |
| `crypto` | 6 | +439 | -9 | BearSSL/PRNG fallback hooks (`libkern/crypto/`, `osfmk/prng/`) |
| `mach` | 16 | +393 | -10 | Mach IPC, scheduler, kernel debug, `printf` hooks |
| `vm-shared-region` | 4 | +62 | -4 | Shared cache, dyld pager, non-PAC arm64e VM fixups |
| `bsd-process` | 18 | +350 | -20 | BSD init/shutdown, iOS 27 syscalls, `posix_spawn`, `pthread`, sysctl |
| `vfs-amfi-sandbox` | 9 | +376 | -24 | VFS, code signing, trustcache, lockdown mode, AMFI hooks |

It also reports how each edit is guarded: `sweet-guarded` (its label for our guards, `ARM64_BOARD_CONFIG_NAMI` and `CONFIG_NAMI`
included), `arch-guarded`, `build/table`, or `unguarded` (mostly iOS 27 ABI edits).

## Apple-File Hygiene Rules (for `FS-01`, `KRN-04`, `DSP-01`, `GPU-01`, `SYS-01`)

To keep `xnu/src/` mechanically rebaseable onto future Apple XNU releases (iOS 27.x / iOS 28):

1. **Isolate new code in files of our own** (`nami_*.c`, `Nami*.cpp`, in the folders above). Drivers, filesystem ports and
   platform helpers MUST live in newly added (`A`) files registered via 1-line entries in `*/conf/files*`.
2. **Keep stock Apple edits minimal.** Limit inline changes in existing Apple files (`M`) to thin
   1–5 line call-out hooks into helpers in our files. Do not exceed **100 changed lines (`ins + del`)**
   in any newly edited stock Apple file.
3. **Guard platform-specific edits.** Wrap our hooks in
   `#if defined(ARM64_BOARD_CONFIG_NAMI)` (or `CONFIG_NAMI`, `CONFIG_NAMI_BRINGUP_DEBUG` for bring-up servers). The build defines
   `ARM64_BOARD_CONFIG_SWEET` along with it, so older guards still work. Use arch guards (`!defined(HAS_APPLE_PAC)`, `!defined(APPLE_ARM64_ARCH_FAMILY)`)
   for generic non-Apple ARM64 behavior.
4. **Never delete stock Apple files (`D`).** Disable unused Apple modules in `config/MASTER*` or
   `*/conf/files*` instead.
5. **Keep an eye on diff headroom (advisory metrics) & structural rebase checks.** `tools/xnu-diff-audit.py --check` enforces structural rebaseability:
   - Zero deleted stock Apple files (`D`).
   - Zero uncategorized (`other`) modified Apple files (add an explicit topic rule in
     `tools/xnu-diff-audit.py` if a new subsystem is genuinely needed).
   - Every topic patch applies cleanly in isolation and sequentially via `git apply --check`
     against `xnu-12377.121.6-base`.
   - File count (`85`), total churn (`3,000` lines), and per-file (`100` lines, plus the 6
     KRN-01/KRN-02 grandfathered files `sleh.c`/`prng_random.c`/`pe_serial.c`/`pe_fiq.c`/`cpu.c`/`start.s`)
     are reported as **advisory headroom metrics** so we notice drift without blocking real hardware bring-up
     (pass `--strict-budgets` to enforce them as hard caps).

## Pre-Merge Audit Commands

Run before merging any kernel task branch into `main`:

```sh
# Full per-topic and per-file audit + budget/rebaseability check (must exit 0)
python3 tools/xnu-diff-audit.py --check

# Compact summary check against HEAD (ignoring unstaged working-tree edits)
python3 tools/xnu-diff-audit.py --target HEAD --summary --check

# Export per-topic patch series and verify `git apply --check` against stock base
python3 tools/xnu-diff-audit.py --export-patches /tmp/xnu-patches
rm -rf /tmp/xnu-patches

# Machine-readable JSON report
python3 tools/xnu-diff-audit.py --check --json
```
