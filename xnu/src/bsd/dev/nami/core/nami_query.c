/*
 * nami_query.c: tells the computer on the USB cable which kernel and kexts run (SYS-54).
 *
 * UDP 192.168.7.2:5142 answers one question, "nami-query 1 kexts <nonce>\n", and changes nothing. Everything else is
 * dropped without an answer: other text, other interfaces, other sources, and more than NAMI_QUERY_PER_S a second.
 * The answer has nothing about the phone's owner in it, and no serial number or address. The installer's kext manager
 * (installer/phone.py) asks it; the text is made in nami_usbhost_proto.h.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kpi_socket.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/thread.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>

#include <pexpert/arm64/nami_board.h>
#include "nami_kext.h"
#include "nami_kpi.h"
#include "nami_startup.h"
#include "nami_sysctl.h"
#include "nami_usbhost_proto.h"

#define NAMI_QUERY_PER_S        10u

extern char osproductversion[];

static uint64_t nami_query_answers, nami_query_dropped;
SYSCTL_QUAD(_nami_usb, OID_AUTO, query_answers, CTLFLAG_RD | CTLFLAG_LOCKED, &nami_query_answers,
    "questions answered on UDP 5142");
SYSCTL_QUAD(_nami_usb, OID_AUTO, query_dropped, CTLFLAG_RD | CTLFLAG_LOCKED, &nami_query_dropped,
    "datagrams to UDP 5142 that got no answer");

/* Line 0 is the kernel, then one for each kext. */
static size_t
nami_query_line(void *ctx __unused, unsigned idx, char *line, size_t cap)
{
	char a[64], b[32];
	size_t n = 0;

	if (idx == 0) {
		uint32_t crc = 0;
		bool kexts = nami_kext_manifest_crc(&crc);
		const char *bad = nami_kext_manifest_error();
		n = (size_t)scnprintf(line, cap, "kernel uuid=%s abi=%u device=%s", kernel_uuid_string,
		    (unsigned)nami_kpi_abi_version(), nami_query_word(a, sizeof(a), nami_board_codename()));
		if (osproductversion[0] != 0) {         /* launchd sets it */
			n += (size_t)scnprintf(line + n, cap - n, " version=%s", nami_query_word(b, sizeof(b), osproductversion));
		}
		if (kexts) {
			n += (size_t)scnprintf(line + n, cap - n, " crc=0x%08x", crc);
		} else if (bad != NULL) {
			n += (size_t)scnprintf(line + n, cap - n, " kexts=%s", nami_query_word(b, sizeof(b), bad));
		} else {
			n += (size_t)scnprintf(line + n, cap - n, " drivers=builtin");
		}
	} else {
		struct nami_kext_info k;
		if (!nami_kext_info(idx - 1, &k)) {
			return 0;
		}
		n = (size_t)scnprintf(line, cap, "kext name=%s version=%s abi=%u flags=0x%x state=%s",
		    nami_query_word(a, sizeof(a), k.name), nami_query_word(b, sizeof(b), k.version), (unsigned)k.abi,
		    (unsigned)k.flags, k.loaded ? "loaded" : "rejected");
		if (k.loaded) {
			n += (size_t)scnprintf(line + n, cap - n, " code=0x%08x", k.code);
		}
	}
	return n + (size_t)scnprintf(line + n, cap - n, "\n");
}

/* Did this datagram come in over the cable? Another interface can carry a 192.168.7.x source, too. */
static bool
nami_query_from_cable(struct msghdr *msg, const struct sockaddr_in *peer)
{
	if (peer->sin_family != AF_INET ||
	    (ntohl(peer->sin_addr.s_addr) & NAMI_USBHOST_MASK) != (NAMI_USBHOST_PHONE & NAMI_USBHOST_MASK)) {
		return false;
	}
	for (struct cmsghdr *cm = CMSG_FIRSTHDR(msg); cm != NULL; cm = CMSG_NXTHDR(msg, cm)) {
		if (cm->cmsg_level == IPPROTO_IP && cm->cmsg_type == IP_RECVIF &&
		    cm->cmsg_len >= CMSG_LEN(offsetof(struct sockaddr_dl, sdl_data) + sizeof(NAMI_USBHOST_IFNAME) - 1)) {
			const struct sockaddr_dl *sdl = (const struct sockaddr_dl *)CMSG_DATA(cm);
			return sdl->sdl_nlen == sizeof(NAMI_USBHOST_IFNAME) - 1 &&
			       memcmp(sdl->sdl_data, NAMI_USBHOST_IFNAME, sizeof(NAMI_USBHOST_IFNAME) - 1) == 0;
		}
	}
	return false;
}

static void
nami_query_thread(void *arg, wait_result_t wr __unused)
{
	socket_t so = (socket_t)arg;
	static char out[NAMI_QUERY_DATAGRAM];
	uint64_t second = 0;
	unsigned in_second = 0;

	for (;;) {
		char ask[64], nonce[NAMI_QUERY_NONCE_MAX + 1], cbuf[128];
		struct sockaddr_in peer = { 0 };
		struct iovec iov = { .iov_base = ask, .iov_len = sizeof(ask) };
		struct msghdr msg = {
			.msg_name = &peer, .msg_namelen = sizeof(peer), .msg_iov = &iov, .msg_iovlen = 1,
			.msg_control = cbuf, .msg_controllen = sizeof(cbuf),
		};
		size_t got = 0;

		bzero(cbuf, sizeof(cbuf));
		if (sock_receive(so, &msg, 0, &got) != 0) {
			delay_for_interval(100, NSEC_PER_MSEC);
			continue;
		}
		clock_sec_t now;
		clock_nsec_t ns;
		clock_get_system_nanotime(&now, &ns);
		if (now != second) {
			second = now;
			in_second = 0;
		}
		if (!nami_query_from_cable(&msg, &peer) || !nami_query_parse(ask, got, nonce) || in_second >= NAMI_QUERY_PER_S) {
			nami_query_dropped++;
			continue;
		}
		in_second++;
		unsigned parts = nami_query_build(nami_query_line, NULL, nonce, 0, 0, out, NULL);
		for (unsigned part = 1; part <= parts; part++) {
			size_t len = 0, sent = 0;
			(void)nami_query_build(nami_query_line, NULL, nonce, part, parts, out, &len);
			struct iovec to = { .iov_base = out, .iov_len = len };
			struct msghdr answer = { .msg_name = &peer, .msg_namelen = sizeof(peer), .msg_iov = &to, .msg_iovlen = 1 };
			(void)sock_send(so, &answer, 0, &sent);
		}
		nami_query_answers++;
	}
}

static void
nami_query_startup(void)
{
	struct sockaddr_in me = {
		.sin_len = sizeof(me), .sin_family = AF_INET, .sin_port = htons(NAMI_QUERY_PORT),
		.sin_addr.s_addr = htonl(NAMI_USBHOST_PHONE),
	};
	ifnet_t ifp = NULL;
	socket_t so = NULL;
	thread_t thread;
	int one = 1;

	if (ifnet_find_by_name(NAMI_USBHOST_IFNAME, &ifp) != 0) {
		printf("NAMI QUERY: no " NAMI_USBHOST_IFNAME ", not started\n");
		return;
	}
	ifnet_release(ifp);
	errno_t err = sock_socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP, NULL, NULL, &so);
	if (err == 0 && (err = sock_setsockopt(so, IPPROTO_IP, IP_RECVIF, &one, sizeof(one))) == 0) {
		err = sock_bind(so, (struct sockaddr *)&me);
	}
	if (err == 0 && kernel_thread_start(nami_query_thread, so, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		printf("NAMI QUERY: answers on udp 192.168.7.2:%d\n", NAMI_QUERY_PORT);
		return;
	}
	if (so != NULL) {
		sock_close(so);
	}
	printf("NAMI QUERY: not started (err %d)\n", err);
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_LATE, "usb-query", nami_query_startup); /* after usb (NAMI_PHASE_COMMS) creates the interface */

#endif /* ARM64_BOARD_CONFIG_NAMI */
