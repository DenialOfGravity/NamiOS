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


class ExternalSources(unittest.TestCase):
    def test_external_kext_sources_reads_kext_toml_registry(self):
        with tempfile.TemporaryDirectory(prefix='la-ext-') as td:
            kdir = os.path.join(td, 'kexts', 'periph', 'panel', 'NamiDemo')
            os.makedirs(kdir)
            with open(os.path.join(kdir, 'kext.toml'), 'w', encoding='utf-8') as fh:
                fh.write(
                    '[kext]\n'
                    'name = "NamiDemo"\n'
                    'version = "2.0.0"\n'
                    'kpi_abi_version = 2\n'
                    'sources = ["xnu/src/bsd/dev/nami/periph/nami_demo.c"]\n'
                )
            self.assertEqual(
                la.external_kext_sources(td),
                {'xnu/src/bsd/dev/nami/periph/nami_demo.c'},
            )

    def test_pick_default_kexts_dir_uses_env(self):
        with tempfile.TemporaryDirectory(prefix='la-kdir-') as td:
            old = os.environ.get('NAMI_KEXTS_DIR')
            os.environ['NAMI_KEXTS_DIR'] = td
            try:
                self.assertEqual(la.pick_default_kexts_dir(), td)
            finally:
                if old is None:
                    os.environ.pop('NAMI_KEXTS_DIR', None)
                else:
                    os.environ['NAMI_KEXTS_DIR'] = old


class Check(unittest.TestCase):
    def run_tool(self, allow_text):
        with tempfile.TemporaryDirectory() as d:
            allow = os.path.join(d, 'allow')
            open(allow, 'w').write(allow_text)
            code = (f'import importlib.util as u,sys;s=u.spec_from_file_location("m",{TOOL!r});m=u.module_from_spec(s);'
                    f's.loader.exec_module(m);m.ALLOW={allow!r};m.link_entries=lambda *a:(set(),[]);m.hw=lambda:{{"hw qcom/a.c A_PA","hw qcom/a.c B_PA"}};'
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


class KextAudit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tpath = os.path.join(HERE, '..', 'tests', 'test_nami_kext.py')
        spec_t = importlib.util.spec_from_file_location('test_nami_kext_helper', tpath)
        cls.tk = importlib.util.module_from_spec(spec_t)
        spec_t.loader.exec_module(cls.tk)

    def _write_synth_kext(self, path, name, symbols):
        blob = self.tk._make_synthetic_macho_object(
            meta_name=name,
            meta_ver='1.0.0',
            kpi_abi=1,
            symbols=symbols,
        )
        with open(path, 'wb') as fh:
            fh.write(blob)

    def test_classify_xnu_changes_splits_base_and_kext(self):
        ext = {
            'xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c',
            'xnu/src/bsd/dev/nami/qcom/nami_geni.c',
        }
        base, kext = la.classify_xnu_changes(
            [
                'README.md',
                'xnu/src/bsd/dev/nami/core/nami_kpi.c',
                'xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c',
            ],
            ext,
        )
        self.assertEqual(base, ['xnu/src/bsd/dev/nami/core/nami_kpi.c'])
        self.assertEqual(kext, ['xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c'])

    def test_kexts_audit_clean_passes_kpi_and_zero_qcom_to_periph(self):
        nkl = self.tk.nkl
        with tempfile.TemporaryDirectory(prefix='la-kext-ok-') as td:
            # QcomDemo exports _qcom_bus_xfer and imports exported _IOSleep + _nami_kpi_ok
            self._write_synth_kext(
                os.path.join(td, 'QcomDemo.kext'),
                'QcomDemo',
                [
                    ('_qcom_bus_xfer', nkl.N_SECT | nkl.N_EXT, 1, 0, 0),
                    ('_IOSleep', nkl.N_UNDF | nkl.N_EXT, 0, 0, 0),
                    ('_nami_kpi_abi_version', nkl.N_UNDF | nkl.N_EXT, 0, 0, 0),
                ],
            )
            # NamiDemo (periph) imports peer _qcom_bus_xfer and exported _IOSleep
            self._write_synth_kext(
                os.path.join(td, 'NamiDemo.kext'),
                'NamiDemo',
                [
                    ('_periph_probe', nkl.N_SECT | nkl.N_EXT, 1, 0, 0),
                    ('_qcom_bus_xfer', nkl.N_UNDF | nkl.N_EXT, 0, 0, 0),
                    ('_IOSleep', nkl.N_UNDF | nkl.N_EXT, 0, 0, 0),
                ],
            )
            # Pass explicit synthetic kernel? Use kernel_path=None by pointing DEFAULT_NODRIVERS_KERNEL to missing
            old_def = la.DEFAULT_NODRIVERS_KERNEL
            la.DEFAULT_NODRIVERS_KERNEL = os.path.join(td, 'no-kernel')
            try:
                res = la.audit_kexts_dir(td)
            finally:
                la.DEFAULT_NODRIVERS_KERNEL = old_def
            self.assertEqual(res['call'], set())
            self.assertEqual(res['kpi'], set())
            self.assertIsNone(res['prelink_error'])
            self.assertEqual(res['kext_count'], 2)

    def test_kexts_audit_catches_qcom_to_periph_and_disallowed_kpi(self):
        nkl = self.tk.nkl
        with tempfile.TemporaryDirectory(prefix='la-kext-bad-') as td:
            self._write_synth_kext(
                os.path.join(td, 'NamiPeriphBad.kext'),
                'NamiPeriphBad',
                [
                    ('_periph_secret_fn', nkl.N_SECT | nkl.N_EXT, 1, 0, 0),
                    ('_kvtophys', nkl.N_UNDF | nkl.N_EXT, 0, 0, 0),
                ],
            )
            self._write_synth_kext(
                os.path.join(td, 'QcomBad.kext'),
                'QcomBad',
                [
                    ('_periph_secret_fn', nkl.N_UNDF | nkl.N_EXT, 0, 0, 0),
                ],
            )
            old_def = la.DEFAULT_NODRIVERS_KERNEL
            la.DEFAULT_NODRIVERS_KERNEL = os.path.join(td, 'no-kernel')
            try:
                res = la.audit_kexts_dir(td)
            finally:
                la.DEFAULT_NODRIVERS_KERNEL = old_def
            self.assertEqual(res['call'], {'call qcom/QcomBad _periph_secret_fn (NamiPeriphBad)'})
            self.assertEqual(res['kpi'], {'kpi periph/NamiPeriphBad _kvtophys'})

    def test_kexts_audit_refuses_base_kernel_changes_and_stale_or_tampered_kext(self):
        import hashlib
        import json

        nkl = self.tk.nkl
        with tempfile.TemporaryDirectory(prefix='la-kext-guard-') as td:
            kp = os.path.join(td, 'NamiPanelS6E3HC2.kext')
            self._write_synth_kext(kp, 'NamiPanelS6E3HC2', [('_IOSleep', nkl.N_UNDF | nkl.N_EXT, 0, 0, 0)])

            # 1. Base-kernel file in changed_files without a fresh NAMI_NO_DRIVERS=1 build -> refused (SystemExit code 2)
            old_work = la.WORK
            la.WORK = os.path.join(td, 'no-work')
            try:
                with self.assertRaises(SystemExit) as cm:
                    la.audit_kexts_dir(td, changed_files=['xnu/src/bsd/dev/nami/core/nami_kpi.c'])
                self.assertEqual(cm.exception.code, 2)
            finally:
                la.WORK = old_work

            # 2. Tampered sha256 in kexts-manifest.json -> refused (SystemExit code 2)
            mpath = os.path.join(td, 'kexts-manifest.json')
            with open(mpath, 'w', encoding='utf-8') as fh:
                json.dump(
                    {
                        'device': 'redfin',
                        'kext_entries': [
                            {
                                'name': 'NamiPanelS6E3HC2',
                                'filename': 'NamiPanelS6E3HC2.kext',
                                'sha256': '0' * 64,
                                'git_sha': 'a' * 40,
                                'dirty': False,
                                'sources': ['xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c'],
                            }
                        ],
                    },
                    fh,
                )
            with self.assertRaises(SystemExit) as cm:
                la.audit_kexts_dir(td)
            self.assertEqual(cm.exception.code, 2)

            # 3. Stale kext (older than source file on disk) -> refused unless stale_ok=True
            with open(kp, 'rb') as fh:
                real_sha = hashlib.sha256(fh.read()).hexdigest()
            src_rel = 'xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c'
            src_full = os.path.join(td, 'repo', src_rel)
            os.makedirs(os.path.dirname(src_full), exist_ok=True)
            with open(src_full, 'w', encoding='utf-8') as fh:
                fh.write('int panel = 1;\n')
            os.utime(kp, (1000, 1000))
            os.utime(src_full, (2000, 2000))
            with open(mpath, 'w', encoding='utf-8') as fh:
                json.dump(
                    {
                        'device': 'redfin',
                        'kext_entries': [
                            {
                                'name': 'NamiPanelS6E3HC2',
                                'filename': 'NamiPanelS6E3HC2.kext',
                                'sha256': real_sha,
                                'git_sha': 'a' * 40,
                                'dirty': False,
                                'sources': [src_rel],
                            }
                        ],
                    },
                    fh,
                )
            old_def = la.DEFAULT_NODRIVERS_KERNEL
            la.DEFAULT_NODRIVERS_KERNEL = os.path.join(td, 'no-kernel')
            try:
                with self.assertRaises(SystemExit) as cm:
                    la.audit_kexts_dir(td, repo_root=os.path.join(td, 'repo'), exports_dir=os.path.join(la.SRC, 'config'))
                self.assertEqual(cm.exception.code, 2)
                res = la.audit_kexts_dir(
                    td,
                    stale_ok=True,
                    repo_root=os.path.join(td, 'repo'),
                    exports_dir=os.path.join(la.SRC, 'config'),
                )
                self.assertEqual(res['kpi'], set())
            finally:
                la.DEFAULT_NODRIVERS_KERNEL = old_def

    def test_cli_is_kext_only_staged_and_check_kexts_failure(self):
        nkl = self.tk.nkl
        with tempfile.TemporaryDirectory(prefix='la-kext-cli-') as td:
            # 1. Verify --is-kext-only --staged inside a temp git repo using kexts/**/kext.toml
            repo = os.path.join(td, 'repo')
            os.makedirs(os.path.join(repo, 'kexts/periph/panel/NamiPanelS6E3HC2'))
            os.makedirs(os.path.join(repo, 'xnu/src/bsd/dev/nami/periph'))
            os.makedirs(os.path.join(repo, 'xnu/src/bsd/dev/nami/core'))
            subprocess.run(['git', '-C', repo, 'init', '-b', 'main'], check=True, capture_output=True)
            subprocess.run(['git', '-C', repo, 'config', 'user.email', 't@n.local'], check=True, capture_output=True)
            subprocess.run(['git', '-C', repo, 'config', 'user.name', 'T'], check=True, capture_output=True)
            with open(os.path.join(repo, 'kexts/periph/panel/NamiPanelS6E3HC2/kext.toml'), 'w', encoding='utf-8') as fh:
                fh.write(
                    '[kext]\n'
                    'name = "NamiPanelS6E3HC2"\n'
                    'version = "2.0.0"\n'
                    'kpi_abi_version = 2\n'
                    'sources = ["xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c"]\n'
                )
            with open(os.path.join(repo, 'xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c'), 'w', encoding='utf-8') as fh:
                fh.write('int p = 1;\n')
            with open(os.path.join(repo, 'xnu/src/bsd/dev/nami/core/nami_kpi.c'), 'w', encoding='utf-8') as fh:
                fh.write('int k = 1;\n')
            subprocess.run(['git', '-C', repo, 'add', '.'], check=True, capture_output=True)
            subprocess.run(['git', '-C', repo, 'commit', '-m', 'init'], check=True, capture_output=True)

            # Stage kext-only edit -> --is-kext-only --staged exits 0
            with open(os.path.join(repo, 'xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c'), 'w', encoding='utf-8') as fh:
                fh.write('int p = 2;\n')
            subprocess.run(['git', '-C', repo, 'add', 'xnu/src/bsd/dev/nami/periph/nami_panel_s6e3hc2.c'], check=True, capture_output=True)
            code_ko = (
                f'import importlib.util as u,sys;s=u.spec_from_file_location("m",{TOOL!r});m=u.module_from_spec(s);'
                f's.loader.exec_module(m);m.REPO={repo!r};sys.argv=["x","--is-kext-only","--staged"];sys.exit(m.main())'
            )
            r_ok = subprocess.run([sys.executable, '-c', code_ko], capture_output=True, text=True)
            self.assertEqual(r_ok.returncode, 0, r_ok.stdout + r_ok.stderr)

            # Also stage a core/ edit -> --is-kext-only --staged exits 1
            with open(os.path.join(repo, 'xnu/src/bsd/dev/nami/core/nami_kpi.c'), 'w', encoding='utf-8') as fh:
                fh.write('int k = 2;\n')
            subprocess.run(['git', '-C', repo, 'add', 'xnu/src/bsd/dev/nami/core/nami_kpi.c'], check=True, capture_output=True)
            r_no = subprocess.run([sys.executable, '-c', code_ko], capture_output=True, text=True)
            self.assertEqual(r_no.returncode, 1, r_no.stdout + r_no.stderr)

            # 2. Verify --check --kexts exits 1 on disallowed KPI symbol via CLI
            kdir = os.path.join(td, 'kdir')
            os.makedirs(kdir)
            self._write_synth_kext(
                os.path.join(kdir, 'NamiBad.kext'),
                'NamiBad',
                [('_kvtophys', nkl.N_UNDF | nkl.N_EXT, 0, 0, 0)],
            )
            code_chk = (
                f'import importlib.util as u,sys;s=u.spec_from_file_location("m",{TOOL!r});m=u.module_from_spec(s);'
                f's.loader.exec_module(m);m.hw=lambda:set();m.DEFAULT_NODRIVERS_KERNEL={os.path.join(td, "none")!r};'
                f'sys.argv=["x","--check","--kexts",{kdir!r}];sys.exit(m.main())'
            )
            r_bad = subprocess.run([sys.executable, '-c', code_chk], capture_output=True, text=True)
            self.assertEqual(r_bad.returncode, 1, r_bad.stdout + r_bad.stderr)
            self.assertIn('kpi periph/NamiBad _kvtophys', r_bad.stdout)


if __name__ == '__main__':
    unittest.main()
