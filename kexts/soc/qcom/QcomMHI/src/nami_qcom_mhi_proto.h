/*
 * nami_qcom_mhi_proto.h — Qualcomm MHI v1.0 protocol wire definitions, MMIO
 * register map, BHI/BHIe staging descriptors, ring math, and ath11k PCIe
 * Wi-Fi endpoint descriptors (SYS-77 Stage 1).
 *
 * Grounded in upstream Linux (torvalds/linux v6.14):
 *   - drivers/bus/mhi/common.h (MMIO register offsets, states, EE enum, TRE macros)
 *   - drivers/bus/mhi/host/internal.h (64B chan/event/cmd contexts, 16B TRE, BHI/BHIe)
 *   - drivers/net/wireless/ath/ath11k/mhi.c & pci.c (QCA6390/WCN6855/QCN9074 IDs,
 *     IPCR channels 20/21, DIAG channels 4/5, LOOPBACK 0/1, event rings)
 *
 * Pure C11/C++20 header with zero XNU-private dependencies; dual-compiled in
 * QcomMHI.kext (KERNEL) and standalone host unit tests (!KERNEL).
 */
#ifndef _NAMI_QCOM_MHI_PROTO_H_
#define _NAMI_QCOM_MHI_PROTO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#include "nami_pcie.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__cplusplus)
#define MHI_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define MHI_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* ==========================================================================
 * Qualcomm ath11k PCIe Wi-Fi vendor/device IDs (Linux ath11k/pci.c)
 * ========================================================================== */

#define QCOM_MHI_PCI_VENDOR_ID      0x17CBu
#define QCOM_MHI_PCI_DEV_QCA6390    0x1101u /* SM8250 Hastings Wi-Fi 6 */
#define QCOM_MHI_PCI_DEV_WCN6855    0x1103u /* SM8350/SM8450 Wi-Fi 6E */
#define QCOM_MHI_PCI_DEV_QCN9074    0x1104u /* Pine Wi-Fi 6E */

enum qcom_mhi_chip_id {
	QCOM_MHI_CHIP_QCA6390 = 0u,
	QCOM_MHI_CHIP_WCN6855 = 1u,
	QCOM_MHI_CHIP_QCN9074 = 2u,
};

struct qcom_mhi_chip_cfg {
	uint16_t    device_id;
	uint16_t    msi_vecs_wanted;
	const char *name;
	const char *fw_prefix;
	uint32_t    max_chans;
	uint32_t    max_events;
	uint32_t    ipcr_ul_ch;
	uint32_t    ipcr_dl_ch;
	uint32_t    diag_ul_ch;
	uint32_t    diag_dl_ch;
};

static const struct qcom_mhi_chip_cfg g_qcom_mhi_chips[] = {
	/* QCOM_MHI_CHIP_QCA6390 */
	{
		.device_id       = QCOM_MHI_PCI_DEV_QCA6390,
		.msi_vecs_wanted = 8u,
		.name            = "QCA6390",
		.fw_prefix       = "ath11k/QCA6390/hw2.0",
		.max_chans       = 32u,
		.max_events      = 2u,
		.ipcr_ul_ch      = 20u,
		.ipcr_dl_ch      = 21u,
		.diag_ul_ch      = 4u,
		.diag_dl_ch      = 5u,
	},
	/* QCOM_MHI_CHIP_WCN6855 */
	{
		.device_id       = QCOM_MHI_PCI_DEV_WCN6855,
		.msi_vecs_wanted = 8u,
		.name            = "WCN6855",
		.fw_prefix       = "ath11k/WCN6855/hw2.0",
		.max_chans       = 32u,
		.max_events      = 2u,
		.ipcr_ul_ch      = 20u,
		.ipcr_dl_ch      = 21u,
		.diag_ul_ch      = 4u,
		.diag_dl_ch      = 5u,
	},
	/* QCOM_MHI_CHIP_QCN9074 */
	{
		.device_id       = QCOM_MHI_PCI_DEV_QCN9074,
		.msi_vecs_wanted = 8u,
		.name            = "QCN9074",
		.fw_prefix       = "ath11k/QCN9074/hw1.0",
		.max_chans       = 32u,
		.max_events      = 2u,
		.ipcr_ul_ch      = 20u,
		.ipcr_dl_ch      = 21u,
		.diag_ul_ch      = 4u,
		.diag_dl_ch      = 5u,
	},
};

/* ==========================================================================
 * MHI v1.0 MMIO register offsets (Linux drivers/bus/mhi/common.h)
 * ========================================================================== */

#define MHI_REG_REGLEN              0x0000u
#define MHI_REG_VER                 0x0008u /* MHIVER (0x01000000 for MHI v1.0) */
#define MHI_REG_CFG                 0x0010u /* MHICFG */
#define MHI_REG_CHDBOFF             0x0018u /* Channel Doorbell array offset */
#define MHI_REG_ERDBOFF             0x0020u /* Event Ring Doorbell array offset */
#define MHI_REG_BHIOFF              0x0028u /* BHI register block offset */
#define MHI_REG_BHIEOFF             0x002Cu /* BHIe register block offset */
#define MHI_REG_DEBUGOFF            0x0030u /* Debug register block offset */
#define MHI_REG_MHICTRL             0x0038u /* MHI Control register */
#define MHI_REG_MHISTATUS           0x0048u /* MHI Status register */

/* Context Array Base Address Pointers & Command Ring Doorbell */
#define MHI_REG_CCABAP_LOWER        0x0058u
#define MHI_REG_CCABAP_HIGHER       0x005Cu
#define MHI_REG_ECABAP_LOWER        0x0060u
#define MHI_REG_ECABAP_HIGHER       0x0064u
#define MHI_REG_CRCBAP_LOWER        0x0068u
#define MHI_REG_CRCBAP_HIGHER       0x006Cu
#define MHI_REG_CRDB_LOWER          0x0070u
#define MHI_REG_CRDB_HIGHER         0x0074u

/* Host address space bounds (control & data segments) */
#define MHI_REG_CTRLBASE_LOWER      0x0080u
#define MHI_REG_CTRLBASE_HIGHER     0x0084u
#define MHI_REG_CTRLLIMIT_LOWER     0x0088u
#define MHI_REG_CTRLLIMIT_HIGHER    0x008Cu
#define MHI_REG_DATABASE_LOWER      0x0098u
#define MHI_REG_DATABASE_HIGHER     0x009Cu
#define MHI_REG_DATALIMIT_LOWER     0x00A0u
#define MHI_REG_DATALIMIT_HIGHER    0x00A4u

#define MHI_VER_1_0                 0x01000000u

/* MHICTRL fields */
#define MHI_CTRL_RESET_MASK         (1u << 1)
#define MHI_CTRL_MHISTATE_SHIFT     8u
#define MHI_CTRL_MHISTATE_MASK      (0xFFu << MHI_CTRL_MHISTATE_SHIFT)

/* MHISTATUS fields */
#define MHI_STATUS_READY_MASK       (1u << 0)
#define MHI_STATUS_SYSERR_MASK      (1u << 2)
#define MHI_STATUS_MHISTATE_SHIFT   8u
#define MHI_STATUS_MHISTATE_MASK    (0xFFu << MHI_STATUS_MHISTATE_SHIFT)

/* BHI register offsets (relative to BHIOFF) */
#define MHI_BHI_VERSION_MINOR       0x0000u
#define MHI_BHI_VERSION_MAJOR       0x0004u
#define MHI_BHI_IMGADDR_LOW         0x0008u
#define MHI_BHI_IMGADDR_HIGH        0x000Cu
#define MHI_BHI_IMGSIZE             0x0010u
#define MHI_BHI_RSVD1               0x0014u
#define MHI_BHI_IMGTXDB             0x0018u
#define MHI_BHI_INTVEC              0x0020u
#define MHI_BHI_EXECENV             0x0028u
#define MHI_BHI_STATUS              0x002Cu
#define MHI_BHI_ERRCODE             0x0030u
#define MHI_BHI_ERRDBG1             0x0034u
#define MHI_BHI_ERRDBG2             0x0038u
#define MHI_BHI_ERRDBG3             0x003Cu
#define MHI_BHI_SERIALNU            0x0040u

/* BHIe register offsets (relative to BHIEOFF) */
#define MHI_BHIE_MSMSOCID           0x0000u
#define MHI_BHIE_TXVECADDR_LOW      0x002Cu
#define MHI_BHIE_TXVECADDR_HIGH     0x0030u
#define MHI_BHIE_TXVECSIZE          0x0034u
#define MHI_BHIE_TXVECDB            0x003Cu
#define MHI_BHIE_TXVECSTATUS        0x0044u
#define MHI_BHIE_RXVECADDR_LOW      0x0060u
#define MHI_BHIE_RXVECADDR_HIGH     0x0064u
#define MHI_BHIE_RXVECSIZE          0x0068u
#define MHI_BHIE_RXVECDB            0x0070u
#define MHI_BHIE_RXVECSTATUS        0x0078u

#define MHI_BHI_STATUS_MASK         0xC0000000u
#define MHI_BHI_STATUS_SHIFT        30u
#define MHI_BHI_STATUS_RESET        0u
#define MHI_BHI_STATUS_PBL_READY    1u
#define MHI_BHI_STATUS_SUCCESS      2u
#define MHI_BHI_STATUS_ERROR        3u

/* ==========================================================================
 * MHI v1.0 States, Execution Environments & Channel/Event/Command codes
 * ========================================================================== */

enum mhi_state {
	MHI_STATE_RESET   = 0x00u,
	MHI_STATE_READY   = 0x01u,
	MHI_STATE_M0      = 0x02u,
	MHI_STATE_M1      = 0x03u,
	MHI_STATE_M2      = 0x04u,
	MHI_STATE_M3      = 0x05u,
	MHI_STATE_M3_FAST = 0x06u,
	MHI_STATE_BHI     = 0x07u,
	MHI_STATE_SYS_ERR = 0xFFu,
};

enum mhi_ee_type {
	MHI_EE_PBL                = 0x00u,
	MHI_EE_SBL                = 0x01u,
	MHI_EE_AMSS               = 0x02u,
	MHI_EE_RDDM               = 0x03u,
	MHI_EE_WFW                = 0x04u,
	MHI_EE_PTHRU              = 0x05u,
	MHI_EE_EDL                = 0x06u,
	MHI_EE_FP                 = 0x07u,
	MHI_EE_DISABLE_TRANSITION = 0x08u,
	MHI_EE_NOT_SUPPORTED      = 0x09u,
};

/* Channel states (stored in mhi_chan_ctxt.chcfg bits [7:0]) */
#define MHI_CH_STATE_DISABLED       0x0u
#define MHI_CH_STATE_ENABLED        0x1u
#define MHI_CH_STATE_RUNNING        0x2u
#define MHI_CH_STATE_SUSPENDED      0x3u
#define MHI_CH_STATE_STOP           0x4u
#define MHI_CH_STATE_ERROR          0x5u

/* Channel burst modes (stored in mhi_chan_ctxt.chcfg bits [15:8]) */
#define MHI_DB_BRST_DISABLE         0x2u
#define MHI_DB_BRST_ENABLE          0x3u

/* Channel direction / type */
#define MHI_CH_TYPE_INVALID         0x0u
#define MHI_CH_TYPE_OUTBOUND        0x1u /* Host -> Device (UL) */
#define MHI_CH_TYPE_INBOUND         0x2u /* Device -> Host (DL) */

/* Event ring types */
#define MHI_ER_TYPE_INVALID         0x0u
#define MHI_ER_TYPE_VALID           0x1u

/* Ring Element (TRE/CRE/ERE) packet types (dword[1] bits [23:16]) */
#define MHI_PKT_TYPE_INVALID        0x00u
#define MHI_PKT_TYPE_NOOP_CMD       0x01u
#define MHI_PKT_TYPE_TRANSFER       0x02u
#define MHI_PKT_TYPE_RESET_CHAN_CMD 0x10u
#define MHI_PKT_TYPE_STOP_CHAN_CMD  0x11u
#define MHI_PKT_TYPE_START_CHAN_CMD 0x12u
#define MHI_PKT_TYPE_STATE_CHANGE_EV 0x20u
#define MHI_PKT_TYPE_CMD_COMP_EV    0x21u
#define MHI_PKT_TYPE_TX_EV          0x22u
#define MHI_PKT_TYPE_EE_EVENT       0x40u

/* TRE flags in dword[1] */
#define MHI_TRE_DATA_CHAIN          (1u << 0)
#define MHI_TRE_DATA_IEOB           (1u << 8)
#define MHI_TRE_DATA_IEOT           (1u << 9)
#define MHI_TRE_DATA_BEI            (1u << 10)
#define MHI_TRE_TYPE_SHIFT          16u
#define MHI_TRE_TYPE_MASK           (0xFFu << MHI_TRE_TYPE_SHIFT)
#define MHI_TRE_CHID_SHIFT          24u
#define MHI_TRE_CHID_MASK           (0xFFu << MHI_TRE_CHID_SHIFT)

/* ==========================================================================
 * MHI v1.0 DMA wire structures (exact spec sizes verified by _Static_assert)
 * ========================================================================== */

struct mhi_chan_ctxt {
	uint32_t chcfg;       /* [7:0] chstate, [15:8] brstmode, [23:16] pollcfg */
	uint32_t chtype;      /* MHI_CH_TYPE_{INVALID,OUTBOUND,INBOUND} */
	uint32_t erindex;     /* Associated event ring index */
	uint32_t reserved0;
	uint64_t rbase;       /* Transfer ring base IOVA */
	uint64_t rlen;        /* Transfer ring size in bytes */
	uint64_t rp;          /* Current read pointer IOVA */
	uint64_t wp;          /* Current write pointer IOVA */
	uint64_t reserved1[2];
};
MHI_STATIC_ASSERT(sizeof(struct mhi_chan_ctxt) == 64u, "mhi_chan_ctxt must be 64 bytes");
MHI_STATIC_ASSERT(offsetof(struct mhi_chan_ctxt, rbase) == 16u, "mhi_chan_ctxt.rbase offset");
MHI_STATIC_ASSERT(offsetof(struct mhi_chan_ctxt, wp) == 40u, "mhi_chan_ctxt.wp offset");

struct mhi_event_ctxt {
	uint32_t intmod;      /* [7:0] rsvd, [15:8] intmodc, [31:16] intmodt */
	uint32_t ertype;      /* MHI_ER_TYPE_{INVALID,VALID} */
	uint32_t msivec;      /* PCIe MSI/MSI-X vector index */
	uint32_t reserved0;
	uint64_t rbase;       /* Event ring base IOVA */
	uint64_t rlen;        /* Event ring size in bytes */
	uint64_t rp;          /* Host read pointer IOVA */
	uint64_t wp;          /* Device write pointer IOVA */
	uint64_t reserved1[2];
};
MHI_STATIC_ASSERT(sizeof(struct mhi_event_ctxt) == 64u, "mhi_event_ctxt must be 64 bytes");
MHI_STATIC_ASSERT(offsetof(struct mhi_event_ctxt, rbase) == 16u, "mhi_event_ctxt.rbase offset");

struct mhi_cmd_ctxt {
	uint32_t reserved0;
	uint32_t reserved1;
	uint32_t reserved2;
	uint32_t reserved3;
	uint64_t rbase;       /* Command ring base IOVA */
	uint64_t rlen;        /* Command ring size in bytes */
	uint64_t rp;          /* Device read pointer IOVA */
	uint64_t wp;          /* Host write pointer IOVA */
	uint64_t reserved4[2];
};
MHI_STATIC_ASSERT(sizeof(struct mhi_cmd_ctxt) == 64u, "mhi_cmd_ctxt must be 64 bytes");
MHI_STATIC_ASSERT(offsetof(struct mhi_cmd_ctxt, rbase) == 16u, "mhi_cmd_ctxt.rbase offset");

struct mhi_ring_element {
	uint64_t ptr;
	uint32_t dword[2];
};
MHI_STATIC_ASSERT(sizeof(struct mhi_ring_element) == 16u, "mhi_ring_element must be 16 bytes");

/* BHIe scatter-gather firmware vector entry (16 bytes per segment) */
struct mhi_bhi_vec_entry {
	uint64_t dma_addr;
	uint64_t size;
};
MHI_STATIC_ASSERT(sizeof(struct mhi_bhi_vec_entry) == 16u, "mhi_bhi_vec_entry must be 16 bytes");

/* Contiguous DMA-coherent MHI control segment (fits cleanly within 16 KiB) */
#define MHI_CTRL_MAX_CHANS          32u
#define MHI_CTRL_MAX_EVENTS         4u
#define MHI_CMD_RING_ELEMENTS       16u
#define MHI_EV_RING_ELEMENTS        64u
#define MHI_XFER_RING_ELEMENTS      32u
#define MHI_BHI_MAX_SEGS            32u

struct mhi_control_seg {
	struct mhi_chan_ctxt    chan_ctxt[MHI_CTRL_MAX_CHANS];                  /* 2048 B */
	struct mhi_event_ctxt   event_ctxt[MHI_CTRL_MAX_EVENTS];                /*  256 B */
	struct mhi_cmd_ctxt     cmd_ctxt[1];                                    /*   64 B */
	struct mhi_ring_element cmd_ring[MHI_CMD_RING_ELEMENTS];                /*  256 B */
	struct mhi_ring_element ev_ring[MHI_CTRL_MAX_EVENTS][MHI_EV_RING_ELEMENTS]; /* 4096 B */
	struct mhi_ring_element ipcr_ul_ring[MHI_XFER_RING_ELEMENTS];           /*  512 B */
	struct mhi_ring_element ipcr_dl_ring[MHI_XFER_RING_ELEMENTS];           /*  512 B */
	struct mhi_bhi_vec_entry bhi_vec[MHI_BHI_MAX_SEGS];                     /*  512 B */
};
MHI_STATIC_ASSERT((sizeof(struct mhi_control_seg) % 64u) == 0u,
    "mhi_control_seg must be 64-byte aligned");
MHI_STATIC_ASSERT(sizeof(struct mhi_control_seg) == 8256u,
    "mhi_control_seg expected wire size");

/* ==========================================================================
 * Pure decoding, ring wraparound, doorbell & staging helpers
 * ========================================================================== */

struct mhi_cfg_decoded {
	uint8_t nch;    /* total channels */
	uint8_t nhwch;  /* hardware-accelerated channels */
	uint8_t ner;    /* total event rings */
	uint8_t nhwer;  /* hardware-accelerated event rings */
};

static inline struct mhi_cfg_decoded
mhi_decode_cfg(uint32_t mhicfg)
{
	struct mhi_cfg_decoded d;
	d.nhwer = (uint8_t)(mhicfg & 0xFFu);
	d.ner   = (uint8_t)((mhicfg >> 8) & 0xFFu);
	d.nhwch = (uint8_t)((mhicfg >> 16) & 0xFFu);
	d.nch   = (uint8_t)((mhicfg >> 24) & 0xFFu);
	return d;
}

static inline uint32_t
mhi_decode_status_state(uint32_t mhistatus)
{
	return (mhistatus & MHI_STATUS_MHISTATE_MASK) >> MHI_STATUS_MHISTATE_SHIFT;
}

static inline bool
mhi_decode_status_ready(uint32_t mhistatus)
{
	return (mhistatus & MHI_STATUS_READY_MASK) != 0u;
}

static inline bool
mhi_decode_status_syserr(uint32_t mhistatus)
{
	return (mhistatus & MHI_STATUS_SYSERR_MASK) != 0u;
}

static inline uint32_t
mhi_encode_ctrl_state(uint32_t state)
{
	return (state << MHI_CTRL_MHISTATE_SHIFT) & MHI_CTRL_MHISTATE_MASK;
}

static inline const char *
mhi_state_name(uint32_t state)
{
	switch (state) {
	case MHI_STATE_RESET:   return "RESET";
	case MHI_STATE_READY:   return "READY";
	case MHI_STATE_M0:      return "M0";
	case MHI_STATE_M1:      return "M1";
	case MHI_STATE_M2:      return "M2";
	case MHI_STATE_M3:      return "M3";
	case MHI_STATE_M3_FAST: return "M3_FAST";
	case MHI_STATE_BHI:     return "BHI";
	case MHI_STATE_SYS_ERR: return "SYS_ERR";
	default:                return "UNKNOWN";
	}
}

static inline const char *
mhi_ee_name(uint32_t ee)
{
	switch (ee) {
	case MHI_EE_PBL:                return "PBL";
	case MHI_EE_SBL:                return "SBL";
	case MHI_EE_AMSS:               return "AMSS";
	case MHI_EE_RDDM:               return "RDDM";
	case MHI_EE_WFW:                return "WFW";
	case MHI_EE_PTHRU:              return "PTHRU";
	case MHI_EE_EDL:                return "EDL";
	case MHI_EE_FP:                 return "FP";
	case MHI_EE_DISABLE_TRANSITION: return "DISABLE_TRANSITION";
	case MHI_EE_NOT_SUPPORTED:      return "NOT_SUPPORTED";
	default:                        return "INVALID";
	}
}

/* Ring doorbell & wraparound arithmetic (IOVA-based pointers, 16B per element) */
struct mhi_ring_cursor {
	uint64_t rbase;
	uint64_t rlen;
	uint64_t rp;
	uint64_t wp;
	uint32_t elements;
};

static inline int
mhi_ring_cursor_init(struct mhi_ring_cursor *rc, uint64_t rbase, uint32_t elements)
{
	if (rc == NULL || rbase == 0u || elements < 2u) {
		return EINVAL;
	}
	rc->rbase = rbase;
	rc->rlen = (uint64_t)elements * sizeof(struct mhi_ring_element);
	rc->rp = rbase;
	rc->wp = rbase;
	rc->elements = elements;
	return 0;
}

static inline uint64_t
mhi_ring_next_ptr(const struct mhi_ring_cursor *rc, uint64_t ptr)
{
	uint64_t next = ptr + sizeof(struct mhi_ring_element);
	if (next >= rc->rbase + rc->rlen) {
		next = rc->rbase;
	}
	return next;
}

static inline uint32_t
mhi_ring_ptr_index(const struct mhi_ring_cursor *rc, uint64_t ptr)
{
	if (rc == NULL || ptr < rc->rbase || ptr >= rc->rbase + rc->rlen) {
		return 0u;
	}
	return (uint32_t)((ptr - rc->rbase) / sizeof(struct mhi_ring_element));
}

static inline uint32_t
mhi_ring_used_count(const struct mhi_ring_cursor *rc)
{
	if (rc == NULL || rc->elements == 0u) {
		return 0u;
	}
	uint32_t ri = mhi_ring_ptr_index(rc, rc->rp);
	uint32_t wi = mhi_ring_ptr_index(rc, rc->wp);
	return (wi >= ri) ? (wi - ri) : (rc->elements - ri + wi);
}

static inline uint32_t
mhi_ring_free_count(const struct mhi_ring_cursor *rc)
{
	if (rc == NULL || rc->elements < 2u) {
		return 0u;
	}
	/* One slot stays empty to distinguish full from empty (wp == rp). */
	return (rc->elements - 1u) - mhi_ring_used_count(rc);
}

static inline int
mhi_ring_enqueue_tre(struct mhi_ring_cursor *rc, struct mhi_ring_element *ring_va,
    uint64_t buf_iova, uint32_t len, uint32_t flags, uint64_t *new_wp_out)
{
	if (rc == NULL || ring_va == NULL || mhi_ring_free_count(rc) == 0u) {
		return ENOSPC;
	}
	uint32_t idx = mhi_ring_ptr_index(rc, rc->wp);
	ring_va[idx].ptr = buf_iova;
	ring_va[idx].dword[0] = len & 0xFFFFu;
	ring_va[idx].dword[1] = (MHI_PKT_TYPE_TRANSFER << MHI_TRE_TYPE_SHIFT) | flags;
	rc->wp = mhi_ring_next_ptr(rc, rc->wp);
	if (new_wp_out != NULL) {
		*new_wp_out = rc->wp;
	}
	return 0;
}

static inline int
mhi_ring_enqueue_cmd(struct mhi_ring_cursor *rc, struct mhi_ring_element *ring_va,
    uint8_t cmd_type, uint8_t chid, uint64_t *new_wp_out)
{
	if (rc == NULL || ring_va == NULL || mhi_ring_free_count(rc) == 0u) {
		return ENOSPC;
	}
	uint32_t idx = mhi_ring_ptr_index(rc, rc->wp);
	ring_va[idx].ptr = 0u;
	ring_va[idx].dword[0] = 0u;
	ring_va[idx].dword[1] = (((uint32_t)chid) << MHI_TRE_CHID_SHIFT) |
	                        (((uint32_t)cmd_type) << MHI_TRE_TYPE_SHIFT);
	rc->wp = mhi_ring_next_ptr(rc, rc->wp);
	if (new_wp_out != NULL) {
		*new_wp_out = rc->wp;
	}
	return 0;
}

/* Channel & Event doorbell register offset helpers (8 bytes per doorbell) */
static inline uint32_t
mhi_chan_db_offset(uint32_t chdboff, uint32_t chid)
{
	return chdboff + (chid * 8u);
}

static inline uint32_t
mhi_event_db_offset(uint32_t erdboff, uint32_t er_idx)
{
	return erdboff + (er_idx * 8u);
}

/*
 * Initialize an `mhi_control_seg` at DMA address `seg_iova` with default
 * ath11k channel contexts (IPCR UL/DL on ER1), event rings (ER0/ER1), and CR0.
 */
static inline int
mhi_control_seg_init(struct mhi_control_seg *seg, uint64_t seg_iova,
    const struct qcom_mhi_chip_cfg *chip, uint32_t num_msi_vecs)
{
	if (seg == NULL || seg_iova == 0u || chip == NULL) {
		return EINVAL;
	}
	memset(seg, 0, sizeof(*seg));

	/* Command ring 0 */
	uint64_t cr_iova = seg_iova + offsetof(struct mhi_control_seg, cmd_ring);
	seg->cmd_ctxt[0].rbase = cr_iova;
	seg->cmd_ctxt[0].rlen  = sizeof(seg->cmd_ring);
	seg->cmd_ctxt[0].rp    = cr_iova;
	seg->cmd_ctxt[0].wp    = cr_iova;

	/* Event rings (ER0 = control/state events, ER1 = IPCR transfer completions) */
	uint32_t n_ev = chip->max_events;
	if (n_ev > MHI_CTRL_MAX_EVENTS) {
		n_ev = MHI_CTRL_MAX_EVENTS;
	}
	for (uint32_t i = 0u; i < n_ev; i++) {
		uint64_t er_iova = seg_iova + offsetof(struct mhi_control_seg, ev_ring[i]);
		uint32_t msi_vec = (num_msi_vecs > (i + 1u)) ? (i + 1u) : 0u;
		seg->event_ctxt[i].intmod = 0u;
		seg->event_ctxt[i].ertype = MHI_ER_TYPE_VALID;
		seg->event_ctxt[i].msivec = msi_vec;
		seg->event_ctxt[i].rbase  = er_iova;
		seg->event_ctxt[i].rlen   = sizeof(seg->ev_ring[i]);
		seg->event_ctxt[i].rp     = er_iova;
		seg->event_ctxt[i].wp     = er_iova + sizeof(seg->ev_ring[i]) - sizeof(struct mhi_ring_element);
	}

	/* IPCR UL (Host -> Device) & DL (Device -> Host) channel contexts */
	uint32_t ul_er = (n_ev > 1u) ? 1u : 0u;
	if (chip->ipcr_ul_ch < MHI_CTRL_MAX_CHANS) {
		uint64_t ul_iova = seg_iova + offsetof(struct mhi_control_seg, ipcr_ul_ring);
		struct mhi_chan_ctxt *c = &seg->chan_ctxt[chip->ipcr_ul_ch];
		c->chcfg   = MHI_CH_STATE_ENABLED | (MHI_DB_BRST_DISABLE << 8);
		c->chtype  = MHI_CH_TYPE_OUTBOUND;
		c->erindex = ul_er;
		c->rbase   = ul_iova;
		c->rlen    = sizeof(seg->ipcr_ul_ring);
		c->rp      = ul_iova;
		c->wp      = ul_iova;
	}
	if (chip->ipcr_dl_ch < MHI_CTRL_MAX_CHANS) {
		uint64_t dl_iova = seg_iova + offsetof(struct mhi_control_seg, ipcr_dl_ring);
		struct mhi_chan_ctxt *c = &seg->chan_ctxt[chip->ipcr_dl_ch];
		c->chcfg   = MHI_CH_STATE_ENABLED | (MHI_DB_BRST_DISABLE << 8);
		c->chtype  = MHI_CH_TYPE_INBOUND;
		c->erindex = ul_er;
		c->rbase   = dl_iova;
		c->rlen    = sizeof(seg->ipcr_dl_ring);
		c->rp      = dl_iova;
		c->wp      = dl_iova;
	}
	return 0;
}

/*
 * Stage a firmware image into BHIe scatter-gather vector entries (fixed chunk
 * size up to `seg_bytes` per entry). Returns the number of entries written or
 * 0 on invalid arguments / insufficient vector slots.
 */
static inline uint32_t
mhi_bhi_build_vec_table(struct mhi_bhi_vec_entry *vec, uint32_t max_entries,
    uint64_t img_iova, uint64_t img_size, uint64_t seg_bytes)
{
	if (vec == NULL || max_entries == 0u || img_iova == 0u ||
	    img_size == 0u || seg_bytes == 0u) {
		return 0u;
	}
	uint32_t count = 0u;
	uint64_t rem = img_size;
	uint64_t cur = img_iova;
	while (rem > 0u) {
		if (count >= max_entries) {
			return 0u;
		}
		uint64_t chunk = (rem > seg_bytes) ? seg_bytes : rem;
		vec[count].dma_addr = cur;
		vec[count].size = chunk;
		cur += chunk;
		rem -= chunk;
		count++;
	}
	return count;
}

/* Helper to look up chip config by PCI vendor/device ID */
static inline const struct qcom_mhi_chip_cfg *
qcom_mhi_find_chip_cfg(uint16_t vendor_id, uint16_t device_id)
{
	if (vendor_id != QCOM_MHI_PCI_VENDOR_ID) {
		return NULL;
	}
	size_t n = sizeof(g_qcom_mhi_chips) / sizeof(g_qcom_mhi_chips[0]);
	for (size_t i = 0; i < n; i++) {
		if (g_qcom_mhi_chips[i].device_id == device_id) {
			return &g_qcom_mhi_chips[i];
		}
	}
	return NULL;
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_QCOM_MHI_PROTO_H_ */
