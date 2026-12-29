#!/usr/bin/env python3
"""mdp-layers.py: the frame the display engine (MDP/DPU at 0x0ae00000) composes, from its own registers (read-only).

  mdp-layers.py regs-cmd                 the phone command that dumps the registers this script reads (only blocks
                                         `p mdp dump` reads too: CTL0/1, VIG0/1, DMA0-2, LM0/1; `pmem r`, read-only)
  mdp-layers.py plan REGS                one line per staged layer, then "read ADDR LEN PIPE STRIDE" (or
                                         "read-iova ADDR LEN PIPE STRIDE" for SMMU Display IOVAs) per surface plane
  mdp-layers.py smmu-walk REGS [OPTS]    walk active MDP SMMU CB page tables to resolve Display IOVAs -> PA runs
  mdp-layers.py smmu-fetch REGS DIR [OPTS] fetch Display IOVA surfaces into DIR/surf-0xADDR.bin via SMMU walk
  mdp-layers.py compose REGS DIR OUT     DIR/surf-0xADDR.bin (the reads) -> OUT: the composed panel frame, raw BGRA
                                         (W x H, 4*W-byte rows; prints "frame WxH:STRIDE" then the layer lines)

How the panel is fed (redfin, DSP-01..05): under direct scanout with DS0/DS1 destination scaling (default), CTL0 stages
1:1 canvas layers on DMA0-2 and scaled/NV12 layers on VIG0 in Source Split across LM0+LM1 (OUT_XY in canvas
coordinates), keeping VIG1 free for AppleM2ScalerCSCDriver (CTL1 -> WB2). On fallback or sweetmdpds=0, CTL0 either
stages DMA0 on the 1080x2340 panel buffer or falls back to ABL's split-panel dual-VIG (VIG0 on LM0, VIG1 on LM1).
Kernel multi-layer GPU presents (xnu 1262/1263, nami.display.present_layers) composite into the panel buffer scanned by
DMA0/VIG0. This script stages every pipe CTL0 names (any stage order, with the mixer's blend op per stage), resolves
Display-IOVA surfaces (< 0x80000000) through the active apps_smmu (0x15000000) VMSAv8-64 stage-1 page tables, and
decodes semi-planar NV12/NV21 VIG layers (SRC0=Y, SRC1=UV, YSTRIDE0=UV<<16|Y) into BGRA.

Register layout (msm DPU, sm8250-class; offsets the kernel uses in 0948/1111): SSPP +0x00 SRC_SIZE, +0x04 SRC_IMG,
+0x08 SRC_XY, +0x0c OUT_SIZE, +0x10 OUT_XY, +0x14 SRC0, +0x18 SRC1 (NV12 UV plane), +0x1c SRC2 (UBWC meta),
+0x24 YSTRIDE0 (low 16 Y/RGB stride, high 16 UV/REC1 stride), +0x30 FORMAT (bits 31:30 fetch mode: 2 = UBWC;
24:23 chroma samp: 3 = 4:2:0; 20:19 fetch planes: 2 = pseudo-planar; 14 DX 10-bit; 10:9 bytes per pixel - 1; 8 alpha),
+0x34 UNPACK (byte i = element: 0 G, 1 B/Cb, 2 R/Cr, 3 A), +0x38 OP_MODE (13 flip LR, 14 flip UD).
CTL +0x00/+0x04 LAYER(LM0/LM1), +0x40/+0x44 LAYER_EXT, +0x70/+0x74 LAYER_EXT2 (stage + 1 per pipe). LM +0x04 OUT_SIZE;
per blend stage s >= 1: +0x20 + 0x18 * (s - 1) BLEND_OP, +0x24 + .. CONST_ALPHA (fg 23:16, bg 7:0).
A UBWC-compressed layer (FORMAT fetch mode 2) is not rows of pixels: it is drawn hatched and reported, not decoded.
"""
import os, re, struct, subprocess, sys

MDP = 0x0ae00000
APPS_SMMU = 0x15000000
CTL = [0x2000, 0x2200]
PIPES = [('vig0', 0x5000), ('vig1', 0x7000), ('dma0', 0x25000), ('dma1', 0x27000), ('dma2', 0x29000)]
LMS = [0x45000, 0x46000]
SETTLE_OFFS = [0x5014, 0x7014, 0x25014, 0x27014, 0x29014, 0x2018]
# pipe -> (CTL_LAYER bit, CTL_LAYER_EXT bit) for 3+1-bit stages; dma2: 4 bits in LAYER_EXT2
STAGE_BITS = {'vig0': (0, 0), 'vig1': (3, 2), 'dma0': (18, 16), 'dma1': (21, 18)}
RAM = (0x80000000, 0x100000000)	# surfaces the tools already read (panel buffers 0xa0..., pool slots 0xc...)
IOVA_WINDOW = (0x01000000, 0x80000000)	# Display SMMU IOVA slots (e.g. 0x40000000..0x7fffffff -> Maps 0x74000000)
# Non-secure MDP SMMU stream (sid, mask) candidates: SM7250 primary (0xb40/0x402), SM8150/SM7150/0x820 fallbacks
MDP_SMMU_STREAMS = ((0xb40, 0x402), (0x800, 0x420), (0x800, 0x440), (0x820, 0x0))
MAX_LEN = 16 << 20
ELEM = {0: 'G', 1: 'B', 2: 'R', 3: 'A'}


def reg_blocks():
    return ([(c, 0x80 // 4 + 2) for c in CTL] +
            [(b, (0x180 if name == 'dma2' else 0x50) // 4) for name, b in PIPES] +
            [(l, 0xc0 // 4) for l in LMS])


def regs_cmd():
    return '; '.join('/var/local/bin/pmem r %#010x %d' % (MDP + b, n) for b, n in reg_blocks())


def regs_cmd_dump():
    """Single-command binary dump via /var/local/bin/pmem-dump (blocks + settle check words)."""
    parts = ['/var/local/bin/pmem-dump %#010x %d' % (MDP + b, n * 4) for b, n in reg_blocks()]
    parts += ['/var/local/bin/pmem-dump %#010x 4' % (MDP + o) for o in SETTLE_OFFS]
    return '; '.join(parts)


def regs_parse_bin(bin_path, out_regs, out_check):
    data = open(bin_path, 'rb').read()
    blocks = reg_blocks()
    expected = sum(n * 4 for _, n in blocks) + len(SETTLE_OFFS) * 4
    if len(data) != expected:
        sys.exit('mdp-layers: binary reg dump size %d != expected %d' % (len(data), expected))
    pos = 0
    lines = []
    for b, n in blocks:
        vals = struct.unpack_from('<%dI' % n, data, pos)
        pos += n * 4
        for i, v in enumerate(vals):
            lines.append('%08x: %08x\n' % (MDP + b + 4 * i, v))
    open(out_regs, 'w').writelines(lines)
    chk = []
    for o in SETTLE_OFFS:
        v = struct.unpack_from('<I', data, pos)[0]
        pos += 4
        chk.append('%08x: %08x\n' % (MDP + o, v))
    open(out_check, 'w').writelines(chk)


def load(path):
    r = {}
    for line in open(path, errors='replace'):
        m = re.match(r'\s*([0-9a-fA-F]{8}):\s*([0-9a-fA-F]{8})\s*$', line)
        if m:
            r[int(m[1], 16) - MDP] = int(m[2], 16)
    return r


def need(r, off):
    if off not in r:
        raise KeyError('register %#x not in the dump' % (MDP + off))
    return r[off]


def wh(v):
    return v & 0xffff, v >> 16


def _addr_kind(addr, length):
    if length <= 0 or length > MAX_LEN:
        return None
    if RAM[0] <= addr and addr + length <= RAM[1]:
        return 'ram'
    if IOVA_WINDOW[0] <= addr and addr + length <= IOVA_WINDOW[1]:
        return 'iova'
    return None


def _popcount15(v):
    return bin(v & 0x7fff).count('1')


def smmu_find_cb_for_stream(smrs, s2crs, ncb, target_sid, target_mask):
    """ARM SMMUv2 SMR->CB lookup for a non-secure stream (matches nami_smmu_find_cb_for_stream)."""
    t_sid = target_sid & 0x7fff
    t_mask = target_mask & 0x7fff
    best = None  # (tier, exact_mask, -mask_bits, cb, smr_idx)
    for i, (smr, s2cr) in enumerate(zip(smrs, s2crs)):
        if (smr & (1 << 31)) == 0:
            continue
        stype = (s2cr >> 16) & 3
        cb = s2cr & 0xff
        if stype != 0 or cb >= ncb:
            continue
        sid = smr & 0x7fff
        mask = (smr >> 16) & 0x7fff
        if (mask & 1) == 0 and ((sid ^ t_sid) & 1) != 0:
            continue  # never bind a secure SMR for a non-secure target
        if (((sid ^ t_sid) & ~mask) & 0x7fff) == 0:
            tier = 2
        elif (((sid ^ t_sid) & ~(mask | t_mask)) & 0x7fff) == 0:
            tier = 1
        else:
            continue
        key = (tier, 1 if mask == t_mask else 0, -_popcount15(mask))
        if best is None or key > best[:3]:
            best = (*key, cb, i)
    if best is None:
        return None
    return best[3], best[4]


def smmu_discover_mdp_cb(read_phys, smmu_pa=APPS_SMMU, streams=MDP_SMMU_STREAMS, cb_override=None):
    """Discover the active non-secure MDP context bank in apps_smmu (0x15000000) and read TTBR0/TCR/SCTLR."""
    id0, id1 = struct.unpack('<2I', read_phys(smmu_pa + 0x20, 8))
    nsmr = min(id0 & 0xff, 128)
    ncb = id1 & 0xff
    psize = 0x10000 if (id1 >> 31) else 0x1000
    npage = 1 << (((id1 >> 28) & 7) + 1)
    if nsmr == 0 or ncb == 0:
        raise RuntimeError('SMMU at %#x reports nsmr=%d ncb=%d' % (smmu_pa, nsmr, ncb))

    cb = cb_override
    smr_idx = -1
    matched_sid = matched_mask = 0
    if cb is None:
        smrs = struct.unpack('<%dI' % nsmr, read_phys(smmu_pa + 0x800, nsmr * 4))
        s2crs = struct.unpack('<%dI' % nsmr, read_phys(smmu_pa + 0xc00, nsmr * 4))
        for sid, mask in streams:
            found = smmu_find_cb_for_stream(smrs, s2crs, ncb, sid, mask)
            if found is not None:
                cb, smr_idx = found
                matched_sid, matched_mask = sid, mask
                break
        if cb is None:
            raise RuntimeError('no non-secure MDP SMMU context bank matched in apps_smmu at %#x' % smmu_pa)

    cbp = (npage + cb) * psize
    cb_regs = read_phys(smmu_pa + cbp, 0x38)
    sctlr = struct.unpack_from('<I', cb_regs, 0x00)[0]
    tcr2 = struct.unpack_from('<I', cb_regs, 0x10)[0]
    ttbr0 = struct.unpack_from('<Q', cb_regs, 0x20)[0]
    tcr = struct.unpack_from('<I', cb_regs, 0x30)[0]
    t0sz = tcr & 0x3f
    tg0 = (tcr >> 14) & 3
    if tg0 == 0:
        page_shift = 12
    elif tg0 == 2:
        page_shift = 14
    elif tg0 == 1:
        page_shift = 16
    else:
        raise RuntimeError('unsupported SMMU TG0=%d in CB%d TCR=%#x' % (tg0, cb, tcr))
    granule = 1 << page_shift
    ttbr0_pa = ttbr0 & (((1 << 48) - 1) & ~(granule - 1))
    return {
        'smmu_pa': smmu_pa,
        'cb': cb,
        'smr_idx': smr_idx,
        'sid': matched_sid,
        'mask': matched_mask,
        'psize': psize,
        'npage': npage,
        'cbp': cbp,
        'sctlr': sctlr,
        'enabled': bool(sctlr & 1),
        'ttbr0': ttbr0,
        'ttbr0_pa': ttbr0_pa,
        'tcr': tcr,
        'tcr2': tcr2,
        't0sz': t0sz,
        'tg0': tg0,
        'page_shift': page_shift,
        'granule': granule,
    }


def smmu_walk_iova(read_phys, ctx, iova, table_cache=None):
    """Walk ARM64 VMSAv8-64 stage-1 page tables (4KB/16KB/64KB granule) for one IOVA.

    Returns (pa, mapped_span_bytes) or None on translation fault.
    """
    if not ctx['enabled']:
        return iova, 1 << 30
    if table_cache is None:
        table_cache = {}
    ps = ctx['page_shift']
    page_size = 1 << ps
    stride = ps - 3
    ia_bits = 64 - ctx['t0sz']
    if ia_bits <= ps or iova >= (1 << ia_bits):
        return None

    start_level = None
    for lvl in range(4):
        shift = ps + (3 - lvl) * stride
        if ia_bits > shift:
            start_level = lvl
            break
    if start_level is None:
        return None

    oa_mask_all = (1 << 48) - 1
    table_pa = ctx['ttbr0_pa']
    for lvl in range(start_level, 4):
        shift = ps + (3 - lvl) * stride
        if lvl == start_level:
            idx_bits = ia_bits - shift
        else:
            idx_bits = stride
        idx = (iova >> shift) & ((1 << idx_bits) - 1)
        table_bytes = max(8 * (1 << idx_bits), 8)
        key = (table_pa, table_bytes)
        tbytes = table_cache.get(key)
        if tbytes is None:
            tbytes = read_phys(table_pa, table_bytes)
            if len(tbytes) < table_bytes:
                return None
            table_cache[key] = tbytes
        desc = struct.unpack_from('<Q', tbytes, idx * 8)[0]
        if (desc & 1) == 0:
            return None
        dtype = desc & 3
        if lvl < 3:
            if dtype == 3:
                table_pa = desc & (oa_mask_all & ~(page_size - 1))
                continue
            if dtype == 1:
                block_size = 1 << shift
                off = iova & (block_size - 1)
                pa = (desc & (oa_mask_all & ~(block_size - 1))) | off
                return pa, block_size - off
            return None
        else:
            if dtype != 3:
                return None
            off = iova & (page_size - 1)
            pa = (desc & (oa_mask_all & ~(page_size - 1))) | off
            return pa, page_size - off
    return None


def smmu_translate_range(read_phys, ctx, iova, length, table_cache=None):
    """Translate [iova, iova + length) into coalesced contiguous physical runs [(pa, run_len), ...]."""
    if table_cache is None:
        table_cache = {}
    runs = []
    cur = iova
    rem = length
    while rem > 0:
        res = smmu_walk_iova(read_phys, ctx, cur, table_cache)
        if res is None:
            raise RuntimeError('SMMU CB%d unmapped IOVA %#x (within %#x+%d)' % (ctx['cb'], cur, iova, length))
        pa, span = res
        step = min(rem, span)
        if runs and runs[-1][0] + runs[-1][1] == pa:
            runs[-1] = (runs[-1][0], runs[-1][1] + step)
        else:
            runs.append((pa, step))
        cur += step
        rem -= step
    return runs


def smmu_read_iova(read_phys, ctx, iova, length, table_cache=None):
    """Read an entire Display-IOVA surface into contiguous bytes via SMMU page-table walk."""
    runs = smmu_translate_range(read_phys, ctx, iova, length, table_cache)
    chunks = []
    for pa, rlen in runs:
        data = read_phys(pa, rlen)
        if len(data) != rlen:
            raise RuntimeError('short physical read at %#x+%d (got %d)' % (pa, rlen, len(data)))
        chunks.append(data)
    return b''.join(chunks)


def smmu_runs_cmd(runs):
    """Emit a single shell command using /var/local/bin/pmem-dump to read every physical run in order."""
    return '; '.join('/var/local/bin/pmem-dump %#x %d' % (pa, rlen) for pa, rlen in runs)


def pmem_file_reader(path='/dev/pmem'):
    fd = os.open(path, os.O_RDONLY)

    def _read(pa, length):
        return os.pread(fd, length, pa)

    return _read


def ssh_pmem_reader(host, ssh_opts=()):
    def _read(pa, length):
        cmd = ['ssh', '-o', 'ConnectTimeout=10', '-o', 'BatchMode=yes', *ssh_opts,
               f'root@{host}', f'/var/local/bin/pmem-dump {hex(pa)} {length}']
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
        if proc.returncode != 0 or len(proc.stdout) != length:
            raise RuntimeError('pmem-dump %#x+%d via %s failed (rc=%d, got %d B: %s)' % (
                pa, length, host, proc.returncode, len(proc.stdout), proc.stderr.decode(errors='replace').strip()))
        return proc.stdout

    return _read


def layers(r):
    """the staged pipes, lowest stage first: dicts with the fetch and the placement"""
    out = []
    scan_pipes = PIPES + [('dma2_rec1', 0x29000)]
    for ci, c in enumerate(CTL):
        for lm in range(2):
            lay, ext = r.get(c + 4 * lm, 0), r.get(c + 0x40 + 4 * lm, 0)
            ext2 = r.get(c + 0x70 + 4 * lm, 0)
            for name, base in scan_pipes:
                if name in STAGE_BITS:
                    lb, eb = STAGE_BITS[name]
                    v = (lay >> lb & 7) | (ext >> eb & 1) << 3
                elif name == 'dma2':
                    v = ext2 & 0xf
                elif name == 'dma2_rec1':
                    v = (ext2 >> 16) & 0xf
                else:
                    v = 0
                if not v:
                    continue
                prev = next((o for o in out if o['pipe'] == name), None)
                if prev is not None:	# source split: one pipe staged on both mixers; record all LMs it feeds
                    if lm not in prev['lms']:
                        prev['lms'].append(lm)
                    continue
                L = {'pipe': name, 'ctl': ci, 'lm': lm, 'lms': [lm], 'stage': v - 1, 'base': base}
                if name == 'dma2_rec1':
                    sw, sh = wh(need(r, base + 0x16c))
                    sx, sy = wh(need(r, base + 0x168))
                    dw, dh = wh(need(r, base + 0x160))
                    dx, dy = wh(need(r, base + 0x164))
                    fmt, unp, op = need(r, base + 0x174), need(r, base + 0x178), need(r, base + 0x17c)
                    addr, stride = need(r, base + 0x18), (need(r, base + 0x24) >> 16) & 0xffff
                    uv_addr, uv_stride = 0, 0
                else:
                    sw, sh = wh(need(r, base + 0x00))
                    sx, sy = wh(need(r, base + 0x08))
                    dw, dh = wh(need(r, base + 0x0c))
                    dx, dy = wh(need(r, base + 0x10))
                    fmt, unp, op = need(r, base + 0x30), need(r, base + 0x34), need(r, base + 0x38)
                    ystride0 = need(r, base + 0x24)
                    addr, stride = need(r, base + 0x14), ystride0 & 0xffff
                    uv_addr, uv_stride = r.get(base + 0x18, 0), (ystride0 >> 16) & 0xffff
                fetch = fmt >> 30
                fetch_planes = (fmt >> 19) & 3
                chroma_samp = (fmt >> 23) & 3
                dx_10bit = (fmt >> 14) & 1
                is_nv12 = (fetch == 0 and fetch_planes == 2 and chroma_samp == 3 and dx_10bit == 0)
                L.update(src=(sx, sy, sw, sh), dst=(dx, dy, dw, dh), addr=addr,
                         stride=stride, fmt=fmt, unpack=unp, op=op,
                         fetch=fetch, cpp=(fmt >> 9 & 3) + 1, alpha=bool(fmt >> 8 & 1),
                         flip=('h' if op >> 13 & 1 else '') + ('v' if op >> 14 & 1 else ''),
                         nv_fmt=None, uv_addr=0, uv_stride=0, uv_rows=0, uv_len=0,
                         addr_kind=None, uv_addr_kind=None, iova=False)
                if is_nv12:
                    nv_fmt = 'NV21' if (unp & 0xff) == 2 else 'NV12'
                    L['order'] = nv_fmt
                    L['nv_fmt'] = nv_fmt
                    L['uv_addr'] = uv_addr
                    L['uv_stride'] = uv_stride
                    L['uv_rows'] = (sy + sh + 1) // 2
                    L['uv_len'] = uv_stride * L['uv_rows']
                else:
                    order = ''.join(ELEM[unp >> (8 * i) & 3] for i in range(4))
                    if not L['alpha']:
                        order = order.replace('A', 'X')
                    L['order'] = order
                s = L['stage']
                lmb = LMS[lm]
                if s >= 1:
                    L['blend'] = (r.get(lmb + 0x20 + 0x18 * (s - 1), 0), r.get(lmb + 0x24 + 0x18 * (s - 1), 0))
                else:
                    L['blend'] = None	# base stage: replaces
                L['rows'] = sy + sh
                L['len'] = L['stride'] * L['rows']
                why = ''
                if L['fetch'] == 2:
                    why = 'UBWC-compressed: not readable raw (the kernel has no decompress/blit verb for it)'
                elif L['fetch'] != 0:
                    why = 'tiled fetch mode %d: not readable raw' % L['fetch']
                elif is_nv12:
                    yk = _addr_kind(L['addr'], L['len'])
                    uvk = _addr_kind(L['uv_addr'], L['uv_len'])
                    L['addr_kind'], L['uv_addr_kind'] = yk, uvk
                    L['iova'] = (yk == 'iova' or uvk == 'iova')
                    if not sw or not sh or not dw or not dh:
                        why = 'empty NV12 source or dest rect'
                    elif not yk or not uvk:
                        why = 'NV12 planes Y=%#x+%d UV=%#x+%d outside RAM/IOVA window' % (
                            L['addr'], L['len'], L['uv_addr'], L['uv_len'])
                    elif (sx + sw) > L['stride'] or ((sx + sw + 1) & ~1) > L['uv_stride']:
                        why = 'NV12 source rect wider than Y/UV stride'
                elif L['cpp'] != 4:
                    why = '%d-byte pixels: format %#x not decoded' % (L['cpp'], fmt)
                else:
                    ak = _addr_kind(L['addr'], L['len'])
                    L['addr_kind'] = ak
                    L['iova'] = (ak == 'iova')
                    if not ak or not sw or not dw:
                        why = 'address %#x + %d outside RAM/IOVA window: not read' % (L['addr'], L['len'])
                    elif (sx + sw) * 4 > L['stride']:
                        why = 'source rect wider than the stride'
                L['skip'] = why
                out.append(L)
    out.sort(key=lambda o: (o['stage'], o['pipe']))
    return out


def panel(r, ls):
    w = h = 0
    active_lms = sorted({lm for o in ls for lm in o.get('lms', [o['lm']])} | {0})
    for lm in active_lms:
        lw, lh = wh(r.get(LMS[lm] + 0x04, 0))
        w, h = w + lw, max(h, lh)
    if ls:
        max_x2 = max(o['dst'][0] + o['dst'][2] for o in ls)
        max_y2 = max(o['dst'][1] + o['dst'][3] for o in ls)
        # DSP-04 odd-width Source Split (563 + 563 = 1126 for a 1125-wide canvas): trim the 1-px padding column
        if max_x2 > 0 and (max_x2 > w or w - max_x2 == 1):
            w = max_x2
        if max_y2 > h:
            h = max_y2
    if not w or not h:
        w, h = 1080, 2340
    return w, h


def blend_desc(b):
    if b is None:
        return 'base'
    op, ca = b
    fa = {0: 'fgK', 1: 'bgK', 2: 'fgA', 3: 'bgA'}[op & 3] + ('~' if op & 4 else '')
    ba = {0: 'fgK', 1: 'bgK', 2: 'fgA', 3: 'bgA'}[op >> 8 & 3] + ('~' if op & 0x400 else '')
    k = 'opaque' if op == 0x400 and (ca >> 16 & 0xff) == 0xff else \
        'premultiplied over' if (op & 0x3bfb) == 0x200 and op & 0x400 and (ca >> 16 & 0xff) == 0xff else \
        'coverage over' if (op & 0x3bfb) == 0x202 and op & 0x400 else 'op %#x' % op
    return '%s (fg %s bg %s, const fg %02x bg %02x)' % (k, fa, ba, ca >> 16 & 0xff, ca & 0xff)


def line(o):
    s, d = o['src'], o['dst']
    lms = '+'.join(str(m) for m in o.get('lms', [o['lm']]))
    extra = ''
    if o.get('nv_fmt'):
        extra += ' uv %#x/%d' % (o['uv_addr'], o['uv_stride'])
    if o.get('iova'):
        extra += ' [IOVA]'
    t = '%s lm%s stage %d: %#x stride %d%s fmt %#x %s %s src %d,%d %dx%d -> dst %d,%d %dx%d%s | %s' % (
        o['pipe'], lms, o['stage'], o['addr'], o['stride'], extra, o['fmt'], o['order'],
        {0: 'linear', 1: 'tiled', 2: 'UBWC'}.get(o['fetch'], 'fetch%d' % o['fetch']),
        s[0], s[1], s[2], s[3], d[0], d[1], d[2], d[3], (' flip ' + o['flip']) if o['flip'] else '', blend_desc(o['blend']))
    if o['skip']:
        t += ' | NOT READ: ' + o['skip']
    return t


def _plane_reads(ls):
    """Collect unique surface plane reads: dict[(verb, addr)] = (len, pipe_tag, stride)."""
    reads = {}

    def _add(verb, addr, length, pipe_tag, stride):
        key = (verb, addr)
        if key not in reads or reads[key][0] < length:
            reads[key] = (length, pipe_tag, stride)

    for o in ls:
        if o['skip']:
            continue
        if o.get('nv_fmt'):
            y_verb = 'read' if o['addr_kind'] == 'ram' else 'read-iova'
            uv_verb = 'read' if o['uv_addr_kind'] == 'ram' else 'read-iova'
            _add(y_verb, o['addr'], o['len'], o['pipe'] + '_y', o['stride'])
            _add(uv_verb, o['uv_addr'], o['uv_len'], o['pipe'] + '_uv', o['uv_stride'])
        else:
            verb = 'read' if o['addr_kind'] == 'ram' else 'read-iova'
            _add(verb, o['addr'], o['len'], o['pipe'], o['stride'])
    return reads


def plan(r):
    ls = layers(r)
    if not ls:
        print('layers none (no pipe staged in CTL0/1)')
        return
    for o in ls:
        print('layer ' + line(o))
    reads = _plane_reads(ls)
    for (verb, a), (n, p, st) in sorted(reads.items(), key=lambda kv: (kv[0][0] != 'read', kv[1][1] != 'vig0')):
        print('%s %#x %d %s %d' % (verb, a, n, p, st))
    print('pipes ' + ' '.join(sorted({o['pipe'] for o in ls})))


def smmu_fetch_layers(r, out_dir, read_phys, smmu_pa=APPS_SMMU, cb_override=None):
    """Walk the active MDP SMMU context bank and materialize every Display-IOVA plane into out_dir/surf-0xADDR.bin."""
    ls = layers(r)
    reads = _plane_reads(ls)
    iova_items = [(a, n, p, st) for (verb, a), (n, p, st) in reads.items() if verb == 'read-iova']
    if not iova_items:
        return {}
    ctx = smmu_discover_mdp_cb(read_phys, smmu_pa=smmu_pa, cb_override=cb_override)
    cache = {}
    fetched = {}
    for a, n, p, _ in iova_items:
        data = smmu_read_iova(read_phys, ctx, a, n, table_cache=cache)
        out_path = os.path.join(out_dir, 'surf-%#x.bin' % a)
        with open(out_path, 'wb') as f:
            f.write(data)
        fetched[hex(a)] = out_path
    return fetched


def hatch(size, label):
    from PIL import Image, ImageDraw
    im = Image.new('RGBA', size, (40, 40, 40, 255))
    d = ImageDraw.Draw(im)
    for k in range(-size[1], size[0], 48):
        d.line([(k, 0), (k + size[1], size[1])], fill=(255, 0, 255, 255), width=6)
    d.rectangle([0, 0, size[0] - 1, size[1] - 1], outline=(255, 0, 255, 255), width=8)
    for y in range(40, size[1], 300):
        d.text((24, y), label, fill=(255, 255, 255, 255))
    return im


def nv12_to_rgba_image(y_data, uv_data, w, h, y_stride, uv_stride, sx=0, sy=0, nv21=False, bt709=None):
    """Convert semi-planar NV12/NV21 (limited-range BT.601/BT.709) to an RGBA PIL.Image."""
    from PIL import Image
    if bt709 is None:
        bt709 = (w >= 1280 or h >= 720)
    try:
        import numpy as np
        y_arr = np.frombuffer(y_data, dtype=np.uint8, count=(sy + h) * y_stride).reshape(sy + h, y_stride)
        y_crop = y_arr[sy:sy + h, sx:sx + w].astype(np.int32)
        uv_rows = (sy + h + 1) // 2
        uv_arr = np.frombuffer(uv_data, dtype=np.uint8, count=uv_rows * uv_stride).reshape(uv_rows, uv_stride)
        cy = np.arange(sy, sy + h) >> 1
        cx = (np.arange(sx, sx + w) >> 1) * 2
        if nv21:
            v_crop = uv_arr[np.ix_(cy, cx)].astype(np.int32)
            u_crop = uv_arr[np.ix_(cy, cx + 1)].astype(np.int32)
        else:
            u_crop = uv_arr[np.ix_(cy, cx)].astype(np.int32)
            v_crop = uv_arr[np.ix_(cy, cx + 1)].astype(np.int32)
        c = y_crop - 16
        d = u_crop - 128
        e = v_crop - 128
        if bt709:
            rr = np.clip((298 * c + 459 * e + 128) >> 8, 0, 255)
            gg = np.clip((298 * c - 55 * d - 136 * e + 128) >> 8, 0, 255)
            bb = np.clip((298 * c + 541 * d + 128) >> 8, 0, 255)
        else:
            rr = np.clip((298 * c + 409 * e + 128) >> 8, 0, 255)
            gg = np.clip((298 * c - 100 * d - 208 * e + 128) >> 8, 0, 255)
            bb = np.clip((298 * c + 516 * d + 128) >> 8, 0, 255)
        rgba = np.empty((h, w, 4), dtype=np.uint8)
        rgba[:, :, 0] = rr
        rgba[:, :, 1] = gg
        rgba[:, :, 2] = bb
        rgba[:, :, 3] = 255
        return Image.fromarray(rgba, 'RGBA')
    except ImportError:
        out = bytearray(w * h * 4)
        p = 0
        for row in range(sy, sy + h):
            y_off = row * y_stride
            uv_off = (row >> 1) * uv_stride
            for col in range(sx, sx + w):
                yv = y_data[y_off + col] - 16
                cidx = uv_off + (col & ~1)
                if nv21:
                    ev = uv_data[cidx] - 128
                    dv = uv_data[cidx + 1] - 128
                else:
                    dv = uv_data[cidx] - 128
                    ev = uv_data[cidx + 1] - 128
                if bt709:
                    r = (298 * yv + 459 * ev + 128) >> 8
                    g = (298 * yv - 55 * dv - 136 * ev + 128) >> 8
                    b = (298 * yv + 541 * dv + 128) >> 8
                else:
                    r = (298 * yv + 409 * ev + 128) >> 8
                    g = (298 * yv - 100 * dv - 208 * ev + 128) >> 8
                    b = (298 * yv + 516 * dv + 128) >> 8
                out[p] = 0 if r < 0 else (255 if r > 255 else r)
                out[p + 1] = 0 if g < 0 else (255 if g > 255 else g)
                out[p + 2] = 0 if b < 0 else (255 if b > 255 else b)
                out[p + 3] = 255
                p += 4
        return Image.frombytes('RGBA', (w, h), bytes(out))


def nv12_to_bgra(y_data, uv_data, w, h, y_stride, uv_stride, sx=0, sy=0, nv21=False, bt709=None):
    """Convert semi-planar NV12/NV21 into raw BGRA bytes (4*w*h)."""
    from PIL import Image
    im = nv12_to_rgba_image(y_data, uv_data, w, h, y_stride, uv_stride, sx=sx, sy=sy, nv21=nv21, bt709=bt709)
    r, g, b, a = im.split()
    return Image.merge('RGBA', (b, g, r, a)).tobytes()


def surface(o, data, uv_data=None):
    from PIL import Image
    sx, sy, sw, sh = o['src']
    if o.get('nv_fmt'):
        im = nv12_to_rgba_image(
            data, uv_data, sw, sh, o['stride'], o['uv_stride'],
            sx=sx, sy=sy, nv21=(o['nv_fmt'] == 'NV21'),
        )
    else:
        rows = len(data) // o['stride']
        im = Image.frombuffer('RGBA', (o['stride'] // 4, rows), data[:rows * o['stride']], 'raw', 'RGBA', o['stride'], 1)
        b = dict(zip(o['order'], im.split()))
        a = b.get('A') or Image.new('L', im.size, 255)
        im = Image.merge('RGBA', (b['R'], b['G'], b['B'], a))
        im = im.crop((sx, sy, sx + sw, sy + sh))
    if 'h' in o['flip']:
        im = im.transpose(Image.FLIP_LEFT_RIGHT)
    if 'v' in o['flip']:
        im = im.transpose(Image.FLIP_TOP_BOTTOM)
    dw, dh = o['dst'][2:]
    if (dw, dh) != (sw, sh):
        im = im.resize((dw, dh), Image.NEAREST)
    return im


def blend_onto(canvas, fg, o):
    """the mixer's stage: out = fg * wf + bg * wb (colour as stored: CA's surfaces are premultiplied, the mixer
    does not multiply the colour by alpha itself; the op says which alpha weighs what)"""
    from PIL import Image, ImageChops
    x, y = o['dst'][:2]
    box = (x, y, x + fg.width, y + fg.height)
    if o['blend'] is None:
        canvas.paste(fg.convert('RGB'), box)
        return
    op, ca = o['blend']
    bg = canvas.crop(box)
    fga, bga = fg.split()[3], Image.new('L', fg.size, 255)	# the mixer's bg is opaque (border colour below)

    def sel(s, inv):
        a = {0: Image.new('L', fg.size, ca >> 16 & 0xff), 1: Image.new('L', fg.size, ca & 0xff), 2: fga, 3: bga}[s]
        return ImageChops.invert(a) if inv else a
    wf, wb = sel(op & 3, op & 4), sel(op >> 8 & 3, op & 0x400)
    m = lambda im, w: ImageChops.multiply(im, Image.merge('RGB', (w, w, w)))
    canvas.paste(ImageChops.add(m(fg.convert('RGB'), wf), m(bg, wb)), box)


def compose(r, d, outp):
    from PIL import Image
    ls = layers(r)
    w, h = panel(r, ls)
    canvas = Image.new('RGB', (w, h), (0, 0, 0))
    for o in ls:
        f = os.path.join(d, 'surf-%#x.bin' % o['addr'])
        f_uv = os.path.join(d, 'surf-%#x.bin' % o['uv_addr']) if o.get('nv_fmt') else None
        if not o['skip'] and not (os.path.exists(f) and os.path.getsize(f) >= o['len']):
            o['skip'] = 'IOVA surface not fetched' if o.get('iova') else 'surface read failed'
        if not o['skip'] and f_uv is not None and not (os.path.exists(f_uv) and os.path.getsize(f_uv) >= o['uv_len']):
            o['skip'] = 'NV12 UV plane read failed'
        if o['skip']:
            fg = hatch(o['dst'][2:], '%s %s' % (o['pipe'], o['skip'][:60]))
            o2 = dict(o, blend=None)
            blend_onto(canvas, fg, o2)
        else:
            uv_bytes = open(f_uv, 'rb').read() if f_uv is not None else None
            blend_onto(canvas, surface(o, open(f, 'rb').read(), uv_data=uv_bytes), o)
    b, g, rr = canvas.split()[2], canvas.split()[1], canvas.split()[0]
    open(outp, 'wb').write(Image.merge('RGBA', (b, g, rr, Image.new('L', (w, h), 255))).tobytes())
    print('frame %dx%d:%d' % (w, h, 4 * w))
    for o in ls:
        print('layer ' + line(o))


def _parse_smmu_opts(args):
    pmem_path = '/dev/pmem'
    ssh_host = None
    smmu_pa = APPS_SMMU
    cb_override = None
    i = 0
    while i < len(args):
        if args[i] == '--pmem' and i + 1 < len(args):
            pmem_path = args[i + 1]; i += 2
        elif args[i] == '--ssh' and i + 1 < len(args):
            ssh_host = args[i + 1]; i += 2
        elif args[i] == '--smmu-pa' and i + 1 < len(args):
            smmu_pa = int(args[i + 1], 0); i += 2
        elif args[i] == '--cb' and i + 1 < len(args):
            cb_override = int(args[i + 1], 0); i += 2
        else:
            sys.exit('mdp-layers: unknown option %s' % args[i])
    reader = ssh_pmem_reader(ssh_host) if ssh_host else pmem_file_reader(pmem_path)
    return reader, smmu_pa, cb_override


def main():
    a = sys.argv[1:]
    if a[:1] == ['regs-cmd']:
        print(regs_cmd())
    elif a[:1] == ['regs-cmd-dump']:
        print(regs_cmd_dump())
    elif a[:1] == ['regs-parse-bin'] and len(a) == 4:
        regs_parse_bin(a[1], a[2], a[3])
    elif a[:1] == ['plan'] and len(a) == 2:
        plan(load(a[1]))
    elif a[:1] == ['smmu-walk'] and len(a) >= 2:
        r = load(a[1])
        reader, smmu_pa, cb_override = _parse_smmu_opts(a[2:])
        ls = layers(r)
        reads = _plane_reads(ls)
        ctx = smmu_discover_mdp_cb(reader, smmu_pa=smmu_pa, cb_override=cb_override)
        print('smmu cb=%d enabled=%d granule=%d t0sz=%d ttbr0=%#x' % (
            ctx['cb'], int(ctx['enabled']), ctx['granule'], ctx['t0sz'], ctx['ttbr0_pa']))
        cache = {}
        for (verb, addr), (n, p, st) in reads.items():
            if verb != 'read-iova':
                continue
            runs = smmu_translate_range(reader, ctx, addr, n, table_cache=cache)
            print('iova %#x %d %s %d -> %d runs' % (addr, n, p, st, len(runs)))
            for pa, rlen in runs:
                print('read-pa %#x %#x %d' % (addr, pa, rlen))
            print('cmd %#x %s' % (addr, smmu_runs_cmd(runs)))
    elif a[:1] == ['smmu-fetch'] and len(a) >= 3:
        r = load(a[1])
        out_dir = a[2]
        reader, smmu_pa, cb_override = _parse_smmu_opts(a[3:])
        fetched = smmu_fetch_layers(r, out_dir, reader, smmu_pa=smmu_pa, cb_override=cb_override)
        for k, v in fetched.items():
            print('fetched %s -> %s' % (k, v))
    elif a[:1] == ['compose'] and len(a) == 4:
        compose(load(a[1]), a[2], a[3])
    else:
        print(__doc__)
        sys.exit(2)


if __name__ == '__main__':
    main()
