# INS-07: Installer: Library tab, Other phones, folders open in front

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/INS-07` (worktree `~/wt27/INS-07`) |
| Priority | high (owner) |
| Value / complexity | 4/5 / 3/5 |
| Phone use | none (host-only; pretended phones) |
| Owner needed | yes: a look at the window |
| Depends on | nothing |
| Related | INS-06, INS-04, INS-05 |
| Learnings | `build`, `tooling` |
| Visual check | no (the installer's own window) |
| Kernel changes | none |

## Problem

Owner, 28 December 2026: the phone picker needs an "Other" entry for untested phones and any phone not in the list. "Open folder" seems to do
nothing (Windows opens the folder behind the installer's window). Downloads, community kexts and a list of kexts belong in a "Library" tab.

## Goal

- Picker: the tested phone, and "Other" with the untested packs, a pack the user adds, or one made from the connected phone's device tree.
- Folders open in the system's file manager, in front of the installer.
- Library tab between Install and Kexts: every downloaded or available kext with version, KPI version, supported phones and required kexts; download,
  update, delete; check for updates of kexts and the base kernel; community kexts; a button that shows the folder. The Kexts tab offers exactly
  the downloaded ones.

## Steps

1. Folder fix, device packs outside the program, library data in the server. 2. Page. 3. Tests, Windows program, a look with a pretended phone.

## Done when

Installer tests and the Windows program's self-test pass, the folder is the front window on Windows, and the owner has looked at it.

## Stop and report if

A pack from outside could open another partition for writing, or anything needs a phone.

## Result log
- 2026-12-28 17:25 INS-07/claude [r27-sys54-2 (659C515A)]: Library tab, Other phones + device packs, folders in front: written, 180 installer tests + repo checks pass, page looked at in Chrome with the real releases and a simulated phone. Learnings read: none relevant to the UI. host-only. next: Windows program, folder test, merge
- 2026-12-28 17:29 INS-07/claude [r27-sys54-2 (659C515A)]: merged: task/INS-07 (13868509). host-only: 180 installer tests, repo checks, Windows program self-test, folders came to the front 6/6 with the packaged program; device pack from a phone only tested with a simulated phone. Owner's look at the new page is open. No push, flash or release
