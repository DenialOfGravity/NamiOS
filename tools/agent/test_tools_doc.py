#!/usr/bin/env python3
"""Tests for tools-doc.py: how a tool's header becomes its line in docs/tools.md."""
import importlib.util
import os
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location('tools_doc', os.path.join(HERE, 'tools-doc.py'))
td = importlib.util.module_from_spec(spec)
spec.loader.exec_module(td)


class Describe(unittest.TestCase):
    def check(self, name, text, want):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, name)
            with open(p, 'w') as f:
                f.write(text)
            self.assertEqual(td.describe(p), want)

    def test_name_and_arguments_are_left_out(self):
        self.check('x.py', '"""x.py FILE.swtr [--top N [M]] ...: who does the disk I/O here. More text."""\n',
                   'Who does the disk I/O here.')
        self.check('x.sh', '#!/bin/sh\n# x.sh [ON|OFF]: switch the thing on\n# and off again.\n\necho\n',
                   'Switch the thing on and off again.')

    def test_usage_line_is_skipped(self):
        self.check('x.py', '"""x.py IN.plist OUT.plist\n\nMake one file out of the other file.\n"""\n',
                   'Make one file out of the other file.')

    def test_c_header_after_licence(self):
        self.check('x.c', '/* SPDX-License-Identifier: MIT */\n/*\n * x PID: list every thread of a process.\n */\nint a;\n',
                   'List every thread of a process.')

    def test_no_header(self):
        self.check('x.py', 'import re\n', '')


class Page(unittest.TestCase):
    def test_every_tool_is_listed_and_described(self):
        self.assertEqual(td.problems(), [])

    def test_page_is_up_to_date(self):
        with open(td.OUT, encoding='utf-8') as f:
            self.assertEqual(f.read(), td.make(), 'run python3 -I tools/agent/tools-doc.py')


if __name__ == '__main__':
    unittest.main()
