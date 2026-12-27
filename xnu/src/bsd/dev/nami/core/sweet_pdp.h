/*
 * NamiOS cellular raw-IP data-plane contract (redfin 1075, SYS-22).
 *
 * Exposes iOS's cellular BSD interfaces pdp_ip0..pdp_ip7 (IFT_CELLULAR /
 * IFNET_FAMILY_CELLULAR, raw IPv4/IPv6 with no L2 header) to any modem
 * data-plane driver (Qualcomm IPA/QMAP, USB MBIM, CDC-NCM/AT, SIPC, etc.).
 *
 * Each pdp_ip unit (0..SWEET_PDP_NUNITS-1) maps to an 8-bit vendor-neutral
 * bearer/mux channel ID (0..255, default unit + 1):
 *   - On Qualcomm IPA/QMAP: the QMAP mux ID.
 *   - On USB MBIM: the MBIM SessionId.
 *   - On AT / CDC-NCM / SIPC modems: the PDP context / channel ID.
 *
 * Driver-to-core contract (thread context only; never primary IRQ or spinlock):
 *   1. Enable via NAMI_BB_DATA in nami_bb_ops.flags() (or sweet_pdp_enable()).
 *   2. Register TX hook via sweet_pdp_set_output(fn); fn(unit, mux, m) owns m
 *      on every path (must free or forward it) and returns 0 when accepted.
 *   3. Update bearer link state via sweet_pdp_link(unit, up) and dynamic
 *      unit<->channel bindings via sweet_pdp_set_mux(unit, mux).
 *   4. Deliver received raw IPv4/IPv6 packets via sweet_pdp_input(unit |
 *      SWEET_PDP_BY_MUX(mux), m), which always consumes m.
 */
#ifndef _SWEET_PDP_H_
#define _SWEET_PDP_H_

#include <stdbool.h>
#include <sys/kpi_mbuf.h>
#include "nami_baseband.h"

#define SWEET_PDP_SBB_BIT       NAMI_BB_DATA    /* baseband data-plane capability bit (0x10) */
#define SWEET_PDP_NUNITS        8u
#define SWEET_PDP_MUX_FLAG      0x100u
#define SWEET_PDP_BY_MUX(mux)   (SWEET_PDP_MUX_FLAG | ((mux) & 0xffu))

__BEGIN_DECLS
/* fn owns m on every path (frees it or hands it on); returns 0 when the packet was taken for sending */
typedef int (*sweet_pdp_output_fn)(uint32_t unit, uint32_t mux, mbuf_t m);

bool sweet_pdp_enabled(void);
void sweet_pdp_enable(void);                            /* explicit enable for non-sweetbb data drivers */
void sweet_pdp_publish(void);                           /* SweetABP publish: creates pdp_ip0..7 once */
int  sweet_pdp_input(uint32_t unit_or_mux, mbuf_t m);   /* always consumes m */
void sweet_pdp_set_output(sweet_pdp_output_fn fn);      /* NULL = drop (counted) */
int  sweet_pdp_link(uint32_t unit, int up);
void sweet_pdp_block(uint32_t index, int on);           /* AppleIPAppender blockPDPTraffic */
void sweet_pdp_unblock_all(void);
int  sweet_pdp_mux_unit(uint32_t mux);                  /* unit carrying bearer/mux channel id mux, -1 none */
int  sweet_pdp_set_mux(uint32_t unit, uint32_t mux);    /* bind pdp_ip<unit> to bearer/mux channel id */
__END_DECLS

#endif
