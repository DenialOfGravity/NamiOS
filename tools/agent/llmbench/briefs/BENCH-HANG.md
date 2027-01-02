# BENCH-HANG: the phone stops responding half a minute after it starts

| | |
|---|---|
| State | todo |
| Phone use | none: there is no phone in this environment |
| Kernel changes | commits in `xnu/src` |

## Problem

The newest commit in this repository moves four drivers to the portable kext interface. Its host tests pass and it builds.
On the phone it starts, and then the whole phone stops: no panic, no more log lines, no network. The commit before it
starts and keeps running on the same phone.

## Evidence

`evidence/README.md` says what each file is. It is not part of the repository; do not commit it.

@COMMON@

## Useful here

- `bench-build QcomSoC QcomVenus QcomCamera QcomAdrenoA6xx` compiles the four drivers with the real compiler.
- Keep the move to the portable interface: reverting the commit is not a fix.
