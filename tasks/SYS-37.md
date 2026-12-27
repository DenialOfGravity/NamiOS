# SYS-37: split the public contributor rules from the owner's own workflow in AGENTS.md

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-37` (worktree `~/wt27/SYS-37`) |
| Priority | - |
| Value / complexity | 3/5 / 2/5 |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Learnings | - (name the topics this task touches in backticks; `pa27 learnings` lists them, `pa27 learnings --task SYS-37` shows them) |
| Visual check | no (yes: screenshots / pixel checks are needed; AGENTS.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/SYS-37` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

`AGENTS.md` mixed rules for everyone (layers, names, what stays out of git) with the owner's own setup (`pa27`, paths, phone
leases, approvals), and `CONTRIBUTING.md` sends other people's agents there.

## Goal

`AGENTS.md` is for every contributor. `MAINTAINER.md` holds the owner's workflow, unchanged in substance, and every agent on the
owner's machine still reads it.

## Steps

1. Split the file; compare sentence by sentence that nothing was dropped.
2. Point `pa27 start`, `redfin27-mcp`, the skills and the task template at the right file.

## Done when

- Every sentence of the old file is in one of the two, or was reworded on purpose (host check).
- A fresh agent on the owner's machine finds the phone rules, both with and without `CLAUDE.local.md`.

## Stop and report if

## Result log
- 2026-12-27 21:38 SYS-37/claude [r27-tel08-1 (44737499)]: merged: task/SYS-37 (d5c956e3), merge 419a439a. Host only, docs and tool texts; no phone, no learnings needed (none relevant). Checked: every sentence of the old AGENTS.md is in AGENTS.md or MAINTAINER.md or reworded on purpose; a fresh claude session found the phone rules with CLAUDE.local.md loaded, and without it through the pointer in AGENTS.md; tools/agent tests and validate-repo ok. Running agents keep the rules they loaded; redfin27-mcp offers redfin_doc('maintainer') after its next restart. Open: texts in tools/hooks still say AGENTS.md (guarded files, owner's REDFIN_GUARD_EDIT). [no new learnings: docs-only split of the rules file]
