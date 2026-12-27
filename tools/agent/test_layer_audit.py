#!/usr/bin/env python3
"""Tests of tools/layer-audit.py that need no kernel build.

  python3 tools/agent/test_layer_audit.py
"""
import importlib.util
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, '..', 'layer-audit.py')
spec = importlib.util.spec_from_file_location('layer_audit', TOOL)
la = importlib.util.module_from_spec(spec)
spec.loader.exec_module(la)


class Hardware(unittest.TestCase):
    def test_finds_addresses_and_interrupts(self):
        got = la.hw_in('#define FOO_PA 0x0c440000u /* spmi */\n#define BAR_INTID (32u + 229u)\n'
                       '#define CSIPHY_PA(n) (0x0ace0000u + 0x2000u * (n))\n\tx = ml_io_map((vm_offset_t)0x0F949000u, 4);\n')
        self.assertEqual(got, {'FOO_PA', 'BAR_INTID', 'CSIPHY_PA', 'ml_io_map(0x0f949000)'})

    def test_ignores_offsets_board_data_and_comments(self):
        self.assertEqual(la.hw_in('#define RING_BASE 0x200\n#define SMMU_PA ((uint32_t)NAMI_SOC_APPS_SMMU)\n'
                                  '/* #define OLD_PA 0x0c440000 */\n// #define OLD2_PA 0x0c440000\n'
                                  '#define BURST_INTID 3\nml_io_map(SMMU_PA, 0x1000);\n'), set())


class Build(unittest.TestCase):
    def make(self):
        b = la.Build.__new__(la.Build)
        b.owner = {'_sweet_haptic': ('periph', 'sweet_haptic'), '_sweet_fb_go': ('iokit_qcom', 'SweetFramebuffer'),
                   '_nami_x': ('core', 'nami_x'), '_br_sha1': ('ours', 'sha')}
        b.apple = {'_kvtophys', '_IOSleep', '_sysctl_register_oid_early', '_sweet_spi_mask'}
        b.uses = {('core', 'sweet_passcode'): {'_sweet_haptic', '_kvtophys'}, ('apple', 'debug'): {'_sweet_haptic'},
                  ('iokit', 'SweetNFC'): {'_sweet_haptic', '_sweet_fb_go'},
                  ('iokit_qcom', 'SweetFramebuffer'): {'_kvtophys', '_IOSleep'},
                  ('qcom', 'sweet_adsp'): {'_sweet_haptic', '_nami_x', '_br_sha1', *b.apple}}
        return b

    def test_only_general_code_calling_a_driver_counts(self):
        self.assertEqual(self.make().calls(), {'call core/sweet_passcode _sweet_haptic (sweet_haptic)',
                                               'call apple/debug _sweet_haptic (sweet_haptic)',
                                               'call iokit/SweetNFC _sweet_haptic (sweet_haptic)',
                                               'call iokit/SweetNFC _sweet_fb_go (SweetFramebuffer)'})

    def test_only_unexported_apple_symbols_in_drivers_count(self):
        self.assertEqual(self.make().kpi(lambda s: s == '_IOSleep'),
                         {'kpi qcom/sweet_adsp _kvtophys', 'kpi iokit_qcom/SweetFramebuffer _kvtophys'})


class Check(unittest.TestCase):
    def run_tool(self, allow_text):
        with tempfile.TemporaryDirectory() as d:
            allow = os.path.join(d, 'allow')
            open(allow, 'w').write(allow_text)
            code = (f'import importlib.util as u,sys;s=u.spec_from_file_location("m",{TOOL!r});m=u.module_from_spec(s);'
                    f's.loader.exec_module(m);m.ALLOW={allow!r};m.hw=lambda:{{"hw qcom/a.c A_PA","hw qcom/a.c B_PA"}};'
                    'sys.argv=["x","--check","--source-only"];sys.exit(m.main())')
            return subprocess.run([sys.executable, '-c', code], capture_output=True, text=True)

    def test_a_new_entry_fails_and_is_named(self):
        r = self.run_tool('hw qcom/a.c A_PA\n')
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn('hw qcom/a.c B_PA', r.stdout)

    def test_known_entries_pass_with_or_without_a_reason(self):
        r = self.run_tool('# head\nhw qcom/a.c A_PA  # why\nhw qcom/a.c B_PA\nhw qcom/gone.c C_PA\n')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('1 gone', r.stdout)

    def test_exports_are_read(self):
        ok = la.exports()
        self.assertTrue(ok('_IOSleep') and ok('_crc32'))
        self.assertFalse(ok('_kvtophys'))


if __name__ == '__main__':
    unittest.main()
