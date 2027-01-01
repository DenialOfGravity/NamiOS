/*
 * nami_dhcp.c: gives the computer on the USB cable its address, 192.168.7.1, so that nobody has to set it (SYS-54).
 *
 * It is a filter on the USB interface, not a socket: it cannot see or answer any other network, and UDP port 67 stays free
 * for iOS, whose bootpd needs it for the personal hotspot. The offer names no router and no name server, so the computer
 * keeps its own internet connection. The frames are made in nami_usbhost_proto.h.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kpi_mbuf.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/kpi_interface.h>
#include <net/kpi_interfacefilter.h>

#include "nami_startup.h"
#include "nami_sysctl.h"
#include "nami_usbhost_proto.h"

static int nami_dhcp_on = 1;
static uint64_t nami_dhcp_replies;
SYSCTL_INT(_nami_usb, OID_AUTO, dhcp, CTLFLAG_RW | CTLFLAG_LOCKED, &nami_dhcp_on, 0,
    "give the computer on the USB cable the address 192.168.7.1 when it asks (default 1)");
SYSCTL_QUAD(_nami_usb, OID_AUTO, dhcp_replies, CTLFLAG_RD | CTLFLAG_LOCKED, &nami_dhcp_replies,
    "DHCP answers sent over USB");

static errno_t
nami_dhcp_input(void *cookie __unused, ifnet_t ifp, protocol_family_t protocol __unused, mbuf_t *data, char **frame __unused)
{
	uint8_t head[28];
	size_t len = mbuf_pkthdr_len(*data);

	if (!nami_dhcp_on || len < sizeof(head) || mbuf_copydata(*data, 0, sizeof(head), head) != 0 ||
	    !nami_dhcp_is_request(head, sizeof(head))) {
		return 0;
	}
	if (len <= NAMI_DHCP_REQUEST_MAX) {
		uint8_t ip[NAMI_DHCP_REQUEST_MAX], out[NAMI_DHCP_REPLY], mac[6];
		unsigned say = 0;
		if (mbuf_copydata(*data, 0, len, ip) == 0 && ifnet_lladdr_copy_bytes(ifp, mac, sizeof(mac)) == 0) {
			say = nami_dhcp_answer(ip, len, mac, out);
		}
		mbuf_t m = NULL;
		unsigned chunks = 1;
		if (say != 0 && mbuf_allocpacket(MBUF_DONTWAIT, sizeof(out), &chunks, &m) == 0) {
			if (mbuf_copyback(m, 0, sizeof(out), out, MBUF_DONTWAIT) != 0) {
				mbuf_freem(m);
			} else if (ifnet_output_raw(ifp, PF_INET, m) == 0) {    /* takes m, also when it fails */
				if (nami_dhcp_replies++ < 10) {
					printf("NAMI DHCP: %s 192.168.7.1\n", say == NAMI_DHCP_OFFER ? "offers" :
					    say == NAMI_DHCP_ACK ? "gave" : "refused another address than");
				}
			}
		}
	}
	mbuf_freem(*data);
	return EJUSTRETURN;
}

static void
nami_dhcp_startup(void)
{
	static const struct iff_filter filter = {
		.iff_name = "nami-dhcp", .iff_protocol = PF_INET, .iff_input = nami_dhcp_input,
	};
	interface_filter_t ref;
	ifnet_t ifp = NULL;

	if (ifnet_find_by_name(NAMI_USBHOST_IFNAME, &ifp) != 0) {
		printf("NAMI DHCP: no " NAMI_USBHOST_IFNAME ", not started\n");
		return;
	}
	errno_t err = iflt_attach(ifp, &filter, &ref);
	ifnet_release(ifp);
	printf("NAMI DHCP: %s (err %d)\n", err ? "not started" : "gives 192.168.7.1 to the computer on the USB cable", err);
}
NAMI_STARTUP_ENTRY(NAMI_PHASE_LATE, "usb-dhcp", nami_dhcp_startup); /* after usb (NAMI_PHASE_COMMS) creates the interface */

#endif /* ARM64_BOARD_CONFIG_NAMI */
