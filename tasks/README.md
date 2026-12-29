# tasks/

The one place that says what is being worked on, what is done and what is next. One file per work item:
`tasks/<ID>.md`. Nothing else tracks status (the old `agent/briefs/`, `results/`, `STATUS-*`, `claude-docs` and
`KNOWN-GOOD.txt` are retired; their content moved here on 2026-11-30).

- `pa27 tasks` (`--all` to include done ones): the live view rendered from `$PF27/lab/tasks/` merged with `tasks/`.
- `$PF27/lab/tasks/INDEX.md`: generated on demand via `pa27 tasks` / `track.py index` (never committed to `main`, avoiding churn).

## A task file

1. Header table: `State` (`todo`, `doing`, `blocked` = waiting for the owner, `paused`, `done`), `Owner` (the session
   working on it, `TASK/agent`), `Branch` (`task/<ID>`, worktree `~/wt27/<ID>`), priority, value/complexity, phone use,
   owner needed, dependencies, related tasks, `Learnings` (the docs/learnings topics it touches: `pa27 learnings --task
   <ID>` and `pa27 start` show them), `Visual check` (yes = screenshots needed: MAINTAINER.md "Visual checks"), kernel changes.
2. The brief: problem, goal, steps, "done when", "stop and report if".
3. `## Result log`: dated lines, newest last, appended by `pa27 checkpoint`. Longer reports go under it as
   `### Report` sections.

## Working a task

- New task: `pa27 newtask ID "title"` (template, state `todo`, committed in `$PF27/lab/tasks/`), then fill in the brief.
  IDs: area + number (`TEL-12`, `PWR-07`); run `pa27 tasks --all` to see the next free number in an area.
- Take it: `pa27 start <ID> --agent <you>` (creates or reuses `~/wt27/<ID>` or your `.t3/worktrees/ios27-redfin/...` worktree),
  then `pa27 checkpoint <ID> "starting: plan" --state doing` (commits to `$PF27/lab/tasks/`, never churning `main`).
- Kernel changes are commits in `xnu/src` on `task/<ID>`. No patch numbers or number ranges any more.
- Checkpoint at every milestone (`pa27 checkpoint <ID> "what is done, what is next"`) and commit work in progress on
  the branch: a session can stop at any moment, and the next one continues from the log.
- Waiting on the owner (test call, tag, unplugged run): finish everything else, then
  `pa27 checkpoint <ID> "OWNER ACTION: exactly what to do, how long, what to watch" --state blocked`.
- Names: use the NamiOS names (AGENTS.md "NamiOS names and architecture"; `pa27 names NAME` translates an old one).
  Open task briefs use them; result logs and `archive/` keep the names of their day.
- Switches: a `nami.<sub>.<leaf>` sysctl only for risky behaviour or an A/B test; it defaults on once verified.
- Finish: the last checkpoint is the result. It says what changed (branch, commits, `nami.*` switches and
  defaults, phone files), how it was verified (commands and the numbers they gave), what is left on the phone (temp
  overrides, files, or "none") and what is still open. Then merge `task/<ID>` into main once the check in MAINTAINER.md
  ("Merging into main") passed, run `pa27 checkpoint <ID> "merged: task/<ID> (SHA) ..." --state done` (auto-flushes
  queued learnings), `pa27 end <ID>`, and `pa27 cleanup <ID>`.

## Old briefs (migrated 2026-11-30)

The briefs written on 2026-11-26 were moved here on 2026-11-30, and the open ones were brought up to the current
rules (no domain owners, no patch ranges, switches on once verified). Their `claude/*.md` references are claude.ai
Project docs that are moving to `docs/`. Reports in the result logs are history: they use the old names (`wq/<ID>`
branches, `NEEDS GEMINI`, patch numbers). AGENTS.md and MAINTAINER.md win where anything disagrees.
