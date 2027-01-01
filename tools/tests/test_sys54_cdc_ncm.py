#!/usr/bin/env python3
"""Host ASan/UBSan unit tests for SYS-54 Step 3: CDC-NCM 1.0 in QcomUSB.kext.

Compiles and executes xnu/src/bsd/dev/nami/qcom/nami_usb_ncm.h directly on the host to verify:
  - USB CDC-NCM 1.0 HS & SS device/configuration descriptors (IAD, NCM functional 0x1a, alt0/alt1)
  - GET_NTB_PARAMETERS 28-byte response & CONNECTION_SPEED_CHANGE notification
  - CDC-NCM class control request state machine (IN + OUT data stages + invalid stalls)
  - NTB-16 pack/unpack round-trips, alignment, ZLP/short-packet avoidance across all frame sizes 60..1514,
    multi-datagram batching, chained NDP16s, empty/ZLP NTBs, and malformed/truncated NTB rejection.
"""
from __future__ import annotations

import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
QCOM = ROOT / "xnu/src/bsd/dev/nami/qcom"
USB_C = QCOM / "nami_usb.c"

HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nami_usb_ncm.h"

struct rx_collect {
	uint8_t *buf;
	size_t   cap;
	size_t   used;
	unsigned count;
};

static void
rx_cb(void *ctx, const uint8_t *dgram, uint32_t len)
{
	struct rx_collect *c = (struct rx_collect *)ctx;
	if (c->used + 4u + len <= c->cap) {
		nami_ncm_put32(c->buf + c->used, len);
		memcpy(c->buf + c->used + 4u, dgram, len);
		c->used += 4u + len;
	}
	c->count++;
}

static int
cmd_dump_descs(void)
{
	uint8_t hdr[20];
	nami_ncm_put32(hdr + 0, (uint32_t)sizeof(nami_ncm_dev_desc));
	nami_ncm_put32(hdr + 4, (uint32_t)sizeof(nami_ncm_dev_desc_ss));
	nami_ncm_put32(hdr + 8, (uint32_t)sizeof(nami_ncm_cfg_desc));
	nami_ncm_put32(hdr + 12, (uint32_t)sizeof(nami_ncm_cfg_desc_ss));
	nami_ncm_put32(hdr + 16, 16u);
	uint8_t spd[16];
	nami_ncm_fill_speed_notify(spd, 480000000u, 480000000u);
	fwrite(hdr, 1, sizeof(hdr), stdout);
	fwrite(nami_ncm_dev_desc, 1, sizeof(nami_ncm_dev_desc), stdout);
	fwrite(nami_ncm_dev_desc_ss, 1, sizeof(nami_ncm_dev_desc_ss), stdout);
	fwrite(nami_ncm_cfg_desc, 1, sizeof(nami_ncm_cfg_desc), stdout);
	fwrite(nami_ncm_cfg_desc_ss, 1, sizeof(nami_ncm_cfg_desc_ss), stdout);
	fwrite(spd, 1, sizeof(spd), stdout);
	return 0;
}

static int
cmd_ntb_params(uint32_t in_max, uint32_t out_max)
{
	uint8_t out[NAMI_NCM_NTB_PARAMS_LEN];
	nami_ncm_fill_ntb_params(out, in_max, out_max);
	fwrite(out, 1, sizeof(out), stdout);
	return 0;
}

static int
cmd_ctrl_selftest(void)
{
	static const uint8_t def_mac[6] = { 0x02, 0x00, 0x5e, 0x77, 0xee, 0x01 };
	static const uint8_t new_mac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	struct nami_ncm_ctrl_state st;
	uint8_t out[64];
	uint32_t out_len = 0;
	uint8_t pending = 0;

	nami_ncm_ctrl_init(&st, 16384u, def_mac);

	/* GET_NTB_PARAMETERS */
	if (!nami_ncm_ctrl_setup(&st, 0xa1, NAMI_NCM_REQ_GET_NTB_PARAMETERS, 0, 0, 28, out, &out_len, &pending)) return 1;
	if (out_len != 28 || pending != 0 || nami_ncm_le32(out + 4) != 16384u || nami_ncm_le32(out + 16) != 16384u) return 2;

	/* Wrong wIndex rejected */
	if (nami_ncm_ctrl_setup(&st, 0xa1, NAMI_NCM_REQ_GET_NTB_PARAMETERS, 0, 1, 28, out, &out_len, &pending)) return 3;

	/* GET_NET_ADDRESS -> default MAC */
	if (!nami_ncm_ctrl_setup(&st, 0xa1, NAMI_NCM_REQ_GET_NET_ADDRESS, 0, 0, 6, out, &out_len, &pending)) return 4;
	if (out_len != 6 || memcmp(out, def_mac, 6) != 0) return 5;

	/* SET_NET_ADDRESS -> updated MAC */
	if (!nami_ncm_ctrl_setup(&st, 0x21, NAMI_NCM_REQ_SET_NET_ADDRESS, 0, 0, 6, out, &out_len, &pending)) return 6;
	if (pending != NAMI_NCM_REQ_SET_NET_ADDRESS) return 7;
	if (!nami_ncm_ctrl_out_complete(&st, pending, new_mac, 6)) return 8;
	if (!nami_ncm_ctrl_setup(&st, 0xa1, NAMI_NCM_REQ_GET_NET_ADDRESS, 0, 0, 6, out, &out_len, &pending)) return 9;
	if (memcmp(out, new_mac, 6) != 0) return 10;

	/* SET_NTB_FORMAT: 0 ok, 1 (NTB-32) stalled */
	if (!nami_ncm_ctrl_setup(&st, 0x21, NAMI_NCM_REQ_SET_NTB_FORMAT, 0, 0, 0, out, &out_len, &pending)) return 11;
	if (nami_ncm_ctrl_setup(&st, 0x21, NAMI_NCM_REQ_SET_NTB_FORMAT, 1, 0, 0, out, &out_len, &pending)) return 12;
	if (!nami_ncm_ctrl_setup(&st, 0xa1, NAMI_NCM_REQ_GET_NTB_FORMAT, 0, 0, 2, out, &out_len, &pending)) return 13;
	if (out_len != 2 || nami_ncm_le16(out) != 0) return 14;

	/* SET_NTB_INPUT_SIZE: <2048 stalled, 4096 accepted, >cap clamped */
	uint8_t sz_buf[4];
	if (!nami_ncm_ctrl_setup(&st, 0x21, NAMI_NCM_REQ_SET_NTB_INPUT_SIZE, 0, 0, 4, out, &out_len, &pending)) return 15;
	nami_ncm_put32(sz_buf, 1024u);
	if (nami_ncm_ctrl_out_complete(&st, pending, sz_buf, 4)) return 16;
	nami_ncm_put32(sz_buf, 4096u);
	if (!nami_ncm_ctrl_out_complete(&st, pending, sz_buf, 4)) return 17;
	if (!nami_ncm_ctrl_setup(&st, 0xa1, NAMI_NCM_REQ_GET_NTB_INPUT_SIZE, 0, 0, 4, out, &out_len, &pending)) return 18;
	if (nami_ncm_le32(out) != 4096u) return 19;
	nami_ncm_put32(sz_buf, 32768u);
	if (!nami_ncm_ctrl_out_complete(&st, NAMI_NCM_REQ_SET_NTB_INPUT_SIZE, sz_buf, 4)) return 20;
	if (st.ntb_in_max != 16384u) return 21;

	/* SET_MAX_DATAGRAM_SIZE: 60..1514 ok, outside stalled */
	if (!nami_ncm_ctrl_setup(&st, 0x21, NAMI_NCM_REQ_SET_MAX_DGRAM_SIZE, 0, 0, 2, out, &out_len, &pending)) return 22;
	nami_ncm_put16(sz_buf, 59u);
	if (nami_ncm_ctrl_out_complete(&st, pending, sz_buf, 2)) return 23;
	nami_ncm_put16(sz_buf, 1515u);
	if (nami_ncm_ctrl_out_complete(&st, pending, sz_buf, 2)) return 24;
	nami_ncm_put16(sz_buf, 1500u);
	if (!nami_ncm_ctrl_out_complete(&st, pending, sz_buf, 2)) return 25;
	if (!nami_ncm_ctrl_setup(&st, 0xa1, NAMI_NCM_REQ_GET_MAX_DGRAM_SIZE, 0, 0, 2, out, &out_len, &pending)) return 26;
	if (nami_ncm_le16(out) != 1500u) return 27;

	/* CRC mode: 0 ok, 1 stalled; packet filter ok */
	if (!nami_ncm_ctrl_setup(&st, 0xa1, NAMI_NCM_REQ_GET_CRC_MODE, 0, 0, 2, out, &out_len, &pending)) return 28;
	if (nami_ncm_le16(out) != 0) return 29;
	if (!nami_ncm_ctrl_setup(&st, 0x21, NAMI_NCM_REQ_SET_CRC_MODE, 0, 0, 0, out, &out_len, &pending)) return 30;
	if (nami_ncm_ctrl_setup(&st, 0x21, NAMI_NCM_REQ_SET_CRC_MODE, 1, 0, 0, out, &out_len, &pending)) return 31;
	if (!nami_ncm_ctrl_setup(&st, 0x21, NAMI_CDC_REQ_SET_ETH_PKT_FILTER, 0x000cu, 0, 0, out, &out_len, &pending)) return 32;

	/* Reset params restores ntb_in_max/max_dgram but preserves host_mac */
	nami_ncm_ctrl_reset_params(&st);
	if (st.ntb_in_max != 16384u || st.max_dgram != 1514u || memcmp(st.host_mac, new_mac, 6) != 0) return 33;

	printf("OK\n");
	return 0;
}

static int
cmd_sweep_zlp(void)
{
	/* Verify every single Ethernet frame size 60..1514 avoids FS/HS/SS ZLP and round-trips cleanly. */
	uint8_t ntb[2048];
	uint8_t frame[1514];
	uint8_t rxbuf[4096];
	for (uint32_t i = 0; i < sizeof(frame); i++) {
		frame[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
	}
	for (uint32_t flen = NAMI_NCM_MIN_DATAGRAM; flen <= NAMI_NCM_MAX_DATAGRAM; flen++) {
		uint16_t seq = (uint16_t)(flen & 0xffffu);
		uint32_t nlen = nami_ncm_pack_one(ntb, sizeof(ntb), seq, frame, flen);
		if (nlen == 0 || nlen > sizeof(ntb)) return 1;
		if ((nlen % 64u) == 0u || (nlen % 512u) == 0u || (nlen % 1024u) == 0u) return 2;
		if (nami_ncm_le16(ntb + 6) != seq || nami_ncm_le16(ntb + 8) != nlen) return 3;

		/* Exact-sized heap copy so ASan catches any out-of-bounds read. */
		uint8_t *exact = malloc(nlen);
		memcpy(exact, ntb, nlen);
		struct rx_collect c = { .buf = rxbuf, .cap = sizeof(rxbuf), .used = 0, .count = 0 };
		int rc = nami_ncm_unpack(exact, nlen, rx_cb, &c);
		free(exact);
		if (rc != 1 || c.count != 1) return 4;
		if (nami_ncm_le32(rxbuf) != flen || memcmp(rxbuf + 4, frame, flen) != 0) return 5;

		/* Also verify in-place pack (nl_send_polled pattern: frame already at ntb + 12). */
		memcpy(ntb + NAMI_NCM_NTH16_LEN, frame, flen);
		uint32_t inpl = nami_ncm_pack_one(ntb, sizeof(ntb), seq, ntb + NAMI_NCM_NTH16_LEN, flen);
		if (inpl != nlen) return 6;
		c.used = 0; c.count = 0;
		if (nami_ncm_unpack(ntb, inpl, rx_cb, &c) != 1 || nami_ncm_le32(rxbuf) != flen ||
		    memcmp(rxbuf + 4, frame, flen) != 0) return 7;
	}
	printf("SWEEP_OK\n");
	return 0;
}

static int
cmd_pack(uint32_t cap, uint16_t seq)
{
	/* stdin: sequence of <u32 len><bytes> frames -> stdout: packed NTB */
	uint8_t *ntb = calloc(1, cap);
	struct nami_ncm_tx_builder b;
	nami_ncm_tx_begin(&b, ntb, cap, seq);
	uint8_t lenb[4];
	while (fread(lenb, 1, 4, stdin) == 4) {
		uint32_t flen = nami_ncm_le32(lenb);
		uint8_t *fr = malloc(flen ? flen : 1);
		if (flen > 0 && fread(fr, 1, flen, stdin) != flen) {
			free(fr); free(ntb); return 2;
		}
		if (!nami_ncm_tx_add(&b, fr, flen)) {
			free(fr);
			break;
		}
		free(fr);
	}
	uint32_t total = nami_ncm_tx_finish(&b);
	if (total > 0) {
		fwrite(ntb, 1, total, stdout);
	}
	free(ntb);
	return 0;
}

static int
cmd_unpack(void)
{
	/* stdin: raw NTB bytes -> stdout: <i32 rc> followed by <u32 len><bytes> per datagram */
	size_t cap = 65536, len = 0;
	uint8_t *tmp = malloc(cap);
	size_t n;
	while ((n = fread(tmp + len, 1, cap - len, stdin)) > 0) {
		len += n;
		if (len == cap) break;
	}
	/* Copy to exact-sized buffer so ASan detects any OOB read past len. */
	uint8_t *exact = malloc(len ? len : 1);
	if (len > 0) memcpy(exact, tmp, len);
	free(tmp);

	uint8_t *rxbuf = malloc(65536);
	struct rx_collect c = { .buf = rxbuf, .cap = 65536, .used = 0, .count = 0 };
	int rc = nami_ncm_unpack(exact, (uint32_t)len, rx_cb, &c);
	free(exact);

	uint8_t rcb[4];
	nami_ncm_put32(rcb, (uint32_t)rc);
	fwrite(rcb, 1, 4, stdout);
	if (rc >= 0 && c.used > 0) {
		fwrite(rxbuf, 1, c.used, stdout);
	}
	free(rxbuf);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc < 2) return 99;
	if (strcmp(argv[1], "descs") == 0) return cmd_dump_descs();
	if (strcmp(argv[1], "params") == 0 && argc >= 4)
		return cmd_ntb_params((uint32_t)strtoul(argv[2], NULL, 0), (uint32_t)strtoul(argv[3], NULL, 0));
	if (strcmp(argv[1], "ctrl") == 0) return cmd_ctrl_selftest();
	if (strcmp(argv[1], "sweep") == 0) return cmd_sweep_zlp();
	if (strcmp(argv[1], "pack") == 0 && argc >= 4)
		return cmd_pack((uint32_t)strtoul(argv[2], NULL, 0), (uint16_t)strtoul(argv[3], NULL, 0));
	if (strcmp(argv[1], "unpack") == 0) return cmd_unpack();
	return 99;
}
"""


def _parse_usb_descriptors(blob: bytes) -> list[bytes]:
    descs = []
    i = 0
    while i < len(blob):
        blen = blob[i]
        assert blen >= 2, f"invalid bLength {blen} at offset {i}"
        assert i + blen <= len(blob), f"descriptor overruns buffer at offset {i}"
        descs.append(blob[i : i + blen])
        i += blen
    return descs


def _build_raw_ntb(
    *,
    sig: bytes = b"NCMH",
    hdr_len: int = 12,
    seq: int = 1,
    blk_len: int | None = None,
    ndp_off: int = 12,
    body: bytes = b"",
) -> bytes:
    total = 12 + len(body) if blk_len is None else blk_len
    return sig + struct.pack("<HHHH", hdr_len, seq, total, ndp_off) + body


class CdcNcmTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if not cc:
            raise unittest.SkipTest("no C compiler available")
        cls.tmpdir = tempfile.TemporaryDirectory(prefix="nami-ncm-")
        src = Path(cls.tmpdir.name) / "ncm_test.c"
        cls.exe = str(Path(cls.tmpdir.name) / "ncm_test")
        src.write_text(HARNESS)
        base = [cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", f"-I{QCOM}", str(src), "-o", cls.exe]
        asan = subprocess.run([*base, "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover"], capture_output=True)
        if asan.returncode != 0:
            subprocess.run(base, check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmpdir.cleanup()

    def run_c(self, *args: str, data: bytes = b"") -> subprocess.CompletedProcess:
        r = subprocess.run([self.exe, *args], input=data, capture_output=True)
        self.assertEqual(r.stderr, b"", f"ASan/UBSan or stderr output: {r.stderr.decode(errors='replace')}")
        return r

    def pack_ntb(self, frames: list[bytes], cap: int = 16384, seq: int = 7) -> bytes:
        inp = b"".join(struct.pack("<I", len(f)) + f for f in frames)
        r = self.run_c("pack", str(cap), str(seq), data=inp)
        self.assertEqual(r.returncode, 0)
        return r.stdout

    def unpack_ntb(self, raw: bytes) -> tuple[int, list[bytes]]:
        r = self.run_c("unpack", data=raw)
        self.assertEqual(r.returncode, 0)
        out = r.stdout
        self.assertGreaterEqual(len(out), 4)
        (rc,) = struct.unpack("<i", out[:4])
        frames = []
        pos = 4
        while pos + 4 <= len(out):
            (flen,) = struct.unpack("<I", out[pos : pos + 4])
            pos += 4
            frames.append(out[pos : pos + flen])
            pos += flen
        return rc, frames

    def test_descriptors_hs_and_ss(self):
        r = self.run_c("descs")
        self.assertEqual(r.returncode, 0)
        raw = r.stdout
        lens = struct.unpack("<5I", raw[:20])
        self.assertEqual(lens, (18, 18, 94, 112, 16))
        pos = 20
        dev_hs = raw[pos : pos + 18]; pos += 18
        dev_ss = raw[pos : pos + 18]; pos += 18
        cfg_hs = raw[pos : pos + 94]; pos += 94
        cfg_ss = raw[pos : pos + 112]; pos += 112
        spd = raw[pos : pos + 16]

        # Device descriptors: IAD class 0xEF/0x02/0x01, VID 0x1209, PID 0x0001, rev 0x0200
        for dd, bcd_usb, mps0 in ((dev_hs, 0x0210, 64), (dev_ss, 0x0300, 9)):
            blen, dtype, usb, cls, sub, proto, mps, vid, pid, rev = struct.unpack("<BBHBBBBHHH", dd[:14])
            self.assertEqual((blen, dtype, usb, cls, sub, proto, mps), (18, 1, bcd_usb, 0xEF, 0x02, 0x01, mps0))
            self.assertEqual((vid, pid, rev), (0x1209, 0x0001, 0x0200))

        # HS & SS config descriptors walk cleanly and match wTotalLength
        for cfg, expected_len, bulk_mps, expect_ss_comp in ((cfg_hs, 94, 512, False), (cfg_ss, 112, 1024, True)):
            self.assertEqual(len(cfg), expected_len)
            self.assertEqual(struct.unpack("<H", cfg[2:4])[0], expected_len)
            descs = _parse_usb_descriptors(cfg)
            self.assertEqual(sum(len(d) for d in descs), expected_len)

            # IAD binding interfaces 0..1 with CDC-NCM (02/0d/00)
            iads = [d for d in descs if d[1] == 0x0B]
            self.assertEqual(len(iads), 1)
            self.assertEqual(list(iads[0]), [8, 0x0B, 0, 2, 0x02, 0x0D, 0x00, 0])

            # Interfaces: comm 0 (02/0d/00, 1 ep), data 1 alt 0 (0a/00/01, 0 eps), data 1 alt 1 (0a/00/01, 2 eps)
            ifaces = [d for d in descs if d[1] == 0x04]
            self.assertEqual(len(ifaces), 3)
            self.assertEqual((ifaces[0][2], ifaces[0][3], ifaces[0][4], ifaces[0][5], ifaces[0][6], ifaces[0][7]),
                             (0, 0, 1, 0x02, 0x0D, 0x00))
            self.assertEqual((ifaces[1][2], ifaces[1][3], ifaces[1][4], ifaces[1][5], ifaces[1][6], ifaces[1][7]),
                             (1, 0, 0, 0x0A, 0x00, 0x01))
            self.assertEqual((ifaces[2][2], ifaces[2][3], ifaces[2][4], ifaces[2][5], ifaces[2][6], ifaces[2][7]),
                             (1, 1, 2, 0x0A, 0x00, 0x01))

            # CDC functional descriptors: Header(0x00), Union(0x06), Ethernet(0x0f), NCM(0x1a)
            cs_if = {d[2]: d for d in descs if d[1] == 0x24}
            self.assertEqual(set(cs_if.keys()), {0x00, 0x06, 0x0F, 0x1A})
            self.assertEqual(list(cs_if[0x06]), [5, 0x24, 0x06, 0, 1])
            self.assertEqual(struct.unpack("<H", cs_if[0x0F][8:10])[0], 1514)
            self.assertEqual(list(cs_if[0x1A]), [6, 0x24, 0x1A, 0x00, 0x01, 0x0B])

            # Endpoints & SS companions
            eps = [d for d in descs if d[1] == 0x05]
            self.assertEqual([(e[2], e[3], struct.unpack("<H", e[4:6])[0]) for e in eps],
                             [(0x82, 3, 16), (0x81, 2, bulk_mps), (0x01, 2, bulk_mps)])
            ss_comps = [d for d in descs if d[1] == 0x30]
            self.assertEqual(len(ss_comps), 3 if expect_ss_comp else 0)

        # CONNECTION_SPEED_CHANGE notification (16 bytes)
        self.assertEqual(spd[:8], bytes([0xA1, 0x2A, 0, 0, 0, 0, 8, 0]))
        self.assertEqual(struct.unpack("<II", spd[8:16]), (480_000_000, 480_000_000))

    def test_get_ntb_parameters_bytes(self):
        for cap in (16384, 2048):
            r = self.run_c("params", str(cap), str(cap))
            self.assertEqual(r.returncode, 0)
            p = r.stdout
            self.assertEqual(len(p), 28)
            fields = struct.unpack("<HHIHHHHIHHHH", p)
            self.assertEqual(fields, (28, 1, cap, 4, 0, 4, 0, cap, 4, 0, 4, 32))

    def test_class_control_requests(self):
        r = self.run_c("ctrl")
        self.assertEqual(r.returncode, 0, f"ctrl selftest failed with code {r.returncode}")
        self.assertEqual(r.stdout.strip(), b"OK")

    def test_zlp_avoidance_and_roundtrip_all_frame_sizes(self):
        r = self.run_c("sweep")
        self.assertEqual(r.returncode, 0, f"sweep failed with code {r.returncode}")
        self.assertEqual(r.stdout.strip(), b"SWEEP_OK")

    def test_multi_datagram_batch_roundtrip_and_alignment(self):
        frames = [
            bytes([0xFF] * 6 + [0x02, 0, 0x5E, 0x77, 0xEE, 0x02, 0x08, 0x06]) + bytes(46),  # 60B ARP
            bytes([(i * 11 + 3) & 0xFF for i in range(61)]),      # unaligned 61B
            bytes([(i * 17 + 5) & 0xFF for i in range(512)]),     # exact 512B
            bytes([(i * 23 + 7) & 0xFF for i in range(1024)]),    # exact 1024B
            bytes([(i * 29 + 9) & 0xFF for i in range(1514)]),    # max MTU 1514B
            bytes([(i * 31 + 1) & 0xFF for i in range(1513)]),    # 1513B
        ]
        ntb = self.pack_ntb(frames, cap=16384, seq=0x1234)
        self.assertLessEqual(len(ntb), 16384)
        self.assertNotEqual(len(ntb) % 64, 0)
        self.assertNotEqual(len(ntb) % 512, 0)
        self.assertEqual(ntb[:4], b"NCMH")
        hdr_len, seq, blk_len, ndp_off = struct.unpack("<HHHH", ntb[4:12])
        self.assertEqual((hdr_len, seq, blk_len), (12, 0x1234, len(ntb)))
        self.assertEqual(ndp_off % 4, 0)
        self.assertEqual(ntb[ndp_off : ndp_off + 4], b"NCM0")
        ndp_len, next_ndp = struct.unpack("<HH", ntb[ndp_off + 4 : ndp_off + 8])
        self.assertEqual((ndp_len, next_ndp), (8 + 4 * (len(frames) + 1), 0))

        # Check every datagram offset is 4-byte aligned and terminator is (0, 0)
        for i in range(len(frames)):
            doff, dlen = struct.unpack("<HH", ntb[ndp_off + 8 + 4 * i : ndp_off + 12 + 4 * i])
            self.assertEqual(doff % 4, 0)
            self.assertEqual(dlen, len(frames[i]))
        self.assertEqual(ntb[ndp_off + ndp_len - 4 : ndp_off + ndp_len], b"\x00\x00\x00\x00")

        rc, got = self.unpack_ntb(ntb)
        self.assertEqual(rc, len(frames))
        self.assertEqual(got, frames)

    def test_capacity_overflow_stops_cleanly(self):
        # 2048B NTB holds one 1514B frame, stops cleanly before the second.
        f1 = bytes([0xAA] * 1514)
        f2 = bytes([0xBB] * 1514)
        ntb = self.pack_ntb([f1, f2], cap=2048, seq=9)
        self.assertLessEqual(len(ntb), 2048)
        rc, got = self.unpack_ntb(ntb)
        self.assertEqual(rc, 1)
        self.assertEqual(got, [f1])

    def test_empty_zlp_zero_blocklen_and_chained_ndps(self):
        # ZLP (0 bytes) -> 0 datagrams, no error
        self.assertEqual(self.unpack_ntb(b""), (0, []))

        # Empty NTB (wNdpIndex == 0) -> 0 datagrams
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=0)), (0, []))

        # Empty NDP16 (only null terminator entries) -> 0 datagrams
        empty_ndp = b"NCM0" + struct.pack("<HHHHHH", 16, 0, 0, 0, 0, 0)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=12, body=empty_ndp)), (0, []))

        # wBlockLength == 0 (ends at short packet, CDC-NCM 1.0 §3.3.1)
        f1 = bytes([0x11] * 64)
        f2 = bytes([0x22] * 80)
        ndp1 = b"NCM0" + struct.pack("<HHHHHH", 16, 12 + 16 + 64, 12 + 16, len(f1), 0, 0)
        ndp2 = b"NCM0" + struct.pack("<HHHHHH", 16, 0, 12 + 16 + 64 + 16, len(f2), 0, 0)
        chained = _build_raw_ntb(blk_len=0, ndp_off=12, body=ndp1 + f1 + ndp2 + f2)
        rc, got = self.unpack_ntb(chained)
        self.assertEqual(rc, 2)
        self.assertEqual(got, [f1, f2])

    def test_malformed_and_truncated_ntbs_rejected(self):
        # Valid multi-datagram NTB truncated at every prefix 1..len-1 must never crash ASan
        valid = self.pack_ntb([bytes([0x55] * 64), bytes([0x66] * 120)], cap=2048, seq=1)
        for cut in range(1, len(valid)):
            rc, _ = self.unpack_ntb(valid[:cut])
            self.assertLess(rc, 0, f"truncated NTB at {cut}/{len(valid)} unexpectedly accepted")

        # Bad NTH16 signature / header length / block length
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(sig=b"XXXX", ndp_off=0))[0], -2)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(hdr_len=16, ndp_off=0))[0], -2)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(blk_len=8, ndp_off=0))[0], -2)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(blk_len=200, ndp_off=0))[0], -2)

        # Bad NDP16 offset (unaligned, inside NTH16, past end), bad sig ("NCM1" CRC unsupported), short wLength
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=13, body=bytes(32)))[0], -3)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=8, body=bytes(32)))[0], -3)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=100, body=bytes(32)))[0], -3)
        crc_ndp = b"NCM1" + struct.pack("<HHHHHH", 16, 0, 0, 0, 0, 0)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=12, body=crc_ndp))[0], -3)
        short_ndp = b"NCM0" + struct.pack("<HHHHHH", 12, 0, 0, 0, 0, 0)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=12, body=short_ndp))[0], -3)

        # NDP16 self-cycle and 2-node cycle
        self_cycle = b"NCM0" + struct.pack("<HHHHHH", 16, 12, 0, 0, 0, 0)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=12, body=self_cycle))[0], -3)
        ndp_a = b"NCM0" + struct.pack("<HHHHHH", 16, 28, 0, 0, 0, 0)
        ndp_b = b"NCM0" + struct.pack("<HHHHHH", 16, 12, 0, 0, 0, 0)
        self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=12, body=ndp_a + ndp_b))[0], -3)

        # Out-of-bounds / too-short / too-long / u16-wrapping datagram entries
        for doff, dlen in ((4, 60), (28, 13), (28, 1519), (28, 200), (0xFFF0, 0x0100)):
            bad_ndp = b"NCM0" + struct.pack("<HHHHHH", 16, 0, doff, dlen, 0, 0)
            self.assertEqual(self.unpack_ntb(_build_raw_ntb(ndp_off=12, body=bad_ndp + bytes(64)))[0], -4,
                             f"expected -4 for dgram ({doff}, {dlen})")

    def test_nami_usb_c_defaults_and_sysctl(self):
        src = USB_C.read_text()
        self.assertIn('#include "nami_usb_ncm.h"', src)
        self.assertIn("static int ud_net_want = UD_NET_ECM;", src)
        self.assertIn("static int ud_net_active = UD_NET_ECM;", src)
        self.assertIn('nami_kpi_sysctl_add_proc("usb", "net"', src)
        self.assertIn('PE_parse_boot_arg_str("nami.usb.net"', src)
        self.assertIn("ud_notify_speed_change", src)


if __name__ == "__main__":
    unittest.main()
