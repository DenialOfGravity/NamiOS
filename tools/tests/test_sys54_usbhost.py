#!/usr/bin/env python3
"""Host tests for SYS-54: the kext answer (UDP 5142) and the DHCP server on the USB cable.

They compile the kernel's own core/nami_usbhost_proto.h and check what it makes against the installer's reader
(installer/phone.py) and a DHCP parser written here.
"""
from __future__ import annotations

import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CORE = ROOT / "xnu/src/bsd/dev/nami/core"
sys.path.insert(0, str(ROOT))
from installer import phone  # noqa: E402

HARNESS = r"""
#include <stdlib.h>
#include "nami_usbhost_proto.h"

/* a line for the kernel, then argv[2] kexts with names as long as the kernel allows */
static size_t line(void *ctx, unsigned i, char *out, size_t cap) {
	if (i > *(unsigned *)ctx) return 0;
	if (i == 0) return (size_t)snprintf(out, cap, "kernel uuid=U version=27.3 abi=1 crc=0x199d0550 device=redfin\n");
	char raw[48], word[48];
	snprintf(raw, sizeof(raw), "Kext %02u=%0*d", i, 38, 0);
	return (size_t)snprintf(out, cap, "kext name=%s version=1.0.0 abi=1 flags=0x0 state=loaded code=0x%08x\n",
	    nami_query_word(word, sizeof(word), raw), i);
}

int main(int argc, char **argv) {
	static uint8_t in[4096], out[NAMI_DHCP_REPLY];
	size_t len = fread(in, 1, sizeof(in), stdin);
	if (argc > 1 && argv[1][0] == 'p') {            /* parse a question */
		char nonce[NAMI_QUERY_NONCE_MAX + 1];
		return nami_query_parse((char *)in, len, nonce) ? (printf("%s", nonce), 0) : 1;
	}
	if (argc > 2 && argv[1][0] == 'q') {            /* answer it: every datagram after its length */
		static char text[NAMI_QUERY_DATAGRAM + 1];
		unsigned kexts = (unsigned)atoi(argv[2]);
		unsigned parts = nami_query_build(line, &kexts, argv[3], 0, 0, text, NULL);
		for (unsigned p = 1; p <= parts; p++) {
			size_t n = 0;
			text[NAMI_QUERY_DATAGRAM] = 0x55;
			nami_query_build(line, &kexts, argv[3], p, parts, text, &n);
			if (text[NAMI_QUERY_DATAGRAM] != 0x55) return 3;
			printf("%zu\n", n);
			fwrite(text, 1, n, stdout);
		}
		return 0;
	}
	/* an own allocation, so that AddressSanitizer sees a read past the packet's end */
	uint8_t *ip = malloc(len ? len : 1);
	memcpy(ip, in, len);
	static const uint8_t mac[6] = { 2, 0, 0x5e, 0x77, 0xee, 2 };
	unsigned say = nami_dhcp_answer(ip, len, mac, out);
	free(ip);
	if (say) fwrite(out, 1, sizeof(out), stdout);
	return 0;
}
"""


def request(kind: int, options: bytes = b"", *, ciaddr: int = 0, sport: int = 68, dport: int = 67, end: bytes = b"\xff") -> bytes:
    bootp = struct.pack(">BBBBIHHIIII", 1, 1, 6, 0, 0xCAFEF00D, 0, 0x8000, ciaddr, 0, 0, 0)
    bootp += bytes.fromhex("02005e77ee01").ljust(16, b"\0") + bytes(192) + bytes.fromhex("63825363") + bytes([53, 1, kind]) + options + end
    udp = struct.pack(">HHHH", sport, dport, 8 + len(bootp), 0) + bootp
    return struct.pack(">BBHHHBBHII", 0x45, 0, 20 + len(udp), 1, 0, 64, 17, 0, 0, 0xFFFFFFFF) + udp


def ip4(text: str) -> bytes:
    return bytes(int(x) for x in text.split("."))


class UsbHost(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
        if not cc:
            raise unittest.SkipTest("no C compiler")
        cls.dir = tempfile.TemporaryDirectory(prefix="nami-usbhost-")
        src, cls.exe = Path(cls.dir.name) / "t.c", str(Path(cls.dir.name) / "t")
        src.write_text(HARNESS)
        base = [cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", f"-I{CORE}", str(src), "-o", cls.exe]
        if subprocess.run([*base, "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover"], capture_output=True).returncode:
            subprocess.run(base, check=True)

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def run_c(self, *args: str, data: bytes = b"") -> subprocess.CompletedProcess:
        r = subprocess.run([self.exe, *args], input=data, capture_output=True)
        self.assertEqual(r.stderr, b"")
        return r

    def dhcp(self, packet: bytes) -> dict | None:
        out = self.run_c("d", data=packet).stdout
        if not out:
            return None
        self.assertEqual((len(out), out[:14].hex()), (342, "ffffffffffff" + "02005e77ee02" + "0800"))
        ip = out[14:]
        words = sum(struct.unpack(">10H", ip[:20]))
        self.assertEqual((words & 0xFFFF) + (words >> 16), 0xFFFF, "IP checksum")
        self.assertEqual((struct.unpack(">H", ip[2:4])[0], ip[9], ip[12:20]), (328, 17, ip4("192.168.7.2") + b"\xff" * 4))
        self.assertEqual(struct.unpack(">HHH", ip[20:26]), (67, 68, 308))
        bp = ip[28:]
        self.assertEqual((bp[0], bp[4:8].hex(), bp[28:34].hex()), (2, "cafef00d", "02005e77ee01"))
        opts, i = {}, 240
        while bp[i] != 255:
            opts[bp[i]] = bp[i + 2:i + 2 + bp[i + 1]]
            i += 2 + bp[i + 1]
        return {"yiaddr": bp[16:20], "opts": opts}

    def test_only_the_question_is_understood(self):
        self.assertEqual(self.run_c("p", data=b"nami-query 1 kexts 0a1b2c3d\n").stdout, b"0a1b2c3d")
        self.assertEqual(self.run_c("p", data=b"nami-query 1 kexts 0123456789abcdef\n").returncode, 0)
        for bad in (b"", b"\n", b"nami-query 1 kexts \n", b"nami-query 1 kexts 0a", b"nami-query 1 kexts 0A\n", b"nami-query 2 kexts 0a\n",
                    b"nami-query 1 kexts 0123456789abcdef0\n", b"nami-query 1 kexts 0a\n\n", b"nami-query 1 kexts 0a \n",
                    b"p fs\n", b"reboot\n", b"nami-query 1 kexts 0a\nreboot\n", b"nami-query 1 kexts 0a\0\n", b"x" * 64):
            self.assertEqual(self.run_c("p", data=bad).returncode, 1, bad)

    def test_the_installer_reads_the_answer(self):
        for kexts in (0, 1, 18, 64):
            raw, parts = self.run_c("q", str(kexts), "0a1b2c3d").stdout, []
            while raw:
                size, raw = raw.split(b"\n", 1)
                parts.append(raw[:int(size)].decode())
                raw = raw[int(size):]
            lines = []
            for i, text in enumerate(parts, 1):
                self.assertLessEqual(len(text), 1400)
                head, *rest = text.splitlines()
                self.assertEqual(head, f"NAMI/1 kexts 0a1b2c3d {i}/{len(parts)}")
                lines += rest
            got = phone._read(lines)
            self.assertEqual((got.state, got.crc, got.kernel["device"], len(got.kexts)), ("ok", 0x199D0550, "redfin", kexts))
            self.assertEqual(sorted(got.codes.values()), list(range(1, kexts + 1)))
            self.assertLessEqual(len(parts), phone.MAX_PARTS)

    def test_a_computer_gets_its_address_and_no_router(self):
        offer = self.dhcp(request(1))
        self.assertEqual((offer["yiaddr"], offer["opts"][53]), (ip4("192.168.7.1"), b"\x02"))
        ack = self.dhcp(request(3, bytes([50, 4]) + ip4("192.168.7.1") + bytes([54, 4]) + ip4("192.168.7.2")))
        self.assertEqual((ack["yiaddr"], ack["opts"][53]), (ip4("192.168.7.1"), b"\x05"))
        renew = self.dhcp(request(3, ciaddr=0xC0A80701))
        self.assertEqual(renew["opts"][53], b"\x05")
        for r in (offer, ack, renew):               # 3: router, 6: name servers, 121/249: routes
            self.assertEqual(set(r["opts"]), {53, 54, 51, 1})
            self.assertEqual((r["opts"][1], r["opts"][54]), (ip4("255.255.255.0"), ip4("192.168.7.2")))
        inform = self.dhcp(request(8, ciaddr=0xC0A80701))
        self.assertEqual((inform["yiaddr"], set(inform["opts"])), (bytes(4), {53, 54, 1}))

    def test_what_is_refused_or_not_answered(self):
        nak = self.dhcp(request(3, bytes([50, 4]) + ip4("192.168.1.20")))
        self.assertEqual((nak["yiaddr"], nak["opts"]), (bytes(4), {53: b"\x06", 54: ip4("192.168.7.2")}))
        self.assertIsNone(self.dhcp(request(3, bytes([50, 4]) + ip4("192.168.7.1") + bytes([54, 4]) + ip4("10.0.0.1"))))
        for other in (request(4), request(7), request(0), request(1, dport=68), request(1, sport=1000), request(1)[:200], b"", b"E"):
            self.assertIsNone(self.dhcp(other))

    def test_damaged_packets_stay_inside_their_memory(self):
        good = request(3, bytes([50, 4]) + ip4("192.168.7.1"))
        for n in range(len(good)):
            self.dhcp_quiet(good[:n])
        self.assertIsNone(self.dhcp(request(1, bytes([12, 200, 65]), end=b"")))     # an option longer than the packet
        self.assertIsNone(self.dhcp(request(1, bytes([12]), end=b"")))
        self.assertIsNotNone(self.dhcp(request(1, bytes(9), end=b"")))              # padding, no end mark

    def dhcp_quiet(self, packet: bytes) -> None:
        self.assertEqual(self.run_c("d", data=packet).stdout, b"")


if __name__ == "__main__":
    unittest.main()
