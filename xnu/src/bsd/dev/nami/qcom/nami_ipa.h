/*
 * redfin 1076 (P4 M3a): the kernel IPA v4.7 / GSI data path (port of wland ipa.c meminit, ipagsi.c p2early/p2late,
 * ipaqmi.c, cell.c DPM Open Port). Boot-arg sweetbb & 0x10 (SBB_DATA); see sweet_ipa.c.
 */
#ifndef _SWEET_IPA_H_
#define _SWEET_IPA_H_
#include <stdint.h>
#include <stdbool.h>
#include <sys/cdefs.h>

#define SWEET_IPA_SRV_PORT      0x4600u /* our IPA QMI service 0x31/1 on the kernel's modem QRTR */
#define SWEET_IPA_CLI_PORT      0x4601u /* our client port: INIT_DRIVER / FILTER_INSTALLED_NOTIF to 0x31/2, DPM Open Port */

/*
 * IPA / GSI hardware-version descriptor (SYS-15), keyed by IPA_COMP_HW_VERSION.
 * Adding another IPA generation (e.g. 4.2, 4.5, 4.9, 4.11) is a pure table entry
 * in sweet_ipa.c; unlisted versions fail closed without writing IPA/GSI registers.
 */
struct nami_ipa_data {
	uint32_t hw_version;
	const char *ver_name;
	bool silicon_verified;          /* true only for IPA versions verified on NamiOS silicon */
	/* MMIO windows */
	uint32_t reg_size;
	uint32_t shared_off;
	uint32_t shared_map_size;
	uint32_t shared_window_size;
	uint32_t smem_expect_base;
	uint32_t smem_expect_size;
	uint32_t gsi_ee0_lo;
	uint32_t gsi_ee0_hi;
	uint32_t gsi_ee1_ch_base;
	uint32_t gsi_ch_stride;
	uint32_t ep_base;
	uint32_t ep_stride;
	/* GSI channels / event ring / IPA endpoints */
	uint32_t ch_mdm_tx;
	uint32_t ch_mdm_rx;
	uint32_t ev_shared;
	uint32_t ep_mdm_tx;
	uint32_t ep_mdm_rx;
	uint32_t ep_modem_ap_rx;
	uint32_t tlv_mdm_tx;
	uint32_t tlv_mdm_rx;
	uint32_t ev_cnt;
	uint32_t tx_tre_cnt;
	uint32_t rx_tre_cnt;
	uint32_t tx_rsrc_grp;
	uint32_t rx_rsrc_grp;
	uint32_t tx_seq_val;
	/* Filter/route SRAM partition map */
	uint32_t flt_ep_bitmap;
	uint32_t flt_slots;
	uint32_t rt_slots;
	uint32_t flt_rt_tbl_bytes;
	uint32_t route_max_idx;
	uint32_t sram_zero_start;
	uint32_t sram_zero_end;
	uint32_t v4_flt_hash;
	uint32_t v4_flt_nhash;
	uint32_t v6_flt_hash;
	uint32_t v6_flt_nhash;
	uint32_t v4_rt_hash;
	uint32_t v4_rt_nhash;
	uint32_t v6_rt_hash;
	uint32_t v6_rt_nhash;
	uint32_t hdr_off;
	uint32_t hdr_size;
	uint32_t mdm_hdr_size;
	uint32_t proc_ctx_off;
	uint32_t proc_ctx_size;
	uint32_t stats_quota_off;
	uint32_t stats_quota_size;
	uint32_t stats_drop_off;
	uint32_t stats_drop_size;
	uint32_t modem_mem_off;
	uint32_t modem_mem_size;
	const uint32_t *canaries;
	uint32_t ncanaries;
	/* Timer & flush config */
	uint32_t qtime_ts_cfg;
	uint32_t qtime_pulse_gran;
	uint32_t filt_rout_hash_flush_mask;
};

__BEGIN_DECLS
const struct nami_ipa_data *nami_ipa_lookup(uint32_t hw_version);
void sweet_ipa_init(void);              /* sweet_bb_init, only with sweetbb & 0x10 */
static inline bool
sweet_ipa_port(uint32_t port)
{
	return port == SWEET_IPA_SRV_PORT || port == SWEET_IPA_CLI_PORT;
}
/* a QRTR packet to one of our ports (sweet_bb.c qrtr_in, ml_lock held: it only queues a copy) */
void sweet_ipa_qrtr_in(uint32_t type, uint32_t src_node, uint32_t src_port, uint32_t dst_port, uint32_t confirm,
    const uint8_t *d, uint32_t n);
/* 1 when the data plane is ready (kern.sweet_ipa_state 3: INIT_COMPLETE sent + DPM port open); the QMI router may hold
 * WDS StartNetworkInterface until then. Lock-free, never blocks. */
int sweet_ipa_ready(void);
/* optional, for the router / PDP manager: a call came up (or went) on mux; gw = the call's IPv4 gateway (network order,
 * 0 = unknown) for the keep-alive. Arms the RX join like the first packet does; up 0 forgets the mux's gateway (1080).
 * Called by the QMI router (sweet_qmux.c, 1080) when CommCenter's calls come and go. */
void sweet_ipa_call(uint32_t mux, int up, uint32_t gw);
/* TEL-09: clear a mux's IPv4 keep-alive gateway when IPv4 disconnects while a dual-stack IPv6 handle stays up. */
void sweet_ipa_clear_gw(uint32_t mux);
/* TEL-06 (sweet_ims.c): start the data plane now, before any call, and receive after 2 s (Android has its pipes running
 * before the first call too). True when it runs; never blocks: ask again. */
bool sweet_ipa_prepare(void);
/* TEL-07: reverse-IP mux (18..21) RX/TX hooks for IWLAN/WFC offload */
typedef void (*sweet_ipa_rev_rx_fn)(uint8_t mux, const uint8_t *ip, uint32_t len);
void sweet_ipa_set_rev_rx(sweet_ipa_rev_rx_fn fn);
int sweet_ipa_tx_raw(uint8_t mux, const uint8_t *ip, uint32_t len);
int sweet_ipa_boot(int phase);          /* Phase 1: in-kernel trigger identical to sysctl kern.sweet_ipa_up */
void sweet_ipa_status(int *state_out, int *drv_out);
__END_DECLS
#endif
