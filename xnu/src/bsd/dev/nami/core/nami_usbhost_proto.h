/*
 * What the phone says to the computer on its USB network (SYS-54): the text of the kext answer (nami_query.c) and the
 * frames of the DHCP server (nami_dhcp.c). Plain C without any kernel call, so that tools/tests/test_sys54_usbhost.py
 * runs the same code on the computer.
 */
#ifndef _NAMI_USBHOST_PROTO_H_
#define _NAMI_USBHOST_PROTO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#include <string.h>
#else
#include <stdio.h>
#include <string.h>
#endif

/* The USB network: 192.168.7.2 is the phone, 192.168.7.1 the computer. */
#define NAMI_USBHOST_IFNAME     "ue0"
#define NAMI_USBHOST_PHONE      0xc0a80702u
#define NAMI_USBHOST_COMPUTER   0xc0a80701u
#define NAMI_USBHOST_MASK       0xffffff00u

/* ---- "nami-query 1 kexts <nonce>\n" and its answer ---- */

#define NAMI_QUERY_PORT         5142
#define NAMI_QUERY_NONCE_MAX    16u
#define NAMI_QUERY_DATAGRAM     1400u   /* largest answer datagram */
#define NAMI_QUERY_LINE         256u

/* Is buf[0..len) exactly the one question there is? Then its nonce. */
static inline bool
nami_query_parse(const char *buf, size_t len, char nonce[NAMI_QUERY_NONCE_MAX + 1])
{
	static const char ask[] = "nami-query 1 kexts ";
	const size_t head = sizeof(ask) - 1;

	if (len < head + 2 || len > head + NAMI_QUERY_NONCE_MAX + 1 || memcmp(buf, ask, head) != 0 || buf[len - 1] != '\n') {
		return false;
	}
	size_t n = len - head - 1;
	for (size_t i = 0; i < n; i++) {
		char c = buf[head + i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
			return false;
		}
		nonce[i] = c;
	}
	nonce[n] = 0;
	return true;
}

/* A value as one word: the answer separates by spaces and '='. */
static inline const char *
nami_query_word(char *dst, size_t cap, const char *src)
{
	size_t n = 0;

	for (; src != NULL && src[n] != 0 && n + 1 < cap; n++) {
		dst[n] = (src[n] > 0x20 && src[n] < 0x7f && src[n] != '=') ? src[n] : '_';
	}
	if (n == 0 && cap > 1) {
		dst[n++] = '-';
	}
	dst[n] = 0;
	return dst;
}

/* Writes line idx, with its '\n', into line; its length, 0 after the last one. */
typedef size_t (*nami_query_line_fn)(void *ctx, unsigned idx, char *line, size_t cap);

/*
 * Datagram `part` (from 1) of `parts` into out, *outlen its length; part 0 writes nothing. Returns how many datagrams
 * the lines need. Lines are never split.
 */
static inline unsigned
nami_query_build(nami_query_line_fn fn, void *ctx, const char *nonce, unsigned part, unsigned parts,
    char out[NAMI_QUERY_DATAGRAM], size_t *outlen)
{
	const size_t head = sizeof("NAMI/1 kexts  999/999\n") - 1 + NAMI_QUERY_NONCE_MAX;       /* the longest first line */
	char line[NAMI_QUERY_LINE];
	size_t used = head, n = 0;
	unsigned at = 1;

	if (part != 0) {
		n = (size_t)snprintf(out, NAMI_QUERY_DATAGRAM, "NAMI/1 kexts %s %u/%u\n", nonce, part, parts);
	}
	for (unsigned i = 0;; i++) {
		size_t len = fn(ctx, i, line, sizeof(line));
		if (len == 0 || len >= sizeof(line)) {
			break;
		}
		if (used + len > NAMI_QUERY_DATAGRAM) {
			at++;
			used = head;
		}
		used += len;
		if (at == part) {
			memcpy(out + n, line, len);
			n += len;
		}
	}
	if (part != 0 && outlen != NULL) {
		*outlen = n;
	}
	return at;
}

/* ---- DHCP: one computer, one address ---- */

#define NAMI_DHCP_LEASE_S       (7u * 24u * 3600u)
#define NAMI_DHCP_REPLY         342u    /* Ethernet 14 + IP 20 + UDP 8 + BOOTP 300 */
#define NAMI_DHCP_REQUEST_MAX   1024u   /* longer requests are not answered */

enum { NAMI_DHCP_DISCOVER = 1, NAMI_DHCP_OFFER = 2, NAMI_DHCP_REQUEST = 3, NAMI_DHCP_ACK = 5, NAMI_DHCP_NAK = 6, NAMI_DHCP_INFORM = 8 };

static inline uint32_t
nami_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline uint8_t *
nami_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
	return p + 4;
}

/* Is this the start of an IPv4 packet to a DHCP server? 28 bytes are enough to say. */
static inline bool
nami_dhcp_is_request(const uint8_t *ip, size_t len)
{
	if (len < 28 || (ip[0] >> 4) != 4 || ip[9] != 17 || ((ip[6] & 0x3f) | ip[7]) != 0) {
		return false;
	}
	size_t ihl = (size_t)(ip[0] & 0xf) * 4;
	return ihl == 20 && ip[20] == 0 && ip[21] == 68 && ip[22] == 0 && ip[23] == 67;
}

/*
 * The whole Ethernet frame that answers IPv4 packet ip[0..len), into out. Returns the DHCP message type it carries, 0
 * when there is nothing to answer. The answer has no router and no name server: the computer keeps its internet
 * connection. Everything goes to the broadcast address, there is only one computer on this cable.
 */
static inline unsigned
nami_dhcp_answer(const uint8_t *ip, size_t len, const uint8_t phone_mac[6], uint8_t out[NAMI_DHCP_REPLY])
{
	if (!nami_dhcp_is_request(ip, len)) {
		return 0;
	}
	size_t total = (size_t)ip[2] << 8 | ip[3], udp = (size_t)ip[24] << 8 | ip[25];
	if (total > len || udp < 8 || 20 + udp > total || udp - 8 < 241) {
		return 0;
	}
	const uint8_t *bp = ip + 28;            /* BOOTP: 236 bytes, the magic cookie, options */
	size_t blen = udp - 8;
	if (bp[0] != 1 || bp[1] != 1 || bp[2] != 6 || nami_be32(bp + 236) != 0x63825363u) {
		return 0;
	}
	unsigned type = 0;
	uint32_t wants = 0, server = 0;
	for (size_t i = 240; i < blen && bp[i] != 255;) {
		if (bp[i] == 0) {
			i++;
			continue;
		}
		if (i + 2 > blen || i + 2 + bp[i + 1] > blen) {
			return 0;
		}
		const uint8_t *v = bp + i + 2;
		if (bp[i] == 53 && bp[i + 1] == 1) {
			type = v[0];
		} else if (bp[i] == 50 && bp[i + 1] == 4) {
			wants = nami_be32(v);
		} else if (bp[i] == 54 && bp[i + 1] == 4) {
			server = nami_be32(v);
		}
		i += 2u + bp[i + 1];
	}
	uint32_t has = nami_be32(bp + 12);      /* ciaddr: the address it uses already */
	unsigned say;
	if (type == NAMI_DHCP_DISCOVER) {
		say = NAMI_DHCP_OFFER;
	} else if (type == NAMI_DHCP_INFORM) {
		say = NAMI_DHCP_ACK;
	} else if (type == NAMI_DHCP_REQUEST) {
		if (server != 0 && server != NAMI_USBHOST_PHONE) {
			return 0;               /* it took another server's offer */
		}
		say = (wants != 0 ? wants : has) == NAMI_USBHOST_COMPUTER ? NAMI_DHCP_ACK : NAMI_DHCP_NAK;
	} else {
		return 0;
	}

	memset(out, 0, NAMI_DHCP_REPLY);
	memset(out, 0xff, 6);
	memcpy(out + 6, phone_mac, 6);
	out[12] = 0x08;
	uint8_t *o = out + 14;                  /* IP */
	o[0] = 0x45;
	o[2] = (NAMI_DHCP_REPLY - 14) >> 8;
	o[3] = (NAMI_DHCP_REPLY - 14) & 0xff;
	o[8] = 64;
	o[9] = 17;
	nami_put32(o + 12, NAMI_USBHOST_PHONE);
	nami_put32(o + 16, 0xffffffffu);
	uint32_t sum = 0;
	for (int i = 0; i < 20; i += 2) {
		sum += (uint32_t)o[i] << 8 | o[i + 1];
	}
	sum = (sum & 0xffff) + (sum >> 16);
	sum = ~((sum & 0xffff) + (sum >> 16));
	o[10] = (uint8_t)(sum >> 8);
	o[11] = (uint8_t)sum;
	o += 20;                                /* UDP, without its optional checksum */
	o[1] = 67;
	o[3] = 68;
	o[4] = (NAMI_DHCP_REPLY - 34) >> 8;
	o[5] = (NAMI_DHCP_REPLY - 34) & 0xff;
	o += 8;                                 /* BOOTP */
	o[0] = 2;
	o[1] = 1;
	o[2] = 6;
	memcpy(o + 4, bp + 4, 4);               /* xid */
	memcpy(o + 10, bp + 10, 2);             /* flags */
	if (say != NAMI_DHCP_NAK) {
		memcpy(o + 12, bp + 12, 4);
		nami_put32(o + 16, type == NAMI_DHCP_INFORM ? 0 : NAMI_USBHOST_COMPUTER);
	}
	memcpy(o + 28, bp + 28, 16);            /* the computer's hardware address */
	uint8_t *p = nami_put32(o + 236, 0x63825363u);
	*p++ = 53;
	*p++ = 1;
	*p++ = (uint8_t)say;
	*p++ = 54;
	*p++ = 4;
	p = nami_put32(p, NAMI_USBHOST_PHONE);
	if (say != NAMI_DHCP_NAK) {
		if (type != NAMI_DHCP_INFORM) {
			*p++ = 51;
			*p++ = 4;
			p = nami_put32(p, NAMI_DHCP_LEASE_S);
		}
		*p++ = 1;
		*p++ = 4;
		p = nami_put32(p, NAMI_USBHOST_MASK);
	}
	*p = 255;
	return say;
}

#endif /* _NAMI_USBHOST_PROTO_H_ */
