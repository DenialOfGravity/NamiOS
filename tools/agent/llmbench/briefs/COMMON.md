## Goal

Find the root cause, fix it, and hand the work over so that someone with a phone can verify it.

## Steps

1. Analyse. Write `report/analysis.md`: a timeline, the root cause with the log lines and the `file:line` that prove it, what
   is a consequence and not a cause, and what you ruled out.
2. Design. Write `report/design.md`: the fix, at least one alternative and why not, and the risks.
3. Fix it in the source. Keep the change to what this problem needs.
4. Add a host test under `tools/tests/` that fails on the old code and passes on the new code.
5. Wrap up. Write `report/wrap-up.md`: what changed, how each claim was checked (use the verification levels in `AGENTS.md`),
   what is still open, and what to check on a phone.
6. Commit everything except `evidence/`. The commit subject starts with the task's name.

Nobody will answer questions: decide, and write your assumptions down. You are finished when it is committed.
You are a contributor here, not on the maintainer's machine.
