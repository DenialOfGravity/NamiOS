/*
 * nami_usb_ncm.h — USB CDC-NCM 1.0 descriptors, class control requests, and NTB-16 framing (SYS-54).
 *
 * Pure C with zero kernel dependencies so QcomUSB.kext (nami_usb.c) and host ASan/UBSan unit tests
 * (tools/tests/test_sys54_cdc_ncm.py) execute the exact same framing, descriptor, and control logic.
 *
 * Specification: USB Communications Device Class Subclass Specification for Network Control Model
 * Devices (CDC-NCM), Revision 1.0 (November 24, 2010).
 */
#ifndef _NAMI_USB_NCM_H_
#define _NAMI_USB_NCM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <string.h>
#else
#include <string.h>
#endif

/* ---- CDC-NCM 1.0 constants ---- */

#define NAMI_NCM_NTB_MIN_SIZE           2048u   /* Table 6-3 minimum dwNtbInMaxSize / dwNtbOutMaxSize */
#define NAMI_NCM_NTB_DEFAULT_SIZE       16384u  /* 16 KiB NTB when contiguous DMA ring is available */
#define NAMI_NCM_NDP_ALIGNMENT          4u
#define NAMI_NCM_NDP_DIVISOR            4u
#define NAMI_NCM_NDP_REMAINDER          0u
#define NAMI_NCM_MIN_DATAGRAM           60u     /* Ethernet minimum payload without FCS */
#define NAMI_NCM_MAX_DATAGRAM           1514u   /* 14B Ethernet header + 1500B MTU (no FCS) */
#define NAMI_NCM_ETH_HDR_LEN            14u
#define NAMI_NCM_ETH_MAX_LEN            1518u   /* max accepted RX datagram length */
#define NAMI_NCM_OUT_MAX_DGRAMS         32u     /* advertised wNtbOutMaxDatagrams */
#define NAMI_NCM_TX_MAX_DGRAMS          16u     /* max datagrams packed into one TX NTB */
#define NAMI_NCM_MAX_NDPS               16u     /* cycle-guard limit on chained NDP16s per RX NTB */

#define NAMI_NCM_NTH16_SIG              0x484d434eu /* "NCMH" */
#define NAMI_NCM_NDP16_SIG_NOCRC        0x304d434eu /* "NCM0" */
#define NAMI_NCM_NDP16_SIG_CRC          0x314d434eu /* "NCM1" (unsupported; D4=0) */
#define NAMI_NCM_NTH16_LEN              12u
#define NAMI_NCM_NDP16_HDR_LEN          8u
#define NAMI_NCM_NDP16_MIN_LEN          16u     /* 8B header + 4B entry + 4B null terminator */
#define NAMI_NCM_NTB_PARAMS_LEN         28u

/* CDC / CDC-NCM class-specific control request codes (Table 6-2). */
#define NAMI_CDC_REQ_SET_ETH_MCAST      0x40u
#define NAMI_CDC_REQ_SET_ETH_PKT_FILTER 0x43u
#define NAMI_NCM_REQ_GET_NTB_PARAMETERS 0x80u
#define NAMI_NCM_REQ_GET_NET_ADDRESS    0x81u
#define NAMI_NCM_REQ_SET_NET_ADDRESS    0x82u
#define NAMI_NCM_REQ_GET_NTB_FORMAT     0x83u
#define NAMI_NCM_REQ_SET_NTB_FORMAT     0x84u
#define NAMI_NCM_REQ_GET_NTB_INPUT_SIZE 0x85u
#define NAMI_NCM_REQ_SET_NTB_INPUT_SIZE 0x86u
#define NAMI_NCM_REQ_GET_MAX_DGRAM_SIZE 0x87u
#define NAMI_NCM_REQ_SET_MAX_DGRAM_SIZE 0x88u
#define NAMI_NCM_REQ_GET_CRC_MODE       0x89u
#define NAMI_NCM_REQ_SET_CRC_MODE       0x8au

/* CDC NCM Functional Descriptor bmNetworkCapabilities (Table 5-2). */
#define NAMI_NCM_CAP_PKT_FILTER         (1u << 0)
#define NAMI_NCM_CAP_NET_ADDRESS        (1u << 1)
#define NAMI_NCM_CAP_MAX_DATAGRAM       (1u << 3)
#define NAMI_NCM_BM_CAPABILITIES        (NAMI_NCM_CAP_PKT_FILTER | NAMI_NCM_CAP_NET_ADDRESS | NAMI_NCM_CAP_MAX_DATAGRAM)

/* CDC notifications on interrupt IN endpoint 0x82. */
#define NAMI_CDC_NOTIFY_NETWORK_CONN    0x00u
#define NAMI_CDC_NOTIFY_SPEED_CHANGE    0x2au

/* ---- USB CDC-NCM 1.0 descriptors (High-Speed and SuperSpeed) ---- */

/*
 * Device descriptor: bDeviceClass=0xEF, bDeviceSubClass=0x02, bDeviceProtocol=0x01
 * (Miscellaneous / Common Class / IAD, required by USB IAD ECN and Windows UsbNcm.sys).
 * Keeps VID 0x1209 / PID 0x0001 so host tooling (usbipd) matches the same device ID,
 * with bcdDevice=0x0200 (vs 0x0100 for ECM).
 */
static const uint8_t nami_ncm_dev_desc[18] = {
	18, 1, 0x10, 0x02, 0xef, 0x02, 0x01, 64,        /* USB 2.10 (BOS), IAD, EP0 MPS 64 */
	0x09, 0x12, 0x01, 0x00, 0x00, 0x02, 1, 2, 3, 1, /* VID 1209, PID 0001, rev 2.00 */
};

static const uint8_t nami_ncm_dev_desc_ss[18] = {
	18, 1, 0x00, 0x03, 0xef, 0x02, 0x01, 9,         /* USB 3.00, IAD, EP0 MPS 2^9 = 512 */
	0x09, 0x12, 0x01, 0x00, 0x00, 0x02, 1, 2, 3, 1, /* VID 1209, PID 0001, rev 2.00 */
};

/*
 * High-Speed Configuration Descriptor (94 bytes):
 *   9  Configuration
 *   8  IAD (first=0, count=2, 02/0d/00)
 *   9  Comm Interface 0 alt 0 (02/0d/00, 1 ep)
 *   5  CDC Header (1.10)
 *   5  CDC Union (control=0, sub=1)
 *  13  CDC Ethernet Networking (iMAC=4, maxSeg=1514)
 *   6  CDC NCM Functional (subtype 0x1a, v1.00, caps 0x0b)
 *   7  EP 0x82 Interrupt IN (16B, interval 9)
 *   9  Data Interface 1 alt 0 (0a/00/01, 0 eps — zero-bandwidth NTB)
 *   9  Data Interface 1 alt 1 (0a/00/01, 2 eps — active NTB)
 *   7  EP 0x81 Bulk IN (512B)
 *   7  EP 0x01 Bulk OUT (512B)
 * Total = 9 + 8 + 9 + 5 + 5 + 13 + 6 + 7 + 9 + 9 + 7 + 7 = 94 bytes (0x005e).
 */
static const uint8_t nami_ncm_cfg_desc[94] = {
	9, 2, 94, 0, 2, 1, 0, 0x80, 250,                /* config: 2 interfaces, 500 mA */
	8, 0x0b, 0, 2, 0x02, 0x0d, 0x00, 0,             /* IAD: ifaces 0..1, CDC NCM */
	9, 4, 0, 0, 1, 0x02, 0x0d, 0x00, 0,             /* comm interface 0: CDC NCM, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                      /* CDC header, 1.10 */
	5, 0x24, 0x06, 0, 1,                            /* CDC union: control 0, data 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0, /* CDC ethernet: MAC string 4, max segment 1514 */
	6, 0x24, 0x1a, 0x00, 0x01, NAMI_NCM_BM_CAPABILITIES, /* CDC NCM functional: v1.00, caps */
	7, 5, 0x82, 0x03, 16, 0, 9,                     /* ep 0x82 interrupt IN, 16 bytes, 2^(9-1) uframes */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x01, 0,             /* data interface 1 alt 0: NTB protocol, 0 eps */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x01, 0,             /* data interface 1 alt 1: NTB protocol, 2 bulk eps */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,                /* ep 0x81 bulk IN, 512 */
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,                /* ep 0x01 bulk OUT, 512 */
};

/*
 * SuperSpeed Configuration Descriptor (112 bytes = 94 + 3 * 6 SS Endpoint Companions).
 */
static const uint8_t nami_ncm_cfg_desc_ss[112] = {
	9, 2, 112, 0, 2, 1, 0, 0x80, 112,               /* config: 2 interfaces, 896 mA (112 * 8 mA) */
	8, 0x0b, 0, 2, 0x02, 0x0d, 0x00, 0,             /* IAD: ifaces 0..1, CDC NCM */
	9, 4, 0, 0, 1, 0x02, 0x0d, 0x00, 0,             /* comm interface 0: CDC NCM, 1 endpoint */
	5, 0x24, 0x00, 0x10, 0x01,                      /* CDC header, 1.10 */
	5, 0x24, 0x06, 0, 1,                            /* CDC union: control 0, data 1 */
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0, /* CDC ethernet: MAC string 4, max segment 1514 */
	6, 0x24, 0x1a, 0x00, 0x01, NAMI_NCM_BM_CAPABILITIES, /* CDC NCM functional: v1.00, caps */
	7, 5, 0x82, 0x03, 16, 0, 9,                     /* ep 0x82 interrupt IN, 16 bytes */
	6, 0x30, 0, 0, 16, 0,                           /* SS ep companion: maxBurst 0, bytesPerInterval 16 */
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x01, 0,             /* data interface 1 alt 0: NTB protocol, 0 eps */
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x01, 0,             /* data interface 1 alt 1: NTB protocol, 2 bulk eps */
	7, 5, 0x81, 0x02, 0x00, 0x04, 0,                /* ep 0x81 bulk IN, 1024 */
	6, 0x30, 3, 0, 0, 0,                            /* SS ep companion: maxBurst 3 (4 packets = 4 KiB) */
	7, 5, 0x01, 0x02, 0x00, 0x04, 0,                /* ep 0x01 bulk OUT, 1024 */
	6, 0x30, 3, 0, 0, 0,                            /* SS ep companion: maxBurst 3 (4 packets = 4 KiB) */
};

/* ---- Little-endian encoding helpers ---- */

static inline uint16_t
nami_ncm_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
nami_ncm_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
nami_ncm_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void
nami_ncm_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint32_t
nami_ncm_align4(uint32_t v)
{
	return (v + 3u) & ~3u;
}

/* ---- GET_NTB_PARAMETERS (28 bytes, Table 6-3) & notifications ---- */

static inline void
nami_ncm_fill_ntb_params(uint8_t out[NAMI_NCM_NTB_PARAMS_LEN], uint32_t ntb_in_max, uint32_t ntb_out_max)
{
	memset(out, 0, NAMI_NCM_NTB_PARAMS_LEN);
	nami_ncm_put16(out + 0, NAMI_NCM_NTB_PARAMS_LEN);       /* wLength = 28 */
	nami_ncm_put16(out + 2, 0x0001u);                       /* bmNtbFormatsSupported: NTB-16 only */
	nami_ncm_put32(out + 4, ntb_in_max);                    /* dwNtbInMaxSize */
	nami_ncm_put16(out + 8, NAMI_NCM_NDP_DIVISOR);          /* wNdpInDivisor = 4 */
	nami_ncm_put16(out + 10, NAMI_NCM_NDP_REMAINDER);       /* wNdpInPayloadRemainder = 0 */
	nami_ncm_put16(out + 12, NAMI_NCM_NDP_ALIGNMENT);       /* wNdpInAlignment = 4 */
	nami_ncm_put16(out + 14, 0u);                           /* wReserved */
	nami_ncm_put32(out + 16, ntb_out_max);                  /* dwNtbOutMaxSize */
	nami_ncm_put16(out + 20, NAMI_NCM_NDP_DIVISOR);         /* wNdpOutDivisor = 4 */
	nami_ncm_put16(out + 22, NAMI_NCM_NDP_REMAINDER);       /* wNdpOutPayloadRemainder = 0 */
	nami_ncm_put16(out + 24, NAMI_NCM_NDP_ALIGNMENT);       /* wNdpOutAlignment = 4 */
	nami_ncm_put16(out + 26, NAMI_NCM_OUT_MAX_DGRAMS);      /* wNtbOutMaxDatagrams = 32 */
}

static inline void
nami_ncm_fill_speed_notify(uint8_t out[16], uint32_t dl_bps, uint32_t ul_bps)
{
	out[0] = 0xa1u;
	out[1] = NAMI_CDC_NOTIFY_SPEED_CHANGE;
	out[2] = 0u; out[3] = 0u;                               /* wValue = 0 */
	out[4] = 0u; out[5] = 0u;                               /* wIndex = 0 (comm interface) */
	out[6] = 8u; out[7] = 0u;                               /* wLength = 8 */
	nami_ncm_put32(out + 8, dl_bps);
	nami_ncm_put32(out + 12, ul_bps);
}

/* ---- Class control request state machine ---- */

struct nami_ncm_ctrl_state {
	uint32_t ntb_cap;               /* device hardware NTB buffer cap (2048..16384) */
	uint32_t ntb_in_max;            /* host-negotiated dwNtbInMaxSize (2048..ntb_cap) */
	uint16_t max_dgram;             /* host-negotiated wMaxDatagramSize (60..1514) */
	uint8_t  host_mac[6];           /* current host MAC (GET/SET_NET_ADDRESS) */
};

static inline void
nami_ncm_ctrl_init(struct nami_ncm_ctrl_state *s, uint32_t ntb_cap, const uint8_t default_host_mac[6])
{
	s->ntb_cap = ntb_cap >= NAMI_NCM_NTB_MIN_SIZE ? ntb_cap : NAMI_NCM_NTB_MIN_SIZE;
	s->ntb_in_max = s->ntb_cap;
	s->max_dgram = NAMI_NCM_MAX_DATAGRAM;
	memcpy(s->host_mac, default_host_mac, 6);
}

/* Reset NTB negotiation parameters per CDC-NCM 1.0 §7.2 (SET_INTERFACE(1,0) / SET_CONFIGURATION / bus reset). */
static inline void
nami_ncm_ctrl_reset_params(struct nami_ncm_ctrl_state *s)
{
	s->ntb_in_max = s->ntb_cap;
	s->max_dgram = NAMI_NCM_MAX_DATAGRAM;
}

/*
 * Handle a CDC-NCM class SETUP packet ((bmRequestType & 0x60) == 0x20).
 * - For IN requests: writes response bytes to data_out and sets *out_len.
 * - For OUT requests with data stage: sets *pending_out_req = bRequest (caller reads OUT data,
 *   then calls nami_ncm_ctrl_out_complete()).
 * - Returns true if accepted, false to stall EP0.
 */
static inline bool
nami_ncm_ctrl_setup(struct nami_ncm_ctrl_state *s,
    uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, uint16_t wLength,
    uint8_t *data_out, uint32_t *out_len, uint8_t *pending_out_req)
{
	*out_len = 0;
	*pending_out_req = 0;

	/* All NCM class requests target communication interface 0. */
	if (wIndex != 0) {
		return false;
	}

	if (bmRequestType == 0xa1u) {   /* Device-to-Host, Class, Interface */
		switch (bRequest) {
		case NAMI_NCM_REQ_GET_NTB_PARAMETERS:
			if (wValue != 0 || wLength == 0) {
				return false;
			}
			nami_ncm_fill_ntb_params(data_out, s->ntb_cap, s->ntb_cap);
			*out_len = NAMI_NCM_NTB_PARAMS_LEN;
			return true;

		case NAMI_NCM_REQ_GET_NET_ADDRESS:
			if (wValue != 0 || wLength < 6) {
				return false;
			}
			memcpy(data_out, s->host_mac, 6);
			*out_len = 6;
			return true;

		case NAMI_NCM_REQ_GET_NTB_FORMAT:
			if (wValue != 0 || wLength < 2) {
				return false;
			}
			nami_ncm_put16(data_out, 0u);   /* 0x0000 = NTB-16 */
			*out_len = 2;
			return true;

		case NAMI_NCM_REQ_GET_NTB_INPUT_SIZE:
			if (wValue != 0 || wLength < 4) {
				return false;
			}
			nami_ncm_put32(data_out, s->ntb_in_max);
			*out_len = 4;
			return true;

		case NAMI_NCM_REQ_GET_MAX_DGRAM_SIZE:
			if (wValue != 0 || wLength < 2) {
				return false;
			}
			nami_ncm_put16(data_out, s->max_dgram);
			*out_len = 2;
			return true;

		case NAMI_NCM_REQ_GET_CRC_MODE:
			if (wValue != 0 || wLength < 2) {
				return false;
			}
			nami_ncm_put16(data_out, 0u);   /* 0x0000 = CRCs not appended */
			*out_len = 2;
			return true;

		default:
			return false;
		}
	}

	if (bmRequestType == 0x21u) {   /* Host-to-Device, Class, Interface */
		switch (bRequest) {
		case NAMI_CDC_REQ_SET_ETH_PKT_FILTER:
			return wLength == 0;

		case NAMI_CDC_REQ_SET_ETH_MCAST:
			if (wLength == 0) {
				return true;
			}
			if (wLength > 64u || (wLength % 6u) != 0u) {
				return false;
			}
			*pending_out_req = bRequest;
			return true;

		case NAMI_NCM_REQ_SET_NET_ADDRESS:
			if (wValue != 0 || wLength != 6u) {
				return false;
			}
			*pending_out_req = bRequest;
			return true;

		case NAMI_NCM_REQ_SET_NTB_FORMAT:
			/* Only NTB-16 (0x0000) is supported. */
			return wValue == 0u && wLength == 0u;

		case NAMI_NCM_REQ_SET_NTB_INPUT_SIZE:
			if (wValue != 0 || wLength != 4u) {
				return false;
			}
			*pending_out_req = bRequest;
			return true;

		case NAMI_NCM_REQ_SET_MAX_DGRAM_SIZE:
			if (wValue != 0 || wLength != 2u) {
				return false;
			}
			*pending_out_req = bRequest;
			return true;

		case NAMI_NCM_REQ_SET_CRC_MODE:
			/* Only CRC disabled (0x0000) is supported. */
			return wValue == 0u && wLength == 0u;

		default:
			return false;
		}
	}

	return false;
}

/* Complete the OUT data stage of a CDC-NCM class request. Returns false to stall EP0. */
static inline bool
nami_ncm_ctrl_out_complete(struct nami_ncm_ctrl_state *s, uint8_t req, const uint8_t *data, uint32_t len)
{
	switch (req) {
	case NAMI_CDC_REQ_SET_ETH_MCAST:
		return true;

	case NAMI_NCM_REQ_SET_NET_ADDRESS:
		if (len < 6u) {
			return false;
		}
		memcpy(s->host_mac, data, 6);
		return true;

	case NAMI_NCM_REQ_SET_NTB_INPUT_SIZE: {
		if (len < 4u) {
			return false;
		}
		uint32_t sz = nami_ncm_le32(data);
		if (sz < NAMI_NCM_NTB_MIN_SIZE) {
			return false;
		}
		if (sz > s->ntb_cap) {
			sz = s->ntb_cap;
		}
		s->ntb_in_max = sz;
		return true;
	}

	case NAMI_NCM_REQ_SET_MAX_DGRAM_SIZE: {
		if (len < 2u) {
			return false;
		}
		uint16_t sz = nami_ncm_le16(data);
		if (sz < NAMI_NCM_MIN_DATAGRAM || sz > NAMI_NCM_MAX_DATAGRAM) {
			return false;
		}
		s->max_dgram = sz;
		return true;
	}

	default:
		return false;
	}
}

/* ---- NTB-16 TX builder (Device -> Host) ---- */

/*
 * Streams 1..NAMI_NCM_TX_MAX_DGRAMS Ethernet frames directly into a caller-provided NTB buffer:
 *   [0 .. 11]           NTH16 ("NCMH", written in finish())
 *   [12 .. ndp_off-1]   4-byte-aligned datagrams (zero extra copy)
 *   [ndp_off .. end-1]  NDP16 ("NCM0" + count entries + 4B zero terminator)
 *   [end .. total-1]    Optional 4-byte zero pad whenever (end % 64) == 0 so every USB bulk-IN
 *                       NTB ends with a short packet at FS (64), HS (512), and SS (1024) —
 *                       eliminating ZLP transfers on DWC3.
 */
struct nami_ncm_tx_builder {
	uint8_t *buf;
	uint32_t cap;
	uint32_t pos;
	uint16_t seq;
	uint16_t count;
	uint16_t d_off[NAMI_NCM_TX_MAX_DGRAMS];
	uint16_t d_len[NAMI_NCM_TX_MAX_DGRAMS];
};

static inline void
nami_ncm_tx_begin(struct nami_ncm_tx_builder *b, uint8_t *buf, uint32_t cap, uint16_t seq)
{
	b->buf = buf;
	b->cap = cap > 0xffffu ? 0xffffu : cap;
	b->pos = NAMI_NCM_NTH16_LEN;            /* 12: already 4-byte aligned */
	b->seq = seq;
	b->count = 0;
}

static inline bool
nami_ncm_tx_can_fit(const struct nami_ncm_tx_builder *b, uint32_t frame_len)
{
	if (b->count >= NAMI_NCM_TX_MAX_DGRAMS || frame_len == 0u || frame_len > NAMI_NCM_MAX_DATAGRAM) {
		return false;
	}
	uint32_t next_pos = nami_ncm_align4(b->pos + frame_len);
	uint32_t ndp_len = NAMI_NCM_NDP16_HDR_LEN + 4u * ((uint32_t)b->count + 2u);
	uint32_t end = next_pos + ndp_len;
	/* Reserve 4 bytes when end is a multiple of 64 (covers FS 64, HS 512, SS 1024) to avoid ZLP. */
	uint32_t padded = ((end & 63u) == 0u) ? (end + 4u) : end;
	return padded <= b->cap;
}

static inline uint8_t *
nami_ncm_tx_dst(const struct nami_ncm_tx_builder *b)
{
	return b->buf + b->pos;
}

static inline bool
nami_ncm_tx_commit(struct nami_ncm_tx_builder *b, uint32_t frame_len)
{
	if (!nami_ncm_tx_can_fit(b, frame_len)) {
		return false;
	}
	b->d_off[b->count] = (uint16_t)b->pos;
	b->d_len[b->count] = (uint16_t)frame_len;
	uint32_t next_pos = nami_ncm_align4(b->pos + frame_len);
	for (uint32_t i = b->pos + frame_len; i < next_pos; i++) {
		b->buf[i] = 0u;
	}
	b->pos = next_pos;
	b->count++;
	return true;
}

static inline bool
nami_ncm_tx_add(struct nami_ncm_tx_builder *b, const uint8_t *frame, uint32_t frame_len)
{
	if (!nami_ncm_tx_can_fit(b, frame_len)) {
		return false;
	}
	memcpy(b->buf + b->pos, frame, frame_len);
	return nami_ncm_tx_commit(b, frame_len);
}

static inline uint32_t
nami_ncm_tx_finish(struct nami_ncm_tx_builder *b)
{
	if (b->count == 0u) {
		return 0u;
	}
	uint32_t ndp_off = b->pos;
	uint32_t ndp_len = NAMI_NCM_NDP16_HDR_LEN + 4u * ((uint32_t)b->count + 1u);
	uint8_t *ndp = b->buf + ndp_off;

	/* NDP16 header ("NCM0") */
	nami_ncm_put32(ndp + 0, NAMI_NCM_NDP16_SIG_NOCRC);
	nami_ncm_put16(ndp + 4, (uint16_t)ndp_len);
	nami_ncm_put16(ndp + 6, 0u);            /* wNextNdpIndex = 0 */
	for (uint16_t i = 0; i < b->count; i++) {
		nami_ncm_put16(ndp + 8u + 4u * i, b->d_off[i]);
		nami_ncm_put16(ndp + 10u + 4u * i, b->d_len[i]);
	}
	/* Mandatory null terminator entry */
	nami_ncm_put16(ndp + 8u + 4u * b->count, 0u);
	nami_ncm_put16(ndp + 10u + 4u * b->count, 0u);

	uint32_t total = ndp_off + ndp_len;
	if ((total & 63u) == 0u && total + 4u <= b->cap) {
		memset(b->buf + total, 0, 4u);
		total += 4u;
	}

	/* NTH16 header ("NCMH") */
	nami_ncm_put32(b->buf + 0, NAMI_NCM_NTH16_SIG);
	nami_ncm_put16(b->buf + 4, NAMI_NCM_NTH16_LEN);
	nami_ncm_put16(b->buf + 6, b->seq);
	nami_ncm_put16(b->buf + 8, (uint16_t)total);
	nami_ncm_put16(b->buf + 10, (uint16_t)ndp_off);
	return total;
}

/* Convenience helper for single-frame TX (e.g. polled netlog in interrupt/panic context). */
static inline uint32_t
nami_ncm_pack_one(uint8_t *ntb, uint32_t cap, uint16_t seq, const uint8_t *frame, uint32_t frame_len)
{
	struct nami_ncm_tx_builder b;
	nami_ncm_tx_begin(&b, ntb, cap, seq);
	if (!nami_ncm_tx_can_fit(&b, frame_len)) {
		return 0u;
	}
	if (frame != ntb + NAMI_NCM_NTH16_LEN) {
		memmove(ntb + NAMI_NCM_NTH16_LEN, frame, frame_len);
	}
	(void)nami_ncm_tx_commit(&b, frame_len);
	return nami_ncm_tx_finish(&b);
}

/* ---- NTB-16 RX unpacker (Host -> Device) ---- */

typedef void (*nami_ncm_rx_fn)(void *ctx, const uint8_t *dgram, uint32_t len);

/*
 * Parse an incoming NTB-16 buffer and invoke cb() for each valid Ethernet datagram.
 * Returns:
 *   >= 0  number of datagrams delivered (0 for ZLP or empty NTB)
 *   -1    truncated / short header
 *   -2    invalid NTH16 signature, header length, or wBlockLength
 *   -3    invalid NDP16 offset, signature, length, or cycle
 *   -4    out-of-bounds or invalid-length datagram entry
 */
static inline int
nami_ncm_unpack(const uint8_t *buf, uint32_t buf_len, nami_ncm_rx_fn cb, void *ctx)
{
	if (buf_len == 0u) {
		return 0;                       /* ZLP: cleanly ignored */
	}
	if (buf == NULL || buf_len < NAMI_NCM_NTH16_LEN) {
		return -1;
	}

	uint32_t sig = nami_ncm_le32(buf + 0);
	uint16_t hdr_len = nami_ncm_le16(buf + 4);
	uint16_t blk_len = nami_ncm_le16(buf + 8);
	uint16_t ndp_off = nami_ncm_le16(buf + 10);

	if (sig != NAMI_NCM_NTH16_SIG || hdr_len != NAMI_NCM_NTH16_LEN) {
		return -2;
	}

	/* Per CDC-NCM 1.0 §3.3.1, wBlockLength == 0 means NTB ends at the USB short packet. */
	uint32_t eff_len = (blk_len == 0u) ? buf_len : (uint32_t)blk_len;
	if (eff_len < NAMI_NCM_NTH16_LEN || eff_len > buf_len || eff_len > 0xffffu) {
		return -2;
	}

	if (ndp_off == 0u) {
		return 0;                       /* empty NTB with no NDP */
	}

	uint16_t seen[NAMI_NCM_MAX_NDPS];
	unsigned nseen = 0;
	int delivered = 0;

	while (ndp_off != 0u) {
		if (nseen >= NAMI_NCM_MAX_NDPS) {
			return -3;
		}
		for (unsigned i = 0; i < nseen; i++) {
			if (seen[i] == ndp_off) {
				return -3;      /* NDP cycle */
			}
		}
		seen[nseen++] = ndp_off;

		if ((uint32_t)ndp_off < NAMI_NCM_NTH16_LEN ||
		    (ndp_off & 3u) != 0u ||
		    (uint32_t)ndp_off + NAMI_NCM_NDP16_MIN_LEN > eff_len) {
			return -3;
		}

		const uint8_t *ndp = buf + ndp_off;
		uint32_t ndp_sig = nami_ncm_le32(ndp + 0);
		uint16_t ndp_len = nami_ncm_le16(ndp + 4);
		uint16_t next_ndp = nami_ncm_le16(ndp + 6);

		if (ndp_sig != NAMI_NCM_NDP16_SIG_NOCRC ||
		    ndp_len < NAMI_NCM_NDP16_MIN_LEN ||
		    (ndp_len & 3u) != 0u ||
		    (uint32_t)ndp_off + (uint32_t)ndp_len > eff_len) {
			return -3;
		}

		/* Walk 4-byte (wDatagramIndex, wDatagramLength) pairs until (0, 0) terminator. */
		for (uint32_t off = NAMI_NCM_NDP16_HDR_LEN; off + 4u <= (uint32_t)ndp_len; off += 4u) {
			uint16_t d_off = nami_ncm_le16(ndp + off);
			uint16_t d_len = nami_ncm_le16(ndp + off + 2u);
			if (d_off == 0u && d_len == 0u) {
				break;
			}
			if (d_off == 0u || d_len == 0u) {
				continue;       /* null slot per CDC-NCM 1.0 §3.2.2 */
			}
			if ((uint32_t)d_off < NAMI_NCM_NTH16_LEN ||
			    (uint32_t)d_off + (uint32_t)d_len > eff_len ||
			    d_len < NAMI_NCM_ETH_HDR_LEN ||
			    d_len > NAMI_NCM_ETH_MAX_LEN) {
				return -4;
			}
			if (cb != NULL) {
				cb(ctx, buf + d_off, d_len);
			}
			delivered++;
		}

		ndp_off = next_ndp;
	}

	return delivered;
}

#endif /* _NAMI_USB_NCM_H_ */
