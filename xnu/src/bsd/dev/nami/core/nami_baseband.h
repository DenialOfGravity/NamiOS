/*
 * NamiOS vendor-neutral baseband control-plane contract (SYS-12 step 5, SYS-22).
 *
 * iOS telephony userland (CommCenter, ABM, locationd) talks to the baseband
 * through core/sweet_abp.c + iokit/Kernel/arm/nami/SweetABP.cpp (AppleBasebandPCI
 * control pipes) and core/sweet_pdp.c (raw IPv4/IPv6 cellular data interfaces
 * pdp_ip0..7).
 *
 * Driver-to-core contract:
 *   1. A baseband transport driver (Qualcomm MPSS/QRTR/QMI, AT, MBIM, or ARI
 *      bridge) registers its struct nami_bb_ops once at startup (rank 185,
 *      before core/sweet_abp.c at rank 190) via nami_bb_register().
 *   2. Core queries active capability flags (NAMI_BB_*), modem link readiness
 *      (NAMI_BB_LINK_DOWN / _INIT / _UP), and forwards CommCenter control-pipe
 *      records (NAMI_BB_MSG_*) via nami_bb_c2w().
 *   3. The driver delivers modem-to-host control frames back to CommCenter via
 *      SweetABPDeliver() and reports control-plane readiness via
 *      sweet_abp_set_ready().
 *   4. Cellular IP data bearers are plumbed separately through core/sweet_pdp.h
 *      (raw IP mbufs keyed by unit 0..7 or 8-bit bearer/mux channel ID).
 *   5. When no baseband driver is present, flags() returns 0, link_state()
 *      returns NAMI_BB_LINK_DOWN, and c2w() is a no-op.
 */
#ifndef _NAMI_BASEBAND_H_
#define _NAMI_BASEBAND_H_

#include <stdbool.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Baseband capability / feature flags reported by the active modem driver. */
#define NAMI_BB_LINK      0x01u  /* modem control link transport active */
#define NAMI_BB_CTRL      0x02u  /* in-kernel control-plane router handles pipes (vs /dev/abpbridge) */
#define NAMI_BB_QMUX      NAMI_BB_CTRL /* legacy alias for NAMI_BB_CTRL */
#define NAMI_BB_SVC       0x04u  /* in-kernel modem AP support services */
#define NAMI_BB_BOOT      0x08u  /* in-kernel modem subsystem boot */
#define NAMI_BB_DATA      0x10u  /* cellular IP data plane (pdp_ip0..7) enabled */
#define NAMI_BB_REALBOOT  0x40u  /* run real ABM bootup handshake instead of shouldBoot=0 */

/* Vendor-neutral modem link states returned by nami_bb_link_state(). */
#define NAMI_BB_LINK_DOWN 0      /* modem link inactive / resetting */
#define NAMI_BB_LINK_INIT 1      /* transport handshake in progress */
#define NAMI_BB_LINK_UP   2      /* control plane ready for traffic */

/* Logical AppleBasebandPCI control pipes and message types passed to c2w(). */
#define NAMI_BB_PIPE_CTRL0 0u    /* primary control pipe (qmux1) */
#define NAMI_BB_PIPE_CTRL1 1u    /* secondary control pipe (qmux2) */

#define NAMI_BB_MSG_DATA   0u    /* control payload frame */
#define NAMI_BB_MSG_OPEN   1u    /* session opened */
#define NAMI_BB_MSG_CLOSE  2u    /* session closed */
#define NAMI_BB_MSG_START  3u    /* pipe started */
#define NAMI_BB_MSG_ABORT  4u    /* pending reads aborted */

/* Native wire protocol spoken by the registered baseband driver. */
enum nami_bb_proto {
	NAMI_BB_PROTO_NONE     = 0,
	NAMI_BB_PROTO_QMI_QMUX = 1, /* Qualcomm QMI over QRTR/QMUX */
	NAMI_BB_PROTO_AT       = 2, /* 3GPP AT command modem */
	NAMI_BB_PROTO_MBIM     = 3, /* USB CDC-MBIM modem */
	NAMI_BB_PROTO_ARI      = 4, /* Intel ARI modem */
	NAMI_BB_PROTO_OTHER    = 5,
};

#define NAMI_BB_OPS_ABI_VERSION 1u

struct nami_bb_ops {
	NAMI_ABI_HEADER;
	const char *name;        /* optional human-readable driver name (e.g. "qcom-mpss-qrtr") */
	uint32_t    proto;       /* enum nami_bb_proto */
	uint32_t (*flags)(void);
	void     (*c2w)(unsigned pipe, uint32_t sess, unsigned type, const void *data, uint32_t len);
	int      (*link_state)(void);
};

/* Core -> driver registry and dispatch */
int         nami_bb_register(const struct nami_bb_ops *ops);
uint32_t    nami_bb_flags(void);
void        nami_bb_c2w(unsigned pipe, uint32_t sess, unsigned type, const void *data, uint32_t len);
int         nami_bb_link_state(void);
const char *nami_bb_driver_name(void);
uint32_t    nami_bb_proto(void);

/* Driver -> core reverse callbacks (implemented in core/sweet_abp.c and iokit/SweetABP.cpp) */
int         SweetABPDeliver(unsigned pipe, uint32_t sess, const void *data, uint32_t len);
void        SweetABPBasebandMessage(uint32_t code);
int         SweetABPPublish(bool on, const char *why);
void        sweet_abp_set_ready(bool ready, const char *why);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_BASEBAND_H_ */
