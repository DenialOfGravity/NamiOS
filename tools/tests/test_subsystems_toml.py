#!/usr/bin/env python3
"""Verify tools/agent/subsystems.toml paths exist and agent shell scripts have no bare `pa` calls (AGT-16).

  python3 -m unittest tools/tests/test_subsystems_toml.py
"""
from __future__ import annotations

import glob
import os
import re
import subprocess
import sys
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SUBSYSTEMS_TOML = REPO / "tools" / "agent" / "subsystems.toml"
AGENT_DIR = REPO / "tools" / "agent"

sys.path.insert(0, str(AGENT_DIR))
import train  # noqa: E402


def _has_glob(pat: str) -> bool:
    return any(ch in pat for ch in "*?[")


def _expand_repo_glob(pat: str) -> list[str]:
    if pat.endswith("/**"):
        base = REPO / pat[:-3]
        if not base.is_dir():
            return []
        hits: list[str] = []
        for root, _dirs, files in os.walk(base):
            for fname in files:
                hits.append(os.path.join(root, fname))
        return hits
    return glob.glob(str(REPO / pat), recursive=True)


class TestSubsystemsToml(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.spec = tomllib.loads(SUBSYSTEMS_TOML.read_text(encoding="utf-8"))

    def test_all_concrete_paths_exist_in_repo(self):
        missing: list[str] = []
        groups: list[tuple[str, list[str]]] = [
            ("merge_safe", list(self.spec.get("merge_safe", []))),
            ("fail_closed_roots", list(self.spec.get("fail_closed_roots", []))),
        ]
        for name, cfg in self.spec.get("subsystems", {}).items():
            groups.append((f"subsystems.{name}", list(cfg.get("paths", []))))

        for group, patterns in groups:
            for pat in patterns:
                if not _has_glob(pat):
                    if not (REPO / pat).exists():
                        missing.append(f"[{group}] {pat}")
        self.assertEqual(missing, [], f"Missing concrete paths in subsystems.toml: {missing}")

    def test_all_globs_match_at_least_one_repo_file(self):
        unmatched: list[str] = []
        groups: list[tuple[str, list[str]]] = [
            ("merge_safe", list(self.spec.get("merge_safe", []))),
            ("fail_closed_roots", list(self.spec.get("fail_closed_roots", []))),
        ]
        for name, cfg in self.spec.get("subsystems", {}).items():
            groups.append((f"subsystems.{name}", list(cfg.get("paths", []))))

        for group, patterns in groups:
            for pat in patterns:
                if _has_glob(pat) and not _expand_repo_glob(pat):
                    unmatched.append(f"[{group}] {pat}")
        self.assertEqual(unmatched, [], f"Stale/empty globs in subsystems.toml: {unmatched}")

    def test_current_driver_and_kext_paths_classify_expected_subsystems(self):
        cases = [
            ("xnu/src/bsd/dev/nami/periph/nami_periph_nfc.c", ["sensors"]),
            ("xnu/src/iokit/Kernel/arm/nami/NamiFramebuffer.cpp", ["mdp"]),
            ("xnu/src/bsd/dev/nami/qcom/nami_mdss_fb.c", ["mdp"]),
            ("xnu/src/bsd/dev/nami/periph/nami_periph_haptic.c", ["audio"]),
            ("kexts/soc/qcom/QcomVenus/kext.toml", ["video"]),
            ("kexts/soc/qcom/QcomCamera/kext.toml", ["camera"]),
            ("kexts/periph/nfc/NamiNFCST54J/kext.toml", ["sensors"]),
            ("xnu/src/bsd/dev/nami/core/nami_kpi.c", ["core-exclusive"]),
        ]
        for path, expected in cases:
            self.assertEqual(
                train.classify_paths([path], spec=self.spec),
                expected,
                f"Unexpected classification for {path}",
            )


class TestAgentShellScriptsNoBarePa(unittest.TestCase):
    # Match bare `pa <subcmd>` or `timeout N pa <subcmd>` outside comments/heredocs.
    BARE_PA_CMD_RE = re.compile(
        r"(?:^|[;&|(`]\s*|\btimeout\s+(?:-\S+\s+)*\d+\s+|\bsetsid\s+)pa(?:\s+(?:sh|klog|get|put|state|revert|boot|shot|status|to-fastboot|cycle|session|trace|build|lease|run|snap)\b)"
    )

    def test_no_bare_pa_invocations_and_valid_bash_syntax(self):
        scripts = sorted(AGENT_DIR.glob("*.sh")) + sorted((AGENT_DIR / "prof").glob("*.sh"))
        self.assertTrue(scripts)
        offenders: list[str] = []
        for script in scripts:
            # Verify bash syntax cleanly
            r = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"bash -n failed for {script}: {r.stderr}")

            in_py_heredoc = False
            for lineno, raw in enumerate(script.read_text(encoding="utf-8").splitlines(), 1):
                stripped = raw.strip()
                if in_py_heredoc:
                    if stripped == "PY":
                        in_py_heredoc = False
                    continue
                if "<<'PY'" in raw or '<<"PY"' in raw or "<<PY" in raw:
                    in_py_heredoc = True
                    continue
                if stripped.startswith("#"):
                    continue
                # Strip trailing inline comment outside quotes crudely only after checking full code prefix
                code = raw.split("#", 1)[0]
                if self.BARE_PA_CMD_RE.search(code):
                    offenders.append(f"{script.relative_to(REPO)}:{lineno}: {stripped}")
        self.assertEqual(offenders, [], f"Bare `pa` command calls found: {offenders}")


if __name__ == "__main__":
    unittest.main()
