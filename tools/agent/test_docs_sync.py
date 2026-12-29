#!/usr/bin/env python3
"""Unit tests for tools/agent/check-docs-sync.py."""
from __future__ import annotations

import importlib.util
import os
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SPEC = importlib.util.spec_from_file_location("check_docs_sync", HERE / "check-docs-sync.py")
CDS = importlib.util.module_from_spec(SPEC)
assert SPEC and SPEC.loader
SPEC.loader.exec_module(CDS)


def _make_mini_repo(root: Path) -> None:
    (root / "tools" / "agent").mkdir(parents=True)
    (root / "tools" / "mcp").mkdir(parents=True)
    (root / "tools" / "agent" / "pa").write_text(
        "#!/bin/bash\n"
        "#   pa27 help           help\n"
        "#   pa27 snap           snapshot\n"
        "#   pa27 oldcmd [DEPRECATED]  retired\n"
        "set -uo pipefail\n"
        "pa_dispatch() {\n"
        "case $act in\n"
        "  help|-h|--help) echo hi;;\n"
        "  snap) echo snap;;\n"
        "  oldcmd) echo old;;\n"
        "esac\n"
        "}\n",
        encoding="utf-8",
    )
    (root / "tools" / "agent" / "phone-agent.sh").write_text(
        "#!/bin/bash\n"
        "run_action() {\n"
        "case $act in\n"
        "  status) echo ok;;\n"
        "esac\n"
        "}\n",
        encoding="utf-8",
    )
    (root / "tools" / "agent" / "README-pa.md").write_text(
        "# pa27\n\n"
        "Use `pa27 help` and `pa27 snap` (`tools/agent/pa`).\n"
        "Deprecated: `pa27 oldcmd` is retired.\n",
        encoding="utf-8",
    )
    (root / "MAINTAINER.md").write_text(
        "# Maintainer\n\nRun `pa27 snap` and `pa27 status`.\n",
        encoding="utf-8",
    )
    (root / "AGENTS.md").write_text(
        "# Agents\n\nRead `MAINTAINER.md`.\n",
        encoding="utf-8",
    )
    (root / "tools" / "mcp" / "config.py").write_text(
        "from pathlib import Path\n"
        "REPO_ROOT = Path('.')\n"
        "AGENT_DIR = REPO_ROOT / 'tools' / 'agent'\n"
        "PF_ROOT = Path('/nonexistent')\n"
        "DOCS_MAP = {\n"
        "    'agents': REPO_ROOT / 'AGENTS.md',\n"
        "    'pa': AGENT_DIR / 'README-pa.md',\n"
        "    'index': PF_ROOT / 'lab' / 'tasks' / 'INDEX.md',\n"
        "}\n",
        encoding="utf-8",
    )


class TestCheckDocsSync(unittest.TestCase):
    def test_real_repo_passes(self) -> None:
        self.assertEqual(CDS.check_all(CDS.DEFAULT_ROOT), [])

    def test_mini_repo_clean(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_mini_repo(root)
            self.assertEqual(CDS.check_all(root), [])

    def test_catches_undocumented_new_pa27_command(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_mini_repo(root)
            pa = root / "tools" / "agent" / "pa"
            pa.write_text(
                pa.read_text().replace("  snap) echo snap;;\n", "  snap) echo snap;;\n  brandnew) echo new;;\n"),
                encoding="utf-8",
            )
            errs = CDS.check_all(root)
            self.assertTrue(any("brandnew" in e and "help header" in e for e in errs), errs)
            self.assertTrue(any("pa27 brandnew" in e and "not documented" in e for e in errs), errs)

    def test_catches_unknown_pa27_ref_in_docs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_mini_repo(root)
            (root / "MAINTAINER.md").write_text(
                "# Maintainer\n\nRun `pa27 ghost-cmd`.\n",
                encoding="utf-8",
            )
            errs = CDS.check_all(root)
            self.assertTrue(any("pa27 ghost-cmd" in e for e in errs), errs)

    def test_catches_deprecated_command_without_deprecation_context(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_mini_repo(root)
            (root / "MAINTAINER.md").write_text(
                "# Maintainer\n\nRun `pa27 oldcmd` before tests.\n",
                encoding="utf-8",
            )
            errs = CDS.check_all(root)
            self.assertTrue(any("deprecated `pa27 oldcmd`" in e for e in errs), errs)

    def test_catches_broken_repo_path_and_retired_pattern(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_mini_repo(root)
            (root / "AGENTS.md").write_text(
                "# Agents\n\n"
                "Edit `tools/agent/does_not_exist.py`.\n"
                "Run `pa test` with SweetMetal2.\n",
                encoding="utf-8",
            )
            errs = CDS.check_all(root)
            self.assertTrue(any("does_not_exist.py" in e for e in errs), errs)
            self.assertTrue(any("pa test" in e for e in errs), errs)
            self.assertTrue(any("SweetMetal2" in e for e in errs), errs)

    def test_allows_pf27_lab_paths_and_templates(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_mini_repo(root)
            (root / "AGENTS.md").write_text(
                "# Agents\n\n"
                "Live manifest lives in `$PF27/lab/state/redfin.toml`.\n"
                "Task files use `tasks/<ID>.md` or `tasks/ID.md`.\n",
                encoding="utf-8",
            )
            self.assertEqual(CDS.check_all(root), [])

    def test_catches_broken_mcp_docs_map(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_mini_repo(root)
            cfg = root / "tools" / "mcp" / "config.py"
            cfg.write_text(
                cfg.read_text().replace("'AGENTS.md'", "'MISSING.md'"),
                encoding="utf-8",
            )
            errs = CDS.check_all(root)
            self.assertTrue(any("DOCS_MAP['agents']" in e and "MISSING.md" in e for e in errs), errs)


if __name__ == "__main__":
    unittest.main()
