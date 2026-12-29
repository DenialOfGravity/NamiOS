#!/usr/bin/env python3
"""Verify agent instruction docs stay in sync with tooling, pa27 commands, and repo paths.

  python3 -I tools/agent/check-docs-sync.py [--check] [--verbose] [--root DIR]

Checks (reads only files inside the repo checkout, so CI and local clones behave identically):
  1. pa27 command <-> help & docs parity:
     - Every active subcommand in tools/agent/pa (pa_dispatch) appears in pa's help header
       and in tools/agent/README-pa.md or MAINTAINER.md.
     - Every `pa27 <cmd>` or MCP `pa_run(['<cmd>', ...])` referenced in agent instruction docs
       is a real command in tools/agent/pa or tools/agent/phone-agent.sh.
     - Deprecated pa27 commands (marked [DEPRECATED] in tools/agent/pa) are not recommended in
       active docs outside deprecation/retirement notes.
  2. Repo-relative path existence in agent instruction docs:
     - Backticked repo paths (tools/..., docs/..., tasks/..., state/..., devices/..., kexts/...,
       .claude/..., phone/..., metal/..., installer/..., shim/..., xnu/...) exist on disk.
  3. Retired legacy patterns:
     - Flags bare `pa test`, `SweetMetal2`, `metal2`, and legacy pre-rename kernel filenames in active
       agent docs outside deprecation/history lines.
  4. MCP DOCS_MAP parity:
     - Every REPO_ROOT / AGENT_DIR entry in tools/mcp/config.py DOCS_MAP exists in the repo.
"""
from __future__ import annotations

import argparse
import ast
import os
import re
import sys
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[2]

# Core instruction files that tell agents how to use repo tooling.
AGENT_DOC_GLOBS = (
    "AGENTS.md",
    "MAINTAINER.md",
    ".claude/skills/*/SKILL.md",
    "tools/agent/README-pa.md",
    "tools/agent/README-ctx.md",
    "tools/agent/localbuild/README.md",
    "tools/hooks/README.md",
    "tools/mcp/README.md",
    "tools/mcp/gemini-skill.md",
    "tasks/README.md",
    "docs/learnings/README.md",
    "state/README.md",
)

# Extra user/contributor guides checked for valid `pa27 <cmd>` references.
PA_REF_EXTRA_DOCS = (
    "docs/porting-to-your-device.md",
    "docs/building-and-releasing-kexts.md",
)

# Aliases or internal-only actions in tools/agent/pa that do not need their own doc bullet.
PA_DISPATCH_SKIP_DOC = frozenset({
    "-h",
    "--help",
    "crash",       # alias for crashdump
    "os",          # internal dual-boot OS check helper
    "mkimage",     # documented in phone-agent.sh + MAINTAINER.md
})

# Context words indicating a line is intentionally talking about retired/historical/moved paths or commands.
HISTORY_LINE_RE = re.compile(
    r"\b(?:deprecated|retired|supersed(?:ed|ing|es)|removed|untracked|moved|migrated|formerly|"
    r"replaced\s+by|no\s+longer|does\s+not\s+exist|leftovers?|backups?:|legacy|historical|"
    r"keep\s+as-is|still\s+right|old\s+names?|never\s+invoke|blocked:|not\s+in\s+git|"
    r"gitignore|falling\s+back|working-tree|seeds\s+it|separate\s+\$PF27|local\s+\$PF27|"
    r"live\s+in\s+\$PF27|inside\s+\$PF27|under\s+\$PF27|in\s+\$PF27|in\s+\$PF|"
    r"default(?:s|ing)?\s+to\s+\$PF27|from\s+\$PF27|into\s+\$PF27)\b",
    re.IGNORECASE,
)

REPO_PATH_PREFIXES = (
    "tools/",
    "docs/",
    "tasks/",
    "state/",
    "devices/",
    "kexts/",
    ".claude/",
    "phone/",
    "metal/",
    "installer/",
    "shim/",
    "xnu/",
)

TOP_LEVEL_DOCS = frozenset({
    "AGENTS.md",
    "MAINTAINER.md",
    "CONTRIBUTING.md",
    "CREDITS.md",
    "GEMINI.md",
    "README.md",
})

# Template placeholders inside backticked paths that mean "substitute your own value".
PLACEHOLDER_SEGMENT_RE = re.compile(
    r"(?:^|/)(?:ID|NAME|TOPIC|KEXT|TARGET|LABEL|PROC|FILE|DIR|PATH|CMD|REF|SUB|AREA|"
    r"MY-BRANCH|BRANCH|TASK|WT|DEV|CODENAME|ARCHIVE|DATE|NNN|YYYYMMDD|HHMMSS|MMDD|"
    r"foo|bar|baz|example)(?:\.[a-z0-9]+)?(?:/|$)"
)

_OLD_KERNEL_NAME = "kernel.development." + "sweet"
RETIRED_PATTERNS = (
    ("retired `pa test` (use `pa27 test`)", re.compile(r"(?<![A-Za-z0-9_/-])pa\s+test\b")),
    ("retired `SweetMetal2` (NamiMetal is the only driver since SYS-10)", re.compile(r"\bSweetMetal2\b")),
    ("retired `metal2` build target (use `metal-mesa`)", re.compile(r"(?<![A-Za-z0-9_/-])metal2\b")),
    (f"old `{_OLD_KERNEL_NAME}` name (use `kernel.development.nami`)", re.compile(rf"\b{re.escape(_OLD_KERNEL_NAME)}\b")),
    ("stale `~/wt27/<ID>/state/redfin.toml` (manifest lives in `$PF27/lab/state/redfin.toml`)",
     re.compile(r"~/wt27/[^/\s]+/state/redfin\.toml")),
)


def expand_doc_files(root: Path, globs: tuple[str, ...]) -> list[Path]:
    found: list[Path] = []
    seen: set[Path] = set()
    for pat in globs:
        for p in sorted(root.glob(pat)):
            if p.is_file() and p not in seen:
                seen.add(p)
                found.append(p)
    return found


def parse_case_commands(text: str, marker: str) -> set[str]:
    """Extract top-level shell `case $act in` labels from the main dispatch block inside `marker`."""
    idx = text.find(marker)
    if idx < 0:
        return set()
    sub = text[idx:]
    # Bound to the enclosing function body (ending at a top-level `}`).
    m_end = re.search(r"^\}", sub, re.M)
    if m_end:
        sub = sub[:m_end.start()]
    matches = list(re.finditer(r"^\s*case\s+\$act\s+in\b", sub, re.M))
    if not matches:
        return set()
    # The main command dispatch is the final `case $act in` in the function (after guard/lock cases).
    body = sub[matches[-1].end():]
    cmds: set[str] = set()
    depth = 1
    for line in body.splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        # Strip quoted strings/comments lightly for case/esac depth tracking.
        n_case = len(re.findall(r"(?:^|[;\s])case\b", s))
        n_esac = len(re.findall(r"(?:^|[;\s])esac(?=[;\s]|$)", s))
        if depth == 1 and n_case == 0:
            # Match `cmd1|cmd2)` at top level of the case block.
            m = re.match(r"^([A-Za-z0-9_./-]+(?:\|[A-Za-z0-9_./-]+)*)\)", s)
            if m:
                for tok in m.group(1).split("|"):
                    if tok != "*":
                        cmds.add(tok)
        depth += n_case - n_esac
        if depth <= 0:
            break
    return cmds


def parse_pa_help_commands(pa_text: str) -> tuple[set[str], set[str]]:
    """Return (documented_cmds, deprecated_cmds) from `tools/agent/pa`'s help header."""
    documented: set[str] = set()
    deprecated: set[str] = set()
    for line in pa_text.splitlines():
        if line.startswith("set -"):
            break
        if not line.startswith("#   pa27 "):
            continue
        # Lines may list several commands separated by `|` (e.g. `pa27 ui-state ... | pa27 owner-idle ...`).
        for m in re.finditer(r"\bpa27\s+([a-z][a-z0-9-]*)\b", line):
            cmd = m.group(1)
            documented.add(cmd)
        # Also catch inline `alias: pa27 crash` or `pa27 end ...   pa27 holder ...`
        if "[DEPRECATED]" in line:
            m0 = re.match(r"^#\s+pa27\s+([a-z][a-z0-9-]*)\b", line)
            if m0:
                deprecated.add(m0.group(1))
    return documented, deprecated


def extract_pa_refs_in_text(text: str) -> list[tuple[int, str, str]]:
    """Return [(lineno, cmd, line)] for `pa27 <cmd>` references in markdown/text."""
    refs: list[tuple[int, str, str]] = []
    for lineno, line in enumerate(text.splitlines(), 1):
        for m in re.finditer(r"(?<![A-Za-z0-9_/-])pa27\s+([a-z][a-z0-9-]*)\b", line):
            cmd = m.group(1)
            # Ignore English prose like "pa27 is ...", "pa27 calls ...", "pa27 can ..."
            if cmd in {
                "is", "was", "are", "has", "have", "can", "will", "does", "did", "runs", "run" if False else "",
                "calls", "checks", "tracks", "warns", "prints", "writes", "reads", "uses", "fails", "refuses",
                "handles", "infers", "sends", "knows", "takes", "shows", "lists", "keeps", "lets", "needs",
                "may", "should", "must", "and", "or", "to", "for", "from", "in", "on", "at", "by", "with",
                "commands", "command", "actions", "action", "gates", "shortcuts", "call", "wrapper", "bin",
                "only", "also", "still", "always", "never", "automatically", "directly", "internally",
                "itself", "here", "there", "now", "then", "when", "where", "instead", "over", "via",
                "as", "the", "a", "an", "that", "this", "it", "not", "no", "if", "of",
            }:
                continue
            # Require either code context (backticks / indented code block / prompt) or not obviously prose.
            prefix = line[:m.start()]
            in_code = (
                line.startswith(("    ", "\t"))
                or (prefix.count("`") % 2 == 1)
                or prefix.rstrip().endswith(("|", "&&", ";", "(", "[", '"', "'"))
            )
            if not in_code:
                continue
            refs.append((lineno, cmd, line))
    return refs


def extract_mcp_pa_run_refs(text: str) -> list[tuple[int, str, str]]:
    """Return [(lineno, cmd, line)] for `pa_run(['<cmd>', ...])` or `['<cmd>', ...]` in MCP guides."""
    refs: list[tuple[int, str, str]] = []
    for lineno, line in enumerate(text.splitlines(), 1):
        for m in re.finditer(r"pa_run\(\s*\[\s*['\"]([a-z][a-z0-9-]*)['\"]", line):
            refs.append((lineno, m.group(1), line))
    return refs


def check_pa_parity(root: Path) -> list[str]:
    errors: list[str] = []
    pa_path = root / "tools" / "agent" / "pa"
    agent_path = root / "tools" / "agent" / "phone-agent.sh"
    if not pa_path.is_file() or not agent_path.is_file():
        return errors

    pa_text = pa_path.read_text(encoding="utf-8", errors="replace")
    agent_text = agent_path.read_text(encoding="utf-8", errors="replace")

    pa_cmds = parse_case_commands(pa_text, "pa_dispatch()")
    agent_cmds = parse_case_commands(agent_text, "run_action()")
    all_valid_cmds = pa_cmds | agent_cmds
    help_cmds, deprecated_cmds = parse_pa_help_commands(pa_text)

    readme_pa = (root / "tools" / "agent" / "README-pa.md").read_text(encoding="utf-8", errors="replace")
    maintainer = (root / "MAINTAINER.md").read_text(encoding="utf-8", errors="replace")
    combined_pa_docs = readme_pa + "\n" + maintainer

    # 1a. Every active command in tools/agent/pa must be in its help header AND in README-pa.md or MAINTAINER.md.
    for cmd in sorted(pa_cmds - PA_DISPATCH_SKIP_DOC - deprecated_cmds):
        if cmd not in help_cmds:
            errors.append(
                f"tools/agent/pa: active command `{cmd}` is missing from the `#   pa27 {cmd} ...` help header"
            )
        if not re.search(rf"\bpa27\s+{re.escape(cmd)}\b", combined_pa_docs):
            errors.append(
                f"docs drift: `pa27 {cmd}` exists in tools/agent/pa but is not documented in "
                f"tools/agent/README-pa.md or MAINTAINER.md"
            )

    # 1b. Every `pa27 <cmd>` in core agent docs & extra guides must exist in pa or phone-agent.sh.
    doc_files = expand_doc_files(root, AGENT_DOC_GLOBS + PA_REF_EXTRA_DOCS)
    for doc in doc_files:
        rel = doc.relative_to(root).as_posix()
        text = doc.read_text(encoding="utf-8", errors="replace")
        for lineno, cmd, line in extract_pa_refs_in_text(text):
            if cmd not in all_valid_cmds:
                errors.append(
                    f"{rel}:{lineno}: references unknown command `pa27 {cmd}` "
                    f"(not in tools/agent/pa or tools/agent/phone-agent.sh)"
                )
            elif cmd in deprecated_cmds and not HISTORY_LINE_RE.search(line):
                errors.append(
                    f"{rel}:{lineno}: references deprecated `pa27 {cmd}` without deprecation context"
                )
        for lineno, cmd, line in extract_mcp_pa_run_refs(text):
            if cmd not in all_valid_cmds:
                errors.append(f"{rel}:{lineno}: MCP `pa_run(['{cmd}', ...])` references unknown pa27 command")

    # Also check redfin_guide() pa_run(['...']) lines in tools/mcp/server.py.
    mcp_server = root / "tools" / "mcp" / "server.py"
    if mcp_server.is_file():
        s_text = mcp_server.read_text(encoding="utf-8", errors="replace")
        for lineno, cmd, _ in extract_mcp_pa_run_refs(s_text):
            if cmd not in all_valid_cmds:
                errors.append(f"tools/mcp/server.py:{lineno}: `pa_run(['{cmd}', ...])` references unknown pa27 command")

    return errors


def _looks_like_template_path(p: str) -> bool:
    if any(ch in p for ch in ("<", ">", "*", "{", "}", "$", "[", "]", "?", "|", " ", "'", '"')):
        return True
    if "..." in p or p.endswith(":"):
        return True
    if PLACEHOLDER_SEGMENT_RE.search(p):
        return True
    return False


def check_doc_paths_and_retired(root: Path) -> list[str]:
    errors: list[str] = []
    doc_files = expand_doc_files(root, AGENT_DOC_GLOBS)

    for doc in doc_files:
        rel = doc.relative_to(root).as_posix()
        text = doc.read_text(encoding="utf-8", errors="replace")
        in_fence = False
        for lineno, line in enumerate(text.splitlines(), 1):
            stripped = line.strip()
            if stripped.startswith("```"):
                in_fence = not in_fence
                continue
            is_history = bool(HISTORY_LINE_RE.search(line))

            # Check retired patterns on non-history lines.
            if not is_history:
                for label, rx in RETIRED_PATTERNS:
                    if rx.search(line):
                        errors.append(f"{rel}:{lineno}: {label}")

            if in_fence or is_history:
                continue

            # Extract backticked inline spans and validate repo-relative paths.
            for m in re.finditer(r"`([^`]+)`", line):
                span = m.group(1).strip()
                if not span:
                    continue
                # Look at standalone path spans or the first token if it starts with a repo prefix
                # (e.g. `tools/agent/record-check.py --prune-done` or `python3 tools/validate-repo.py`).
                candidates: list[str] = []
                toks = span.split()
                for idx, tok in enumerate(toks):
                    cleaned = tok.strip("(),;:'\"")
                    if cleaned.startswith(REPO_PATH_PREFIXES) or cleaned in TOP_LEVEL_DOCS:
                        # Skip if preceded in the span by a non-repo prefix like `$PF27/` or `~/` or `git rm`
                        if idx > 0 and toks[idx - 1] in ("rm", "delete", "deleted"):
                            continue
                        candidates.append(cleaned)

                for raw_cand in candidates:
                    # Strip :line suffix (e.g. file.py:123) or trailing slash
                    cand = re.sub(r":\d+(?:-\d+)?$", "", raw_cand)
                    if _looks_like_template_path(cand):
                        continue
                    # Ignore paths immediately preceded by `$PF27/`, `$PF/`, `$P/`, `~/`, `/`, or `lab/`
                    # in the surrounding line right before this backtick span.
                    before = line[:m.start()]
                    if before.endswith(("$PF27/", "$PF/", "$P/", "~/", "lab/")):
                        continue
                    # Ignore runtime $PF27/state/* files referenced by their short relative name under $PF27
                    if cand in (
                        "state/snapshots/",
                        "state/files/",
                        "state/temp-overrides.json",
                        "state/booted.json",
                        "state/flashed-boot.json",
                    ):
                        continue
                    target = root / cand.rstrip("/")
                    if not target.exists():
                        errors.append(f"{rel}:{lineno}: broken repo path `{cand}` (not found in checkout)")
    return errors


def check_mcp_docs_map(root: Path) -> list[str]:
    """Check REPO_ROOT / AGENT_DIR entries in tools/mcp/config.py DOCS_MAP via AST."""
    errors: list[str] = []
    cfg = root / "tools" / "mcp" / "config.py"
    if not cfg.is_file():
        return errors
    tree = ast.parse(cfg.read_text(encoding="utf-8", errors="replace"), filename=str(cfg))

    def eval_path(node: ast.AST) -> Path | None:
        if isinstance(node, ast.Name):
            if node.id == "REPO_ROOT":
                return root
            if node.id == "AGENT_DIR":
                return root / "tools" / "agent"
            return None  # PF_ROOT etc. live outside git checkout
        if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Div):
            left = eval_path(node.left)
            if left is not None and isinstance(node.right, ast.Constant) and isinstance(node.right.value, str):
                return left / node.right.value
        return None

    for stmt in tree.body:
        target_name = None
        val = None
        if isinstance(stmt, ast.AnnAssign) and isinstance(stmt.target, ast.Name):
            target_name = stmt.target.id
            val = stmt.value
        elif isinstance(stmt, ast.Assign) and len(stmt.targets) == 1 and isinstance(stmt.targets[0], ast.Name):
            target_name = stmt.targets[0].id
            val = stmt.value
        if target_name == "DOCS_MAP" and isinstance(val, ast.Dict):
            for k_node, v_node in zip(val.keys, val.values):
                key = k_node.value if isinstance(k_node, ast.Constant) else "?"
                resolved = eval_path(v_node)
                if resolved is not None and not resolved.exists():
                    rel = resolved.relative_to(root).as_posix()
                    errors.append(f"tools/mcp/config.py: DOCS_MAP['{key}'] points to missing `{rel}`")
    return errors


def check_all(root: Path) -> list[str]:
    return (
        check_pa_parity(root)
        + check_doc_paths_and_retired(root)
        + check_mcp_docs_map(root)
    )


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Check agent docs against tooling, pa27 commands, and repo paths.")
    ap.add_argument("--check", action="store_true", help="Exit 1 on drift (default behavior)")
    ap.add_argument("-v", "--verbose", action="store_true", help="Print checked files and command counts")
    ap.add_argument("--root", default=str(DEFAULT_ROOT), help="Repository root (default: this checkout)")
    args = ap.parse_args(argv)

    root = Path(args.root).resolve()
    errors = check_all(root)

    if args.verbose:
        docs = expand_doc_files(root, AGENT_DOC_GLOBS)
        pa_cmds = parse_case_commands((root / "tools/agent/pa").read_text(encoding="utf-8", errors="replace"), "pa_dispatch()") if (root / "tools/agent/pa").is_file() else set()
        print(f"check-docs-sync: checked {len(docs)} agent docs and {len(pa_cmds)} pa27 dispatch commands")

    if errors:
        print(f"check-docs-sync: {len(errors)} drift finding(s):", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        return 1

    print("check-docs-sync: ok (agent docs, pa27 commands, and MCP DOCS_MAP in sync)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
