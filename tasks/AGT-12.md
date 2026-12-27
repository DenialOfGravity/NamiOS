# AGT-12: Sort out the tool scripts: remove dead ones, list the rest in docs/tools.md

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/AGT-12` (worktree `~/wt27/AGT-12`) |
| Priority | - |
| Value / complexity | 3/5 (agents and contributors find the right tool; about 2,900 dead lines gone) / 2/5 |
| Phone use | none |
| Owner needed | yes (approves the removal list before anything is deleted) |
| Depends on | nothing |
| Related | AGT-07, AGT-11 |
| Learnings | `tooling` |
| Visual check | no |
| Kernel changes | none (one comment in `phone/bt/bluetool.c`) |

## Problem

`tools/` and `phone/` hold about 300 scripts and small programs. Many came over from the iOS 16 project and no longer apply, and
`docs/tools.md`, the page meant to list them, does not exist (`tools/agent/README-pa.md` points to it).

## A: remove (24 files, 2,931 lines; git keeps them)

Nothing that stays uses them, except the mentions named in step 1.

- `tools/agent/nami-trace-rs.py`: an older copy of `nami-trace.py` with two extra debug prints; no caller.
- `tools/agent/bench/` (all 9 files): the benchmark set for iOS 16's `SweetMetal2.bundle`, which `SYS-10` removed.
- `tools/agent/quickwins-launchd.py`, `test_quickwins_launchd.py`, `bt-launchd.py`: hand edits of the phone's launchd.plist.
  `tools/ios27root/gen-launchd-plist.py` does the Bluetooth part; the other tweaks break the kernel-only rule.
- `tools/agent/tid-bringup.sh`: starts the old fingerprint daemon `sweetfpcd`.
- `tools/agent/klog-r9.py`: works with one old kernel only (fixed addresses); `klog.py` replaced it.
- `tools/agent/xnu-tree-convert.sh`, `hfsgrow-backup.sh`: one-off jobs of the iOS 16 project.
- `tools/agent/gpu-owners.py`: compares with Turnip, for one test of 15 November.
- `tools/agent/nfc-oslog.sh`: needs a program and notes that are not on this PC.
- `tools/agent/token-ledger.py`: counts tokens of the retired phone-agent outbox workflow.
- `tools/agent/localbuild/hmv7-sweep.sh`: its own header says to use `prof/ir3sweep.sh`.
- `tools/redfin-boot.sh`, `redfin-ram-base.py`, `unpack_bootv2.py`: the old way to make and boot images, now `pa27 mkimage` / `pa27 boot`.

## B: the owner decides (13 files, 1,555 lines)

They may still work, but no code uses them and few notes name them.

- GPU analysis: `rd-summary.py`, `prof/prof-an.py`, `prof/mainpass.py`, `prof/abshots-ctl.sh`, `exp-agg.py`, `anim-settle.py`
- Finished bring-up work: `bt-spike.sh`, `usb-wedge-repro.sh`, `nfc-on.sh` (NFC is still open: SYS-06), `install-modem-rfc.sh`, `fatx.py`
- Patching a root that is already installed: `tools/ios27root/gen-usr02-patch.py`, `tools/launchd-add-job.py`

## Steps

1. Remove A and what the owner picks from B; take their names out of `nami_names.py`, `test_agt07.py` and `phone/bt/bluetool.c`.
2. Make `docs/tools.md` with `tools-doc.py`, group it by purpose, and have a check fail when it is out of date.
3. Give a first-line description to the tools that lack one.

## Done when

host-only: all tests and `validate-repo.py` pass, no reference to a removed file is left outside records, `tools-doc.py --check` passes.

## Stop and report if

A removed script turns out to be used by the phone agent, a service or another session's branch.

## Result log

