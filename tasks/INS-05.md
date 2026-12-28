# INS-05: Project website on GitHub Pages: phone picker with kernel and kext downloads, community kext list

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/INS-05` (worktree `~/wt27/INS-05`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (one place to find the right files for a phone) / 2/5 |
| Phone use | none |
| Owner needed | yes: push to GitHub, and once Settings, Pages, Source: "GitHub Actions" |
| Depends on | nothing |
| Related | INS-04 (installer for other phones), SYS-38 (kext registry) |
| Learnings | `tooling`, `build` |
| Visual check | no (yes: screenshots / pixel checks are needed; MAINTAINER.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | none |

## Problem

A visitor has to read the README, find the newest release, know which of its eight files fit the phone, and clone the whole repository
to get the installer.

## Goal

A GitHub Pages site: what NamiOS is, a phone picker with the newest matching kernel, kexts and installer, and a list for community
kexts.

## Steps

1. `site/` (pages), `tools/build-site.py` (fills them from `devices/`, `kexts/`, README and the GitHub releases, and packs the installer from
   the release's tag), `kexts/community/` (entry format), `.github/workflows/pages.yml`, a check in `ci.yml`, tests.
2. Owner: push, then switch Pages to "GitHub Actions". Afterwards add the address to README.md and the repository's About box.

## Done when

- **host-only:** `tools/tests/test_build_site.py` and `tools/build-site.py --check` pass; pages looked at on wide and narrow screens, light and
  dark; the commands shown on the download page start the installer from the packed download.
- The live site shows the newest release, and a new release updates it without a push.

## Result log

