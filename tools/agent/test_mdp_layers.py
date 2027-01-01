#!/usr/bin/env python3
"""Unit tests for tools/agent/mdp-layers.py: ARM64 SMMU page-table IOVA->PA walk and NV12/NV21->BGRA compose."""
import importlib.util
import os
import struct
import sys

_HERE = os.path.dirname(os.path.abspath(__file__))
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

from _pytest_compat import ensure_pf_sandbox, pytest, run_module  # noqa: E402

if __name__ == '__main__':
    ensure_pf_sandbox()

from PIL import Image

_SPEC = importlib.util.spec_from_file_location('mdp_layers', os.path.join(_HERE, 'mdp-layers.py'))
mdp = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(mdp)


class FakePhysMem:
    """Sparse physical memory & MMIO backing store for mocked SMMU page-table walks."""

    def __init__(self):
        self.words = {}
        self.pages = {}  # (base_pa, bytes)

    def write_u32(self, pa, val):
        self.words[pa] = val & 0xffffffff

    def write_u64(self, pa, val):
        self.write_u32(pa, val & 0xffffffff)
        self.write_u32(pa + 4, (val >> 32) & 0xffffffff)

    def write_bytes(self, pa, data):
        for off in range(0, len(data), 4):
            chunk = data[off:off + 4]
            if len(chunk) == 4:
                self.words[pa + off] = struct.unpack('<I', chunk)[0]
            else:
                self.pages[(pa + off, len(chunk))] = chunk
        self.pages[(pa, len(data))] = bytes(data)

    def read(self, pa, length):
        if (pa, length) in self.pages:
            return self.pages[(pa, length)]
        # Check if contained inside any written region
        for (base, sz), blob in self.pages.items():
            if base <= pa and pa + length <= base + sz:
                off = pa - base
                return blob[off:off + length]
        # Fall back to 32-bit word table (MMIO / page table descriptors)
        out = bytearray(length)
        for off in range(0, length, 4):
            w = self.words.get(pa + off, 0)
            n = min(4, length - off)
            out[off:off + n] = struct.pack('<I', w)[:n]
        return bytes(out)


def _setup_smmu(mem, *, smmu_pa=mdp.APPS_SMMU, psize=0x10000, npage=8, nsmr=16, ncb=16,
                smr_idx=3, sid=0xb40, mask=0x402, cb=2, ttbr0_pa=0xa2000000,
                t0sz=25, tg0=0, sctlr=0x00001127):
    id0 = nsmr & 0xff
    # npage = 1 << (((id1 >> 28) & 7) + 1)
    npage_enc = (npage.bit_length() - 2) & 7
    id1 = (ncb & 0xff) | (npage_enc << 28) | ((1 << 31) if psize == 0x10000 else 0)
    mem.write_u32(smmu_pa + 0x20, id0)
    mem.write_u32(smmu_pa + 0x24, id1)
    # Also put a secure SMR (bit 0 = 1) at slot 2 to verify non-secure matcher skips it
    mem.write_u32(smmu_pa + 0x800 + 4 * 2, (1 << 31) | ((mask & 0x7fff) << 16) | ((sid | 1) & 0x7fff))
    mem.write_u32(smmu_pa + 0xc00 + 4 * 2, 1)  # CB1 (secure)
    # Non-secure MDP SMR
    mem.write_u32(smmu_pa + 0x800 + 4 * smr_idx, (1 << 31) | ((mask & 0x7fff) << 16) | (sid & 0x7fff))
    mem.write_u32(smmu_pa + 0xc00 + 4 * smr_idx, cb)  # TYPE=0 (translate), CBNDX=cb

    cbp = (npage + cb) * psize
    ttbr0 = ttbr0_pa | (cb << 48)
    tcr = (t0sz & 0x3f) | ((tg0 & 3) << 14) | (1 << 8) | (1 << 10) | (3 << 12) | (1 << 23)
    mem.write_u32(smmu_pa + cbp + 0x00, sctlr)
    mem.write_u32(smmu_pa + cbp + 0x10, 0x00038011)
    mem.write_u64(smmu_pa + cbp + 0x20, ttbr0)
    mem.write_u32(smmu_pa + cbp + 0x30, tcr)


def test_smmu_discover_cb_and_4kb_page_table_walk():
    mem = FakePhysMem()
    l1_pa = 0xa2100000
    l2_pa = 0xa2101000
    l3_pa = 0xa2102000
    _setup_smmu(mem, ttbr0_pa=l1_pa, t0sz=25, tg0=0)

    # Map Display IOVA 0x74000000 (Maps surface!) across 3 pages:
    #   page 0 -> PA 0x1_8001_0000 (above 4 GB!)
    #   page 1 -> PA 0x1_8001_1000 (contiguous with page 0 -> should coalesce to 8 KB run!)
    #   page 2 -> PA 0x1_9000_5000 (discontiguous -> separate 4 KB run!)
    iova = 0x74000000
    l1_idx = (iova >> 30) & 511   # 1
    l2_idx = (iova >> 21) & 511   # 0x1a0
    l3_idx = (iova >> 12) & 511   # 0
    mem.write_u64(l1_pa + l1_idx * 8, l2_pa | 3)
    mem.write_u64(l2_pa + l2_idx * 8, l3_pa | 3)
    # Also map a 2 MB L2 block at 0x80000000 -> 0x80000000 (identity)
    l2_id_pa = 0xa2103000
    mem.write_u64(l1_pa + 2 * 8, l2_id_pa | 3)
    mem.write_u64(l2_id_pa + 0 * 8, 0x80000000 | 1)  # block descriptor (bits 1:0 == 1)

    p0 = 0x180010000
    p1 = 0x180011000
    p2 = 0x190005000
    pte_flags = 3 | (1 << 6) | (2 << 8) | (1 << 10)
    mem.write_u64(l3_pa + (l3_idx + 0) * 8, p0 | pte_flags)
    mem.write_u64(l3_pa + (l3_idx + 1) * 8, p1 | pte_flags)
    mem.write_u64(l3_pa + (l3_idx + 2) * 8, p2 | pte_flags)

    payload0 = bytes([0x11]) * 4096
    payload1 = bytes([0x22]) * 4096
    payload2 = bytes([0x33]) * 4096
    mem.write_bytes(p0, payload0)
    mem.write_bytes(p1, payload1)
    mem.write_bytes(p2, payload2)

    ctx = mdp.smmu_discover_mdp_cb(mem.read)
    assert ctx['cb'] == 2
    assert ctx['enabled'] is True
    assert ctx['granule'] == 4096
    assert ctx['t0sz'] == 25
    assert ctx['ttbr0_pa'] == l1_pa

    # Block descriptor walk
    pa_blk, span_blk = mdp.smmu_walk_iova(mem.read, ctx, 0x80001234)
    assert pa_blk == 0x80001234
    assert span_blk == (2 << 20) - 0x1234

    # Scattered 4KB pages with coalescing
    runs = mdp.smmu_translate_range(mem.read, ctx, iova, 10000)
    assert runs == [(p0, 8192), (p2, 1808)]

    buf = mdp.smmu_read_iova(mem.read, ctx, iova, 10000)
    assert buf[:4096] == payload0
    assert buf[4096:8192] == payload1
    assert buf[8192:10000] == payload2[:1808]

    cmd = mdp.smmu_runs_cmd(runs)
    assert f'/var/local/bin/pmem-dump {hex(p0)} 8192' in cmd
    assert f'/var/local/bin/pmem-dump {hex(p2)} 1808' in cmd

    # Unmapped page must return None / raise RuntimeError
    assert mdp.smmu_walk_iova(mem.read, ctx, iova + 3 * 4096) is None
    with pytest.raises(RuntimeError):
        mdp.smmu_translate_range(mem.read, ctx, iova, 4 * 4096)


def test_smmu_16kb_granule_walk():
    mem = FakePhysMem()
    l1_pa = 0xa3000000
    l2_pa = 0xa3004000
    l3_pa = 0xa3008000
    # SM8150-style stream 0x800/0x420 with 16 KB granule (TG0=2), T0SZ=25 (39-bit IA)
    _setup_smmu(mem, sid=0x800, mask=0x420, cb=4, ttbr0_pa=l1_pa, t0sz=25, tg0=2)

    iova = 0x74004000  # 16 KB aligned
    # 16KB granule: ps=14, stride=11 -> L1 shift=36, L2 shift=25, L3 shift=14
    l1_idx = (iova >> 36) & 7
    l2_idx = (iova >> 25) & 2047
    l3_idx = (iova >> 14) & 2047
    mem.write_u64(l1_pa + l1_idx * 8, l2_pa | 3)
    mem.write_u64(l2_pa + l2_idx * 8, l3_pa | 3)
    pa_page = 0x1a0004000
    mem.write_u64(l3_pa + l3_idx * 8, pa_page | 3)

    ctx = mdp.smmu_discover_mdp_cb(mem.read)
    assert ctx['cb'] == 4
    assert ctx['granule'] == 16384
    pa, span = mdp.smmu_walk_iova(mem.read, ctx, iova + 0x100)
    assert pa == pa_page + 0x100
    assert span == 16384 - 0x100


def _make_nv12_regs(y_addr, uv_addr, w, h, y_stride, uv_stride, nv21=False, dst_w=None, dst_h=None):
    dst_w = dst_w or w
    dst_h = dst_h or h
    base = 0x5000  # vig0
    r = {
        0x2000: 1,          # CTL0 LM0: vig0 at stage 0 (val=1)
        0x2004: 0,
        0x2040: 0,
        0x2044: 0,
        0x2070: 0,
        0x2074: 0,
        0x45000 + 0x04: (dst_h << 16) | dst_w,  # LM0 OUT_SIZE
        base + 0x00: (h << 16) | w,             # SRC_SIZE
        base + 0x08: 0,                         # SRC_XY
        base + 0x0c: (dst_h << 16) | dst_w,     # OUT_SIZE
        base + 0x10: 0,                         # OUT_XY
        base + 0x14: y_addr,                    # SRC0 (Y)
        base + 0x18: uv_addr,                   # SRC1 (UV)
        base + 0x24: (uv_stride << 16) | y_stride,  # YSTRIDE0
        base + 0x30: 0x0192923f,                # SSPP_FMT_NV12
        base + 0x34: 0x00000102 if nv21 else 0x00000201,
        base + 0x38: 0,                         # OP_MODE
    }
    return r


def test_nv12_and_nv21_to_bgra_conversion_and_compose(tmp_path):
    w, h = 8, 4
    y_stride, uv_stride = 16, 16  # padded strides

    # Left half: red (BT.601 limited: Y=81, U=90, V=240); right half: blue (Y=41, U=240, V=110)
    y_buf = bytearray(y_stride * h)
    uv_buf = bytearray(uv_stride * (h // 2))
    for row in range(h):
        for col in range(w):
            y_buf[row * y_stride + col] = 81 if col < 4 else 41
    for row in range(h // 2):
        for col in range(0, w, 2):
            u, v = (90, 240) if col < 4 else (240, 110)
            uv_buf[row * uv_stride + col] = u
            uv_buf[row * uv_stride + col + 1] = v

    bgra = mdp.nv12_to_bgra(bytes(y_buf), bytes(uv_buf), w, h, y_stride, uv_stride, nv21=False, bt709=False)
    assert len(bgra) == w * h * 4
    # Top-left pixel (red in BGRA -> B~0, G~0, R~255, A=255)
    b0, g0, r0, a0 = bgra[0:4]
    assert r0 > 240 and g0 < 15 and b0 < 15 and a0 == 255
    # Top-right pixel (blue in BGRA -> B~255, G~0, R~0, A=255)
    b1, g1, r1, a1 = bgra[4 * 4:4 * 4 + 4]
    assert b1 > 240 and g1 < 15 and r1 < 15 and a1 == 255

    # Full layers() + plan() + compose() with NV12 in RAM
    y_addr, uv_addr = 0xa0100000, 0xa0110000
    r = _make_nv12_regs(y_addr, uv_addr, w, h, y_stride, uv_stride)
    ls = mdp.layers(r)
    assert len(ls) == 1
    assert ls[0]['skip'] == ''
    assert ls[0]['nv_fmt'] == 'NV12'
    assert ls[0]['uv_addr'] == uv_addr
    assert ls[0]['uv_stride'] == uv_stride

    (tmp_path / f'surf-{hex(y_addr)}.bin').write_bytes(bytes(y_buf))
    (tmp_path / f'surf-{hex(uv_addr)}.bin').write_bytes(bytes(uv_buf))
    out_bgra = tmp_path / 'out.bgra'
    mdp.compose(r, str(tmp_path), str(out_bgra))
    composed = out_bgra.read_bytes()
    assert len(composed) == w * h * 4
    assert composed[2] > 240 and composed[0] < 15  # red left
    assert composed[4 * 4] > 240 and composed[4 * 4 + 2] < 15  # blue right

    # NV21 swap check (V, U order)
    vu_buf = bytearray(uv_stride * (h // 2))
    for row in range(h // 2):
        for col in range(0, w, 2):
            u, v = (90, 240) if col < 4 else (240, 110)
            vu_buf[row * uv_stride + col] = v
            vu_buf[row * uv_stride + col + 1] = u
    bgra21 = mdp.nv12_to_bgra(bytes(y_buf), bytes(vu_buf), w, h, y_stride, uv_stride, nv21=True, bt709=False)
    assert bgra21 == bgra


def test_iova_display_layer_plan_smmu_fetch_and_compose(tmp_path, capsys):
    # Stage a 4x4 BGRA layer at Display IOVA 0x74000000 (Maps-like IOVA < 0x80000000!)
    w, h, stride = 4, 4, 16
    iova = 0x74000000
    base = 0x25000  # dma0
    r = {
        0x2000: 1 << 18,  # CTL0 LM0: dma0 at stage 0
        0x2004: 0,
        0x2040: 0,
        0x2044: 0,
        0x2070: 0,
        0x2074: 0,
        0x45000 + 0x04: (h << 16) | w,
        base + 0x00: (h << 16) | w,
        base + 0x08: 0,
        base + 0x0c: (h << 16) | w,
        base + 0x10: 0,
        base + 0x14: iova,
        base + 0x24: stride,
        base + 0x30: 0x000237ff,  # RGBA8 4bpp
        base + 0x34: 0x03020001,  # BGRA
        base + 0x38: 0,
    }
    ls = mdp.layers(r)
    assert len(ls) == 1
    assert ls[0]['skip'] == ''
    assert ls[0]['iova'] is True

    mdp.plan(r)
    plan_out = capsys.readouterr().out
    assert f'read-iova {hex(iova)} {stride * h} dma0 {stride}' in plan_out

    # Back it with a mocked SMMU page table pointing to PA 0x1_a000_0000
    mem = FakePhysMem()
    l1_pa, l2_pa, l3_pa = 0xa2200000, 0xa2201000, 0xa2202000
    _setup_smmu(mem, ttbr0_pa=l1_pa, t0sz=25, tg0=0)
    mem.write_u64(l1_pa + ((iova >> 30) & 511) * 8, l2_pa | 3)
    mem.write_u64(l2_pa + ((iova >> 21) & 511) * 8, l3_pa | 3)
    surf_pa = 0x1a0000000
    mem.write_u64(l3_pa + ((iova >> 12) & 511) * 8, surf_pa | 3)
    # Green pixels in BGRA: (B=0, G=200, R=10, A=255)
    surf_bytes = bytes([0, 200, 10, 255]) * (w * h)
    mem.write_bytes(surf_pa, surf_bytes)

    fetched = mdp.smmu_fetch_layers(r, str(tmp_path), mem.read)
    assert hex(iova) in fetched

    out_bgra = tmp_path / 'iova_out.bgra'
    mdp.compose(r, str(tmp_path), str(out_bgra))
    got = out_bgra.read_bytes()
    assert got == surf_bytes


if __name__ == '__main__':
    sys.exit(run_module(globals()))
