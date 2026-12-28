# SYS-49: Releases take only builds that match main; no push while redfin.toml misses what done tasks installed

| | |
|---|---|
| State | doing |
| Owner | claude |
| Branch | `task/SYS-49` (worktree `~/wt27/SYS-49`) |
| Priority | - |
| Value / complexity | 4/5 / 2/5 |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Related | SYS-31, SYS-48, GPU-53, INS-03 |
| Learnings | `build` |
| Visual check | no (yes: screenshots / pixel checks are needed; MAINTAINER.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | none |

## Problem

`v27.3-alpha3` announced the Metal work of GPU-51 and GPU-53 and shipped the driver from before it. GPU-53 and INS-03 left their files on the phone as
test installs (`pa27 put`) and never recorded them in `state/redfin.toml`, and the packer takes its files from that record.

## Goal

A release cannot contain a build older than its source, and `main` cannot be pushed while the record misses what finished tasks installed.

## Steps

1. `installer/release_builds.py`: `mk-release.py` and `pack-oss --release` take only builds whose sources equal HEAD's.
2. `tools/agent/record-check.py`: compare the PC's log of installs and flashes with `state/redfin.toml`.
3. `tools/hooks/pre-push`: refuse a push of `main` when step 2 finds something. **Guardrail file: the owner applies the patch.**
4. Bring `state/redfin.toml` up to date, or the first push is refused.

## Done when

- packing with alpha3's Metal build is refused, packing with today's builds gives the alpha4 files (host-only)
- the hook is in place and `record-check.py` finds nothing

## Result log
