/*
 * SYS-07: how long a made-up "success" for one of iOS's Broadcom vendor commands has to be.
 *
 * bluetoothd takes the Bluetooth chip for a Broadcom one. The WCN399x answers those commands with 0x01 (unknown
 * command), and nami_bt.c turns that into a success with zeros, because bluetoothd gives up on some features when they
 * fail. Nine zero bytes are enough for most commands, but bluetoothd's reply parsers abort the daemon (bcm_vsc.c,
 * "ByteStream_NumReadBytesAvail(*pBs) >= N") when a reply is shorter than what they read. So each command whose parser
 * reads more than nine bytes is listed here with the most its parser can read (iOS 27.3, MobileBluetooth-2702.6).
 *
 * Plain C without kernel headers: tools/tests/test_bt_vsc.py compiles this file on the PC.
 */
#ifndef _NAMI_BT_VSC_H_
#define _NAMI_BT_VSC_H_

#include <stdint.h>
#include <string.h>

#define NAMI_BT_VSC_DEFAULT_LEN 9u      /* bytes after the status byte */
#define NAMI_BT_VSC_MAX_LEN     212u
#define NAMI_BT_VSC_HDR_LEN     7u      /* H4 type, event, length, packets, opcode (2), status */
#define NAMI_BT_VSC_EVT_MAX     (NAMI_BT_VSC_HDR_LEN + NAMI_BT_VSC_MAX_LEN)

struct nami_bt_vsc_reply {
	uint16_t op;
	uint8_t  len;
};

static const struct nami_bt_vsc_reply nami_bt_vsc_replies[] = {
	{ 0xfdf0u, 197u },      /* enhanced profiling statistics (asked for by iOS's power logging) */
	{ 0xfe10u, 16u },       /* transmit counters of the internal and external amplifier */
	{ 0xfe3bu, 212u },      /* low-power core statistics (asked for when a scan starts) */
	{ 0xfe47u, 212u },      /* LE scan statistics */
	{ 0xfe5au, 170u },      /* channel map of the high-rate link */
	{ 0xfe5du, 12u },       /* enhanced transmit power level */
	{ 0xfe61u, 20u },       /* power database entries (reads this much when the echoed first byte is 1 or 2) */
};

static inline unsigned
nami_bt_vsc_reply_len(uint16_t op)
{
	for (unsigned i = 0; i < sizeof(nami_bt_vsc_replies) / sizeof(nami_bt_vsc_replies[0]); i++) {
		if (nami_bt_vsc_replies[i].op == op) {
			return nami_bt_vsc_replies[i].len;
		}
	}
	return NAMI_BT_VSC_DEFAULT_LEN;
}

/*
 * Writes the H4 Command Complete event "op succeeded" with zeros after the status; the first of them is `sub`, which
 * some commands expect back. Returns its length.
 */
static inline unsigned
nami_bt_vsc_success(uint8_t e[NAMI_BT_VSC_EVT_MAX], uint16_t op, uint8_t packets, uint8_t sub)
{
	unsigned len = nami_bt_vsc_reply_len(op);

	memset(e, 0, NAMI_BT_VSC_HDR_LEN + len);
	e[0] = 0x04u;                   /* H4 event */
	e[1] = 0x0eu;                   /* Command Complete */
	e[2] = (uint8_t)(4u + len);
	e[3] = packets;
	e[4] = (uint8_t)op;
	e[5] = (uint8_t)(op >> 8);
	e[7] = sub;
	return NAMI_BT_VSC_HDR_LEN + len;
}

#endif /* _NAMI_BT_VSC_H_ */
