# AGT-12: Sort out the tool scripts: remove dead ones, list the rest in docs/tools.md

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/AGT-12` (worktree `~/wt27/AGT-12`) |
| Priority | - |
| Value / complexity | 3/5 (agents and contributors find the right tool; dead scripts gone) / 2/5 |
| Phone use | none |
| Owner needed | yes (approved the removal, 27 December) |
| Depends on | nothing |
| Related | AGT-07, AGT-11 |
| Learnings | `tooling` |
| Visual check | no |
| Kernel changes | none (one comment in `phone/bt/bluetool.c`) |

## Problem

`tools/` and `phone/` hold about 300 scripts and small programs. Many came over from the iOS 16 project and no longer apply, and
`docs/tools.md`, the page meant to list them, does not exist (`tools/agent/README-pa.md` points to it).

## Rule (owner, 27 December)

Keep anything other people might need for their own diagnostics and debugging; remove the rest. Git keeps what is removed.

## Removed (21 files)

- `tools/agent/nami-trace-rs.py`: an older copy of `nami-trace.py` with two extra debug prints.
- `tools/agent/bench/` (8 files): scripts for iOS 16's Metal bundle; `prof/` and `pa27 trace|session|shot` do these jobs.
- `tools/agent/quickwins-launchd.py` with its test, `bt-launchd.py`: hand edits of the startup list, which
  `tools/ios27root/gen-launchd-plist.py` makes now; the other tweaks break the kernel-only rule.
- `tools/agent/tid-bringup.sh` (starts the old fingerprint daemon), `klog-r9.py` (one old kernel's fixed addresses),
  `xnu-tree-convert.sh`, `hfsgrow-backup.sh` (one-off jobs), `token-ledger.py` (a retired workflow),
  `localbuild/hmv7-sweep.sh` (`prof/ir3sweep.sh` replaced it).
- `tools/redfin-boot.sh`, `redfin-ram-base.py`: the old way to make and boot images, now `pa27 mkimage` / `pa27 boot`.
- `tools/ios27root/gen-usr02-patch.py`: patched an installed phone during bring-up; its list still switched off Bluetooth, cellular
  and the camera daemon. The installer replaced it (owner: "remove it").

## Kept under the rule

All GPU analysis and bring-up scripts of the first list B, plus `gpu-owners.py`, `nfc-oslog.sh`, `unpack_bootv2.py`,
`launchd-add-job.py`, and `bench/p5-agg.py` as `tools/agent/scanout-agg.py` (it reads lines the kernel still prints).

## Steps

1. Remove the files above; take their names out of `nami_names.py`, `test_agt07.py` and `phone/bt/bluetool.c`.
2. Make `docs/tools.md` with `tools-doc.py`, group it by purpose, and have a check fail when it is out of date.
3. Give a first-line description to the tools that lack one.

## Done when

host-only: all tests and `validate-repo.py` pass, no reference to a removed file is left outside records, `tools-doc.py --check` passes.

## Stop and report if

A removed script turns out to be used by the phone agent, a service or another session's branch.

## Result log
- 2026-12-27 23:03 AGT-12/claude [r27-sys04-9 (1E01442F)]: merged: task/AGT-12 (85690278, merge f18415c5); host-only verified: agent-check, tools/tests, installer tests, kext sync pass. 20 dead scripts removed, diagnostics kept (owner's rule), docs/tools.md grouped by purpose and checked by validate-repo. Learnings read: none relevant. Open: owner decides whether tools/ios27root/gen-usr02-patch.py goes (out of date: its list switches Bluetooth and cellular off). [no new learnings: script clean-up and a generated docs page; how it works is in tools-doc.py's header]
- 2026-12-27 23:11 AGT-12/claude [r27-sys04-9 (1E01442F)]: merged: task/AGT-12 (removed tools/ios27root/gen-usr02-patch.py on the owner's word; merge 1d4dda7d); host-only verified. Nothing open. [no new learnings: one file removed]
