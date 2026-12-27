#!/usr/bin/env python3
"""python3 -I tools/test_soc_args.py: tools/soc-args.py's FDT parser and --check on a small DTB made here (no
phone tree in git: AGENTS.md). The tree mimics redfin's shapes: 2+2 cells under /, 1+1 under /soc with a
`ranges` that is identity (empty) or an offset, reserved-memory by phandle, tcsr-mutex hwlocks via syscon."""
import importlib.util
import os
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
S = os.path.join(HERE, 'soc-args.py')
spec = importlib.util.spec_from_file_location('soc_args', S)
sa = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sa)


def u32(*v):
    return struct.pack('>%dI' % len(v), *v)


def s(*v):
    return b''.join(x.encode() + b'\0' for x in v)


def fdt(tree):
    """tree: (name, [(prop, bytes)], [children]) -> DTB bytes (version 17)."""
    strings, offs, out = bytearray(), {}, bytearray()

    def soff(n):
        if n not in offs:
            offs[n] = len(strings)
            strings.extend(n.encode() + b'\0')
        return offs[n]

    def node(t):
        name, props, kids = t
        out.extend(u32(1))
        nb = name.encode() + b'\0'
        out.extend(nb + b'\0' * (-len(nb) % 4))
        for k, v in props:
            out.extend(u32(3, len(v), soff(k)))
            out.extend(v + b'\0' * (-len(v) % 4))
        out.extend(u32(4))                          # a NOP, which the parser must skip
        for c in kids:
            node(c)
        out.extend(u32(2))

    node(tree)
    out.extend(u32(9))
    hdr = 40
    rsv = u32(0, 0, 0, 0)
    off_rsv = hdr
    off_struct = off_rsv + len(rsv)
    off_strings = off_struct + len(out)
    total = off_strings + len(strings)
    head = u32(0xd00dfeed, total, off_struct, off_strings, off_rsv, 17, 16, 0, len(strings), len(out))
    return head + rsv + bytes(out) + bytes(strings)


def redfin_like(soc_ranges=b'', smem=0x80900000):
    rm = ('reserved-memory', [('#address-cells', u32(2)), ('#size-cells', u32(2)), ('ranges', b'')], [
        ('smem_region@80900000', [('reg', u32(0, smem, 0, 0x200000)), ('phandle', u32(0x10))], []),
        ('pil_adsp_region@89200000', [('reg', u32(0, 0x89200000, 0, 0x2800000)), ('phandle', u32(0x11))], []),
        ('pil_wlan_fw_region@8ba00000', [('reg', u32(0, 0x8ba00000, 0, 0x200000)), ('phandle', u32(0x12))], []),
        ('modem_wlan_region@8c000000', [('reg', u32(0, 0x8c000000, 0, 0x11800000)), ('phandle', u32(0x13))], []),
        ('pil_gpu_region@8bc15400', [('reg', u32(0, 0x8bc15400, 0, 0x2000))], []),
        ('kregistry_mem@C8000000', [('reg', u32(0, 0xc8000000, 0, 0x10000))], []),
        ('cmd_db@80860000', [('reg', u32(0, 0x80860000, 0, 0x20000))], []),
        ('alt_ramoops_region@b8241000', [('reg', u32(0, 0xb8241000, 0, 0x400000))], []),
        ('pil_ipa_fw_mem@8bc00000', [('reg', u32(0, 0x8bc00000, 0, 0x10000))], []),
        ('pil_video_region@86a00000', [('reg', u32(0, 0x86a00000, 0, 0x500000))], []),
        ('cont_splash_region@a0000000', [('reg', u32(0, 0xa0000000, 0, 0x2300000))], []),
    ])
    wlan_ce_spis = [132, 81, 415, 416, 417, 86, 94, 96, 82, 119, 120, 87]
    wlan_irqs = [x for spi in wlan_ce_spis for x in (0, spi, 4)]
    kids = [
        ('syscon@1f40000', [('compatible', s('syscon')), ('reg', u32(0x1f40000, 0x20000)), ('phandle', u32(0x20))], []),
        ('hwlock', [('compatible', s('qcom,tcsr-mutex')), ('syscon', u32(0x20, 0, 0x1000)), ('phandle', u32(0x21))], []),
        ('qcom,smem', [('compatible', s('qcom,smem')), ('memory-region', u32(0x10)), ('hwlocks', u32(0x21, 3))], []),
        ('apps-smmu@15000000', [('compatible', s('qcom,qsmmu-v500')), ('#iommu-cells', u32(2)), ('phandle', u32(0x30)),
                                ('reg', u32(0x15000000, 0x100000, 0x15182000, 0x20))], []),
        ('qcom,qmp-aop@c300000', [('compatible', s('qcom,qmp-mbox')), ('reg', u32(0xc300000, 0x1000))], []),
        ('qcom,ipcc@408000', [('compatible', s('qcom,ipcc')), ('reg', u32(0x408000, 0x1000)), ('interrupts', u32(0, 229, 4))], []),
        ('tsens@c222000', [('compatible', s('qcom,tsens26xx')), ('reg', u32(0xc222000, 8, 0xc263000, 0x1ff))], []),
        ('tsens@c223000', [('compatible', s('qcom,tsens26xx')), ('reg', u32(0xc223000, 8, 0xc265000, 0x1ff))], []),
        ('kgsl-smmu@3da0000', [('compatible', s('qcom,qsmmu-v500')), ('#iommu-cells', u32(2)), ('phandle', u32(0x31)),
                               ('reg', u32(0x3da0000, 0x10000))], []),
        ('qcom,kgsl-3d0@3d00000', [('compatible', s('qcom,kgsl-3d0', 'qcom,kgsl-3d')),
                                   ('reg', u32(0x3d00000, 0x40000, 0x3d61000, 0x800, 0x3de0000, 0x1000)),
                                   ('reg-names', s('kgsl_3d0_reg_memory', 'cx_dbgc', 'rscc')),
                                   ('interrupts', u32(0, 300, 4)),
                                   ('iommus', u32(0x31, 0x0, 0x401, 0x31, 0x5, 0x400, 0x31, 0x4, 0x400))], []),
        ('qcom,gpucc@3d90000', [('compatible', s('qcom,lito-gpucc', 'syscon')), ('reg', u32(0x3d90000, 0x9000))], []),
        ('qcom,lpass@3000000', [('compatible', s('qcom,pil-tz-generic')), ('reg', u32(0x3000000, 0x100)), ('memory-region', u32(0x11))], []),
        ('qcom,mss@4080000', [('compatible', s('qcom,pil-tz-generic')), ('reg', u32(0x4080000, 0x100)), ('memory-region', u32(0x13))], []),
        ('qcom,icnss@18800000', [('compatible', s('qcom,icnss')), ('reg', u32(0x18800000, 0x800000)),
                                 ('qcom,wlan-msa-fixed-region', u32(0x12)),
                                 ('interrupts', u32(*wlan_irqs)),
                                 ('iommus', u32(0x30, 0xc0, 0x1))], []),
        ('qcom,qupv3_0_geni_se@8c0000', [('compatible', s('qcom,qupv3-geni-se')), ('reg', u32(0x8c0000, 0x2000))], []),
        ('qcom,qupv3_1_geni_se@9c0000', [('compatible', s('qcom,qupv3-geni-se')), ('reg', u32(0x9c0000, 0x2000))], []),
        ('qcom,qup_uart@894000', [('compatible', s('qcom,msm-geni-serial-hs')), ('reg', u32(0x894000, 0x4000)),
                                  ('interrupts', u32(0, 606, 4))], []),
        ('i2c@98c000', [('compatible', s('qcom,i2c-geni')), ('reg', u32(0x98c000, 0x4000)),
                        ('#address-cells', u32(1)), ('#size-cells', u32(0))], [
            ('drv2624@5a', [('compatible', s('ti,drv2624')), ('reg', u32(0x5a))], [])]),
        ('i2c@984000', [('compatible', s('qcom,i2c-geni')), ('reg', u32(0x984000, 0x4000)),
                        ('#address-cells', u32(1)), ('#size-cells', u32(0))], [
            ('st21nfc@08', [('compatible', s('st,st21nfc')), ('reg', u32(0x08))], [])]),
        ('spi@880000', [('compatible', s('qcom,spi-geni')), ('reg', u32(0x880000, 0x4000)),
                        ('#address-cells', u32(1)), ('#size-cells', u32(0))], [
            ('touch@0', [('compatible', s('sec,sec_ts')), ('reg', u32(0))], [])]),
        ('qcom,msm-imem@146ab000', [('compatible', s('qcom,msm-imem')), ('reg', u32(0x146ab000, 0x1000)),
                                    ('#address-cells', u32(1)), ('#size-cells', u32(1)),
                                    ('ranges', u32(0, 0x146ab000, 0x1000))], [
            ('restart_reason@65c', [('compatible', s('qcom,msm-imem-restart_reason')), ('reg', u32(0x65c, 4))], [])]),
        ('qcom,lmh-cpu-vdd@18358800', [('compatible', s('qcom,lmh-cpu-vdd')), ('reg', u32(0x18358800, 0x1000))], []),
        ('qcom,lmh-cpu-vdd@18350800', [('compatible', s('qcom,lmh-cpu-vdd')), ('reg', u32(0x18350800, 0x1000))], []),
        ('qcom,gcc@100000', [('compatible', s('qcom,gcc-lito', 'syscon')), ('reg', u32(0x100000, 0x1f0000))], []),
        ('qcom,camcc@ad00000', [('compatible', s('qcom,lito-camcc', 'syscon')), ('reg', u32(0xad00000, 0x10000))], []),
        ('qcom,spmi@c440000', [('compatible', s('qcom,spmi-pmic-arb')),
                               ('reg', u32(0xc440000, 0x1100, 0xc600000, 0x2000000, 0xe600000, 0x100000, 0xe700000, 0xa0000, 0xc40a000, 0x26000)),
                               ('reg-names', s('core', 'chnls', 'obsrvr', 'intr', 'cnfg')),
                               ('interrupts', u32(0, 481, 4))], []),
        ('pinctrl@f000000', [('compatible', s('qcom,lito-pinctrl')), ('reg', u32(0xf000000, 0xc00000)),
                             ('interrupts', u32(0, 208, 4))], []),
        ('lpi_pinctrl@33c0000', [('compatible', s('qcom,lito-lpi-pinctrl')), ('reg', u32(0x33c0000, 0x10000))], []),
        ('qcom,rpmh-rsc@18220000', [('compatible', s('qcom,rpmh-rsc')), ('reg', u32(0x18220000, 0x10000))], []),
        ('interrupt-controller@b220000', [('compatible', s('qcom,lito-pdc', 'qcom,pdc')), ('reg', u32(0xb220000, 0x30000))], []),
        ('ufshc@1d84000', [('compatible', s('qcom,ufshc')), ('reg', u32(0x1d84000, 0x3000)), ('interrupts', u32(0, 265, 4))], []),
        ('ufsphy_mem@1d87000', [('compatible', s('qcom,ufs-phy-qmp-v4')), ('reg', u32(0x1d87000, 0xe00))], []),
        ('system-cache-controller@9200000', [('compatible', s('qcom,llcc-v1')), ('reg', u32(0x9200000, 0x50000, 0x9600000, 0x50000))], []),
        ('qcom,wdt@17c10000', [('compatible', s('qcom,kpss-wdt')), ('reg', u32(0x17c10000, 0x1000)), ('interrupts', u32(0, 0, 4))], []),
        ('qcom,pshold@c264000', [('compatible', s('qcom,pshold')), ('reg', u32(0xc264000, 0x1000))], []),
        ('timer@17c20000', [('compatible', s('arm,armv7-timer-mem')), ('reg', u32(0x17c20000, 0x1000)), ('interrupts', u32(0, 8, 4))], []),
        ('qcom,mdss@ae00000', [('compatible', s('qcom,mdss')), ('reg', u32(0xae00000, 0x100000)), ('interrupts', u32(0, 83, 4))], []),
        ('qcom,mdss_dsi_ctrl0@ae94000', [('compatible', s('qcom,mdss-dsi-ctrl')), ('reg', u32(0xae94000, 0x400))], []),
        ('dwc3@a600000', [('compatible', s('snps,dwc3')), ('reg', u32(0xa600000, 0xd000)),
                          ('interrupts', u32(0, 240, 4)), ('iommus', u32(0x30, 0xe0, 0x0))], []),
        ('qusb@88e2000', [('reg', u32(0x88e2000, 0x400))], []),
        ('hsphy@88e3000', [('reg', u32(0x88e3000, 0x1000))], []),
        ('ssphy@88e8000', [('reg', u32(0x88e8000, 0x3000))], []),
        ('qcom,ipa@1e00000', [('compatible', s('qcom,ipa')),
                              ('reg', u32(0x1e40000, 0x40000, 0x1e04000, 0x20000)),
                              ('reg-names', s('ipa-shared', 'gsi')),
                              ('interrupts', u32(0, 432, 4)),
                              ('interrupt-names', s('gsi')),
                              ('iommus', u32(0x30, 0x520, 0x0, 0x30, 0x522, 0x0))], []),
        ('qcom,cpufreq-hw@18323000', [('compatible', s('qcom,cpufreq-hw')),
                                      ('reg', u32(0x18323000, 0x1000, 0x18325800, 0x1000, 0x18327800, 0x1000))], []),
        ('qcom,ife-lite@acc4000', [('reg', u32(0xacc4000, 0x4000)), ('iommus', u32(0x30, 0x800, 0x5e0))], []),
        ('qcom,csid-lite@acc8000', [('reg', u32(0xacc8000, 0x1000))], []),
        ('qcom,csiphy@ace0000', [('reg', u32(0xace0000, 0x1000))], []),
        ('qcom,refgen@ff1000', [('reg', u32(0xff1000, 0x1000))], []),
        ('qcom,a5@ac10000', [('reg', u32(0xac10000, 0x1000)), ('interrupts', u32(0, 463, 1)),
                             ('iommus', u32(0x30, 0x1042, 0, 0x30, 0x11a0, 0, 0x30, 0x1220, 0, 0x30, 0x1300, 0x20,
                                            0x30, 0x1180, 0, 0x30, 0x1200, 0, 0x30, 0x11e0, 0, 0x30, 0x1260, 0))], []),
        ('qcom,cam-cpas@ac40000', [('reg', u32(0xac40000, 0x1000))], []),
        ('qcom,vidc@aa00000', [('compatible', s('qcom,msm-vidc')), ('reg', u32(0xaa00000, 0xe4000)),
                               ('iommus', u32(0x30, 0x1380, 0, 0x30, 0x13a0, 0, 0x30, 0x13c0, 0,
                                              0x30, 0x13e0, 0, 0x30, 0x1360, 0, 0x30, 0x1304, 0xe0))], []),
        ('qcom,videocc@ab00000', [('compatible', s('qcom,lito-videocc')), ('reg', u32(0xab00000, 0x4000))], []),
        ('qfprom@786000', [('reg', u32(0x786000, 0x4000))], []),
        ('qcom,msm-audio-ion', [('compatible', s('qcom,msm-audio-ion')), ('iommus', u32(0x30, 0x1401, 0))], []),
        ('qcom,msm_fastrpc_compute_cb10', [('iommus', u32(0x30, 0x1403, 0))], []),
        ('qcom,msm_fastrpc_compute_cb11', [('iommus', u32(0x30, 0x1404, 0))], []),
        ('qcom,msm_fastrpc_compute_cb12', [('iommus', u32(0x30, 0x1405, 0))], []),
    ]
    soc = ('soc', [('#address-cells', u32(1)), ('#size-cells', u32(1)), ('ranges', soc_ranges)], kids)
    return fdt(('', [('model', s('test redfin')), ('compatible', s('google,redfin-sm7250', 'qcom,sm7250')),
                     ('#address-cells', u32(2)), ('#size-cells', u32(2))], [rm, soc]))


def run(path, *a):
    r = subprocess.run([sys.executable, '-I', S, path, *a], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


class T(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp()

    def write(self, blob):
        p = os.path.join(self.d, 'fdt')
        open(p, 'wb').write(blob)
        return p

    def test_parse_tree(self):
        root = sa.parse(redfin_like())
        paths = [n.path for n in root.walk()]
        self.assertIn('/soc/i2c@98c000/drv2624@5a', paths)
        self.assertIn('/reserved-memory/smem_region@80900000', paths)
        kgsl = next(n for n in root.walk() if n.name.startswith('qcom,kgsl-3d0'))
        self.assertEqual(kgsl.strs('compatible'), ['qcom,kgsl-3d0', 'qcom,kgsl-3d'])
        self.assertEqual(sa.regs(kgsl)[2], (0x3de0000, 0x1000))

    def test_check_all_agree(self):
        rc, out = run(self.write(redfin_like()), '--check')
        self.assertEqual(rc, 0, out)
        total = len(sa.CODE) + len(sa.IRQS) + len(sa.STREAMS)
        self.assertIn(f'{total} of {total} agree', out)

    def test_emit_toml_includes_irqs_and_streams(self):
        rc, out = run(self.write(redfin_like()), '--emit-toml')
        self.assertEqual(rc, 0, out)
        self.assertIn('[soc.addrs]', out)
        self.assertIn('[soc.irqs]', out)
        self.assertIn('ufs = 297', out)
        self.assertIn('[soc.streams]', out)
        self.assertIn('gpu_user = [0x0, 0x401]', out)

    def test_args_output(self):
        rc, out = run(self.write(redfin_like()))
        self.assertEqual(rc, 0, out)
        self.assertIn('soc_smem=0x80900000  # /soc/qcom,smem memory-region -> /reserved-memory/smem_region@80900000', out)
        self.assertIn('soc_smem_lock=0x1f43000', out)
        self.assertIn('soc_haptics_se=0x98c000', out)
        self.assertIn('soc_qup0_wrapper=0x8c0000', out)

    def test_difference_found(self):
        rc, out = run(self.write(redfin_like(smem=0x86000000)), '--check')    # sm8150's SMEM
        self.assertEqual(rc, 1)
        self.assertRegex(out, r'DIFF\s+smem\s')

    def test_ranges_translate(self):
        # /soc's children at bus address 0 map to CPU 0x1000000: every /soc address moves by that much
        root = sa.parse(redfin_like(soc_ranges=u32(0, 0, 0x1000000, 0x40000000)))
        ipcc = next(n for n in root.walk() if n.name.startswith('qcom,ipcc'))
        self.assertEqual(sa.regs(ipcc), [(0x1408000, 0x1000)])
        rc, out = run(self.write(redfin_like(soc_ranges=u32(0, 0, 0x1000000, 0x40000000))), '--check')
        self.assertEqual(rc, 1)
        self.assertRegex(out, r'DIFF\s+ipcc')

    def test_missing_node(self):
        blob = redfin_like().replace(b'camcc', b'xxxxx')    # node name and compatible
        rc, out = run(self.write(blob), '--check')
        self.assertEqual(rc, 1)
        self.assertRegex(out, r'MISSING\s+camcc')

    def test_not_fdt(self):
        rc, out = run(self.write(b'ADT\0' * 20))
        self.assertEqual(rc, 2)
        self.assertIn('not an FDT', out)


if __name__ == '__main__':
    unittest.main()
