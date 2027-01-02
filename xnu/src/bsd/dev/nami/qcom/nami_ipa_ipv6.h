/*
 * TEL-09 Part A: Pure C11 helpers for cellular IPv4/IPv6 TX packet validation,
 * QMAP v5 header encoding, IPv4 keep-alive state preservation, and dual-stack
 * QMI WDS IP-family / GetRuntimeSettings (0x002d) / mux handle lifecycle logic.
 *
 * Dual-compilable: included by nami_ipa.c and nami_qmux.c inside portable
 * QcomModemIPA.kext AND directly by host ASan+UBSan unit tests in
 * tools/tests/test_tel09_cellular_ipv6.py.
 */
#ifndef _NAMI_IPA_IPV6_H_
#define _NAMI_IPA_IPV6_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define NAMI_IPA_QMAP_HDR_LEN           4u
#define NAMI_IPA_QMAP5_CSUM_HDR_LEN     4u
#define NAMI_IPA_QMAP5_TOTAL_HDR_LEN    (NAMI_IPA_QMAP_HDR_LEN + NAMI_IPA_QMAP5_CSUM_HDR_LEN)
#define NAMI_IPA_TX_CAP_DEFAULT         2048u
#define NAMI_IPA_TX_MAX_PAYLOAD         (NAMI_IPA_TX_CAP_DEFAULT - NAMI_IPA_QMAP5_TOTAL_HDR_LEN)
#define NAMI_IPA_IPV4_MIN_LEN           20u
#define NAMI_IPA_IPV6_MIN_LEN           40u

/* QMI WDS IP-family values (WDS 0x004d TLV 0x01 / WDS 0x0020 TLV 0x19) */
#define NAMI_WDS_IP_UNKNOWN             0u
#define NAMI_WDS_IP_V4                  4u
#define NAMI_WDS_IP_V6                  6u

/* QMI WDS TLV IDs relevant to dual-stack IPv4/IPv6 handling */
#define NAMI_WDS_TLV_SET_IP_FAM         0x01u   /* WDS 0x004d SetClientIPFamilyPref */
#define NAMI_WDS_TLV_START_IP_FAM       0x19u   /* WDS 0x0020 StartNetworkInterface */
#define NAMI_WDS_TLV_IPV4_GW            0x20u   /* WDS 0x002d IPv4 gateway (4 B LE) */
#define NAMI_WDS_TLV_IPV6_ADDR          0x25u   /* WDS 0x002d IPv6 addr + prefix (17 B) */
#define NAMI_WDS_TLV_IPV6_GW            0x26u   /* WDS 0x002d IPv6 gateway + prefix (17 B) */
#define NAMI_WDS_IPV6_TLV_MIN_LEN       17u

enum nami_ipa_tx_verdict {
	NAMI_IPA_TX_OK_V4 = 0,
	NAMI_IPA_TX_OK_V6 = 1,
	NAMI_IPA_TX_DROP_SIZE = 2,
	NAMI_IPA_TX_DROP_AF = 3,
};

/*
 * Classify an outbound raw IP packet for IPA QMAP v5 TX encapsulation.
 * Accepts IPv4 (len >= 20) and IPv6 (len >= 40) up to max_payload bytes.
 * Truncated IPv4 (<20), truncated IPv6 (<40), or oversized (>max_payload)
 * packets return NAMI_IPA_TX_DROP_SIZE; non-IPv4/IPv6 versions return
 * NAMI_IPA_TX_DROP_AF.
 */
static inline enum nami_ipa_tx_verdict
nami_ipa_tx_classify(const uint8_t *hdr, size_t pkt_len, size_t max_payload)
{
	if (hdr == NULL || pkt_len < NAMI_IPA_IPV4_MIN_LEN || pkt_len > max_payload) {
		return NAMI_IPA_TX_DROP_SIZE;
	}
	uint8_t ver = (uint8_t)(hdr[0] >> 4);
	if (ver == 4u) {
		return NAMI_IPA_TX_OK_V4;
	}
	if (ver == 6u) {
		if (pkt_len < NAMI_IPA_IPV6_MIN_LEN) {
			return NAMI_IPA_TX_DROP_SIZE;
		}
		return NAMI_IPA_TX_OK_V6;
	}
	return NAMI_IPA_TX_DROP_AF;
}

/*
 * Validate an inbound raw IP packet deaggregated from a QMAP frame.
 */
static inline bool
nami_ipa_rx_valid(const uint8_t *ip, uint32_t n, uint8_t *ver_out)
{
	if (ip == NULL || n == 0u) {
		return false;
	}
	uint8_t v = (uint8_t)(ip[0] >> 4);
	if ((v == 4u && n >= NAMI_IPA_IPV4_MIN_LEN) ||
	    (v == 6u && n >= NAMI_IPA_IPV6_MIN_LEN)) {
		if (ver_out != NULL) {
			*ver_out = v;
		}
		return true;
	}
	return false;
}

/*
 * Encode the 8-byte QMAP v5 data + checksum-offload header for either IPv4 or
 * IPv6 TX packets. Checksum offload is left disabled (bit 0 = 0) because the
 * AP network stack already supplies software checksums for both v4 and v6.
 */
static inline void
nami_ipa_qmap5_encode_hdr(uint8_t out_hdr[NAMI_IPA_QMAP5_TOTAL_HDR_LEN],
    uint8_t mux, uint16_t pkt_len)
{
	out_hdr[0] = 0x40u;                     /* CD=0 (data), NEXT_HDR=1 (QMAP v5), PAD=0 */
	out_hdr[1] = mux;
	out_hdr[2] = (uint8_t)(pkt_len >> 8);
	out_hdr[3] = (uint8_t)(pkt_len & 0xffu);
	out_hdr[4] = (uint8_t)(2u << 1);        /* CSUM_OFFLOAD header type (2), offload_en=0 */
	out_hdr[5] = 0u;
	out_hdr[6] = 0u;
	out_hdr[7] = 0u;
}

/*
 * Update IPA keep-alive state on an accepted TX packet.
 * Strictly guards IPv4 source address / mux capture behind NAMI_IPA_TX_OK_V4
 * so IPv6 TX packets never corrupt the IPv4 ICMP keep-alive state while still
 * recording uplink activity (last_ul_ms, keep_slept).
 */
static inline void
nami_ipa_keepalive_on_tx(uint32_t *keep_ip, uint32_t *keep_mux,
    uint64_t *last_ul_ms, volatile bool *keep_slept,
    enum nami_ipa_tx_verdict verdict, const uint8_t *hdr,
    uint32_t mux, uint64_t now_ms)
{
	if (verdict == NAMI_IPA_TX_OK_V4 && hdr != NULL) {
		if (keep_ip != NULL) {
			memcpy(keep_ip, hdr + 12, 4);
		}
		if (keep_mux != NULL) {
			*keep_mux = mux & 0xffu;
		}
	}
	if (last_ul_ms != NULL) {
		*last_ul_ms = now_ms;
	}
	if (keep_slept != NULL) {
		*keep_slept = false;
	}
}

/* Bounds-checked QMI TLV lookup helper (3-byte header: u8 id, u16 le len). */
static inline const uint8_t *
nami_wds_tlv_find(const uint8_t *tl, uint32_t tn, uint8_t id, uint32_t *len_out)
{
	if (tl == NULL) {
		return NULL;
	}
	for (uint32_t k = 0; k + 3u <= tn;) {
		uint32_t l = (uint32_t)tl[k + 1] | ((uint32_t)tl[k + 2] << 8);
		if (k + 3u + l > tn) {
			break;
		}
		if (tl[k] == id) {
			if (len_out != NULL) {
				*len_out = l;
			}
			return tl + k + 3u;
		}
		k += 3u + l;
	}
	return NULL;
}

/*
 * Parse a 1-byte QMI WDS IP-family preference TLV (0x01 in WDS 0x004d
 * SetClientIPFamilyPref or 0x19 in WDS 0x0020 StartNetworkInterface).
 * Returns NAMI_WDS_IP_V4 (4), NAMI_WDS_IP_V6 (6), or NAMI_WDS_IP_UNKNOWN (0).
 */
static inline uint8_t
nami_wds_parse_ip_family_tlv(const uint8_t *tl, uint32_t tn, uint8_t tlv_id)
{
	uint32_t l = 0;
	const uint8_t *p = nami_wds_tlv_find(tl, tn, tlv_id, &l);
	if (p == NULL || l < 1u) {
		return NAMI_WDS_IP_UNKNOWN;
	}
	if (p[0] == NAMI_WDS_IP_V4 || p[0] == NAMI_WDS_IP_V6) {
		return p[0];
	}
	return NAMI_WDS_IP_UNKNOWN;
}

struct nami_wds_runtime_info {
	bool has_v4_gw;
	uint32_t v4_gw_be;              /* network byte order (matches d_gw_known) */
	bool has_v6_addr;
	uint8_t v6_prefix_len;
	bool has_v6_gw;
	uint8_t v6_gw_prefix_len;
};

/*
 * Parse IPv4 gateway (TLV 0x20) and IPv6 address/gateway (TLVs 0x25/0x26) from
 * a QMI WDS GetRuntimeSettings (0x002d) response TLV payload. Supports IPv4-only,
 * IPv6-only, and dual-stack responses without mutual exclusion.
 */
static inline void
nami_wds_parse_runtime_settings(const uint8_t *tl, uint32_t tn,
    struct nami_wds_runtime_info *out)
{
	memset(out, 0, sizeof(*out));
	uint32_t l = 0;
	const uint8_t *p = nami_wds_tlv_find(tl, tn, NAMI_WDS_TLV_IPV4_GW, &l);
	if (p != NULL && l >= 4u) {
		uint8_t be[4] = { p[3], p[2], p[1], p[0] };
		memcpy(&out->v4_gw_be, be, 4);
		out->has_v4_gw = true;
	}
	l = 0;
	p = nami_wds_tlv_find(tl, tn, NAMI_WDS_TLV_IPV6_ADDR, &l);
	if (p != NULL && l >= NAMI_WDS_IPV6_TLV_MIN_LEN) {
		out->has_v6_addr = true;
		out->v6_prefix_len = p[16];
	}
	l = 0;
	p = nami_wds_tlv_find(tl, tn, NAMI_WDS_TLV_IPV6_GW, &l);
	if (p != NULL && l >= NAMI_WDS_IPV6_TLV_MIN_LEN) {
		out->has_v6_gw = true;
		out->v6_gw_prefix_len = p[16];
	}
}

/*
 * Decide whether d_call_up() should arm the 2 s IPv4 gateway wait timer
 * (which fires a router-originated IPv4 WDS 0x002d if CommCenter doesn't).
 * IPv6 WDS clients never carry an IPv4 gateway, so they must never arm it.
 */
static inline bool
nami_wds_should_arm_v4_gw_wait(uint8_t ip_family, uint8_t cur_gw_state, uint32_t mux_v4_gw)
{
	if (ip_family == NAMI_WDS_IP_V6) {
		return false;
	}
	return (cur_gw_state != 3u) || (mux_v4_gw == 0u);
}

enum nami_wds_mux_action {
	NAMI_WDS_MUX_KEEP_ALL = 0,      /* sibling handles remain; keep link and IPv4 gw */
	NAMI_WDS_MUX_CLEAR_V4_GW = 1,   /* IPv6 handle(s) remain, IPv4 gone; keep link, clear stale IPv4 gw */
	NAMI_WDS_MUX_LINK_DOWN = 2,     /* zero handles left; tear down link and IPA call */
};

/*
 * Decide dual-stack mux teardown action after removing a handle on mux.
 */
static inline enum nami_wds_mux_action
nami_wds_mux_teardown_action(int total_handles, int v4_handles, uint32_t cur_v4_gw)
{
	if (total_handles <= 0) {
		return NAMI_WDS_MUX_LINK_DOWN;
	}
	if (cur_v4_gw != 0u && v4_handles <= 0) {
		return NAMI_WDS_MUX_CLEAR_V4_GW;
	}
	return NAMI_WDS_MUX_KEEP_ALL;
}

#endif /* _NAMI_IPA_IPV6_H_ */
