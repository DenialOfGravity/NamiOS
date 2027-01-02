/*
 * exynos_usb_hw.h — Samsung Exynos / Google Tensor G2 (GS201) Synopsys DWC3
 * USB Ethernet gadget register definitions, DEPCMD encoders, TRB ring builders,
 * event-buffer decoder, FDT parser, warm-handoff vs cold reset state machine,
 * and CDC-ECM / CDC-NCM 1.0 descriptors & NTB-16 framing (SYS-78 Phase 3).
 *
 * Grounded in:
 *   - Upstream Linux `drivers/usb/dwc3/` (`core.h`, `gadget.c`, `ep0.c`)
 *   - Upstream Linux `drivers/phy/samsung/phy-exynos5-usbdrd.c` & GS101/GS201
 *     USBDRD DWC3 bindings (`samsung,exynos9-dwusb` + `synopsys,dwc3` +
 *     `samsung,exynos-usbdrd-phy`, verified on Pixel 7 Pro cheetah MP DTB)
 *   - USB CDC-ECM 1.2 & CDC-NCM 1.0 (November 24, 2010) specifications
 *
 * Pure C11/C++20 header with zero XNU-private dependencies; dual-compiled in
 * ExynosUSB.kext (KERNEL) and standalone host ASan+UBSan unit tests (!KERNEL).
 */
#ifndef _EXYNOS_USB_HW_H_
#define _EXYNOS_USB_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef KERNEL
#include <sys/errno.h>
#include "nami_fdt.h"
#else
#include <errno.h>
#include "nami_fdt.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. Synopsys DWC3 Global & Device Register Offsets (core base + offset)
 * ========================================================================== */

#define DWC3_MMIO_MIN_SIZE            0x00010000u

/* Global registers */
#define DWC3_GSBUSCFG0                0xC100u
#define DWC3_GSBUSCFG1                0xC104u
#define DWC3_GTXTHRCFG                0xC108u
#define DWC3_GRXTHRCFG                0xC10Cu
#define DWC3_GCTL                     0xC110u
#define DWC3_GEVTEN                   0xC114u
#define DWC3_GSTS                     0xC118u
#define DWC3_GUCTL1                   0xC11Cu
#define DWC3_GSNPSID                  0xC120u
#define DWC3_GGPIO                    0xC124u
#define DWC3_GUID                     0xC128u
#define DWC3_GUCTL                    0xC12Cu
#define DWC3_GBUSERRADDRLO            0xC130u
#define DWC3_GBUSERRADDRHI            0xC134u
#define DWC3_GHWPARAMS0               0xC140u
#define DWC3_GHWPARAMS1               0xC144u
#define DWC3_GHWPARAMS2               0xC148u
#define DWC3_GHWPARAMS3               0xC14Cu
#define DWC3_GHWPARAMS4               0xC150u
#define DWC3_GHWPARAMS5               0xC154u
#define DWC3_GHWPARAMS6               0xC158u
#define DWC3_GHWPARAMS7               0xC15Cu
#define DWC3_GDBGFIFOSPACE            0xC160u
#define DWC3_GDBGEPINFO0              0xC178u
#define DWC3_GDBGEPINFO1              0xC17Cu
#define DWC3_GUSB2PHYCFG(n)           (0xC200u + 0x04u * (uint32_t)(n))
#define DWC3_GUSB3PIPECTL(n)          (0xC2C0u + 0x04u * (uint32_t)(n))
#define DWC3_GTXFIFOSIZ(n)            (0xC300u + 0x04u * (uint32_t)(n))
#define DWC3_GRXFIFOSIZ(n)            (0xC380u + 0x04u * (uint32_t)(n))
#define DWC3_GEVNTADRLO(n)            (0xC400u + 0x10u * (uint32_t)(n))
#define DWC3_GEVNTADRHI(n)            (0xC404u + 0x10u * (uint32_t)(n))
#define DWC3_GEVNTSIZ(n)              (0xC408u + 0x10u * (uint32_t)(n))
#define DWC3_GEVNTCOUNT(n)            (0xC40Cu + 0x10u * (uint32_t)(n))
#define DWC3_GHWPARAMS8               0xC600u
#define DWC3_GFLADJ                   0xC630u

/* Device registers */
#define DWC3_DCFG                     0xC700u
#define DWC3_DCTL                     0xC704u
#define DWC3_DEVTEN                   0xC708u
#define DWC3_DSTS                     0xC70Cu
#define DWC3_DGCMDPAR                 0xC710u
#define DWC3_DGCMD                    0xC714u
#define DWC3_DALEPENA                 0xC720u
#define DWC3_DEPCMDPAR2(n)            (0xC800u + 0x10u * (uint32_t)(n))
#define DWC3_DEPCMDPAR1(n)            (0xC804u + 0x10u * (uint32_t)(n))
#define DWC3_DEPCMDPAR0(n)            (0xC808u + 0x10u * (uint32_t)(n))
#define DWC3_DEPCMD(n)                (0xC80Cu + 0x10u * (uint32_t)(n))

/* GSNPSID core revision prefixes (DWC3, DWC3.1, DWC3.2) */
#define DWC3_GSNPSID_DWC3             0x5533u
#define DWC3_GSNPSID_DWC31            0x3331u
#define DWC3_GSNPSID_DWC32            0x3332u

static inline bool
exynos_dwc3_gsnpsid_valid(uint32_t gsnpsid)
{
	uint32_t hi = (gsnpsid >> 16) & 0xFFFFu;
	return hi == DWC3_GSNPSID_DWC3 ||
	       hi == DWC3_GSNPSID_DWC31 ||
	       hi == DWC3_GSNPSID_DWC32;
}

static inline uint16_t
exynos_dwc3_revision(uint32_t gsnpsid)
{
	return (uint16_t)(gsnpsid & 0xFFFFu);
}

/* GCTL bits */
#define DWC3_GCTL_DSBLCLKGTNG         (1u << 0)
#define DWC3_GCTL_SCALEDOWN_MASK      (3u << 4)
#define DWC3_GCTL_CORESOFTRESET       (1u << 11)
#define DWC3_GCTL_PRTCAPDIR_SHIFT     12u
#define DWC3_GCTL_PRTCAPDIR_MASK      (3u << 12)
#define DWC3_GCTL_PRTCAP_HOST         1u
#define DWC3_GCTL_PRTCAP_DEVICE       2u
#define DWC3_GCTL_PRTCAP_OTG          3u
#define DWC3_GCTL_U2RSTECN            (1u << 16)
#define DWC3_GCTL_PWRDNSCALE_SHIFT    19u
#define DWC3_GCTL_PWRDNSCALE_MASK     (0x1FFFu << 19)

/* GUSB2PHYCFG / GUSB3PIPECTL bits */
#define DWC3_GUSB2PHYCFG_PHYIF_16BIT  (1u << 3)
#define DWC3_GUSB2PHYCFG_SUSPHY       (1u << 6)
#define DWC3_GUSB2PHYCFG_USBTRDTIM_S  10u
#define DWC3_GUSB2PHYCFG_USBTRDTIM_M  (0xFu << 10)
#define DWC3_GUSB2PHYCFG_U2_FREECLK   (1u << 30)
#define DWC3_GUSB2PHYCFG_PHYSOFTRST   (1u << 31)

#define DWC3_GUSB3PIPECTL_SUSPHY      (1u << 17)
#define DWC3_GUSB3PIPECTL_PHYSOFTRST  (1u << 31)

/* GFLADJ bits (snps,quirk-frame-length-adjustment) */
#define DWC3_GFLADJ_30MHZ_SDBND_SEL   (1u << 7)
#define DWC3_GFLADJ_30MHZ_MASK        0x3Fu

/* GEVNTSIZ / GEVNTCOUNT bits */
#define DWC3_GEVNTSIZ_INTMASK         (1u << 31)
#define DWC3_GEVNTSIZ_SIZE_MASK       0xFFFFu
#define DWC3_GEVNTCOUNT_MASK          0xFFFFu

/* DCFG bits */
#define DWC3_DCFG_DEVSPD_MASK         0x7u
#define DWC3_DCFG_HIGHSPEED           0u
#define DWC3_DCFG_FULLSPEED           1u
#define DWC3_DCFG_SUPERSPEED          4u
#define DWC3_DCFG_SUPERSPEED_PLUS     5u
#define DWC3_DCFG_DEVADDR_SHIFT       3u
#define DWC3_DCFG_DEVADDR_MASK        (0x7Fu << 3)

/* DCTL bits */
#define DWC3_DCTL_ACCEPTU1ENA         (1u << 9)
#define DWC3_DCTL_INITU1ENA           (1u << 10)
#define DWC3_DCTL_ACCEPTU2ENA         (1u << 11)
#define DWC3_DCTL_INITU2ENA           (1u << 12)
#define DWC3_DCTL_CSFTRST             (1u << 30)
#define DWC3_DCTL_RUN_STOP            (1u << 31)

/* DSTS bits */
#define DWC3_DSTS_CONNECTSPD_MASK     0x7u
#define DWC3_DSTS_USBLNKST_SHIFT      18u
#define DWC3_DSTS_USBLNKST_MASK       (0xFu << 18)
#define DWC3_DSTS_DEVCTRLHLT          (1u << 22)

/* DEVTEN bits */
#define DWC3_DEVTEN_DISCONNEVTEN      (1u << 0)
#define DWC3_DEVTEN_USBRSTEN          (1u << 1)
#define DWC3_DEVTEN_CONNECTDONEEN     (1u << 2)
#define DWC3_DEVTEN_ULSTCNGEN         (1u << 3)
#define DWC3_DEVTEN_WKUPEVTEN         (1u << 4)
#define DWC3_DEVTEN_U3L2L1SUSPEN      (1u << 6)
#define DWC3_DEVTEN_ERRTICERREVTEN    (1u << 9)

#define DWC3_DEVTEN_DEFAULT_MASK \
	(DWC3_DEVTEN_DISCONNEVTEN | DWC3_DEVTEN_USBRSTEN | DWC3_DEVTEN_CONNECTDONEEN | \
	 DWC3_DEVTEN_WKUPEVTEN | DWC3_DEVTEN_U3L2L1SUSPEN | DWC3_DEVTEN_ERRTICERREVTEN)

/* Exynos USBDRD PHY v3.01 (phy@11200000 reg[0]) & Exynos PD status offsets */
#define EXYNOS_USBDRD_LINKSYSTEM      0x0004u
#define EXYNOS_USBDRD_LINKPORT        0x0044u
#define EXYNOS_USBDRD_LINKPORT_VBUS_FORCE (1u << 10)
#define EXYNOS_USBDRD_LINKPORT_VBUS_VAL   (1u << 11)
#define EXYNOS_USBDRD_HSPCTRL         0x0054u
#define EXYNOS_USBDRD_UTMI            0x0058u

#define EXYNOS_PD_STATUS_OFF          0x0004u
#define EXYNOS_PD_STATUS_ON_MASK      0x000Fu

/* ==========================================================================
 * 2. DEPCMD Encoding Helpers
 * ========================================================================== */

#define DWC3_DEPCMD_DEPCFG            1u
#define DWC3_DEPCMD_DEPXFERCFG        2u
#define DWC3_DEPCMD_GETEPSTATE        3u
#define DWC3_DEPCMD_SETSTALL          4u
#define DWC3_DEPCMD_CLEARSTALL        5u
#define DWC3_DEPCMD_DEPSTRTXFER       6u
#define DWC3_DEPCMD_DEPUPDXFER        7u
#define DWC3_DEPCMD_DEPENDXFER        8u
#define DWC3_DEPCMD_DEPSTRTCFG        9u

#define DWC3_DEPCMD_CMDIOC            (1u << 8)
#define DWC3_DEPCMD_CMDACT            (1u << 10)
#define DWC3_DEPCMD_HIPRI_FORCERM     (1u << 11)
#define DWC3_DEPCMD_STATUS_SHIFT      12u
#define DWC3_DEPCMD_STATUS_MASK       0xFu
#define DWC3_DEPCMD_PARAM_SHIFT       16u
#define DWC3_DEPCMD_RSC_IDX_MASK      0x7Fu

/* DEPCFG parameter 0 bitfields */
#define DWC3_DEPCFG_EP_TYPE_SHIFT     1u
#define DWC3_DEPCFG_MAX_PKT_SHIFT     3u
#define DWC3_DEPCFG_FIFO_NUM_SHIFT    17u
#define DWC3_DEPCFG_BURST_SIZE_SHIFT  22u
#define DWC3_DEPCFG_ACTION_SHIFT      30u
#define DWC3_DEPCFG_ACTION_INIT       0u
#define DWC3_DEPCFG_ACTION_RESTORE    1u
#define DWC3_DEPCFG_ACTION_MODIFY     2u

/* DEPCFG parameter 1 bitfields */
#define DWC3_DEPCFG_XFER_COMPLETE_EN  (1u << 8)
#define DWC3_DEPCFG_XFER_IN_PROG_EN   (1u << 9)
#define DWC3_DEPCFG_XFER_NOT_READY_EN (1u << 10)
#define DWC3_DEPCFG_BINTERVAL_SHIFT   16u
#define DWC3_DEPCFG_EP_NUMBER_SHIFT   25u

/* USB Endpoint transfer types (for DEPCFG EP_TYPE) */
#define DWC3_EP_TYPE_CONTROL          0u
#define DWC3_EP_TYPE_ISOC             1u
#define DWC3_EP_TYPE_BULK             2u
#define DWC3_EP_TYPE_INT              3u

/* Physical endpoint indices: 2n = OUT, 2n+1 = IN */
#define EXYNOS_USB_EP0_OUT            0u
#define EXYNOS_USB_EP0_IN             1u
#define EXYNOS_USB_EP_RX              2u /* 0x01 bulk OUT */
#define EXYNOS_USB_EP_TX              3u /* 0x81 bulk IN */
#define EXYNOS_USB_EP_INT             5u /* 0x82 interrupt IN */
#define EXYNOS_USB_MAX_PHYS_EPS       6u

struct exynos_dwc3_depcmd {
	uint32_t cmd;
	uint32_t par0;
	uint32_t par1;
	uint32_t par2;
};

static inline uint32_t
exynos_dwc3_depcmd_status(uint32_t depcmd_reg)
{
	return (depcmd_reg >> DWC3_DEPCMD_STATUS_SHIFT) & DWC3_DEPCMD_STATUS_MASK;
}

static inline uint8_t
exynos_dwc3_depcmd_rsc_idx(uint32_t depcmd_reg)
{
	return (uint8_t)((depcmd_reg >> DWC3_DEPCMD_PARAM_SHIFT) & DWC3_DEPCMD_RSC_IDX_MASK);
}

static inline struct exynos_dwc3_depcmd
exynos_dwc3_cmd_depstrtcfg(uint8_t xfer_rsc_idx)
{
	struct exynos_dwc3_depcmd c;
	c.cmd  = DWC3_DEPCMD_DEPSTRTCFG | (((uint32_t)xfer_rsc_idx & 0x7Fu) << DWC3_DEPCMD_PARAM_SHIFT);
	c.par0 = 0u;
	c.par1 = 0u;
	c.par2 = 0u;
	return c;
}

static inline struct exynos_dwc3_depcmd
exynos_dwc3_cmd_depcfg(uint8_t phys_ep, uint8_t ep_type, uint16_t max_pkt,
    uint8_t max_burst, uint8_t fifo_num, uint8_t action, uint8_t binterval_m1,
    bool xfer_cmpl, bool xfer_in_prog, bool xfer_nrdy)
{
	struct exynos_dwc3_depcmd c;
	c.cmd = DWC3_DEPCMD_DEPCFG;
	c.par0 = (((uint32_t)ep_type & 0x3u) << DWC3_DEPCFG_EP_TYPE_SHIFT) |
	         (((uint32_t)max_pkt & 0x7FFu) << DWC3_DEPCFG_MAX_PKT_SHIFT) |
	         (((uint32_t)fifo_num & 0x1Fu) << DWC3_DEPCFG_FIFO_NUM_SHIFT) |
	         (((uint32_t)max_burst & 0xFu) << DWC3_DEPCFG_BURST_SIZE_SHIFT) |
	         (((uint32_t)action & 0x3u) << DWC3_DEPCFG_ACTION_SHIFT);
	c.par1 = (xfer_cmpl ? DWC3_DEPCFG_XFER_COMPLETE_EN : 0u) |
	         (xfer_in_prog ? DWC3_DEPCFG_XFER_IN_PROG_EN : 0u) |
	         (xfer_nrdy ? DWC3_DEPCFG_XFER_NOT_READY_EN : 0u) |
	         (((uint32_t)binterval_m1 & 0xFFu) << DWC3_DEPCFG_BINTERVAL_SHIFT) |
	         (((uint32_t)phys_ep & 0x1Fu) << DWC3_DEPCFG_EP_NUMBER_SHIFT);
	c.par2 = 0u;
	return c;
}

static inline struct exynos_dwc3_depcmd
exynos_dwc3_cmd_depxfercfg(uint16_t num_xfer_res)
{
	struct exynos_dwc3_depcmd c;
	c.cmd  = DWC3_DEPCMD_DEPXFERCFG;
	c.par0 = (uint32_t)(num_xfer_res & 0xFFFFu);
	c.par1 = 0u;
	c.par2 = 0u;
	return c;
}

static inline struct exynos_dwc3_depcmd
exynos_dwc3_cmd_depstrtxfer(uint64_t trb_pa)
{
	struct exynos_dwc3_depcmd c;
	c.cmd  = DWC3_DEPCMD_DEPSTRTXFER;
	c.par0 = (uint32_t)(trb_pa >> 32);
	c.par1 = (uint32_t)(trb_pa & 0xFFFFFFFFu);
	c.par2 = 0u;
	return c;
}

static inline struct exynos_dwc3_depcmd
exynos_dwc3_cmd_depupdxfer(uint8_t rsc_idx)
{
	struct exynos_dwc3_depcmd c;
	c.cmd  = DWC3_DEPCMD_DEPUPDXFER | (((uint32_t)rsc_idx & 0x7Fu) << DWC3_DEPCMD_PARAM_SHIFT);
	c.par0 = 0u;
	c.par1 = 0u;
	c.par2 = 0u;
	return c;
}

static inline struct exynos_dwc3_depcmd
exynos_dwc3_cmd_dependxfer(uint8_t rsc_idx, bool force_rm, bool cmd_ioc)
{
	struct exynos_dwc3_depcmd c;
	c.cmd = DWC3_DEPCMD_DEPENDXFER |
	        (((uint32_t)rsc_idx & 0x7Fu) << DWC3_DEPCMD_PARAM_SHIFT) |
	        (force_rm ? DWC3_DEPCMD_HIPRI_FORCERM : 0u) |
	        (cmd_ioc ? DWC3_DEPCMD_CMDIOC : 0u);
	c.par0 = 0u;
	c.par1 = 0u;
	c.par2 = 0u;
	return c;
}

static inline struct exynos_dwc3_depcmd
exynos_dwc3_cmd_setstall(void)
{
	struct exynos_dwc3_depcmd c;
	c.cmd = DWC3_DEPCMD_SETSTALL;
	c.par0 = 0u;
	c.par1 = 0u;
	c.par2 = 0u;
	return c;
}

static inline struct exynos_dwc3_depcmd
exynos_dwc3_cmd_clearstall(void)
{
	struct exynos_dwc3_depcmd c;
	c.cmd = DWC3_DEPCMD_CLEARSTALL;
	c.par0 = 0u;
	c.par1 = 0u;
	c.par2 = 0u;
	return c;
}

static inline struct exynos_dwc3_depcmd
exynos_dwc3_cmd_getepstate(void)
{
	struct exynos_dwc3_depcmd c;
	c.cmd = DWC3_DEPCMD_GETEPSTATE;
	c.par0 = 0u;
	c.par1 = 0u;
	c.par2 = 0u;
	return c;
}

/* ==========================================================================
 * 3. Event Buffer Decoding & Ring Helper
 * ========================================================================== */

/* Device-specific event types (ev[0]==1, (ev>>8)&0xf) */
#define DWC3_DEVICE_EVENT_DISCONNECT        0u
#define DWC3_DEVICE_EVENT_RESET             1u
#define DWC3_DEVICE_EVENT_CONNECT_DONE      2u
#define DWC3_DEVICE_EVENT_LINK_STATUS_CHG   3u
#define DWC3_DEVICE_EVENT_WAKEUP            4u
#define DWC3_DEVICE_EVENT_HIBER_REQ         5u
#define DWC3_DEVICE_EVENT_SUSPEND           6u
#define DWC3_DEVICE_EVENT_SOF               7u
#define DWC3_DEVICE_EVENT_ERRATIC_ERROR     9u
#define DWC3_DEVICE_EVENT_CMD_CMPL          10u
#define DWC3_DEVICE_EVENT_OVERFLOW          11u

/* Endpoint-specific event types (ev[0]==0, (ev>>6)&0xf) */
#define DWC3_DEPEVT_XFERCOMPLETE            1u
#define DWC3_DEPEVT_XFERINPROGRESS          2u
#define DWC3_DEPEVT_XFERNOTREADY            3u
#define DWC3_DEPEVT_STREAMEVT               6u
#define DWC3_DEPEVT_EPCMDCMPLT              7u

/* XferNotReady status codes ((ev>>12)&0xf) */
#define DWC3_DEPEVT_STATUS_CONTROL_DATA     1u
#define DWC3_DEPEVT_STATUS_CONTROL_STATUS   2u
#define DWC3_DEPEVT_STATUS_XFER_ACTIVE      8u

struct exynos_dwc3_event {
	uint32_t raw;
	bool     is_dev_evt;
	uint8_t  ep;        /* physical endpoint 0..31 (valid if !is_dev_evt) */
	uint8_t  type;      /* DWC3_DEVICE_EVENT_* or DWC3_DEPEVT_* */
	uint8_t  status;    /* endpoint event status nibble (valid if !is_dev_evt) */
	uint16_t info;      /* upper 16 bits: event info / param */
};

static inline struct exynos_dwc3_event
exynos_dwc3_decode_event(uint32_t raw)
{
	struct exynos_dwc3_event ev;
	ev.raw = raw;
	ev.is_dev_evt = (raw & 1u) != 0u;
	if (ev.is_dev_evt) {
		ev.ep     = 0u;
		ev.type   = (uint8_t)((raw >> 8) & 0xFu);
		ev.status = 0u;
		ev.info   = (uint16_t)((raw >> 16) & 0xFFFFu);
	} else {
		ev.ep     = (uint8_t)((raw >> 1) & 0x1Fu);
		ev.type   = (uint8_t)((raw >> 6) & 0xFu);
		ev.status = (uint8_t)((raw >> 12) & 0xFu);
		ev.info   = (uint16_t)((raw >> 16) & 0xFFFFu);
	}
	return ev;
}

static inline uint32_t
exynos_dwc3_encode_dev_event(uint8_t dev_evt_type, uint16_t info)
{
	return 1u | (((uint32_t)dev_evt_type & 0xFu) << 8) | ((uint32_t)info << 16);
}

static inline uint32_t
exynos_dwc3_encode_ep_event(uint8_t ep, uint8_t ep_evt_type, uint8_t status, uint16_t param)
{
	return (((uint32_t)ep & 0x1Fu) << 1) |
	       (((uint32_t)ep_evt_type & 0xFu) << 6) |
	       (((uint32_t)status & 0xFu) << 12) |
	       ((uint32_t)param << 16);
}

struct exynos_dwc3_evt_ring {
	uint32_t size; /* buffer size in bytes (must be non-zero multiple of 4) */
	uint32_t pos;  /* current byte offset in [0, size) */
};

static inline void
exynos_dwc3_evt_ring_init(struct exynos_dwc3_evt_ring *r, uint32_t size)
{
	r->size = (size >= 4u) ? (size & ~3u) : 4u;
	r->pos  = 0u;
}

static inline struct exynos_dwc3_event
exynos_dwc3_evt_ring_pop(struct exynos_dwc3_evt_ring *r, const uint32_t *buf_words)
{
	uint32_t raw = buf_words[r->pos >> 2];
	r->pos += 4u;
	if (r->pos >= r->size) {
		r->pos = 0u;
	}
	return exynos_dwc3_decode_event(raw);
}

/* ==========================================================================
 * 4. TRB Layout & Ring Construction
 * ========================================================================== */

#define DWC3_TRB_CTRL_HWO             (1u << 0)
#define DWC3_TRB_CTRL_LST             (1u << 1)
#define DWC3_TRB_CTRL_CHN             (1u << 2)
#define DWC3_TRB_CTRL_CSP             (1u << 3)
#define DWC3_TRB_CTRL_TRBCTL_SHIFT    4u
#define DWC3_TRB_CTRL_TRBCTL_MASK     (0x3Fu << 4)
#define DWC3_TRB_CTRL_TRBCTL(t)       (((uint32_t)(t) & 0x3Fu) << 4)
#define DWC3_TRB_CTRL_ISP_IMI         (1u << 10)
#define DWC3_TRB_CTRL_IOC             (1u << 11)

#define DWC3_TRBCTL_NORMAL            1u
#define DWC3_TRBCTL_CONTROL_SETUP     2u
#define DWC3_TRBCTL_CONTROL_STATUS2   3u
#define DWC3_TRBCTL_CONTROL_STATUS3   4u
#define DWC3_TRBCTL_CONTROL_DATA      5u
#define DWC3_TRBCTL_ISOCHRONOUS_FIRST 6u
#define DWC3_TRBCTL_ISOCHRONOUS       7u
#define DWC3_TRBCTL_LINK_TRB          8u

#define DWC3_TRB_SIZE_MASK            0x00FFFFFFu
#define DWC3_TRB_STATUS_SHIFT         28u
#define DWC3_TRB_STATUS_MASK          0xFu

struct exynos_dwc3_trb {
	uint32_t bpl;
	uint32_t bph;
	uint32_t size;
	uint32_t ctrl;
};

#if defined(__cplusplus)
static_assert(sizeof(struct exynos_dwc3_trb) == 16, "DWC3 TRB must be 16 bytes");
#else
_Static_assert(sizeof(struct exynos_dwc3_trb) == 16, "DWC3 TRB must be 16 bytes");
#endif

static inline void
exynos_dwc3_trb_init(struct exynos_dwc3_trb *trb, uint64_t buf_pa, uint32_t len,
    uint8_t trbctl, uint32_t ctrl_flags)
{
	trb->bpl  = (uint32_t)(buf_pa & 0xFFFFFFFFu);
	trb->bph  = (uint32_t)(buf_pa >> 32);
	trb->size = len & DWC3_TRB_SIZE_MASK;
	trb->ctrl = DWC3_TRB_CTRL_TRBCTL(trbctl) | ctrl_flags;
}

static inline void
exynos_dwc3_trb_init_link(struct exynos_dwc3_trb *trb, uint64_t target_pa, bool hwo)
{
	trb->bpl  = (uint32_t)(target_pa & 0xFFFFFFFFu);
	trb->bph  = (uint32_t)(target_pa >> 32);
	trb->size = 0u;
	trb->ctrl = DWC3_TRB_CTRL_TRBCTL(DWC3_TRBCTL_LINK_TRB) |
	            (hwo ? DWC3_TRB_CTRL_HWO : 0u);
}

static inline uint32_t
exynos_dwc3_trb_remaining(const struct exynos_dwc3_trb *trb)
{
	return trb->size & DWC3_TRB_SIZE_MASK;
}

static inline uint8_t
exynos_dwc3_trb_status(const struct exynos_dwc3_trb *trb)
{
	return (uint8_t)((trb->size >> DWC3_TRB_STATUS_SHIFT) & DWC3_TRB_STATUS_MASK);
}

static inline bool
exynos_dwc3_trb_hw_owned(const struct exynos_dwc3_trb *trb)
{
	return (trb->ctrl & DWC3_TRB_CTRL_HWO) != 0u;
}

/*
 * Populate a circular RX TRB ring of `slots` Normal TRBs followed by 1 Link TRB
 * (total `slots + 1` entries) wrapping back to `ring_pa`.
 * Each RX TRB sets HWO | ISP_IMI | IOC | CSP so short packets raise XferInProgress
 * and advance smoothly to the next slot in the ring.
 */
static inline void
exynos_dwc3_trb_init_rx_ring(struct exynos_dwc3_trb *trbs, uint32_t slots,
    uint64_t ring_pa, uint64_t buf_base_pa, uint32_t buf_stride, uint32_t slot_len)
{
	for (uint32_t i = 0u; i < slots; i++) {
		exynos_dwc3_trb_init(&trbs[i],
		    buf_base_pa + (uint64_t)i * (uint64_t)buf_stride,
		    slot_len,
		    DWC3_TRBCTL_NORMAL,
		    DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_ISP_IMI |
		    DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_CSP);
	}
	exynos_dwc3_trb_init_link(&trbs[slots], ring_pa, true);
}

/*
 * Populate a multi-TRB TX list (1..count Normal TRBs):
 *   - chain_sg == true: scatter-gather single USB transfer (CHN set on [0..count-2],
 *     LST | ISP_IMI | IOC on [count-1]).
 *   - chain_sg == false: batched independent USB transfers (no CHN, so each TRB ends
 *     with its own short packet, and LST | ISP_IMI | IOC on [count-1]).
 */
static inline void
exynos_dwc3_trb_init_tx_list(struct exynos_dwc3_trb *trbs, uint32_t count,
    const uint64_t *buf_pas, const uint32_t *lens, bool chain_sg)
{
	if (count == 0u) {
		return;
	}
	for (uint32_t i = 0u; i < count; i++) {
		bool is_last = (i + 1u == count);
		uint32_t flags = DWC3_TRB_CTRL_HWO;
		if (!is_last && chain_sg) {
			flags |= DWC3_TRB_CTRL_CHN;
		}
		if (is_last) {
			flags |= DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC;
		}
		exynos_dwc3_trb_init(&trbs[i], buf_pas[i], lens[i], DWC3_TRBCTL_NORMAL, flags);
	}
}

/* ==========================================================================
 * 5. GS201 / Exynos FDT Discovery & Warm-Handoff vs Cold Reset State Machine
 * ========================================================================== */

enum exynos_usb_max_speed {
	EXYNOS_USB_SPD_HS  = 0,
	EXYNOS_USB_SPD_FS  = 1,
	EXYNOS_USB_SPD_SS  = 4,
	EXYNOS_USB_SPD_SSP = 5,
};

struct exynos_usb_fdt_info {
	nami_fdt_node_t wrap_node;
	nami_fdt_node_t dwc_node;
	nami_fdt_node_t phy_node;
	uint64_t        dwc3_pa;
	uint64_t        dwc3_size;
	uint32_t        irq_intid;
	bool            has_irq;
	uint64_t        phy_usb2_pa;
	uint64_t        phy_usb2_size;
	uint64_t        phy_combo_pa;
	uint64_t        phy_combo_size;
	uint64_t        phy_pcs_pa;
	uint64_t        phy_pcs_size;
	uint64_t        pd_pa;
	uint64_t        pd_size;
	uint64_t        pmu_pa;
	uint32_t        pmu_usb2_off;
	uint32_t        pmu_dp_off;
	uint64_t        dma_pool_pa;
	uint64_t        dma_pool_size;
	uint32_t        fladj_30mhz;
	uint32_t        max_speed;          /* EXYNOS_USB_SPD_* */
	bool            dis_u1_entry;
	bool            dis_u2_entry;
	bool            dis_u2_freeclk_exists;
	bool            has_lpm_erratum;
	bool            is_not_vbus_pad;
	bool            is_peripheral;
};

static inline uint32_t
exynos_usb_parse_max_speed(const char *s)
{
	if (s == NULL) {
		return EXYNOS_USB_SPD_SS;
	}
	if (strcmp(s, "super-speed-plus") == 0) {
		return EXYNOS_USB_SPD_SSP;
	}
	if (strcmp(s, "super-speed") == 0) {
		return EXYNOS_USB_SPD_SS;
	}
	if (strcmp(s, "high-speed") == 0) {
		return EXYNOS_USB_SPD_HS;
	}
	if (strcmp(s, "full-speed") == 0) {
		return EXYNOS_USB_SPD_FS;
	}
	return EXYNOS_USB_SPD_SS;
}

static inline bool
exynos_usb_node_is_dwc3(nami_fdt_node_t node)
{
	return nami_fdt_node_is_compatible(node, "synopsys,dwc3") ||
	       nami_fdt_node_is_compatible(node, "snps,dwc3");
}

static inline bool
exynos_usb_node_is_exynos_wrapper(nami_fdt_node_t node)
{
	return nami_fdt_node_is_compatible(node, "samsung,exynos9-dwusb") ||
	       nami_fdt_node_is_compatible(node, "samsung,exynos-dwusb") ||
	       nami_fdt_node_is_compatible(node, "samsung,exynos850-dwusb") ||
	       nami_fdt_node_is_compatible(node, "google,gs201-dwc3") ||
	       nami_fdt_node_is_compatible(node, "google,gs101-dwc3");
}

static inline bool
exynos_usb_node_is_exynos_phy(nami_fdt_node_t node)
{
	return nami_fdt_node_is_compatible(node, "samsung,exynos-usbdrd-phy") ||
	       nami_fdt_node_is_compatible(node, "samsung,exynos5420-usbdrd-phy") ||
	       nami_fdt_node_is_compatible(node, "google,gs101-usbdrd-phy") ||
	       nami_fdt_node_is_compatible(node, "google,gs201-usbdrd-phy");
}

/*
 * Locate an Exynos / GS201 USBDRD DWC3 controller in live FDT.
 * Strictly refuses Qualcomm DWC3 wrappers (`qcom,dwc*`) so this kext cleanly
 * declines on Snapdragon phones (Pixel 5 / redfin) and QEMU virt.
 */
static inline bool
exynos_usb_parse_fdt(struct exynos_usb_fdt_info *out)
{
	if (out == NULL || !nami_fdt_available()) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->wrap_node = NAMI_FDT_NODE_INVALID;
	out->dwc_node  = NAMI_FDT_NODE_INVALID;
	out->phy_node  = NAMI_FDT_NODE_INVALID;
	out->max_speed = EXYNOS_USB_SPD_SS;
	out->is_peripheral = true;

	static const char *const wrap_compats[] = {
		"samsung,exynos9-dwusb",
		"samsung,exynos-dwusb",
		"samsung,exynos850-dwusb",
		"google,gs201-dwc3",
		"google,gs101-dwc3",
	};

	nami_fdt_node_t wrap = NAMI_FDT_NODE_INVALID;
	nami_fdt_node_t dwc  = NAMI_FDT_NODE_INVALID;

	for (size_t i = 0u; i < sizeof(wrap_compats) / sizeof(wrap_compats[0]); i++) {
		for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, wrap_compats[i]);
		     n != NAMI_FDT_NODE_INVALID;
		     n = nami_fdt_find_compatible(n, wrap_compats[i])) {
			if (!nami_fdt_node_enabled(n)) {
				continue;
			}
			wrap = n;
			for (nami_fdt_node_t ch = nami_fdt_first_child(n);
			     ch != NAMI_FDT_NODE_INVALID;
			     ch = nami_fdt_next_sibling(ch)) {
				if (exynos_usb_node_is_dwc3(ch) && nami_fdt_node_enabled(ch)) {
					dwc = ch;
					break;
				}
			}
			break;
		}
		if (wrap != NAMI_FDT_NODE_INVALID) {
			break;
		}
	}

	/* Fallback: standalone synopsys,dwc3 / snps,dwc3 ONLY if paired with an Exynos PHY. */
	if (wrap == NAMI_FDT_NODE_INVALID) {
		static const char *const dwc_compats[] = { "synopsys,dwc3", "snps,dwc3" };
		for (size_t i = 0u; i < 2u && dwc == NAMI_FDT_NODE_INVALID; i++) {
			for (nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, dwc_compats[i]);
			     n != NAMI_FDT_NODE_INVALID;
			     n = nami_fdt_find_compatible(n, dwc_compats[i])) {
				if (!nami_fdt_node_enabled(n)) {
					continue;
				}
				nami_fdt_node_t parent = nami_fdt_parent(n);
				if (parent != NAMI_FDT_NODE_INVALID &&
				    (nami_fdt_node_compatible_has_prefix(parent, "qcom,") ||
				     nami_fdt_node_is_compatible(parent, "qcom,dwc3"))) {
					continue;
				}
				uint32_t phy_ph = 0u;
				nami_fdt_node_t pn = NAMI_FDT_NODE_INVALID;
				if (nami_fdt_get_u32_index(n, "phys", 0u, &phy_ph)) {
					pn = nami_fdt_find_phandle(phy_ph);
				}
				if ((parent != NAMI_FDT_NODE_INVALID && exynos_usb_node_is_exynos_wrapper(parent)) ||
				    (pn != NAMI_FDT_NODE_INVALID && exynos_usb_node_is_exynos_phy(pn))) {
					wrap = parent;
					dwc  = n;
					break;
				}
			}
		}
	}

	if (wrap == NAMI_FDT_NODE_INVALID && dwc == NAMI_FDT_NODE_INVALID) {
		return false;
	}
	if (dwc == NAMI_FDT_NODE_INVALID) {
		dwc = wrap;
	}
	out->wrap_node = wrap;
	out->dwc_node  = dwc;

	/* DWC3 MMIO base & size */
	if (!nami_fdt_get_reg(dwc, 0u, &out->dwc3_pa, &out->dwc3_size)) {
		if (wrap == NAMI_FDT_NODE_INVALID ||
		    !nami_fdt_get_reg(wrap, 0u, &out->dwc3_pa, &out->dwc3_size)) {
			return false;
		}
	}
	if (out->dwc3_pa == 0ULL) {
		return false;
	}
	if (out->dwc3_size < DWC3_MMIO_MIN_SIZE) {
		out->dwc3_size = DWC3_MMIO_MIN_SIZE;
	}

	/* IRQ (GIC SPI INTID) */
	if (nami_fdt_get_irq(dwc, 0u, &out->irq_intid) ||
	    (wrap != NAMI_FDT_NODE_INVALID && nami_fdt_get_irq(wrap, 0u, &out->irq_intid))) {
		out->has_irq = (out->irq_intid >= 32u);
	}

	/* Optional Exynos USBDRD PHY node */
	uint32_t phy_ph = 0u;
	nami_fdt_node_t phy = NAMI_FDT_NODE_INVALID;
	if (nami_fdt_get_u32_index(dwc, "phys", 0u, &phy_ph) ||
	    (wrap != NAMI_FDT_NODE_INVALID && nami_fdt_get_u32_index(wrap, "phys", 0u, &phy_ph))) {
		phy = nami_fdt_find_phandle(phy_ph);
	}
	if (phy == NAMI_FDT_NODE_INVALID) {
		phy = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-usbdrd-phy");
	}
	if (phy != NAMI_FDT_NODE_INVALID) {
		out->phy_node = phy;
		(void)nami_fdt_get_reg(phy, 0u, &out->phy_usb2_pa, &out->phy_usb2_size);
		(void)nami_fdt_get_reg(phy, 1u, &out->phy_combo_pa, &out->phy_combo_size);
		(void)nami_fdt_get_reg(phy, 2u, &out->phy_pcs_pa, &out->phy_pcs_size);
		uint32_t pmu_ph = 0u;
		if (nami_fdt_get_u32(phy, "samsung,pmu-syscon", &pmu_ph)) {
			nami_fdt_node_t pmu = nami_fdt_find_phandle(pmu_ph);
			if (pmu != NAMI_FDT_NODE_INVALID) {
				(void)nami_fdt_get_reg(pmu, 0u, &out->pmu_pa, NULL);
			}
		}
		(void)nami_fdt_get_u32(phy, "pmu_offset", &out->pmu_usb2_off);
		(void)nami_fdt_get_u32(phy, "pmu_offset_dp", &out->pmu_dp_off);
	}

	/* Optional power-domain (pd-hsi0) */
	uint32_t pd_ph = 0u;
	if ((wrap != NAMI_FDT_NODE_INVALID && nami_fdt_get_u32_index(wrap, "power-domains", 0u, &pd_ph)) ||
	    nami_fdt_get_u32_index(dwc, "power-domains", 0u, &pd_ph)) {
		nami_fdt_node_t pd = nami_fdt_find_phandle(pd_ph);
		if (pd != NAMI_FDT_NODE_INVALID) {
			(void)nami_fdt_get_reg(pd, 0u, &out->pd_pa, &out->pd_size);
		}
	}

	/* Optional reserved DMA memory-region (e.g. xhci_dma@0x97000000) */
	(void)nami_fdt_get_memory_region(dwc, "memory-region", 0u,
	    &out->dma_pool_pa, &out->dma_pool_size);

	/* Quirks & capabilities */
	out->dis_u1_entry          = (nami_fdt_get_prop(dwc, "snps,dis-u1-entry-quirk", NULL) != NULL);
	out->dis_u2_entry          = (nami_fdt_get_prop(dwc, "snps,dis-u2-entry-quirk", NULL) != NULL);
	out->dis_u2_freeclk_exists = (nami_fdt_get_prop(dwc, "snps,dis-u2-freeclk-exists-quirk", NULL) != NULL);
	out->has_lpm_erratum       = (nami_fdt_get_prop(dwc, "snps,has-lpm-erratum", NULL) != NULL);
	uint32_t vbus_pad = 0u;
	if ((wrap != NAMI_FDT_NODE_INVALID && nami_fdt_get_u32(wrap, "is_not_vbus_pad", &vbus_pad) && vbus_pad != 0u) ||
	    (phy != NAMI_FDT_NODE_INVALID && nami_fdt_get_u32(phy, "is_not_vbus_pad", &vbus_pad) && vbus_pad != 0u)) {
		out->is_not_vbus_pad = true;
	}
	(void)nami_fdt_get_u32(dwc, "snps,quirk-frame-length-adjustment", &out->fladj_30mhz);
	out->max_speed = exynos_usb_parse_max_speed(nami_fdt_get_string(dwc, "maximum-speed"));

	const char *dr = nami_fdt_get_string(dwc, "dr_mode");
	if (dr != NULL && strcmp(dr, "host") == 0) {
		out->is_peripheral = false;
	}
	return true;
}

/* ==========================================================================
 * 6. Injectable MMIO Ops & Warm-Handoff vs Cold DWC3 Reset State Machine
 * ========================================================================== */

struct exynos_dwc3_io_ops {
	uint32_t (*rd32)(void *ctx, uint32_t off);
	void     (*wr32)(void *ctx, uint32_t off, uint32_t val);
	void     (*delay_us)(void *ctx, uint32_t us);
};

enum exynos_usb_handoff_mode {
	EXYNOS_USB_HANDOFF_UNPOWERED = 0, /* PD off or invalid GSNPSID */
	EXYNOS_USB_HANDOFF_WARM      = 1, /* ABL fastboot left DWC3 + PHYs live */
	EXYNOS_USB_HANDOFF_COLD      = 2, /* PD on & GSNPSID valid, controller uninitialized */
};

static inline const char *
exynos_usb_handoff_str(enum exynos_usb_handoff_mode mode)
{
	switch (mode) {
	case EXYNOS_USB_HANDOFF_WARM: return "warm";
	case EXYNOS_USB_HANDOFF_COLD: return "cold";
	default:                      return "unpowered";
	}
}

static inline const char *
exynos_usb_speed_str(uint32_t spd)
{
	switch (spd) {
	case DWC3_DCFG_HIGHSPEED:       return "HS";
	case DWC3_DCFG_FULLSPEED:       return "FS";
	case DWC3_DCFG_SUPERSPEED:      return "SS";
	case DWC3_DCFG_SUPERSPEED_PLUS: return "SSP";
	default:                        return "?";
	}
}

static inline const char *
exynos_usb_link_state_str(uint32_t lnk)
{
	switch (lnk) {
	case 0u:  return "U0/L0";
	case 1u:  return "U1/L1";
	case 2u:  return "U2/L2";
	case 3u:  return "U3/SUSP";
	case 4u:  return "SS_DIS";
	case 5u:  return "RX_DET";
	case 6u:  return "SS_INACT";
	case 7u:  return "POLL";
	case 8u:  return "RECOV";
	case 10u: return "COMP";
	case 11u: return "LOOP";
	case 14u: return "RESUME";
	case 15u: return "RESET";
	default:  return "?";
	}
}

/*
 * Inspect DWC3 state left by ABL before writing any register.
 * On `fastboot boot`, ABL leaves the USBDRD power domain, clocks, and HS/SS PHYs
 * initialized with a live GEVNTADR/DEVTEN/DCTL/GCTL(device) configuration; we
 * classify that as WARM and MUST NOT assert GCTL.CORESOFTRESET or PHYSOFTRST
 * (which would drop SuperSpeed PIPE/UTMI clocks or tear down live PHY rails).
 */
static inline enum exynos_usb_handoff_mode
exynos_dwc3_classify_handoff(const struct exynos_dwc3_io_ops *io, void *io_ctx,
    bool pd_is_on, uint32_t *gsnpsid_out)
{
	if (!pd_is_on || io == NULL || io->rd32 == NULL) {
		if (gsnpsid_out != NULL) {
			*gsnpsid_out = 0u;
		}
		return EXYNOS_USB_HANDOFF_UNPOWERED;
	}
	uint32_t id = io->rd32(io_ctx, DWC3_GSNPSID);
	if (gsnpsid_out != NULL) {
		*gsnpsid_out = id;
	}
	if (!exynos_dwc3_gsnpsid_valid(id)) {
		return EXYNOS_USB_HANDOFF_UNPOWERED;
	}
	uint32_t evlo   = io->rd32(io_ctx, DWC3_GEVNTADRLO(0u));
	uint32_t evhi   = io->rd32(io_ctx, DWC3_GEVNTADRHI(0u));
	uint32_t devten = io->rd32(io_ctx, DWC3_DEVTEN);
	uint32_t dctl   = io->rd32(io_ctx, DWC3_DCTL);
	uint32_t gctl   = io->rd32(io_ctx, DWC3_GCTL);
	uint32_t prtcap = (gctl & DWC3_GCTL_PRTCAPDIR_MASK) >> DWC3_GCTL_PRTCAPDIR_SHIFT;

	if (evlo != 0u || evhi != 0u || devten != 0u ||
	    (dctl & DWC3_DCTL_RUN_STOP) != 0u ||
	    prtcap == DWC3_GCTL_PRTCAP_DEVICE) {
		return EXYNOS_USB_HANDOFF_WARM;
	}
	return EXYNOS_USB_HANDOFF_COLD;
}

static inline int
exynos_dwc3_hw_exec_depcmd(const struct exynos_dwc3_io_ops *io, void *io_ctx,
    uint8_t ep, const struct exynos_dwc3_depcmd *cmd, uint8_t *rsc_idx_out)
{
	io->wr32(io_ctx, DWC3_DEPCMDPAR0(ep), cmd->par0);
	io->wr32(io_ctx, DWC3_DEPCMDPAR1(ep), cmd->par1);
	io->wr32(io_ctx, DWC3_DEPCMDPAR2(ep), cmd->par2);
	io->wr32(io_ctx, DWC3_DEPCMD(ep), cmd->cmd | DWC3_DEPCMD_CMDACT);
	for (int i = 0; i < 1000; i++) {
		uint32_t v = io->rd32(io_ctx, DWC3_DEPCMD(ep));
		if ((v & DWC3_DEPCMD_CMDACT) == 0u) {
			uint32_t status = exynos_dwc3_depcmd_status(v);
			if (status != 0u) {
				return -EIO;
			}
			if (rsc_idx_out != NULL) {
				*rsc_idx_out = exynos_dwc3_depcmd_rsc_idx(v);
			}
			return 0;
		}
		if (io->delay_us != NULL) {
			io->delay_us(io_ctx, 1u);
		}
	}
	return -ETIMEDOUT;
}

static inline int
exynos_dwc3_hw_setup_ep0(const struct exynos_dwc3_io_ops *io, void *io_ctx, uint16_t init_mps)
{
	struct exynos_dwc3_depcmd scfg = exynos_dwc3_cmd_depstrtcfg(0u);
	struct exynos_dwc3_depcmd ep0_out = exynos_dwc3_cmd_depcfg(
	    EXYNOS_USB_EP0_OUT, DWC3_EP_TYPE_CONTROL, init_mps, 0u, 0u,
	    DWC3_DEPCFG_ACTION_INIT, 0u, true, false, true);
	struct exynos_dwc3_depcmd ep0_in = exynos_dwc3_cmd_depcfg(
	    EXYNOS_USB_EP0_IN, DWC3_EP_TYPE_CONTROL, init_mps, 0u, 0u,
	    DWC3_DEPCFG_ACTION_INIT, 0u, true, false, true);
	struct exynos_dwc3_depcmd xfer = exynos_dwc3_cmd_depxfercfg(1u);

	int rc;
	if ((rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP0_OUT, &scfg, NULL)) != 0) {
		return rc;
	}
	if ((rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP0_OUT, &ep0_out, NULL)) != 0) {
		return rc;
	}
	if ((rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP0_OUT, &xfer, NULL)) != 0) {
		return rc;
	}
	if ((rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP0_IN, &ep0_in, NULL)) != 0) {
		return rc;
	}
	if ((rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP0_IN, &xfer, NULL)) != 0) {
		return rc;
	}
	io->wr32(io_ctx, DWC3_DALEPENA, (1u << EXYNOS_USB_EP0_OUT) | (1u << EXYNOS_USB_EP0_IN));
	return 0;
}

/*
 * Initialize the DWC3 device controller in either WARM (ABL fastboot handoff) or
 * COLD (uninitialized controller with PD on) mode, program the event ring and EP0,
 * and leave DCTL.RUN_STOP ready to assert (caller arms SETUP TRB first, then sets
 * DCTL.RUN_STOP).
 */
static inline int
exynos_dwc3_hw_init_device(const struct exynos_dwc3_io_ops *io, void *io_ctx,
    enum exynos_usb_handoff_mode mode, const struct exynos_usb_fdt_info *info,
    uint64_t evt_pa, uint32_t evt_size, bool allow_superspeed)
{
	if (mode == EXYNOS_USB_HANDOFF_UNPOWERED || io == NULL ||
	    io->rd32 == NULL || io->wr32 == NULL || evt_size < 16u) {
		return -ENODEV;
	}

	/* If controller is currently running (warm ABL fastboot), halt cleanly first. */
	uint32_t dctl = io->rd32(io_ctx, DWC3_DCTL);
	if ((dctl & DWC3_DCTL_RUN_STOP) != 0u) {
		io->wr32(io_ctx, DWC3_DCTL, dctl & ~DWC3_DCTL_RUN_STOP);
		for (int i = 0; i < 500; i++) {
			if ((io->rd32(io_ctx, DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) != 0u) {
				break;
			}
			if (io->delay_us != NULL) {
				io->delay_us(io_ctx, 1000u);
			}
		}
	}

	/*
	 * Cold-only core reset: never run GCTL.CORESOFTRESET / PHYSOFTRST on warm
	 * fastboot handoff so live GS201 USB3/USB2 PHY rails and PIPE clocks stay intact.
	 */
	if (mode == EXYNOS_USB_HANDOFF_COLD) {
		uint32_t gctl = io->rd32(io_ctx, DWC3_GCTL);
		io->wr32(io_ctx, DWC3_GCTL, gctl | DWC3_GCTL_CORESOFTRESET);
		io->wr32(io_ctx, DWC3_GUSB2PHYCFG(0u),
		    io->rd32(io_ctx, DWC3_GUSB2PHYCFG(0u)) | DWC3_GUSB2PHYCFG_PHYSOFTRST);
		io->wr32(io_ctx, DWC3_GUSB3PIPECTL(0u),
		    io->rd32(io_ctx, DWC3_GUSB3PIPECTL(0u)) | DWC3_GUSB3PIPECTL_PHYSOFTRST);
		if (io->delay_us != NULL) {
			io->delay_us(io_ctx, 1000u);
		}
		io->wr32(io_ctx, DWC3_GUSB2PHYCFG(0u),
		    io->rd32(io_ctx, DWC3_GUSB2PHYCFG(0u)) & ~DWC3_GUSB2PHYCFG_PHYSOFTRST);
		io->wr32(io_ctx, DWC3_GUSB3PIPECTL(0u),
		    io->rd32(io_ctx, DWC3_GUSB3PIPECTL(0u)) & ~DWC3_GUSB3PIPECTL_PHYSOFTRST);
		io->wr32(io_ctx, DWC3_GCTL, gctl & ~DWC3_GCTL_CORESOFTRESET);
		if (io->delay_us != NULL) {
			io->delay_us(io_ctx, 1000u);
		}

		/* Configure device mode & safe clock/UTMI defaults. */
		uint32_t phy2 = io->rd32(io_ctx, DWC3_GUSB2PHYCFG(0u));
		phy2 &= ~(DWC3_GUSB2PHYCFG_SUSPHY | DWC3_GUSB2PHYCFG_USBTRDTIM_M);
		phy2 |= (9u << DWC3_GUSB2PHYCFG_USBTRDTIM_S); /* 8-bit UTMI */
		if (info != NULL && info->dis_u2_freeclk_exists) {
			phy2 &= ~DWC3_GUSB2PHYCFG_U2_FREECLK;
		}
		io->wr32(io_ctx, DWC3_GUSB2PHYCFG(0u), phy2);

		gctl = io->rd32(io_ctx, DWC3_GCTL);
		gctl &= ~(DWC3_GCTL_PRTCAPDIR_MASK | DWC3_GCTL_SCALEDOWN_MASK | DWC3_GCTL_PWRDNSCALE_MASK);
		gctl |= (DWC3_GCTL_PRTCAP_DEVICE << DWC3_GCTL_PRTCAPDIR_SHIFT) |
		        DWC3_GCTL_U2RSTECN | DWC3_GCTL_DSBLCLKGTNG |
		        (2u << DWC3_GCTL_PWRDNSCALE_SHIFT);
		io->wr32(io_ctx, DWC3_GCTL, gctl);
	}

	/* Apply GS201 frame-length adjustment quirk if present in FDT. */
	if (info != NULL && info->fladj_30mhz != 0u) {
		uint32_t fladj = io->rd32(io_ctx, DWC3_GFLADJ);
		fladj &= ~DWC3_GFLADJ_30MHZ_MASK;
		fladj |= (info->fladj_30mhz & DWC3_GFLADJ_30MHZ_MASK) | DWC3_GFLADJ_30MHZ_SDBND_SEL;
		io->wr32(io_ctx, DWC3_GFLADJ, fladj);
	}

	/* Device-only soft reset (leaves global PHY & link PLL state intact). */
	io->wr32(io_ctx, DWC3_DCTL, DWC3_DCTL_CSFTRST);
	int i;
	for (i = 0; i < 500; i++) {
		if ((io->rd32(io_ctx, DWC3_DCTL) & DWC3_DCTL_CSFTRST) == 0u) {
			break;
		}
		if (io->delay_us != NULL) {
			io->delay_us(io_ctx, 1000u);
		}
	}
	if ((io->rd32(io_ctx, DWC3_DCTL) & DWC3_DCTL_CSFTRST) != 0u) {
		return -ETIMEDOUT;
	}

	/* Honor GS201 U1/U2 entry disable quirks in DCTL. */
	if (info != NULL && (info->dis_u1_entry || info->dis_u2_entry)) {
		uint32_t dc = io->rd32(io_ctx, DWC3_DCTL);
		if (info->dis_u1_entry) {
			dc &= ~(DWC3_DCTL_INITU1ENA | DWC3_DCTL_ACCEPTU1ENA);
		}
		if (info->dis_u2_entry) {
			dc &= ~(DWC3_DCTL_INITU2ENA | DWC3_DCTL_ACCEPTU2ENA);
		}
		io->wr32(io_ctx, DWC3_DCTL, dc);
	}

	/* Event buffer 0 (interrupt masked until IRQ/poll loop arms it). */
	io->wr32(io_ctx, DWC3_GEVNTADRLO(0u), (uint32_t)(evt_pa & 0xFFFFFFFFu));
	io->wr32(io_ctx, DWC3_GEVNTADRHI(0u), (uint32_t)(evt_pa >> 32));
	io->wr32(io_ctx, DWC3_GEVNTSIZ(0u), DWC3_GEVNTSIZ_INTMASK | (evt_size & DWC3_GEVNTSIZ_SIZE_MASK));
	uint32_t stale_cnt = io->rd32(io_ctx, DWC3_GEVNTCOUNT(0u)) & DWC3_GEVNTCOUNT_MASK;
	if (stale_cnt != 0u) {
		io->wr32(io_ctx, DWC3_GEVNTCOUNT(0u), stale_cnt);
	}

	/* Maximum speed (SuperSpeed / SSP with hardware fallback to HS, or forced HS). */
	uint32_t want_spd = DWC3_DCFG_HIGHSPEED;
	if (allow_superspeed) {
		uint32_t fdt_spd = (info != NULL) ? info->max_speed : EXYNOS_USB_SPD_SS;
		if (fdt_spd == EXYNOS_USB_SPD_SSP) {
			want_spd = DWC3_DCFG_SUPERSPEED_PLUS;
		} else if (fdt_spd == EXYNOS_USB_SPD_SS) {
			want_spd = DWC3_DCFG_SUPERSPEED;
		}
	}
	uint32_t dcfg = io->rd32(io_ctx, DWC3_DCFG) & ~(DWC3_DCFG_DEVSPD_MASK | DWC3_DCFG_DEVADDR_MASK);
	io->wr32(io_ctx, DWC3_DCFG, dcfg | want_spd);
	io->wr32(io_ctx, DWC3_DEVTEN, DWC3_DEVTEN_DEFAULT_MASK);

	return exynos_dwc3_hw_setup_ep0(io, io_ctx, 512u);
}

static inline int
exynos_dwc3_hw_run_stop(const struct exynos_dwc3_io_ops *io, void *io_ctx, bool run)
{
	uint32_t dctl = io->rd32(io_ctx, DWC3_DCTL);
	if (run) {
		io->wr32(io_ctx, DWC3_DCTL, dctl | DWC3_DCTL_RUN_STOP);
		for (int i = 0; i < 500; i++) {
			if ((io->rd32(io_ctx, DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) == 0u) {
				return 0;
			}
			if (io->delay_us != NULL) {
				io->delay_us(io_ctx, 1000u);
			}
		}
		return -ETIMEDOUT;
	}
	io->wr32(io_ctx, DWC3_DCTL, dctl & ~DWC3_DCTL_RUN_STOP);
	for (int i = 0; i < 500; i++) {
		if ((io->rd32(io_ctx, DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) != 0u) {
			return 0;
		}
		if (io->delay_us != NULL) {
			io->delay_us(io_ctx, 1000u);
		}
	}
	return -ETIMEDOUT;
}

static inline int
exynos_dwc3_hw_configure_data_eps(const struct exynos_dwc3_io_ops *io, void *io_ctx, bool is_ss)
{
	uint16_t bulk_mps   = is_ss ? 1024u : 512u;
	uint8_t  bulk_burst = is_ss ? 3u : 0u; /* maxBurst=3 (4 packets = 4 KiB) at SS */

	struct exynos_dwc3_depcmd scfg = exynos_dwc3_cmd_depstrtcfg(2u);
	struct exynos_dwc3_depcmd rx_cfg = exynos_dwc3_cmd_depcfg(
	    EXYNOS_USB_EP_RX, DWC3_EP_TYPE_BULK, bulk_mps, bulk_burst, 0u,
	    DWC3_DEPCFG_ACTION_INIT, 0u, true, true, false);
	struct exynos_dwc3_depcmd tx_cfg = exynos_dwc3_cmd_depcfg(
	    EXYNOS_USB_EP_TX, DWC3_EP_TYPE_BULK, bulk_mps, bulk_burst, 1u,
	    DWC3_DEPCFG_ACTION_INIT, 0u, true, false, false);
	struct exynos_dwc3_depcmd int_cfg = exynos_dwc3_cmd_depcfg(
	    EXYNOS_USB_EP_INT, DWC3_EP_TYPE_INT, 16u, 0u, 2u,
	    DWC3_DEPCFG_ACTION_INIT, 8u, true, false, false);
	struct exynos_dwc3_depcmd xfer = exynos_dwc3_cmd_depxfercfg(1u);

	int rc;
	if ((rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP0_OUT, &scfg, NULL)) != 0 ||
	    (rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP_RX, &rx_cfg, NULL)) != 0 ||
	    (rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP_RX, &xfer, NULL)) != 0 ||
	    (rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP_TX, &tx_cfg, NULL)) != 0 ||
	    (rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP_TX, &xfer, NULL)) != 0 ||
	    (rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP_INT, &int_cfg, NULL)) != 0 ||
	    (rc = exynos_dwc3_hw_exec_depcmd(io, io_ctx, EXYNOS_USB_EP_INT, &xfer, NULL)) != 0) {
		return rc;
	}
	uint32_t ena = io->rd32(io_ctx, DWC3_DALEPENA);
	ena |= (1u << EXYNOS_USB_EP_RX) | (1u << EXYNOS_USB_EP_TX) | (1u << EXYNOS_USB_EP_INT);
	io->wr32(io_ctx, DWC3_DALEPENA, ena);
	return 0;
}

/* ==========================================================================
 * 7. CDC-ECM & CDC-NCM 1.0 USB Descriptors, Control Plane, and NTB-16 Framing
 * ========================================================================== */

enum exynos_usb_net_mode {
	EXYNOS_USB_NET_ECM = 0,
	EXYNOS_USB_NET_NCM = 1,
};

#define EXYNOS_NCM_NTB_MIN_SIZE       2048u
#define EXYNOS_NCM_NTB_DEFAULT_SIZE   16384u
#define EXYNOS_NCM_NDP_ALIGNMENT      4u
#define EXYNOS_NCM_NDP_DIVISOR        4u
#define EXYNOS_NCM_NDP_REMAINDER      0u
#define EXYNOS_NCM_MIN_DATAGRAM       60u
#define EXYNOS_NCM_MAX_DATAGRAM       1514u
#define EXYNOS_NCM_ETH_HDR_LEN        14u
#define EXYNOS_NCM_ETH_MAX_LEN        1518u
#define EXYNOS_NCM_OUT_MAX_DGRAMS     32u
#define EXYNOS_NCM_TX_MAX_DGRAMS      16u
#define EXYNOS_NCM_MAX_NDPS           16u

#define EXYNOS_NCM_NTH16_SIG          0x484D434Eu /* "NCMH" */
#define EXYNOS_NCM_NDP16_SIG_NOCRC    0x304D434Eu /* "NCM0" */
#define EXYNOS_NCM_NDP16_SIG_CRC      0x314D434Eu /* "NCM1" (unsupported) */
#define EXYNOS_NCM_NTH16_LEN          12u
#define EXYNOS_NCM_NDP16_HDR_LEN      8u
#define EXYNOS_NCM_NDP16_MIN_LEN      16u
#define EXYNOS_NCM_NTB_PARAMS_LEN     28u

/* CDC / CDC-NCM class requests */
#define EXYNOS_CDC_REQ_SET_ETH_MCAST      0x40u
#define EXYNOS_CDC_REQ_SET_ETH_PKT_FILTER 0x43u
#define EXYNOS_NCM_REQ_GET_NTB_PARAMETERS 0x80u
#define EXYNOS_NCM_REQ_GET_NET_ADDRESS    0x81u
#define EXYNOS_NCM_REQ_SET_NET_ADDRESS    0x82u
#define EXYNOS_NCM_REQ_GET_NTB_FORMAT     0x83u
#define EXYNOS_NCM_REQ_SET_NTB_FORMAT     0x84u
#define EXYNOS_NCM_REQ_GET_NTB_INPUT_SIZE 0x85u
#define EXYNOS_NCM_REQ_SET_NTB_INPUT_SIZE 0x86u
#define EXYNOS_NCM_REQ_GET_MAX_DGRAM_SIZE 0x87u
#define EXYNOS_NCM_REQ_SET_MAX_DGRAM_SIZE 0x88u
#define EXYNOS_NCM_REQ_GET_CRC_MODE       0x89u
#define EXYNOS_NCM_REQ_SET_CRC_MODE       0x8Au

#define EXYNOS_NCM_CAP_PKT_FILTER         (1u << 0)
#define EXYNOS_NCM_CAP_NET_ADDRESS        (1u << 1)
#define EXYNOS_NCM_CAP_MAX_DATAGRAM       (1u << 3)
#define EXYNOS_NCM_BM_CAPABILITIES \
	(EXYNOS_NCM_CAP_PKT_FILTER | EXYNOS_NCM_CAP_NET_ADDRESS | EXYNOS_NCM_CAP_MAX_DATAGRAM)

#define EXYNOS_CDC_NOTIFY_NETWORK_CONN    0x00u
#define EXYNOS_CDC_NOTIFY_SPEED_CHANGE    0x2Au

/* Standard USB request codes */
#define EXYNOS_USB_REQ_GET_STATUS         0x00u
#define EXYNOS_USB_REQ_CLEAR_FEATURE      0x01u
#define EXYNOS_USB_REQ_SET_FEATURE        0x03u
#define EXYNOS_USB_REQ_SET_ADDRESS        0x05u
#define EXYNOS_USB_REQ_GET_DESCRIPTOR     0x06u
#define EXYNOS_USB_REQ_GET_CONFIGURATION  0x08u
#define EXYNOS_USB_REQ_SET_CONFIGURATION  0x09u
#define EXYNOS_USB_REQ_GET_INTERFACE      0x0Au
#define EXYNOS_USB_REQ_SET_INTERFACE      0x0Bu
#define EXYNOS_USB_REQ_SET_SEL            0x30u
#define EXYNOS_USB_REQ_SET_ISOCH_DELAY    0x31u

#define EXYNOS_USB_DT_DEVICE              1u
#define EXYNOS_USB_DT_CONFIG              2u
#define EXYNOS_USB_DT_STRING              3u
#define EXYNOS_USB_DT_BOS                 15u

/* NamiOS `ue0` contract: 192.168.7.2 (phone) <-> 192.168.7.1 (host), netlog UDP 6666 */
#define EXYNOS_USB_PHONE_IPV4             0xC0A80702u /* 192.168.7.2 */
#define EXYNOS_USB_HOST_IPV4              0xC0A80701u /* 192.168.7.1 */
#define EXYNOS_USB_SUBNET_MASK            0xFFFFFF00u /* /24 */
#define EXYNOS_USB_BCAST_IPV4             0xC0A807FFu /* 192.168.7.255 */
#define EXYNOS_USB_NETLOG_PORT            6666u
#define EXYNOS_USB_FLAME_CMD_PORT         5141u /* compatible with tools/flame-cmd.py reboot */
#define EXYNOS_USB_CTRL_PORT              5143u
#define EXYNOS_USB_NETLOG_MAX_PAYLOAD     1400u

enum exynos_usb_remote_cmd {
	EXYNOS_USB_CMD_NONE            = 0,
	EXYNOS_USB_CMD_REBOOT_FASTBOOT = 1,
	EXYNOS_USB_CMD_REBOOT_SYNC     = 2,
	EXYNOS_USB_CMD_HALT            = 3,
};

static const uint8_t exynos_usb_phone_mac[6] = { 0x02u, 0x00u, 0x5Eu, 0x77u, 0xEEu, 0x02u };
static const uint8_t exynos_usb_host_mac[6]  = { 0x02u, 0x00u, 0x5Eu, 0x77u, 0xEEu, 0x01u };

/* ---- CDC-ECM Device & Configuration Descriptors ---- */
static const uint8_t exynos_ecm_dev_desc[18] = {
	18, 1, 0x10, 0x02, 0x02, 0x00, 0x00, 64,
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};

static const uint8_t exynos_ecm_dev_desc_ss[18] = {
	18, 1, 0x00, 0x03, 0x02, 0x00, 0x00, 9,
	0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};

static const uint8_t exynos_usb_bos_desc[22] = {
	5, 0x0F, 22, 0, 2,
	7, 0x10, 0x02, 0x02, 0x00, 0x00, 0x00,
	10, 0x10, 0x03, 0x00, 0x0E, 0x00, 0x01, 0x0A, 0x20, 0x00,
};

static const uint8_t exynos_ecm_cfg_desc[80] = {
	9, 2, 80, 0, 2, 1, 0, 0x80, 250,
	9, 4, 0, 0, 1, 0x02, 0x06, 0x00, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x06, 0, 1,
	13, 0x24, 0x0F, 4, 0, 0, 0, 0, 0xEA, 0x05, 0, 0, 0,
	7, 5, 0x82, 0x03, 16, 0, 9,
	9, 4, 1, 0, 0, 0x0A, 0x00, 0x00, 0,
	9, 4, 1, 1, 2, 0x0A, 0x00, 0x00, 0,
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,
};

static const uint8_t exynos_ecm_cfg_desc_ss[98] = {
	9, 2, 98, 0, 2, 1, 0, 0x80, 112,
	9, 4, 0, 0, 1, 0x02, 0x06, 0x00, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x06, 0, 1,
	13, 0x24, 0x0F, 4, 0, 0, 0, 0, 0xEA, 0x05, 0, 0, 0,
	7, 5, 0x82, 0x03, 16, 0, 9,
	6, 0x30, 0, 0, 16, 0,
	9, 4, 1, 0, 0, 0x0A, 0x00, 0x00, 0,
	9, 4, 1, 1, 2, 0x0A, 0x00, 0x00, 0,
	7, 5, 0x81, 0x02, 0x00, 0x04, 0,
	6, 0x30, 3, 0, 0, 0,
	7, 5, 0x01, 0x02, 0x00, 0x04, 0,
	6, 0x30, 3, 0, 0, 0,
};

/* ---- CDC-NCM 1.0 Device & Configuration Descriptors ---- */
static const uint8_t exynos_ncm_dev_desc[18] = {
	18, 1, 0x10, 0x02, 0xEF, 0x02, 0x01, 64,
	0x09, 0x12, 0x01, 0x00, 0x00, 0x02, 1, 2, 3, 1,
};

static const uint8_t exynos_ncm_dev_desc_ss[18] = {
	18, 1, 0x00, 0x03, 0xEF, 0x02, 0x01, 9,
	0x09, 0x12, 0x01, 0x00, 0x00, 0x02, 1, 2, 3, 1,
};

static const uint8_t exynos_ncm_cfg_desc[94] = {
	9, 2, 94, 0, 2, 1, 0, 0x80, 250,
	8, 0x0B, 0, 2, 0x02, 0x0D, 0x00, 0,
	9, 4, 0, 0, 1, 0x02, 0x0D, 0x00, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x06, 0, 1,
	13, 0x24, 0x0F, 4, 0, 0, 0, 0, 0xEA, 0x05, 0, 0, 0,
	6, 0x24, 0x1A, 0x00, 0x01, EXYNOS_NCM_BM_CAPABILITIES,
	7, 5, 0x82, 0x03, 16, 0, 9,
	9, 4, 1, 0, 0, 0x0A, 0x00, 0x01, 0,
	9, 4, 1, 1, 2, 0x0A, 0x00, 0x01, 0,
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,
};

static const uint8_t exynos_ncm_cfg_desc_ss[112] = {
	9, 2, 112, 0, 2, 1, 0, 0x80, 112,
	8, 0x0B, 0, 2, 0x02, 0x0D, 0x00, 0,
	9, 4, 0, 0, 1, 0x02, 0x0D, 0x00, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x06, 0, 1,
	13, 0x24, 0x0F, 4, 0, 0, 0, 0, 0xEA, 0x05, 0, 0, 0,
	6, 0x24, 0x1A, 0x00, 0x01, EXYNOS_NCM_BM_CAPABILITIES,
	7, 5, 0x82, 0x03, 16, 0, 9,
	6, 0x30, 0, 0, 16, 0,
	9, 4, 1, 0, 0, 0x0A, 0x00, 0x01, 0,
	9, 4, 1, 1, 2, 0x0A, 0x00, 0x01, 0,
	7, 5, 0x81, 0x02, 0x00, 0x04, 0,
	6, 0x30, 3, 0, 0, 0,
	7, 5, 0x01, 0x02, 0x00, 0x04, 0,
	6, 0x30, 3, 0, 0, 0,
};

/* ---- Little-endian encoding helpers ---- */
static inline uint16_t
exynos_usb_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t
exynos_usb_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
exynos_usb_put16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void
exynos_usb_put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
	p[2] = (uint8_t)((v >> 16) & 0xFFu);
	p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint32_t
exynos_usb_align4(uint32_t v)
{
	return (v + 3u) & ~3u;
}

static inline uint32_t
exynos_usb_build_string_desc(uint8_t idx, bool is_ncm, uint8_t *out, uint32_t out_cap)
{
	if (out == NULL || out_cap < 4u) {
		return 0u;
	}
	if (idx == 0u) {
		out[0] = 4u;
		out[1] = EXYNOS_USB_DT_STRING;
		out[2] = 0x09u;
		out[3] = 0x04u; /* en-US */
		return 4u;
	}
	const char *str = NULL;
	switch (idx) {
	case 1u: str = "NamiOS"; break;
	case 2u: str = is_ncm ? "NamiOS USB Ethernet (GS201 NCM)" : "NamiOS USB Ethernet (GS201 ECM)"; break;
	case 3u: str = "0001"; break;
	case 4u: str = "02005E77EE01"; break;
	default: return 0u;
	}
	uint32_t n = 2u;
	for (; *str != '\0' && (n + 2u) <= out_cap && (n + 2u) <= 126u; str++) {
		out[n++] = (uint8_t)*str;
		out[n++] = 0u;
	}
	out[0] = (uint8_t)n;
	out[1] = EXYNOS_USB_DT_STRING;
	return n;
}

/* ---- CDC Notifications ---- */
static inline void
exynos_usb_fill_conn_notify(uint8_t out[8], bool connected)
{
	out[0] = 0xA1u;
	out[1] = EXYNOS_CDC_NOTIFY_NETWORK_CONN;
	out[2] = connected ? 1u : 0u;
	out[3] = 0u;
	out[4] = 0u;
	out[5] = 0u;
	out[6] = 0u;
	out[7] = 0u;
}

static inline void
exynos_usb_fill_speed_notify(uint8_t out[16], uint32_t dl_bps, uint32_t ul_bps)
{
	out[0] = 0xA1u;
	out[1] = EXYNOS_CDC_NOTIFY_SPEED_CHANGE;
	out[2] = 0u;
	out[3] = 0u;
	out[4] = 0u;
	out[5] = 0u;
	out[6] = 8u;
	out[7] = 0u;
	exynos_usb_put32(out + 8u, dl_bps);
	exynos_usb_put32(out + 12u, ul_bps);
}

static inline void
exynos_ncm_fill_ntb_params(uint8_t out[EXYNOS_NCM_NTB_PARAMS_LEN],
    uint32_t ntb_in_max, uint32_t ntb_out_max)
{
	memset(out, 0, EXYNOS_NCM_NTB_PARAMS_LEN);
	exynos_usb_put16(out + 0u,  EXYNOS_NCM_NTB_PARAMS_LEN);
	exynos_usb_put16(out + 2u,  0x0001u); /* NTB-16 only */
	exynos_usb_put32(out + 4u,  ntb_in_max);
	exynos_usb_put16(out + 8u,  EXYNOS_NCM_NDP_DIVISOR);
	exynos_usb_put16(out + 10u, EXYNOS_NCM_NDP_REMAINDER);
	exynos_usb_put16(out + 12u, EXYNOS_NCM_NDP_ALIGNMENT);
	exynos_usb_put16(out + 14u, 0u);
	exynos_usb_put32(out + 16u, ntb_out_max);
	exynos_usb_put16(out + 20u, EXYNOS_NCM_NDP_DIVISOR);
	exynos_usb_put16(out + 22u, EXYNOS_NCM_NDP_REMAINDER);
	exynos_usb_put16(out + 24u, EXYNOS_NCM_NDP_ALIGNMENT);
	exynos_usb_put16(out + 26u, EXYNOS_NCM_OUT_MAX_DGRAMS);
}

/* ---- CDC-NCM 1.0 Control State ---- */
struct exynos_ncm_ctrl_state {
	uint32_t ntb_cap;
	uint32_t ntb_in_max;
	uint16_t max_dgram;
	uint8_t  host_mac[6];
};

static inline void
exynos_ncm_ctrl_init(struct exynos_ncm_ctrl_state *s, uint32_t ntb_cap,
    const uint8_t default_host_mac[6])
{
	s->ntb_cap = (ntb_cap >= EXYNOS_NCM_NTB_MIN_SIZE) ? ntb_cap : EXYNOS_NCM_NTB_MIN_SIZE;
	s->ntb_in_max = s->ntb_cap;
	s->max_dgram = EXYNOS_NCM_MAX_DATAGRAM;
	memcpy(s->host_mac, default_host_mac, 6u);
}

static inline void
exynos_ncm_ctrl_reset_params(struct exynos_ncm_ctrl_state *s)
{
	s->ntb_in_max = s->ntb_cap;
	s->max_dgram  = EXYNOS_NCM_MAX_DATAGRAM;
}

static inline bool
exynos_ncm_ctrl_setup(struct exynos_ncm_ctrl_state *s,
    uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex, uint16_t wLength,
    uint8_t *data_out, uint32_t *out_len, uint8_t *pending_out_req)
{
	*out_len = 0u;
	*pending_out_req = 0u;
	if (wIndex != 0u) {
		return false;
	}
	if (bmRequestType == 0xA1u) {
		switch (bRequest) {
		case EXYNOS_NCM_REQ_GET_NTB_PARAMETERS:
			if (wValue != 0u || wLength == 0u) {
				return false;
			}
			exynos_ncm_fill_ntb_params(data_out, s->ntb_cap, s->ntb_cap);
			*out_len = EXYNOS_NCM_NTB_PARAMS_LEN;
			return true;
		case EXYNOS_NCM_REQ_GET_NET_ADDRESS:
			if (wValue != 0u || wLength < 6u) {
				return false;
			}
			memcpy(data_out, s->host_mac, 6u);
			*out_len = 6u;
			return true;
		case EXYNOS_NCM_REQ_GET_NTB_FORMAT:
			if (wValue != 0u || wLength < 2u) {
				return false;
			}
			exynos_usb_put16(data_out, 0u);
			*out_len = 2u;
			return true;
		case EXYNOS_NCM_REQ_GET_NTB_INPUT_SIZE:
			if (wValue != 0u || wLength < 4u) {
				return false;
			}
			exynos_usb_put32(data_out, s->ntb_in_max);
			*out_len = 4u;
			return true;
		case EXYNOS_NCM_REQ_GET_MAX_DGRAM_SIZE:
			if (wValue != 0u || wLength < 2u) {
				return false;
			}
			exynos_usb_put16(data_out, s->max_dgram);
			*out_len = 2u;
			return true;
		case EXYNOS_NCM_REQ_GET_CRC_MODE:
			if (wValue != 0u || wLength < 2u) {
				return false;
			}
			exynos_usb_put16(data_out, 0u);
			*out_len = 2u;
			return true;
		default:
			return false;
		}
	}
	if (bmRequestType == 0x21u) {
		switch (bRequest) {
		case EXYNOS_CDC_REQ_SET_ETH_PKT_FILTER:
			return wLength == 0u;
		case EXYNOS_CDC_REQ_SET_ETH_MCAST:
			if (wLength == 0u) {
				return true;
			}
			if (wLength > 64u || (wLength % 6u) != 0u) {
				return false;
			}
			*pending_out_req = bRequest;
			return true;
		case EXYNOS_NCM_REQ_SET_NET_ADDRESS:
			if (wValue != 0u || wLength != 6u) {
				return false;
			}
			*pending_out_req = bRequest;
			return true;
		case EXYNOS_NCM_REQ_SET_NTB_FORMAT:
			return wValue == 0u && wLength == 0u;
		case EXYNOS_NCM_REQ_SET_NTB_INPUT_SIZE:
			if (wValue != 0u || wLength != 4u) {
				return false;
			}
			*pending_out_req = bRequest;
			return true;
		case EXYNOS_NCM_REQ_SET_MAX_DGRAM_SIZE:
			if (wValue != 0u || wLength != 2u) {
				return false;
			}
			*pending_out_req = bRequest;
			return true;
		case EXYNOS_NCM_REQ_SET_CRC_MODE:
			return wValue == 0u && wLength == 0u;
		default:
			return false;
		}
	}
	return false;
}

static inline bool
exynos_ncm_ctrl_out_complete(struct exynos_ncm_ctrl_state *s, uint8_t req,
    const uint8_t *data, uint32_t len)
{
	switch (req) {
	case EXYNOS_CDC_REQ_SET_ETH_MCAST:
		return true;
	case EXYNOS_NCM_REQ_SET_NET_ADDRESS:
		if (len < 6u) {
			return false;
		}
		memcpy(s->host_mac, data, 6u);
		return true;
	case EXYNOS_NCM_REQ_SET_NTB_INPUT_SIZE: {
		if (len < 4u) {
			return false;
		}
		uint32_t sz = exynos_usb_le32(data);
		if (sz < EXYNOS_NCM_NTB_MIN_SIZE) {
			return false;
		}
		if (sz > s->ntb_cap) {
			sz = s->ntb_cap;
		}
		s->ntb_in_max = sz;
		return true;
	}
	case EXYNOS_NCM_REQ_SET_MAX_DGRAM_SIZE: {
		if (len < 2u) {
			return false;
		}
		uint16_t sz = exynos_usb_le16(data);
		if (sz < EXYNOS_NCM_MIN_DATAGRAM || sz > EXYNOS_NCM_MAX_DATAGRAM) {
			return false;
		}
		s->max_dgram = sz;
		return true;
	}
	default:
		return false;
	}
}

/* ---- Pure EP0 Setup Dispatcher (for both kernel and unit tests) ---- */

enum exynos_ep0_action {
	EXYNOS_EP0_ACT_STALL      = 0,
	EXYNOS_EP0_ACT_STATUS2    = 1, /* 0-length setup: proceed to 2-stage status */
	EXYNOS_EP0_ACT_DATA_IN    = 2, /* send `data_len` bytes from `data_buf` */
	EXYNOS_EP0_ACT_DATA_OUT   = 3, /* receive OUT data stage (`pending_out_req`) */
};

struct exynos_ep0_result {
	enum exynos_ep0_action action;
	uint32_t               data_len;
	uint8_t                pending_out_req;
	bool                   set_address;
	uint8_t                new_address;
	bool                   set_config;
	uint8_t                new_config;
	bool                   set_interface;
	uint8_t                iface_num;
	uint8_t                iface_alt;
};

static inline struct exynos_ep0_result
exynos_usb_ep0_parse_setup(const uint8_t setup[8], bool is_ncm, bool is_ss,
    bool configured, uint8_t data_alt, struct exynos_ncm_ctrl_state *ncm_ctrl,
    uint8_t *data_buf, uint32_t data_cap)
{
	struct exynos_ep0_result res;
	memset(&res, 0, sizeof(res));

	uint8_t  type   = setup[0];
	uint8_t  req    = setup[1];
	uint16_t value  = exynos_usb_le16(setup + 2u);
	uint16_t index  = exynos_usb_le16(setup + 4u);
	uint16_t length = exynos_usb_le16(setup + 6u);
	bool     dir_in = (type & 0x80u) != 0u;
	uint32_t n      = 0u;
	bool     ok     = true;

	if ((type & 0x60u) == 0x20u) {
		if (is_ncm && ncm_ctrl != NULL) {
			ok = exynos_ncm_ctrl_setup(ncm_ctrl, type, req, value, index, length,
			    data_buf, &n, &res.pending_out_req);
		} else {
			/* CDC-ECM class requests (e.g. SET_ETHERNET_PACKET_FILTER) have 0 data stage. */
			ok = (length == 0u);
		}
	} else if ((type & 0x60u) != 0u) {
		ok = false;
	} else {
		switch (req) {
		case EXYNOS_USB_REQ_GET_DESCRIPTOR: {
			uint8_t dt = (uint8_t)(value >> 8);
			const uint8_t *src = NULL;
			uint32_t src_len = 0u;
			if (dt == EXYNOS_USB_DT_DEVICE) {
				src = is_ncm
				    ? (is_ss ? exynos_ncm_dev_desc_ss : exynos_ncm_dev_desc)
				    : (is_ss ? exynos_ecm_dev_desc_ss : exynos_ecm_dev_desc);
				src_len = 18u;
			} else if (dt == EXYNOS_USB_DT_CONFIG) {
				if (is_ncm) {
					src     = is_ss ? exynos_ncm_cfg_desc_ss : exynos_ncm_cfg_desc;
					src_len = is_ss ? (uint32_t)sizeof(exynos_ncm_cfg_desc_ss)
					                : (uint32_t)sizeof(exynos_ncm_cfg_desc);
				} else {
					src     = is_ss ? exynos_ecm_cfg_desc_ss : exynos_ecm_cfg_desc;
					src_len = is_ss ? (uint32_t)sizeof(exynos_ecm_cfg_desc_ss)
					                : (uint32_t)sizeof(exynos_ecm_cfg_desc);
				}
			} else if (dt == EXYNOS_USB_DT_STRING) {
				n = exynos_usb_build_string_desc((uint8_t)(value & 0xFFu), is_ncm,
				    data_buf, data_cap);
				ok = (n != 0u);
			} else if (dt == EXYNOS_USB_DT_BOS) {
				src     = exynos_usb_bos_desc;
				src_len = (uint32_t)sizeof(exynos_usb_bos_desc);
			} else {
				ok = false;
			}
			if (src != NULL) {
				if (src_len > data_cap) {
					ok = false;
				} else {
					memcpy(data_buf, src, src_len);
					n = src_len;
				}
			}
			break;
		}
		case EXYNOS_USB_REQ_SET_ADDRESS:
			res.set_address = true;
			res.new_address = (uint8_t)(value & 0x7Fu);
			break;
		case EXYNOS_USB_REQ_SET_CONFIGURATION:
			res.set_config = true;
			res.new_config = (uint8_t)(value & 0xFFu);
			break;
		case EXYNOS_USB_REQ_GET_CONFIGURATION:
			if (data_cap >= 1u) {
				data_buf[0] = configured ? 1u : 0u;
				n = 1u;
			} else {
				ok = false;
			}
			break;
		case EXYNOS_USB_REQ_GET_STATUS:
			if (data_cap >= 2u) {
				data_buf[0] = 0u;
				data_buf[1] = 0u;
				n = 2u;
			} else {
				ok = false;
			}
			break;
		case EXYNOS_USB_REQ_SET_INTERFACE:
			res.set_interface = true;
			res.iface_num = (uint8_t)(index & 0xFFu);
			res.iface_alt = (uint8_t)(value & 0xFFu);
			break;
		case EXYNOS_USB_REQ_GET_INTERFACE:
			if (data_cap >= 1u) {
				data_buf[0] = (index == 1u) ? data_alt : 0u;
				n = 1u;
			} else {
				ok = false;
			}
			break;
		case EXYNOS_USB_REQ_CLEAR_FEATURE:
		case EXYNOS_USB_REQ_SET_FEATURE:
		case EXYNOS_USB_REQ_SET_SEL:
		case EXYNOS_USB_REQ_SET_ISOCH_DELAY:
			break;
		default:
			ok = false;
			break;
		}
	}

	if (!ok) {
		res.action = EXYNOS_EP0_ACT_STALL;
		return res;
	}
	if (length == 0u) {
		res.action = EXYNOS_EP0_ACT_STATUS2;
		return res;
	}
	if (dir_in) {
		if (n > length) {
			n = length;
		}
		res.action = EXYNOS_EP0_ACT_DATA_IN;
		res.data_len = n;
	} else {
		res.action = EXYNOS_EP0_ACT_DATA_OUT;
		res.data_len = is_ss ? 512u : 64u;
	}
	return res;
}

/* ---- CDC-NCM 1.0 NTB-16 TX Builder & RX Unpacker ---- */

struct exynos_ncm_tx_builder {
	uint8_t *buf;
	uint32_t cap;
	uint32_t pos;
	uint16_t seq;
	uint16_t count;
	uint16_t d_off[EXYNOS_NCM_TX_MAX_DGRAMS];
	uint16_t d_len[EXYNOS_NCM_TX_MAX_DGRAMS];
};

static inline void
exynos_ncm_tx_begin(struct exynos_ncm_tx_builder *b, uint8_t *buf, uint32_t cap, uint16_t seq)
{
	b->buf   = buf;
	b->cap   = (cap > 0xFFFFu) ? 0xFFFFu : cap;
	b->pos   = EXYNOS_NCM_NTH16_LEN;
	b->seq   = seq;
	b->count = 0u;
}

static inline bool
exynos_ncm_tx_can_fit(const struct exynos_ncm_tx_builder *b, uint32_t frame_len)
{
	if (b->count >= EXYNOS_NCM_TX_MAX_DGRAMS ||
	    frame_len == 0u || frame_len > EXYNOS_NCM_MAX_DATAGRAM) {
		return false;
	}
	uint32_t next_pos = exynos_usb_align4(b->pos + frame_len);
	uint32_t ndp_len  = EXYNOS_NCM_NDP16_HDR_LEN + 4u * ((uint32_t)b->count + 2u);
	uint32_t end      = next_pos + ndp_len;
	uint32_t padded   = ((end & 63u) == 0u) ? (end + 4u) : end;
	return padded <= b->cap;
}

static inline uint8_t *
exynos_ncm_tx_dst(const struct exynos_ncm_tx_builder *b)
{
	return b->buf + b->pos;
}

static inline bool
exynos_ncm_tx_commit(struct exynos_ncm_tx_builder *b, uint32_t frame_len)
{
	if (!exynos_ncm_tx_can_fit(b, frame_len)) {
		return false;
	}
	b->d_off[b->count] = (uint16_t)b->pos;
	b->d_len[b->count] = (uint16_t)frame_len;
	uint32_t next_pos = exynos_usb_align4(b->pos + frame_len);
	for (uint32_t i = b->pos + frame_len; i < next_pos; i++) {
		b->buf[i] = 0u;
	}
	b->pos = next_pos;
	b->count++;
	return true;
}

static inline bool
exynos_ncm_tx_add(struct exynos_ncm_tx_builder *b, const uint8_t *frame, uint32_t frame_len)
{
	if (!exynos_ncm_tx_can_fit(b, frame_len)) {
		return false;
	}
	memcpy(b->buf + b->pos, frame, frame_len);
	return exynos_ncm_tx_commit(b, frame_len);
}

static inline uint32_t
exynos_ncm_tx_finish(struct exynos_ncm_tx_builder *b)
{
	if (b->count == 0u) {
		return 0u;
	}
	uint32_t ndp_off = b->pos;
	uint32_t ndp_len = EXYNOS_NCM_NDP16_HDR_LEN + 4u * ((uint32_t)b->count + 1u);
	uint8_t *ndp = b->buf + ndp_off;

	exynos_usb_put32(ndp + 0u, EXYNOS_NCM_NDP16_SIG_NOCRC);
	exynos_usb_put16(ndp + 4u, (uint16_t)ndp_len);
	exynos_usb_put16(ndp + 6u, 0u);
	for (uint16_t i = 0u; i < b->count; i++) {
		exynos_usb_put16(ndp + 8u + 4u * (uint32_t)i, b->d_off[i]);
		exynos_usb_put16(ndp + 10u + 4u * (uint32_t)i, b->d_len[i]);
	}
	exynos_usb_put16(ndp + 8u + 4u * (uint32_t)b->count, 0u);
	exynos_usb_put16(ndp + 10u + 4u * (uint32_t)b->count, 0u);

	uint32_t total = ndp_off + ndp_len;
	if ((total & 63u) == 0u && total + 4u <= b->cap) {
		memset(b->buf + total, 0, 4u);
		total += 4u;
	}

	exynos_usb_put32(b->buf + 0u, EXYNOS_NCM_NTH16_SIG);
	exynos_usb_put16(b->buf + 4u, EXYNOS_NCM_NTH16_LEN);
	exynos_usb_put16(b->buf + 6u, b->seq);
	exynos_usb_put16(b->buf + 8u, (uint16_t)total);
	exynos_usb_put16(b->buf + 10u, (uint16_t)ndp_off);
	return total;
}

static inline uint32_t
exynos_ncm_pack_one(uint8_t *ntb, uint32_t cap, uint16_t seq,
    const uint8_t *frame, uint32_t frame_len)
{
	struct exynos_ncm_tx_builder b;
	exynos_ncm_tx_begin(&b, ntb, cap, seq);
	if (!exynos_ncm_tx_can_fit(&b, frame_len)) {
		return 0u;
	}
	if (frame != ntb + EXYNOS_NCM_NTH16_LEN) {
		memmove(ntb + EXYNOS_NCM_NTH16_LEN, frame, frame_len);
	}
	(void)exynos_ncm_tx_commit(&b, frame_len);
	return exynos_ncm_tx_finish(&b);
}

typedef void (*exynos_ncm_rx_fn)(void *ctx, const uint8_t *dgram, uint32_t len);

static inline int
exynos_ncm_unpack(const uint8_t *buf, uint32_t buf_len, exynos_ncm_rx_fn cb, void *ctx)
{
	if (buf_len == 0u) {
		return 0;
	}
	if (buf == NULL || buf_len < EXYNOS_NCM_NTH16_LEN) {
		return -1;
	}
	uint32_t sig     = exynos_usb_le32(buf + 0u);
	uint16_t hdr_len = exynos_usb_le16(buf + 4u);
	uint16_t blk_len = exynos_usb_le16(buf + 8u);
	uint16_t ndp_off = exynos_usb_le16(buf + 10u);

	if (sig != EXYNOS_NCM_NTH16_SIG || hdr_len != EXYNOS_NCM_NTH16_LEN) {
		return -2;
	}
	uint32_t eff_len = (blk_len == 0u) ? buf_len : (uint32_t)blk_len;
	if (eff_len < EXYNOS_NCM_NTH16_LEN || eff_len > buf_len || eff_len > 0xFFFFu) {
		return -2;
	}
	if (ndp_off == 0u) {
		return 0;
	}

	uint16_t seen[EXYNOS_NCM_MAX_NDPS];
	uint32_t nseen = 0u;
	int delivered = 0;

	while (ndp_off != 0u) {
		if (nseen >= EXYNOS_NCM_MAX_NDPS) {
			return -3;
		}
		for (uint32_t i = 0u; i < nseen; i++) {
			if (seen[i] == ndp_off) {
				return -3;
			}
		}
		seen[nseen++] = ndp_off;

		if ((uint32_t)ndp_off < EXYNOS_NCM_NTH16_LEN ||
		    (ndp_off & 3u) != 0u ||
		    (uint32_t)ndp_off + EXYNOS_NCM_NDP16_MIN_LEN > eff_len) {
			return -3;
		}
		const uint8_t *ndp = buf + ndp_off;
		uint32_t ndp_sig  = exynos_usb_le32(ndp + 0u);
		uint16_t ndp_len  = exynos_usb_le16(ndp + 4u);
		uint16_t next_ndp = exynos_usb_le16(ndp + 6u);

		if (ndp_sig != EXYNOS_NCM_NDP16_SIG_NOCRC ||
		    ndp_len < EXYNOS_NCM_NDP16_MIN_LEN ||
		    (ndp_len & 3u) != 0u ||
		    (uint32_t)ndp_off + (uint32_t)ndp_len > eff_len) {
			return -3;
		}

		for (uint32_t off = EXYNOS_NCM_NDP16_HDR_LEN;
		     off + 4u <= (uint32_t)ndp_len; off += 4u) {
			uint16_t d_off = exynos_usb_le16(ndp + off);
			uint16_t d_len = exynos_usb_le16(ndp + off + 2u);
			if (d_off == 0u && d_len == 0u) {
				break;
			}
			if (d_off == 0u || d_len == 0u) {
				continue;
			}
			if ((uint32_t)d_off < EXYNOS_NCM_NTH16_LEN ||
			    (uint32_t)d_off + (uint32_t)d_len > eff_len ||
			    d_len < EXYNOS_NCM_ETH_HDR_LEN ||
			    d_len > EXYNOS_NCM_ETH_MAX_LEN) {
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

/* ---- Ethernet TX normalization & UDP netlog frame helper ---- */

static inline uint32_t
exynos_usb_prepare_tx_frame(uint8_t *fr, uint32_t len, uint32_t cap, bool ecm_zlp_pad)
{
	if (fr == NULL || len == 0u || len > EXYNOS_NCM_MAX_DATAGRAM || cap < 64u) {
		return 0u;
	}
	/* macOS CDC-ECM drops ARP replies unicast to iMACAddress; broadcast them. */
	if (len >= 42u && fr[12] == 0x08u && fr[13] == 0x06u &&
	    fr[20] == 0x00u && fr[21] == 0x02u) {
		memset(fr, 0xFF, 6u);
	}
	while (len < EXYNOS_NCM_MIN_DATAGRAM && len < cap) {
		fr[len++] = 0u;
	}
	if (ecm_zlp_pad && (len % 512u) == 0u && (len + 1u) <= cap) {
		fr[len++] = 0u;
	}
	return len;
}

static inline uint32_t
exynos_usb_build_netlog_frame(uint8_t *fr, uint32_t cap, const uint8_t host_mac[6],
    uint16_t ip_id, const char *payload, uint32_t n, bool ecm_zlp_pad)
{
	if (fr == NULL || payload == NULL || n == 0u || n > EXYNOS_USB_NETLOG_MAX_PAYLOAD) {
		return 0u;
	}
	uint32_t iplen = 20u + 8u + n;
	uint32_t total = 14u + iplen;
	if (total + 2u > cap || total > EXYNOS_NCM_MAX_DATAGRAM) {
		return 0u;
	}
	memcpy(fr + 0u, host_mac, 6u);
	memcpy(fr + 6u, exynos_usb_phone_mac, 6u);
	fr[12] = 0x08u;
	fr[13] = 0x00u;

	uint8_t *ip = fr + 14u;
	ip[0]  = 0x45u;
	ip[1]  = 0x00u;
	ip[2]  = (uint8_t)(iplen >> 8);
	ip[3]  = (uint8_t)(iplen & 0xFFu);
	ip[4]  = (uint8_t)(ip_id >> 8);
	ip[5]  = (uint8_t)(ip_id & 0xFFu);
	ip[6]  = 0x40u; /* DF */
	ip[7]  = 0x00u;
	ip[8]  = 64u;
	ip[9]  = 17u;   /* UDP */
	ip[10] = 0x00u;
	ip[11] = 0x00u;
	ip[12] = 192u; ip[13] = 168u; ip[14] = 7u; ip[15] = 2u;
	ip[16] = 192u; ip[17] = 168u; ip[18] = 7u; ip[19] = 1u;

	uint32_t sum = 0u;
	for (int i = 0; i < 20; i += 2) {
		sum += ((uint32_t)ip[i] << 8) | (uint32_t)ip[i + 1];
	}
	while ((sum >> 16) != 0u) {
		sum = (sum & 0xFFFFu) + (sum >> 16);
	}
	sum = (~sum) & 0xFFFFu;
	ip[10] = (uint8_t)(sum >> 8);
	ip[11] = (uint8_t)(sum & 0xFFu);

	uint8_t *udp = ip + 20u;
	udp[0] = (uint8_t)(EXYNOS_USB_NETLOG_PORT >> 8);
	udp[1] = (uint8_t)(EXYNOS_USB_NETLOG_PORT & 0xFFu);
	udp[2] = (uint8_t)(EXYNOS_USB_NETLOG_PORT >> 8);
	udp[3] = (uint8_t)(EXYNOS_USB_NETLOG_PORT & 0xFFu);
	udp[4] = (uint8_t)((8u + n) >> 8);
	udp[5] = (uint8_t)((8u + n) & 0xFFu);
	udp[6] = 0u;
	udp[7] = 0u;
	memcpy(udp + 8u, payload, n);

	while (total < EXYNOS_NCM_MIN_DATAGRAM && total < cap) {
		fr[total++] = 0u;
	}
	if (ecm_zlp_pad && (total % 512u) == 0u && (total + 1u) <= cap) {
		fr[total++] = 0u;
	}
	return total;
}

/*
 * Parse a host->phone Ethernet+IPv4+UDP control frame on port EXYNOS_USB_CTRL_PORT
 * (192.168.7.1 -> 192.168.7.2:5143). Operates directly on raw Ethernet bytes so
 * remote reboot works even if BSD networking or rootfs mount is wedged.
 */
static inline enum exynos_usb_remote_cmd
exynos_usb_parse_remote_cmd(const uint8_t *fr, uint32_t len)
{
	if (fr == NULL || len < 14u + 20u + 8u) {
		return EXYNOS_USB_CMD_NONE;
	}
	/* EtherType IPv4 (0x0800) */
	if (fr[12] != 0x08u || fr[13] != 0x00u) {
		return EXYNOS_USB_CMD_NONE;
	}
	const uint8_t *ip = fr + 14u;
	if ((ip[0] >> 4) != 4u) {
		return EXYNOS_USB_CMD_NONE;
	}
	uint32_t ihl = (uint32_t)(ip[0] & 0x0Fu) * 4u;
	if (ihl < 20u || 14u + ihl + 8u > len) {
		return EXYNOS_USB_CMD_NONE;
	}
	/* Protocol UDP (17), non-fragmented */
	if (ip[9] != 17u) {
		return EXYNOS_USB_CMD_NONE;
	}
	uint32_t src_ip = ((uint32_t)ip[12] << 24) | ((uint32_t)ip[13] << 16) |
	                  ((uint32_t)ip[14] << 8)  | (uint32_t)ip[15];
	uint32_t dst_ip = ((uint32_t)ip[16] << 24) | ((uint32_t)ip[17] << 16) |
	                  ((uint32_t)ip[18] << 8)  | (uint32_t)ip[19];
	if (src_ip != EXYNOS_USB_HOST_IPV4 ||
	    (dst_ip != EXYNOS_USB_PHONE_IPV4 && dst_ip != EXYNOS_USB_BCAST_IPV4)) {
		return EXYNOS_USB_CMD_NONE;
	}
	const uint8_t *udp = ip + ihl;
	uint16_t dport = (uint16_t)(((uint16_t)udp[2] << 8) | (uint16_t)udp[3]);
	uint16_t ulen  = (uint16_t)(((uint16_t)udp[4] << 8) | (uint16_t)udp[5]);
	if (ulen < 8u || 14u + ihl + (uint32_t)ulen > len) {
		return EXYNOS_USB_CMD_NONE;
	}
	const uint8_t *pay = udp + 8u;
	uint32_t plen = (uint32_t)ulen - 8u;
	while (plen > 0u && (pay[plen - 1u] == '\n' || pay[plen - 1u] == '\r' || pay[plen - 1u] == ' ')) {
		plen--;
	}
	if (dport == EXYNOS_USB_FLAME_CMD_PORT) {
		if (plen == 6u && memcmp(pay, "reboot", 6u) == 0) {
			return EXYNOS_USB_CMD_REBOOT_FASTBOOT;
		}
		return EXYNOS_USB_CMD_NONE;
	}
	if (dport != EXYNOS_USB_CTRL_PORT) {
		return EXYNOS_USB_CMD_NONE;
	}
	if (plen == 20u && memcmp(pay, "NAMI_REBOOT_FASTBOOT", 20u) == 0) {
		return EXYNOS_USB_CMD_REBOOT_FASTBOOT;
	}
	if (plen == 16u && memcmp(pay, "NAMI_REBOOT_SYNC", 16u) == 0) {
		return EXYNOS_USB_CMD_REBOOT_SYNC;
	}
	if (plen == 9u && memcmp(pay, "NAMI_HALT", 9u) == 0) {
		return EXYNOS_USB_CMD_HALT;
	}
	return EXYNOS_USB_CMD_NONE;
}

#ifdef __cplusplus
}
#endif

#endif /* _EXYNOS_USB_HW_H_ */
