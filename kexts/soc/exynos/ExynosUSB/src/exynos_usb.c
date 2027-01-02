/*
 * exynos_usb.c — Standalone portable Samsung Exynos / Google Tensor G2 (GS201)
 * Synopsys DWC3 USB Ethernet gadget kext (SYS-78 Phase 3).
 *
 * Out-of-tree (`in_tree = false`), pure-C, `class = "portable"`, KPI ABI v2
 * kext with zero peer kext dependencies (`depends = []`).
 *
 * Capabilities:
 *   - Discovers GS201 / Exynos USBDRD DWC3 (`samsung,exynos9-dwusb` /
 *     `samsung,exynos-dwusb` + child `synopsys,dwc3` / `snps,dwc3`) from live
 *     FDT; cleanly logs one line and declines `nami_netlog_ops` on non-Exynos
 *     boards (Pixel 5 / Qualcomm, QEMU virt).
 *   - Warm-handoff from ABL fastboot without touching live SuperSpeed/HighSpeed
 *     PHY rails or asserting `GCTL.CORESOFTRESET`; falls back to cold DWC3 core
 *     reset only when the power domain is on and ABL left DWC3 uninitialized.
 *   - Full CDC-ECM and CDC-NCM 1.0 USB Ethernet gadget over High-Speed and
 *     SuperSpeed/SSP, bringing up `ue0` at 192.168.7.2/24 (host 192.168.7.1/24),
 *     dynamic `nami.usb.*` sysctls, and `nami_netlog_ops` (UDP 6666).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/sockio.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/nami_board.h>
#include <libkern/libkern.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/ethernet.h>
#include <net/if_ether.h>
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <net/if_media.h>
#include <netinet/in.h>

#include "nami_abi.h"
#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_kpi.h"
#include "nami_log.h"
#include "nami_runtime.h"
#include "nami_startup.h"

#include "exynos_usb_hw.h"

/* ---- Core DMA region layout (16 KiB contiguous) ---- */
#define EXYNOS_DMA_EVT_OFF        0x0000u /* 4 KiB event ring */
#define EXYNOS_DMA_EVT_SIZE       0x1000u
#define EXYNOS_DMA_TRB_EP0_OUT    0x1000u
#define EXYNOS_DMA_TRB_EP0_IN     0x1010u
#define EXYNOS_DMA_TRB_RX         0x1020u
#define EXYNOS_DMA_TRB_TX         0x1030u
#define EXYNOS_DMA_SETUP_OFF      0x1040u /* 8 B setup packet */
#define EXYNOS_DMA_TRB_INT        0x1050u
#define EXYNOS_DMA_DATA_OFF       0x1100u /* 512 B EP0 data buffer */
#define EXYNOS_DMA_DATA_CAP       0x0200u
#define EXYNOS_DMA_NOTIFY_OFF     0x1300u /* 16 B CDC notification */
#define EXYNOS_DMA_RX_OFF         0x2000u /* 2 KiB single RX frame */
#define EXYNOS_DMA_TX_OFF         0x2800u /* 2 KiB single TX frame */
#define EXYNOS_DMA_NL_TRB_OFF     0x3000u /* polled netlog TRB */
#define EXYNOS_DMA_NL_BUF_OFF     0x3100u /* polled netlog frame/NTB */
#define EXYNOS_DMA_FRAME_MAX      0x0800u
#define EXYNOS_DMA_CORE_SIZE      0x4000u

/* Optional fast TX batch / NCM buffer & RX rings */
#define EXYNOS_TXQ_CAP            32u
#define EXYNOS_TXQ_MAX            64u
#define EXYNOS_TXB_MAX            16u
#define EXYNOS_TXB_BUF_OFF(i)     (0x0800u + 0x0800u * (uint32_t)(i))
#define EXYNOS_TXB_SIZE           EXYNOS_TXB_BUF_OFF(EXYNOS_TXB_MAX)

#define EXYNOS_RXB_SLOTS          16u
#define EXYNOS_RXB_BUF_OFF(i)     (0x1000u + EXYNOS_DMA_FRAME_MAX * (uint32_t)(i))
#define EXYNOS_RXB_SIZE           (0x1000u + EXYNOS_DMA_FRAME_MAX * EXYNOS_RXB_SLOTS)

#define EXYNOS_NCM_RX_SLOTS       8u
#define EXYNOS_NCM_RX_BUF_OFF(i)  (0x1000u + EXYNOS_NCM_NTB_DEFAULT_SIZE * (uint32_t)(i))
#define EXYNOS_NCM_RX_SIZE        (0x1000u + EXYNOS_NCM_NTB_DEFAULT_SIZE * EXYNOS_NCM_RX_SLOTS)

enum exynos_ep0_state {
	EP0_SETUP = 0,
	EP0_DATA,
	EP0_WAIT_STATUS2,
	EP0_WAIT_STATUS3,
	EP0_STATUS,
};

struct exynos_usb_dev {
	struct exynos_usb_fdt_info   fdt;
	enum exynos_usb_handoff_mode handoff;
	uint32_t                     gsnpsid;

	vm_offset_t                  dwc_va;
	vm_offset_t                  phy_usb2_va;
	vm_offset_t                  dma_va;
	uint64_t                     dma_pa;
	bool                         dma_uncached;

	vm_offset_t                  txb_va;
	uint64_t                     txb_pa;
	vm_offset_t                  rxb_va;
	uint64_t                     rxb_pa;
	vm_offset_t                  ncm_rxb_va;
	uint64_t                     ncm_rxb_pa;

	struct exynos_dwc3_evt_ring  evt_ring;
	enum exynos_ep0_state        ep0_state;
	bool                         ep0_data_in;
	uint8_t                      ep0_out_req;

	uint32_t                     speed;
	bool                         is_ss;
	bool                         configured;
	uint8_t                      data_alt;
	bool                         data_up;
	bool                         int_speed_pending;

	bool                         xact[EXYNOS_USB_MAX_PHYS_EPS];
	uint8_t                      rsc[EXYNOS_USB_MAX_PHYS_EPS];

	bool                         rx_ring_active;
	bool                         ncm_rx_ring_active;
	uint32_t                     rx_head;

	ifnet_t                      ifp;
	nami_kpi_mtx_t               lock;
	mbuf_t                       txq[EXYNOS_TXQ_MAX];
	uint32_t                     txq_head;
	uint32_t                     txq_count;
	bool                         tx_busy;
	vm_offset_t                  tx_trb_va;
	uint64_t                     tx_trb_pa;

	struct exynos_ncm_ctrl_state ncm_ctrl;
	uint16_t                     ncm_tx_seq;

	int                          sleep_chan;
	int                          reattach_wait_chan;
	volatile int                 reattach_req;
	volatile bool                irq_on;

	/* Tunables */
	int                          net_want;
	int                          net_active;
	int                          superspeed;
	int                          rxring;
	int                          txbatch;
	int                          netlog_mode;
	int                          remote_reboot;
	volatile int                 reboot_pending;

	/* Counters & diagnostics */
	uint64_t                     rx_frames;
	uint64_t                     tx_frames;
	uint64_t                     tx_xfers;
	uint64_t                     tx_drops;
	uint64_t                     irqs;
	uint64_t                     events;
	uint64_t                     resets;
	uint64_t                     rearms;
	uint64_t                     suspends;
	uint64_t                     resumes;
	uint64_t                     reattach_count;
	uint64_t                     ncm_rx_ntbs;
	uint64_t                     ncm_rx_bad;
	uint64_t                     ncm_tx_ntbs;
	uint64_t                     ncm_tx_dgrams;
	uint32_t                     cfg_count;
	uint32_t                     last_disc_dsts;
	const char                  *last_disc_reason;

	/* Netlog state */
	uint64_t                     nl_pos;
	uint16_t                     nl_ipid;
	uint32_t                     nl_in_flight;
	uint64_t                     nl_frames;
	uint64_t                     nl_polled;
	uint64_t                     nl_drops;
	uint64_t                     nl_pdrops;
	uint64_t                     nl_bytes;
};

static struct exynos_usb_dev g_usb;

/* ---- MMIO & cache helpers ---- */

static uint32_t
exynos_dwc_rd32(void *ctx, uint32_t off)
{
	struct exynos_usb_dev *u = (struct exynos_usb_dev *)ctx;
	uint32_t v = *(volatile uint32_t *)(u->dwc_va + off);
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static void
exynos_dwc_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct exynos_usb_dev *u = (struct exynos_usb_dev *)ctx;
	*(volatile uint32_t *)(u->dwc_va + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
exynos_dwc_delay_us(void *ctx __unused, uint32_t us)
{
	nami_kpi_delay_us(us);
}

static const struct exynos_dwc3_io_ops g_dwc_io = {
	.rd32     = exynos_dwc_rd32,
	.wr32     = exynos_dwc_wr32,
	.delay_us = exynos_dwc_delay_us,
};

static inline void
exynos_dma_sync(uint32_t off, uint32_t len)
{
	if (g_usb.dma_uncached) {
		__asm__ volatile ("dsb sy" ::: "memory");
		return;
	}
	nami_kpi_dcache_op(g_usb.dma_pa + off, len, NAMI_DCACHE_FLUSH | NAMI_DCACHE_PHYS);
}

static inline void
exynos_dma_sync_pa(uint64_t pa, uint32_t len)
{
	if (g_usb.dma_uncached && pa >= g_usb.dma_pa && pa < g_usb.dma_pa + EXYNOS_DMA_CORE_SIZE) {
		__asm__ volatile ("dsb sy" ::: "memory");
		return;
	}
	nami_kpi_dcache_op(pa, len, NAMI_DCACHE_FLUSH | NAMI_DCACHE_PHYS);
}

static inline bool
exynos_usb_is_ncm(void)
{
	return __atomic_load_n(&g_usb.net_active, __ATOMIC_ACQUIRE) == EXYNOS_USB_NET_NCM;
}

static const char *
exynos_usb_net_mode_str(int mode)
{
	return (mode == EXYNOS_USB_NET_NCM) ? "ncm" : "ecm";
}

static bool
exynos_usb_parse_net_mode(const char *s, int *out)
{
	if (strcmp(s, "ecm") == 0 || strcmp(s, "0") == 0) {
		*out = EXYNOS_USB_NET_ECM;
		return true;
	}
	if (strcmp(s, "ncm") == 0 || strcmp(s, "1") == 0) {
		*out = EXYNOS_USB_NET_NCM;
		return true;
	}
	return false;
}

static void
exynos_usb_latch_net_mode(void)
{
	int want = __atomic_load_n(&g_usb.net_want, __ATOMIC_ACQUIRE);
	int cur  = __atomic_load_n(&g_usb.net_active, __ATOMIC_ACQUIRE);
	if (want != cur) {
		__atomic_store_n(&g_usb.net_active, want, __ATOMIC_RELEASE);
		printf("NAMI EXYNOS-USB: active net protocol %s -> %s\n",
		    exynos_usb_net_mode_str(cur), exynos_usb_net_mode_str(want));
	}
	uint32_t cap = (g_usb.rxring != 0 && g_usb.txb_va != 0 && g_usb.ncm_rxb_va != 0)
	    ? EXYNOS_NCM_NTB_DEFAULT_SIZE : EXYNOS_DMA_FRAME_MAX;
	g_usb.ncm_ctrl.ntb_cap = cap;
	if (g_usb.ncm_ctrl.ntb_in_max > cap || g_usb.ncm_ctrl.ntb_in_max < EXYNOS_NCM_NTB_MIN_SIZE) {
		g_usb.ncm_ctrl.ntb_in_max = cap;
	}
}

static void
exynos_usb_sleep_ms(uint32_t ms)
{
	uint64_t deadline = 0;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	if (assert_wait_deadline(&g_usb.sleep_chan, THREAD_UNINT, deadline) == THREAD_WAITING) {
		thread_block(THREAD_CONTINUE_NULL);
	}
}

static void
exynos_usb_irq(void *arg __unused)
{
	if (g_usb.dwc_va != 0) {
		exynos_dwc_wr32(&g_usb, DWC3_GEVNTSIZ(0u),
		    DWC3_GEVNTSIZ_INTMASK | EXYNOS_DMA_EVT_SIZE);
	}
	__atomic_fetch_add(&g_usb.irqs, 1u, __ATOMIC_RELAXED);
	thread_wakeup(&g_usb.sleep_chan);
}

static void
exynos_usb_sleep_irq_ms(uint32_t ms)
{
	uint64_t deadline = 0;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	if (assert_wait_deadline(&g_usb.sleep_chan, THREAD_UNINT, deadline) == THREAD_WAITING) {
		exynos_dwc_wr32(&g_usb, DWC3_GEVNTSIZ(0u), EXYNOS_DMA_EVT_SIZE);
		if ((exynos_dwc_rd32(&g_usb, DWC3_GEVNTCOUNT(0u)) & DWC3_GEVNTCOUNT_MASK) != 0u) {
			exynos_dwc_wr32(&g_usb, DWC3_GEVNTSIZ(0u),
			    DWC3_GEVNTSIZ_INTMASK | EXYNOS_DMA_EVT_SIZE);
			nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
			return;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	exynos_dwc_wr32(&g_usb, DWC3_GEVNTSIZ(0u), DWC3_GEVNTSIZ_INTMASK | EXYNOS_DMA_EVT_SIZE);
}

/* ---- Endpoint command & TRB submission ---- */

static int
exynos_usb_epcmd(uint8_t ep, const struct exynos_dwc3_depcmd *cmd)
{
	uint8_t rsc = 0u;
	int rc = exynos_dwc3_hw_exec_depcmd(&g_dwc_io, &g_usb, ep, cmd, &rsc);
	if (rc != 0) {
		printf("NAMI EXYNOS-USB: ep%u cmd 0x%x failed (%d)\n", ep, cmd->cmd & 0xFu, rc);
		return rc;
	}
	if ((cmd->cmd & 0xFu) == DWC3_DEPCMD_DEPSTRTXFER && ep < EXYNOS_USB_MAX_PHYS_EPS) {
		g_usb.rsc[ep]  = rsc;
		g_usb.xact[ep] = true;
	}
	return 0;
}

static int
exynos_usb_start_single_trb(uint8_t ep, uint32_t trb_off, uint32_t buf_off,
    uint32_t len, uint8_t trbctl)
{
	struct exynos_dwc3_trb *t = (struct exynos_dwc3_trb *)(g_usb.dma_va + trb_off);
	exynos_dwc3_trb_init(t, g_usb.dma_pa + buf_off, len, trbctl,
	    DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC);
	exynos_dma_sync(trb_off, sizeof(*t));
	if (len != 0u) {
		exynos_dma_sync(buf_off, len);
	}
	struct exynos_dwc3_depcmd cmd = exynos_dwc3_cmd_depstrtxfer(g_usb.dma_pa + trb_off);
	return exynos_usb_epcmd(ep, &cmd);
}

static void
exynos_usb_ep0_start(uint8_t ep, uint32_t buf_off, uint32_t len, uint8_t trbctl)
{
	uint32_t trb_off = (ep == EXYNOS_USB_EP0_IN) ? EXYNOS_DMA_TRB_EP0_IN : EXYNOS_DMA_TRB_EP0_OUT;
	(void)exynos_usb_start_single_trb(ep, trb_off, buf_off, len, trbctl);
}

static void
exynos_usb_ep0_start_setup(void)
{
	g_usb.ep0_state = EP0_SETUP;
	exynos_usb_ep0_start(EXYNOS_USB_EP0_OUT, EXYNOS_DMA_SETUP_OFF, 8u, DWC3_TRBCTL_CONTROL_SETUP);
}

static void
exynos_usb_ep0_stall(void)
{
	struct exynos_dwc3_depcmd stall = exynos_dwc3_cmd_setstall();
	(void)exynos_usb_epcmd(EXYNOS_USB_EP0_OUT, &stall);
	exynos_usb_ep0_start_setup();
}

/* ---- Forward declarations ---- */
static void exynos_usb_rx_arm(void);
static void exynos_usb_tx_kick_locked(void);
static void exynos_usb_link_event(bool up);

static void
exynos_usb_notify_connected(void)
{
	uint8_t *n = (uint8_t *)(g_usb.dma_va + EXYNOS_DMA_NOTIFY_OFF);
	exynos_usb_fill_conn_notify(n, true);
	g_usb.int_speed_pending = exynos_usb_is_ncm();
	(void)exynos_usb_start_single_trb(EXYNOS_USB_EP_INT, EXYNOS_DMA_TRB_INT,
	    EXYNOS_DMA_NOTIFY_OFF, 8u, DWC3_TRBCTL_NORMAL);
}

static void
exynos_usb_notify_speed_change(void)
{
	uint8_t *n = (uint8_t *)(g_usb.dma_va + EXYNOS_DMA_NOTIFY_OFF);
	uint32_t bps = g_usb.is_ss ? 4000000000u : 480000000u;
	exynos_usb_fill_speed_notify(n, bps, bps);
	(void)exynos_usb_start_single_trb(EXYNOS_USB_EP_INT, EXYNOS_DMA_TRB_INT,
	    EXYNOS_DMA_NOTIFY_OFF, 16u, DWC3_TRBCTL_NORMAL);
}

static void
exynos_usb_configure_data(void)
{
	if (g_usb.configured) {
		return;
	}
	if (exynos_dwc3_hw_configure_data_eps(&g_dwc_io, &g_usb, g_usb.is_ss) != 0) {
		printf("NAMI EXYNOS-USB: data endpoint setup failed\n");
		return;
	}
	nami_kpi_mtx_lock(g_usb.lock);
	g_usb.configured = true;
	nami_kpi_mtx_unlock(g_usb.lock);
	g_usb.data_up = false;
	exynos_usb_rx_arm();
	if (g_usb.cfg_count++ > 0u) {
		g_usb.rearms++;
		printf("NAMI EXYNOS-USB: %s endpoints re-configured (rearms %llu)\n",
		    exynos_usb_is_ncm() ? "NCM" : "ECM", (unsigned long long)g_usb.rearms);
	} else {
		printf("NAMI EXYNOS-USB: %s endpoints configured (%s)\n",
		    exynos_usb_is_ncm() ? "NCM" : "ECM", exynos_usb_speed_str(g_usb.speed));
	}
}

static uint32_t
exynos_usb_eps_stop_locked(void)
{
	static const uint8_t eps[3] = { EXYNOS_USB_EP_RX, EXYNOS_USB_EP_TX, EXYNOS_USB_EP_INT };
	bool ended_any = false;
	for (int i = 0; i < 3; i++) {
		uint8_t ep = eps[i];
		if (g_usb.xact[ep]) {
			struct exynos_dwc3_depcmd endc =
			    exynos_dwc3_cmd_dependxfer(g_usb.rsc[ep], true, false);
			(void)exynos_usb_epcmd(ep, &endc);
			g_usb.xact[ep] = false;
			ended_any = true;
		}
	}
	if (ended_any) {
		nami_kpi_delay_us(100u);
	}
	g_usb.tx_busy = false;
	uint32_t dropped = 0u;
	while (g_usb.txq_count > 0u) {
		mbuf_freem(g_usb.txq[g_usb.txq_head]);
		g_usb.txq[g_usb.txq_head] = NULL;
		g_usb.txq_head = (g_usb.txq_head + 1u) % EXYNOS_TXQ_MAX;
		g_usb.txq_count--;
		dropped++;
	}
	g_usb.txq_head = 0u;
	return dropped;
}

static void
exynos_usb_data_down(const char *why, bool link_off)
{
	nami_kpi_mtx_lock(g_usb.lock);
	bool was = g_usb.configured;
	g_usb.configured        = false;
	g_usb.data_up           = false;
	g_usb.int_speed_pending = false;
	g_usb.ep0_out_req       = 0u;
	g_usb.ncm_tx_seq        = 0u;
	if (link_off) {
		exynos_ncm_ctrl_reset_params(&g_usb.ncm_ctrl);
	}
	uint32_t dropped = exynos_usb_eps_stop_locked();
	nami_kpi_mtx_unlock(g_usb.lock);

	uint32_t ena = exynos_dwc_rd32(&g_usb, DWC3_DALEPENA);
	ena &= ~((1u << EXYNOS_USB_EP_RX) | (1u << EXYNOS_USB_EP_TX) | (1u << EXYNOS_USB_EP_INT));
	exynos_dwc_wr32(&g_usb, DWC3_DALEPENA, ena);
	if (was && link_off) {
		exynos_usb_link_event(false);
	}
	printf("NAMI EXYNOS-USB: data endpoints down (%s, was=%d, dropped=%u)\n",
	    why, was ? 1 : 0, dropped);
}

static void
exynos_usb_data_rearm(const char *why)
{
	exynos_usb_data_down(why, false);
	exynos_usb_configure_data();
	if (g_usb.configured && g_usb.data_alt == 1u) {
		exynos_usb_notify_connected();
		g_usb.data_up = true;
	}
}

/* ---- EP0 setup handler ---- */

static void
exynos_usb_handle_setup(void)
{
	const uint8_t *setup = (const uint8_t *)(g_usb.dma_va + EXYNOS_DMA_SETUP_OFF);
	uint8_t       *data  = (uint8_t *)(g_usb.dma_va + EXYNOS_DMA_DATA_OFF);

	struct exynos_ep0_result res = exynos_usb_ep0_parse_setup(
	    setup, exynos_usb_is_ncm(), g_usb.is_ss, g_usb.configured,
	    g_usb.data_alt, &g_usb.ncm_ctrl, data, EXYNOS_DMA_DATA_CAP);

	g_usb.ep0_data_in = (setup[0] & 0x80u) != 0u;
	g_usb.ep0_out_req = res.pending_out_req;

	if (res.set_address) {
		uint32_t dcfg = exynos_dwc_rd32(&g_usb, DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK;
		exynos_dwc_wr32(&g_usb, DWC3_DCFG,
		    dcfg | ((uint32_t)res.new_address << DWC3_DCFG_DEVADDR_SHIFT));
		printf("NAMI EXYNOS-USB: address %u\n", (unsigned)res.new_address);
	} else if (res.set_config) {
		if (g_usb.configured) {
			exynos_usb_data_down("set_configuration", true);
		}
		g_usb.data_alt = 0u;
		if (res.new_config == 1u) {
			exynos_usb_configure_data();
		}
		printf("NAMI EXYNOS-USB: configured (%u)\n", (unsigned)res.new_config);
	} else if (res.set_interface && res.iface_num == 1u) {
		g_usb.data_alt = res.iface_alt;
		if (res.iface_alt == 0u && exynos_usb_is_ncm()) {
			exynos_ncm_ctrl_reset_params(&g_usb.ncm_ctrl);
			g_usb.ncm_tx_seq = 0u;
		} else if (res.iface_alt == 1u && g_usb.configured &&
		    (g_usb.data_up || g_usb.xact[EXYNOS_USB_EP_INT])) {
			exynos_usb_data_rearm("set_interface_alt1");
			exynos_usb_link_event(true);
		} else if (res.iface_alt == 1u && g_usb.configured) {
			exynos_usb_notify_connected();
			g_usb.data_up = true;
			exynos_usb_link_event(true);
		}
	}

	switch (res.action) {
	case EXYNOS_EP0_ACT_STALL:
		exynos_usb_ep0_stall();
		break;
	case EXYNOS_EP0_ACT_STATUS2:
		g_usb.ep0_state = EP0_WAIT_STATUS2;
		break;
	case EXYNOS_EP0_ACT_DATA_IN:
		g_usb.ep0_state = EP0_DATA;
		exynos_usb_ep0_start(EXYNOS_USB_EP0_IN, EXYNOS_DMA_DATA_OFF,
		    res.data_len, DWC3_TRBCTL_CONTROL_DATA);
		break;
	case EXYNOS_EP0_ACT_DATA_OUT:
		g_usb.ep0_state = EP0_DATA;
		exynos_usb_ep0_start(EXYNOS_USB_EP0_OUT, EXYNOS_DMA_DATA_OFF,
		    res.data_len, DWC3_TRBCTL_CONTROL_DATA);
		break;
	}
}

/* ---- RX & TX data path (ECM & NCM 1.0) ---- */

static void
exynos_usb_rx_arm(void)
{
	if (exynos_usb_is_ncm() && g_usb.rxring != 0 && g_usb.ncm_rxb_va != 0) {
		struct exynos_dwc3_trb *ring = (struct exynos_dwc3_trb *)g_usb.ncm_rxb_va;
		exynos_dwc3_trb_init_rx_ring(ring, EXYNOS_NCM_RX_SLOTS,
		    g_usb.ncm_rxb_pa, g_usb.ncm_rxb_pa + EXYNOS_NCM_RX_BUF_OFF(0u),
		    EXYNOS_NCM_NTB_DEFAULT_SIZE, EXYNOS_NCM_NTB_DEFAULT_SIZE);
		exynos_dma_sync_pa(g_usb.ncm_rxb_pa,
		    sizeof(struct exynos_dwc3_trb) * (EXYNOS_NCM_RX_SLOTS + 1u));
		g_usb.rx_head = 0u;
		struct exynos_dwc3_depcmd cmd = exynos_dwc3_cmd_depstrtxfer(g_usb.ncm_rxb_pa);
		g_usb.ncm_rx_ring_active = (exynos_usb_epcmd(EXYNOS_USB_EP_RX, &cmd) == 0);
		g_usb.rx_ring_active = g_usb.ncm_rx_ring_active;
		return;
	}
	g_usb.ncm_rx_ring_active = false;

	if (!exynos_usb_is_ncm() && g_usb.rxring != 0 && g_usb.rxb_va != 0) {
		struct exynos_dwc3_trb *ring = (struct exynos_dwc3_trb *)g_usb.rxb_va;
		exynos_dwc3_trb_init_rx_ring(ring, EXYNOS_RXB_SLOTS,
		    g_usb.rxb_pa, g_usb.rxb_pa + EXYNOS_RXB_BUF_OFF(0u),
		    EXYNOS_DMA_FRAME_MAX, EXYNOS_DMA_FRAME_MAX);
		exynos_dma_sync_pa(g_usb.rxb_pa,
		    sizeof(struct exynos_dwc3_trb) * (EXYNOS_RXB_SLOTS + 1u));
		g_usb.rx_head = 0u;
		struct exynos_dwc3_depcmd cmd = exynos_dwc3_cmd_depstrtxfer(g_usb.rxb_pa);
		g_usb.rx_ring_active = (exynos_usb_epcmd(EXYNOS_USB_EP_RX, &cmd) == 0);
		return;
	}
	g_usb.rx_ring_active = false;
	(void)exynos_usb_start_single_trb(EXYNOS_USB_EP_RX, EXYNOS_DMA_TRB_RX,
	    EXYNOS_DMA_RX_OFF, EXYNOS_DMA_FRAME_MAX, DWC3_TRBCTL_NORMAL);
}

/* Public IOKit.exports platform reboot/halt entry (<IOKit/IOPlatformExpert.h>). */
extern int PEHaltRestart(unsigned int type);
#define EXYNOS_PE_HALT_CPU    0u /* kPEHaltCPU */
#define EXYNOS_PE_RESTART_CPU 1u /* kPERestartCPU */

static void exynos_netlog_polled(void);

static void
exynos_usb_remote_reboot_thread(void *arg, wait_result_t wr __unused)
{
	enum exynos_usb_remote_cmd cmd = (enum exynos_usb_remote_cmd)(uintptr_t)arg;
	if (cmd == EXYNOS_USB_CMD_REBOOT_SYNC) {
		printf("NAMI EXYNOS-USB: remote reboot (vfs sync) -> fastboot\n");
		nami_kpi_vfs_sync();
	} else if (cmd == EXYNOS_USB_CMD_HALT) {
		printf("NAMI EXYNOS-USB: remote halt requested via UDP %u\n", EXYNOS_USB_CTRL_PORT);
	} else {
		printf("NAMI EXYNOS-USB: remote reboot -> fastboot (UDP %u)\n", EXYNOS_USB_CTRL_PORT);
	}
	exynos_netlog_polled();
	nami_kpi_delay_us(50000u);
	(void)PEHaltRestart(cmd == EXYNOS_USB_CMD_HALT ? EXYNOS_PE_HALT_CPU : EXYNOS_PE_RESTART_CPU);
}

static void
exynos_usb_rx_deliver_frame(const uint8_t *buf, uint32_t len)
{
	if (g_usb.remote_reboot != 0) {
		enum exynos_usb_remote_cmd cmd = exynos_usb_parse_remote_cmd(buf, len);
		if (cmd != EXYNOS_USB_CMD_NONE) {
			if (__atomic_exchange_n(&g_usb.reboot_pending, 1, __ATOMIC_ACQ_REL) == 0) {
				thread_t th = THREAD_NULL;
				if (kernel_thread_start(exynos_usb_remote_reboot_thread,
				    (void *)(uintptr_t)cmd, &th) == KERN_SUCCESS && th != THREAD_NULL) {
					thread_deallocate(th);
				} else {
					exynos_usb_remote_reboot_thread((void *)(uintptr_t)cmd, 0);
				}
			}
			return;
		}
	}
	if (g_usb.ifp == NULL || len < ETHER_HDR_LEN || len > ETHER_MAX_LEN) {
		return;
	}
	mbuf_t m = NULL;
	if (mbuf_gethdr(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) == 0 &&
	    mbuf_mclget(MBUF_DONTWAIT, MBUF_TYPE_DATA, &m) == 0 &&
	    (mbuf_flags(m) & MBUF_EXT) != 0 && mbuf_maxlen(m) >= len) {
		struct ifnet_stat_increment_param stats;
		bzero(&stats, sizeof(stats));
		memcpy(mbuf_data(m), buf, len);
		mbuf_setlen(m, len);
		mbuf_pkthdr_setlen(m, len);
		void *frame_header = mbuf_data(m);
		mbuf_pkthdr_setrcvif(m, g_usb.ifp);
		mbuf_pkthdr_setheader(m, frame_header);
		mbuf_pkthdr_adjustlen(m, -ETHER_HDR_LEN);
		(void)mbuf_setdata(m, (char *)mbuf_data(m) + ETHER_HDR_LEN,
		    mbuf_len(m) - ETHER_HDR_LEN);
		stats.packets_in = 1;
		stats.bytes_in   = len;
		g_usb.rx_frames++;
		ifnet_input(g_usb.ifp, m, &stats);
	} else if (m != NULL) {
		mbuf_freem(m);
	}
}

static void
exynos_usb_ncm_rx_cb(void *ctx __unused, const uint8_t *dgram, uint32_t dlen)
{
	exynos_usb_rx_deliver_frame(dgram, dlen);
}

static void
exynos_usb_rx_deliver_payload(const uint8_t *buf, uint32_t len, bool is_ncm)
{
	if (!is_ncm) {
		exynos_usb_rx_deliver_frame(buf, len);
		return;
	}
	if (len == 0u) {
		return;
	}
	int rc = exynos_ncm_unpack(buf, len, exynos_usb_ncm_rx_cb, NULL);
	if (rc < 0) {
		if (g_usb.ncm_rx_bad++ < 20u) {
			printf("NAMI EXYNOS-USB: bad NTB-16 rc=%d len=%u\n", rc, len);
		}
		return;
	}
	g_usb.ncm_rx_ntbs++;
}

static void
exynos_usb_rx_ring_drain(void)
{
	bool     ncm_ring = g_usb.ncm_rx_ring_active;
	uint32_t slots    = ncm_ring ? EXYNOS_NCM_RX_SLOTS : EXYNOS_RXB_SLOTS;
	uint32_t slot_sz  = ncm_ring ? EXYNOS_NCM_NTB_DEFAULT_SIZE : EXYNOS_DMA_FRAME_MAX;
	vm_offset_t rva   = ncm_ring ? g_usb.ncm_rxb_va : g_usb.rxb_va;
	uint64_t    rpa   = ncm_ring ? g_usb.ncm_rxb_pa : g_usb.rxb_pa;
	uint32_t drained  = 0u;

	while (drained < slots) {
		uint32_t idx = g_usb.rx_head;
		uint64_t tpa = rpa + sizeof(struct exynos_dwc3_trb) * idx;
		struct exynos_dwc3_trb *t =
		    (struct exynos_dwc3_trb *)(rva + sizeof(struct exynos_dwc3_trb) * idx);
		exynos_dma_sync_pa(tpa, sizeof(*t));
		if (exynos_dwc3_trb_hw_owned(t)) {
			break;
		}
		uint32_t rem  = exynos_dwc3_trb_remaining(t);
		uint32_t len  = (rem <= slot_sz) ? (slot_sz - rem) : 0u;
		uint32_t boff = ncm_ring ? EXYNOS_NCM_RX_BUF_OFF(idx) : EXYNOS_RXB_BUF_OFF(idx);
		uint32_t slen = ncm_ring ? ((len + 63u) & ~63u) : slot_sz;
		if (slen > slot_sz) {
			slen = slot_sz;
		}
		if (slen > 0u) {
			exynos_dma_sync_pa(rpa + boff, slen);
		}
		exynos_usb_rx_deliver_payload((const uint8_t *)(rva + boff), len, ncm_ring);

		/* Re-arm slot */
		t->size = slot_sz & DWC3_TRB_SIZE_MASK;
		t->ctrl = DWC3_TRB_CTRL_TRBCTL(DWC3_TRBCTL_NORMAL) |
		          DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_ISP_IMI |
		          DWC3_TRB_CTRL_IOC | DWC3_TRB_CTRL_CSP;
		exynos_dma_sync_pa(tpa, sizeof(*t));
		g_usb.rx_head = (idx + 1u) % slots;
		drained++;
	}
	if (drained > 0u && g_usb.xact[EXYNOS_USB_EP_RX] && g_usb.configured) {
		struct exynos_dwc3_depcmd upd =
		    exynos_dwc3_cmd_depupdxfer(g_usb.rsc[EXYNOS_USB_EP_RX]);
		(void)exynos_usb_epcmd(EXYNOS_USB_EP_RX, &upd);
	}
}

static void
exynos_usb_rx_single_done(void)
{
	struct exynos_dwc3_trb *t = (struct exynos_dwc3_trb *)(g_usb.dma_va + EXYNOS_DMA_TRB_RX);
	exynos_dma_sync(EXYNOS_DMA_TRB_RX, sizeof(*t));
	uint32_t rem = exynos_dwc3_trb_remaining(t);
	uint32_t len = (rem <= EXYNOS_DMA_FRAME_MAX) ? (EXYNOS_DMA_FRAME_MAX - rem) : 0u;
	exynos_dma_sync(EXYNOS_DMA_RX_OFF, EXYNOS_DMA_FRAME_MAX);
	exynos_usb_rx_deliver_payload((const uint8_t *)(g_usb.dma_va + EXYNOS_DMA_RX_OFF),
	    len, exynos_usb_is_ncm());
	exynos_usb_rx_arm();
}

static uint32_t
exynos_usb_mbuf_to_frame(mbuf_t m, uint8_t *dst, uint32_t cap, bool ecm_zlp_pad)
{
	size_t raw_len = mbuf_pkthdr_len(m);
	if (raw_len == 0u || raw_len > EXYNOS_NCM_MAX_DATAGRAM) {
		mbuf_freem(m);
		return 0u;
	}
	mbuf_copydata(m, 0, raw_len, dst);
	mbuf_freem(m);
	return exynos_usb_prepare_tx_frame(dst, (uint32_t)raw_len, cap, ecm_zlp_pad);
}

static void
exynos_usb_tx_kick_ncm_locked(void)
{
	if (g_usb.tx_busy || g_usb.txq_count == 0u || !g_usb.configured || g_usb.data_alt != 1u) {
		return;
	}
	uint32_t max_ntb = g_usb.ncm_ctrl.ntb_in_max;
	if (max_ntb < EXYNOS_NCM_NTB_MIN_SIZE) {
		max_ntb = EXYNOS_NCM_NTB_MIN_SIZE;
	}
	bool use_big = (g_usb.txb_va != 0 && max_ntb > EXYNOS_DMA_FRAME_MAX);
	uint8_t    *ntb_buf;
	uint64_t    ntb_pa;
	vm_offset_t trb_va;
	uint64_t    trb_pa;
	if (use_big) {
		if (max_ntb > EXYNOS_NCM_NTB_DEFAULT_SIZE) {
			max_ntb = EXYNOS_NCM_NTB_DEFAULT_SIZE;
		}
		ntb_buf = (uint8_t *)(g_usb.txb_va + EXYNOS_TXB_BUF_OFF(0u));
		ntb_pa  = g_usb.txb_pa + EXYNOS_TXB_BUF_OFF(0u);
		trb_va  = g_usb.txb_va;
		trb_pa  = g_usb.txb_pa;
	} else {
		max_ntb = EXYNOS_DMA_FRAME_MAX;
		ntb_buf = (uint8_t *)(g_usb.dma_va + EXYNOS_DMA_TX_OFF);
		ntb_pa  = g_usb.dma_pa + EXYNOS_DMA_TX_OFF;
		trb_va  = g_usb.dma_va + EXYNOS_DMA_TRB_TX;
		trb_pa  = g_usb.dma_pa + EXYNOS_DMA_TRB_TX;
	}

	uint32_t max_dgrams = (g_usb.txbatch >= 2) ? (uint32_t)g_usb.txbatch : 1u;
	if (max_dgrams > EXYNOS_NCM_TX_MAX_DGRAMS) {
		max_dgrams = EXYNOS_NCM_TX_MAX_DGRAMS;
	}

	struct exynos_ncm_tx_builder b;
	exynos_ncm_tx_begin(&b, ntb_buf, max_ntb, g_usb.ncm_tx_seq);

	while (b.count < max_dgrams && g_usb.txq_count > 0u) {
		mbuf_t m = g_usb.txq[g_usb.txq_head];
		size_t raw_len = mbuf_pkthdr_len(m);
		if (raw_len > g_usb.ncm_ctrl.max_dgram || raw_len > EXYNOS_NCM_MAX_DATAGRAM) {
			g_usb.txq_head = (g_usb.txq_head + 1u) % EXYNOS_TXQ_MAX;
			g_usb.txq_count--;
			mbuf_freem(m);
			g_usb.tx_drops++;
			continue;
		}
		uint32_t eff_len = (uint32_t)(raw_len < EXYNOS_NCM_MIN_DATAGRAM
		    ? EXYNOS_NCM_MIN_DATAGRAM : raw_len);
		if (!exynos_ncm_tx_can_fit(&b, eff_len)) {
			if (b.count > 0u) {
				break;
			}
			g_usb.txq_head = (g_usb.txq_head + 1u) % EXYNOS_TXQ_MAX;
			g_usb.txq_count--;
			mbuf_freem(m);
			g_usb.tx_drops++;
			continue;
		}
		g_usb.txq_head = (g_usb.txq_head + 1u) % EXYNOS_TXQ_MAX;
		g_usb.txq_count--;
		uint32_t flen = exynos_usb_mbuf_to_frame(m, exynos_ncm_tx_dst(&b),
		    b.cap - b.pos, false);
		if (flen == 0u) {
			continue;
		}
		(void)exynos_ncm_tx_commit(&b, flen);
	}

	uint32_t ntb_len = exynos_ncm_tx_finish(&b);
	if (ntb_len == 0u) {
		return;
	}
	g_usb.ncm_tx_seq++;

	struct exynos_dwc3_trb *t = (struct exynos_dwc3_trb *)trb_va;
	exynos_dwc3_trb_init(t, ntb_pa, ntb_len, DWC3_TRBCTL_NORMAL,
	    DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC);
	exynos_dma_sync_pa(ntb_pa, ntb_len);
	exynos_dma_sync_pa(trb_pa, sizeof(*t));

	g_usb.tx_busy      = true;
	g_usb.tx_frames   += b.count;
	g_usb.tx_xfers++;
	g_usb.ncm_tx_ntbs++;
	g_usb.ncm_tx_dgrams += b.count;
	g_usb.tx_trb_va    = trb_va;
	g_usb.tx_trb_pa    = trb_pa;

	struct exynos_dwc3_depcmd cmd = exynos_dwc3_cmd_depstrtxfer(trb_pa);
	if (exynos_usb_epcmd(EXYNOS_USB_EP_TX, &cmd) != 0) {
		g_usb.tx_busy = false;
		g_usb.tx_drops += b.count;
	}
}

static void
exynos_usb_tx_kick_ecm_batch_locked(uint32_t max_frames)
{
	uint64_t bpas[EXYNOS_TXB_MAX];
	uint32_t lens[EXYNOS_TXB_MAX];
	uint32_t k = 0u;

	while (k < max_frames && g_usb.txq_count > 0u) {
		mbuf_t m = g_usb.txq[g_usb.txq_head];
		g_usb.txq_head = (g_usb.txq_head + 1u) % EXYNOS_TXQ_MAX;
		g_usb.txq_count--;
		uint32_t boff = EXYNOS_TXB_BUF_OFF(k);
		uint32_t len = exynos_usb_mbuf_to_frame(m,
		    (uint8_t *)(g_usb.txb_va + boff), EXYNOS_DMA_FRAME_MAX, true);
		if (len == 0u) {
			continue;
		}
		exynos_dma_sync_pa(g_usb.txb_pa + boff, len);
		bpas[k] = g_usb.txb_pa + boff;
		lens[k] = len;
		k++;
	}
	if (k == 0u) {
		return;
	}

	struct exynos_dwc3_trb *trbs = (struct exynos_dwc3_trb *)g_usb.txb_va;
	exynos_dwc3_trb_init_tx_list(trbs, k, bpas, lens, false);
	exynos_dma_sync_pa(g_usb.txb_pa, sizeof(*trbs) * k);

	g_usb.tx_busy    = true;
	g_usb.tx_frames += k;
	g_usb.tx_xfers++;
	g_usb.tx_trb_va  = g_usb.txb_va;
	g_usb.tx_trb_pa  = g_usb.txb_pa;

	struct exynos_dwc3_depcmd cmd = exynos_dwc3_cmd_depstrtxfer(g_usb.txb_pa);
	if (exynos_usb_epcmd(EXYNOS_USB_EP_TX, &cmd) != 0) {
		g_usb.tx_busy = false;
		g_usb.tx_drops += k;
	}
}

static void
exynos_usb_tx_kick_locked(void)
{
	if (exynos_usb_is_ncm()) {
		exynos_usb_tx_kick_ncm_locked();
		return;
	}
	uint32_t batch = (g_usb.txbatch >= 2) ? (uint32_t)g_usb.txbatch : 0u;
	if (batch >= 2u && g_usb.txb_va != 0) {
		if (!g_usb.tx_busy && g_usb.txq_count > 0u && g_usb.configured) {
			exynos_usb_tx_kick_ecm_batch_locked(
			    batch > EXYNOS_TXB_MAX ? EXYNOS_TXB_MAX : batch);
		}
		return;
	}
	while (!g_usb.tx_busy && g_usb.txq_count > 0u && g_usb.configured) {
		mbuf_t m = g_usb.txq[g_usb.txq_head];
		g_usb.txq_head = (g_usb.txq_head + 1u) % EXYNOS_TXQ_MAX;
		g_usb.txq_count--;
		uint32_t len = exynos_usb_mbuf_to_frame(m,
		    (uint8_t *)(g_usb.dma_va + EXYNOS_DMA_TX_OFF), EXYNOS_DMA_FRAME_MAX, true);
		if (len == 0u) {
			continue;
		}
		g_usb.tx_busy   = true;
		g_usb.tx_frames++;
		g_usb.tx_xfers++;
		g_usb.tx_trb_va = g_usb.dma_va + EXYNOS_DMA_TRB_TX;
		g_usb.tx_trb_pa = g_usb.dma_pa + EXYNOS_DMA_TRB_TX;
		if (exynos_usb_start_single_trb(EXYNOS_USB_EP_TX, EXYNOS_DMA_TRB_TX,
		    EXYNOS_DMA_TX_OFF, len, DWC3_TRBCTL_NORMAL) != 0) {
			g_usb.tx_busy = false;
			g_usb.tx_drops++;
			break;
		}
	}
}

/* ---- BSD ifnet (`ue0` at 192.168.7.2/24) ---- */

static errno_t
exynos_usb_if_output(ifnet_t ifp, mbuf_t m)
{
	nami_kpi_mtx_lock(g_usb.lock);
	uint32_t cap = (g_usb.txbatch >= 2 && g_usb.txb_va != 0) ? EXYNOS_TXQ_MAX : EXYNOS_TXQ_CAP;
	if (g_usb.txq_count >= cap || !g_usb.configured ||
	    (exynos_usb_is_ncm() && g_usb.data_alt != 1u)) {
		if (g_usb.configured && (!exynos_usb_is_ncm() || g_usb.data_alt == 1u)) {
			g_usb.tx_drops++;
		}
		nami_kpi_mtx_unlock(g_usb.lock);
		mbuf_freem(m);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		return 0;
	}
	ifnet_stat_increment_out(ifp, 1, mbuf_pkthdr_len(m), 0);
	g_usb.txq[(g_usb.txq_head + g_usb.txq_count) % EXYNOS_TXQ_MAX] = m;
	g_usb.txq_count++;
	exynos_usb_tx_kick_locked();
	nami_kpi_mtx_unlock(g_usb.lock);
	return 0;
}

static void
exynos_usb_link_event(bool up)
{
	if (g_usb.ifp != NULL) {
		nami_kpi_dlil_post_link_event(g_usb.ifp, up);
	}
}

static errno_t
exynos_usb_if_ioctl(ifnet_t ifp, unsigned long cmd, void *data)
{
	int media = IFM_ETHER | IFM_AUTO;
	errno_t media_err = nami_kpi_ifnet_ioctl_gifmedia(cmd, data,
	    media, g_usb.configured ? (IFM_ETHER | IFM_1000_T | IFM_FDX) : media,
	    IFM_AVALID | (g_usb.configured ? IFM_ACTIVE : 0), &media, 1);
	if (media_err != EOPNOTSUPP) {
		return media_err;
	}
	switch (cmd) {
	case SIOCSIFADDR:
	case SIOCAIFADDR:
		ifnet_set_flags(ifp, IFF_UP, IFF_UP);
		return 0;
	case SIOCSIFFLAGS:
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static void
exynos_usb_if_detach(ifnet_t ifp __unused)
{
}

static void
exynos_usb_if_create(void)
{
	static const uint8_t bcast[ETHER_ADDR_LEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
	struct ifnet_init_params init;

	g_usb.lock = nami_kpi_mtx_alloc("exynos_usb");
	bzero(&init, sizeof(init));
	init.uniqueid       = "nami-exynos-usb";
	init.uniqueid_len   = sizeof("nami-exynos-usb") - 1;
	init.name           = "ue";
	init.unit           = 0;
	init.family         = IFNET_FAMILY_ETHERNET;
	init.type           = IFT_ETHER;
	init.output         = exynos_usb_if_output;
	init.demux          = ether_demux;
	init.add_proto      = ether_add_proto;
	init.del_proto      = ether_del_proto;
	init.check_multi    = ether_check_multi;
	init.framer         = ether_frameout;
	init.ioctl          = exynos_usb_if_ioctl;
	init.detach         = exynos_usb_if_detach;
	init.broadcast_addr = bcast;
	init.broadcast_len  = ETHER_ADDR_LEN;

	if (ifnet_allocate(&init, &g_usb.ifp) != 0) {
		printf("NAMI EXYNOS-USB: ifnet_allocate failed\n");
		g_usb.ifp = NULL;
		return;
	}
	ifnet_set_addrlen(g_usb.ifp, ETHER_ADDR_LEN);
	ifnet_set_hdrlen(g_usb.ifp, sizeof(struct ether_header));
	ifnet_set_mtu(g_usb.ifp, ETHERMTU);
	ifnet_set_baudrate(g_usb.ifp, 480000000);
	ifnet_set_flags(g_usb.ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xFFFF);
	if (ifnet_attach(g_usb.ifp, NULL) != 0) {
		printf("NAMI EXYNOS-USB: ifnet_attach failed\n");
		g_usb.ifp = NULL;
		return;
	}
	ifnet_set_lladdr(g_usb.ifp, exynos_usb_phone_mac, ETHER_ADDR_LEN);

	errno_t err = nami_kpi_proto_plumb(PF_INET, g_usb.ifp);
	socket_t so = NULL;
	if (err == 0) {
		err = sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so);
	}
	if (err == 0) {
		struct ifaliasreq ifra;
		bzero(&ifra, sizeof(ifra));
		snprintf(ifra.ifra_name, sizeof(ifra.ifra_name), "ue0");
		struct sockaddr_in *a = (struct sockaddr_in *)&ifra.ifra_addr;
		a->sin_len         = sizeof(*a);
		a->sin_family      = AF_INET;
		a->sin_addr.s_addr = htonl(EXYNOS_USB_PHONE_IPV4);
		a = (struct sockaddr_in *)&ifra.ifra_mask;
		a->sin_len         = sizeof(*a);
		a->sin_family      = AF_INET;
		a->sin_addr.s_addr = htonl(EXYNOS_USB_SUBNET_MASK);
		a = (struct sockaddr_in *)&ifra.ifra_broadaddr;
		a->sin_len         = sizeof(*a);
		a->sin_family      = AF_INET;
		a->sin_addr.s_addr = htonl(EXYNOS_USB_BCAST_IPV4);
		err = sock_ioctl(so, SIOCAIFADDR, &ifra);
		sock_close(so);
	}
	ifnet_set_flags(g_usb.ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	printf("NAMI EXYNOS-USB: ue0 192.168.7.2/24 %s (err %d)\n",
	    err ? "NOT configured" : "up", err);
}

/* ---- Event dispatch & soft reattach ---- */

static void
exynos_usb_handle_event(const struct exynos_dwc3_event *ev)
{
	if (ev->is_dev_evt) {
		uint32_t dsts = exynos_dwc_rd32(&g_usb, DWC3_DSTS);
		switch (ev->type) {
		case DWC3_DEVICE_EVENT_RESET:
			g_usb.last_disc_dsts   = dsts;
			g_usb.last_disc_reason = "bus_reset";
			exynos_dwc_wr32(&g_usb, DWC3_DCFG,
			    exynos_dwc_rd32(&g_usb, DWC3_DCFG) & ~DWC3_DCFG_DEVADDR_MASK);
			g_usb.resets++;
			g_usb.data_alt = 0u;
			exynos_usb_data_down("bus_reset", true);
			exynos_usb_latch_net_mode();
			printf("NAMI EXYNOS-USB: bus reset (DSTS 0x%08x)\n", dsts);
			break;
		case DWC3_DEVICE_EVENT_CONNECT_DONE: {
			uint32_t spd = dsts & DWC3_DSTS_CONNECTSPD_MASK;
			g_usb.speed  = spd;
			g_usb.is_ss  = (spd == DWC3_DCFG_SUPERSPEED || spd == DWC3_DCFG_SUPERSPEED_PLUS);
			uint16_t mps = g_usb.is_ss ? 512u : 64u;
			struct exynos_dwc3_depcmd c0 = exynos_dwc3_cmd_depcfg(
			    EXYNOS_USB_EP0_OUT, DWC3_EP_TYPE_CONTROL, mps, 0u, 0u,
			    DWC3_DEPCFG_ACTION_MODIFY, 0u, true, false, true);
			struct exynos_dwc3_depcmd c1 = exynos_dwc3_cmd_depcfg(
			    EXYNOS_USB_EP0_IN, DWC3_EP_TYPE_CONTROL, mps, 0u, 0u,
			    DWC3_DEPCFG_ACTION_MODIFY, 0u, true, false, true);
			(void)exynos_usb_epcmd(EXYNOS_USB_EP0_OUT, &c0);
			(void)exynos_usb_epcmd(EXYNOS_USB_EP0_IN, &c1);
			if (g_usb.ifp != NULL) {
				ifnet_set_baudrate(g_usb.ifp, g_usb.is_ss ? 5000000000ULL : 480000000ULL);
			}
			printf("NAMI EXYNOS-USB: connected speed=%s (ep0 mps=%u)\n",
			    exynos_usb_speed_str(spd), (unsigned)mps);
			break;
		}
		case DWC3_DEVICE_EVENT_DISCONNECT:
			g_usb.last_disc_dsts   = dsts;
			g_usb.last_disc_reason = "disconnect";
			g_usb.resets++;
			g_usb.data_alt = 0u;
			exynos_usb_data_down("disconnect", true);
			exynos_usb_latch_net_mode();
			printf("NAMI EXYNOS-USB: disconnect (DSTS 0x%08x)\n", dsts);
			break;
		case DWC3_DEVICE_EVENT_WAKEUP:
			g_usb.resumes++;
			break;
		case DWC3_DEVICE_EVENT_SUSPEND:
			g_usb.suspends++;
			g_usb.last_disc_dsts   = dsts;
			g_usb.last_disc_reason = "suspend";
			break;
		case DWC3_DEVICE_EVENT_ERRATIC_ERROR:
			g_usb.last_disc_dsts   = dsts;
			g_usb.last_disc_reason = "erratic";
			printf("NAMI EXYNOS-USB: erratic error (DSTS 0x%08x)\n", dsts);
			break;
		default:
			break;
		}
		return;
	}

	/* Endpoint events */
	if (ev->ep == EXYNOS_USB_EP_RX &&
	    (ev->type == DWC3_DEPEVT_XFERCOMPLETE || ev->type == DWC3_DEPEVT_XFERINPROGRESS)) {
		if (g_usb.rx_ring_active) {
			if (!g_usb.xact[EXYNOS_USB_EP_RX] || !g_usb.configured) {
				return;
			}
			exynos_usb_rx_ring_drain();
			if (ev->type == DWC3_DEPEVT_XFERCOMPLETE) {
				g_usb.xact[EXYNOS_USB_EP_RX] = false;
				if (g_usb.configured) {
					exynos_usb_rx_arm();
				}
			}
			return;
		}
		if (ev->type == DWC3_DEPEVT_XFERCOMPLETE &&
		    g_usb.xact[EXYNOS_USB_EP_RX] && g_usb.configured) {
			g_usb.xact[EXYNOS_USB_EP_RX] = false;
			exynos_usb_rx_single_done();
		}
		return;
	}

	if (ev->ep == EXYNOS_USB_EP_TX && ev->type == DWC3_DEPEVT_XFERCOMPLETE) {
		nami_kpi_mtx_lock(g_usb.lock);
		if (g_usb.tx_trb_va != 0) {
			exynos_dma_sync_pa(g_usb.tx_trb_pa, sizeof(struct exynos_dwc3_trb));
			struct exynos_dwc3_trb *t = (struct exynos_dwc3_trb *)g_usb.tx_trb_va;
			if (!g_usb.xact[EXYNOS_USB_EP_TX] || exynos_dwc3_trb_hw_owned(t)) {
				nami_kpi_mtx_unlock(g_usb.lock);
				return;
			}
		}
		g_usb.xact[EXYNOS_USB_EP_TX] = false;
		g_usb.tx_busy = false;
		exynos_usb_tx_kick_locked();
		nami_kpi_mtx_unlock(g_usb.lock);
		return;
	}

	if (ev->ep == EXYNOS_USB_EP_INT && ev->type == DWC3_DEPEVT_XFERCOMPLETE) {
		g_usb.xact[EXYNOS_USB_EP_INT] = false;
		if (g_usb.int_speed_pending && g_usb.configured && g_usb.data_alt == 1u) {
			g_usb.int_speed_pending = false;
			exynos_usb_notify_speed_change();
		}
		return;
	}

	if (ev->ep > EXYNOS_USB_EP0_IN) {
		return;
	}

	/* EP0 control transfer state machine */
	if (ev->type == DWC3_DEPEVT_XFERCOMPLETE) {
		switch (g_usb.ep0_state) {
		case EP0_SETUP:
			exynos_dma_sync(EXYNOS_DMA_SETUP_OFF, 8u);
			exynos_usb_handle_setup();
			break;
		case EP0_DATA:
			if (!g_usb.ep0_data_in && g_usb.ep0_out_req != 0u) {
				uint32_t mps = g_usb.is_ss ? 512u : 64u;
				struct exynos_dwc3_trb *t =
				    (struct exynos_dwc3_trb *)(g_usb.dma_va + EXYNOS_DMA_TRB_EP0_OUT);
				exynos_dma_sync(EXYNOS_DMA_TRB_EP0_OUT, sizeof(*t));
				uint32_t rem = exynos_dwc3_trb_remaining(t);
				uint32_t got = (rem <= mps) ? (mps - rem) : 0u;
				exynos_dma_sync(EXYNOS_DMA_DATA_OFF, mps);
				uint8_t oreq = g_usb.ep0_out_req;
				g_usb.ep0_out_req = 0u;
				if (!exynos_ncm_ctrl_out_complete(&g_usb.ncm_ctrl, oreq,
				    (const uint8_t *)(g_usb.dma_va + EXYNOS_DMA_DATA_OFF), got)) {
					exynos_usb_ep0_stall();
					break;
				}
			}
			g_usb.ep0_state = EP0_WAIT_STATUS3;
			break;
		case EP0_STATUS:
			exynos_usb_ep0_start_setup();
			break;
		default:
			break;
		}
		return;
	}

	if (ev->type == DWC3_DEPEVT_XFERNOTREADY &&
	    ev->status == DWC3_DEPEVT_STATUS_CONTROL_STATUS) {
		if (g_usb.ep0_state == EP0_WAIT_STATUS2 || g_usb.ep0_state == EP0_WAIT_STATUS3) {
			uint8_t ctl = (g_usb.ep0_state == EP0_WAIT_STATUS3)
			    ? DWC3_TRBCTL_CONTROL_STATUS3 : DWC3_TRBCTL_CONTROL_STATUS2;
			g_usb.ep0_state = EP0_STATUS;
			exynos_usb_ep0_start(ev->ep, EXYNOS_DMA_DATA_OFF, 0u, ctl);
		}
	}
}

static void
exynos_usb_soft_reattach(void)
{
	uint32_t dsts_before = exynos_dwc_rd32(&g_usb, DWC3_DSTS);
	g_usb.last_disc_dsts   = dsts_before;
	g_usb.last_disc_reason = "reattach";
	g_usb.data_alt = 0u;
	exynos_usb_data_down("reattach", true);
	exynos_usb_latch_net_mode();

	(void)exynos_dwc3_hw_run_stop(&g_dwc_io, &g_usb, false);
	exynos_usb_sleep_ms(250u);

	/* Re-initialize device side only (never tear down PHY rails on soft reattach). */
	int rc = exynos_dwc3_hw_init_device(&g_dwc_io, &g_usb, EXYNOS_USB_HANDOFF_WARM,
	    &g_usb.fdt, g_usb.dma_pa + EXYNOS_DMA_EVT_OFF, EXYNOS_DMA_EVT_SIZE,
	    g_usb.superspeed != 0);
	exynos_dwc3_evt_ring_init(&g_usb.evt_ring, EXYNOS_DMA_EVT_SIZE);
	if (rc == 0) {
		exynos_usb_ep0_start_setup();
		(void)exynos_dwc3_hw_run_stop(&g_dwc_io, &g_usb, true);
	}
	g_usb.reattach_count++;
	printf("NAMI EXYNOS-USB: soft reattach done (rc=%d, DSTS 0x%08x -> 0x%08x)\n",
	    rc, dsts_before, exynos_dwc_rd32(&g_usb, DWC3_DSTS));
}

static void
exynos_usb_event_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t quiet = 0u;
	for (;;) {
		if (__atomic_load_n(&g_usb.reattach_req, __ATOMIC_ACQUIRE) != 0) {
			exynos_usb_soft_reattach();
			__atomic_store_n(&g_usb.reattach_req, 0, __ATOMIC_RELEASE);
			thread_wakeup(&g_usb.reattach_wait_chan);
			quiet = 0u;
		}

		exynos_dwc_wr32(&g_usb, DWC3_GEVNTSIZ(0u),
		    DWC3_GEVNTSIZ_INTMASK | EXYNOS_DMA_EVT_SIZE);
		uint32_t count = exynos_dwc_rd32(&g_usb, DWC3_GEVNTCOUNT(0u)) & DWC3_GEVNTCOUNT_MASK;
		if (count != 0u) {
			quiet = 0u;
			exynos_dma_sync(EXYNOS_DMA_EVT_OFF, EXYNOS_DMA_EVT_SIZE);
			const uint32_t *evbuf = (const uint32_t *)(g_usb.dma_va + EXYNOS_DMA_EVT_OFF);
			for (uint32_t done = 0u; done + 4u <= count; done += 4u) {
				struct exynos_dwc3_event ev =
				    exynos_dwc3_evt_ring_pop(&g_usb.evt_ring, evbuf);
				g_usb.events++;
				exynos_usb_handle_event(&ev);
			}
			exynos_dwc_wr32(&g_usb, DWC3_GEVNTCOUNT(0u), count);
			continue;
		}

		if (quiet < 200u) {
			quiet++;
		}
		bool irq_mode = g_usb.irq_on &&
		    ((nami_rt_param_get(NAMI_RT_PM_IDLE_FLAGS) & 4u) != 0u);
		if (irq_mode) {
			uint32_t lnk = (exynos_dwc_rd32(&g_usb, DWC3_DSTS) & DWC3_DSTS_USBLNKST_MASK) >>
			    DWC3_DSTS_USBLNKST_SHIFT;
			uint32_t wait_ms = (!g_usb.configured || lnk >= 3u) ? 500u
			    : (g_usb.tx_busy ? 10u
			       : (nami_rt_param_get(NAMI_RT_DISPLAY_OFF) ? 500u : 200u));
			exynos_usb_sleep_irq_ms(wait_ms);
		} else {
			exynos_usb_sleep_ms((quiet < 200u || g_usb.tx_busy) ? 1u : 10u);
		}
	}
}

/* ---- Netlog (`nami_netlog_ops`, UDP 192.168.7.2:6666 -> 192.168.7.1:6666) ---- */

static bool
exynos_nl_link_up(void)
{
	return g_usb.dma_va != 0 && g_usb.ifp != NULL &&
	       g_usb.configured && g_usb.data_alt == 1u;
}

static bool
exynos_nl_tx_hw_busy(void)
{
	if (!g_usb.xact[EXYNOS_USB_EP_TX]) {
		return false;
	}
	if (g_usb.txb_va != 0 && g_usb.tx_trb_va == g_usb.txb_va) {
		exynos_dma_sync_pa(g_usb.txb_pa, sizeof(struct exynos_dwc3_trb) * EXYNOS_TXB_MAX);
		const struct exynos_dwc3_trb *trbs = (const struct exynos_dwc3_trb *)g_usb.txb_va;
		for (uint32_t k = 0u; k < EXYNOS_TXB_MAX; k++) {
			if (exynos_dwc3_trb_hw_owned(&trbs[k])) {
				return true;
			}
			if ((trbs[k].ctrl & DWC3_TRB_CTRL_LST) != 0u) {
				break;
			}
		}
	}
	exynos_dma_sync(EXYNOS_DMA_TRB_TX, sizeof(struct exynos_dwc3_trb));
	exynos_dma_sync(EXYNOS_DMA_NL_TRB_OFF, sizeof(struct exynos_dwc3_trb));
	const struct exynos_dwc3_trb *tx  = (const struct exynos_dwc3_trb *)(g_usb.dma_va + EXYNOS_DMA_TRB_TX);
	const struct exynos_dwc3_trb *nlt = (const struct exynos_dwc3_trb *)(g_usb.dma_va + EXYNOS_DMA_NL_TRB_OFF);
	return exynos_dwc3_trb_hw_owned(tx) || exynos_dwc3_trb_hw_owned(nlt);
}

static bool
exynos_nl_send_polled(const char *pl, uint32_t n)
{
	uint64_t t0 = mach_absolute_time(), lim = 0;
	nanoseconds_to_absolutetime(5ULL * NSEC_PER_MSEC, &lim);
	while (exynos_nl_tx_hw_busy()) {
		if (mach_absolute_time() - t0 > lim) {
			return false;
		}
		nami_kpi_delay_us(20u);
	}

	uint8_t *fr = (uint8_t *)(g_usb.dma_va + EXYNOS_DMA_NL_BUF_OFF);
	uint32_t buf_cap = EXYNOS_DMA_CORE_SIZE - EXYNOS_DMA_NL_BUF_OFF;
	uint32_t len = 0u;
	if (exynos_usb_is_ncm()) {
		uint32_t flen = exynos_usb_build_netlog_frame(fr + EXYNOS_NCM_NTH16_LEN,
		    buf_cap - EXYNOS_NCM_NTH16_LEN, g_usb.ncm_ctrl.host_mac,
		    g_usb.nl_ipid++, pl, n, false);
		if (flen == 0u) {
			return false;
		}
		len = exynos_ncm_pack_one(fr, buf_cap, g_usb.ncm_tx_seq++,
		    fr + EXYNOS_NCM_NTH16_LEN, flen);
	} else {
		len = exynos_usb_build_netlog_frame(fr, buf_cap, g_usb.ncm_ctrl.host_mac,
		    g_usb.nl_ipid++, pl, n, true);
	}
	if (len == 0u) {
		return false;
	}

	struct exynos_dwc3_trb *t = (struct exynos_dwc3_trb *)(g_usb.dma_va + EXYNOS_DMA_NL_TRB_OFF);
	uint64_t tpa = g_usb.dma_pa + EXYNOS_DMA_NL_TRB_OFF;
	exynos_dwc3_trb_init(t, g_usb.dma_pa + EXYNOS_DMA_NL_BUF_OFF, len, DWC3_TRBCTL_NORMAL,
	    DWC3_TRB_CTRL_HWO | DWC3_TRB_CTRL_LST | DWC3_TRB_CTRL_ISP_IMI | DWC3_TRB_CTRL_IOC);
	exynos_dma_sync(EXYNOS_DMA_NL_BUF_OFF, len);
	exynos_dma_sync(EXYNOS_DMA_NL_TRB_OFF, sizeof(*t));

	struct exynos_dwc3_depcmd cmd = exynos_dwc3_cmd_depstrtxfer(tpa);
	uint8_t rsc = 0u;
	if (exynos_dwc3_hw_exec_depcmd(&g_dwc_io, &g_usb, EXYNOS_USB_EP_TX, &cmd, &rsc) != 0) {
		return false;
	}
	g_usb.rsc[EXYNOS_USB_EP_TX]  = rsc;
	g_usb.xact[EXYNOS_USB_EP_TX] = true;
	g_usb.tx_trb_va = g_usb.dma_va + EXYNOS_DMA_NL_TRB_OFF;
	g_usb.tx_trb_pa = tpa;
	g_usb.tx_busy   = true;

	t0 = mach_absolute_time();
	for (;;) {
		exynos_dma_sync(EXYNOS_DMA_NL_TRB_OFF, sizeof(*t));
		if (!exynos_dwc3_trb_hw_owned(t)) {
			return true;
		}
		if (mach_absolute_time() - t0 > lim) {
			return false;
		}
		nami_kpi_delay_us(20u);
	}
}

static void
exynos_netlog_polled_impl(bool in_panic)
{
	static char buf_norm[2048];
	static char buf_panic[2048];
	char *buf = in_panic ? buf_panic : buf_norm;

	if (g_usb.netlog_mode == 0 || !exynos_nl_link_up()) {
		g_usb.nl_pdrops++;
		return;
	}
	bool locked = false;
	if (!in_panic) {
		uint32_t exp = 0u;
		if (!__atomic_compare_exchange_n(&g_usb.nl_in_flight, &exp, 1u, false,
		    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			g_usb.nl_pdrops++;
			return;
		}
		if (g_usb.lock != NULL) {
			if (!nami_kpi_mtx_trylock(g_usb.lock)) {
				__atomic_store_n(&g_usb.nl_in_flight, 0u, __ATOMIC_RELEASE);
				g_usb.nl_pdrops++;
				return;
			}
			locked = true;
		}
	}

	uint64_t end = nami_log_read(NULL, NULL, 0);
	uint64_t pos = __atomic_load_n(&g_usb.nl_pos, __ATOMIC_RELAXED);
	if (end > pos && (end - pos) > (64u << 10)) {
		pos = end - (64u << 10);
	}
	for (int guard = 0; guard < 128 && pos < end; guard++) {
		uint64_t p = pos;
		uint32_t n = (uint32_t)nami_log_read(&p, buf, EXYNOS_USB_NETLOG_MAX_PAYLOAD);
		if (n == 0u) {
			break;
		}
		if (exynos_nl_send_polled(buf, n)) {
			g_usb.nl_polled++;
			g_usb.nl_bytes += n;
		} else {
			g_usb.nl_pdrops++;
			break;
		}
		pos = p;
		__atomic_store_n(&g_usb.nl_pos, pos, __ATOMIC_RELAXED);
	}
	if (locked) {
		nami_kpi_mtx_unlock(g_usb.lock);
	}
	if (!in_panic) {
		__atomic_store_n(&g_usb.nl_in_flight, 0u, __ATOMIC_RELEASE);
	}
}

static void
exynos_netlog_polled(void)
{
	exynos_netlog_polled_impl(false);
}

static void
exynos_netlog_panic_flush(void)
{
	g_usb.netlog_mode = 1;
	exynos_netlog_polled_impl(true);
	nami_kpi_delay_us(15000u);
}

static const struct nami_netlog_ops g_exynos_usb_netlog_ops = {
	NAMI_OPS_INIT(NAMI_NETLOG_OPS_ABI_VERSION, struct nami_netlog_ops),
	.panic_flush = exynos_netlog_panic_flush,
	.polled      = exynos_netlog_polled,
};

static void
exynos_usb_netlog_thread(void *arg __unused, wait_result_t wr __unused)
{
	static char chunk[EXYNOS_USB_NETLOG_MAX_PAYLOAD];
	static uint8_t frame[EXYNOS_DMA_FRAME_MAX];
	uint64_t total = nami_log_read(NULL, NULL, 0);
	g_usb.nl_pos = (total > (128u << 10)) ? (total - (128u << 10)) : 0u;

	for (;;) {
		exynos_usb_sleep_ms((g_usb.netlog_mode != 0 && exynos_nl_link_up()) ? 50u : 500u);
		if (g_usb.netlog_mode == 0) {
			g_usb.nl_pos = nami_log_read(NULL, NULL, 0);
			continue;
		}
		if (!exynos_nl_link_up()) {
			continue;
		}
		for (int k = 0; k < 8 && g_usb.txq_count < (EXYNOS_TXQ_CAP / 2u); k++) {
			uint64_t pos = __atomic_load_n(&g_usb.nl_pos, __ATOMIC_RELAXED);
			uint64_t p   = pos;
			uint32_t n   = (uint32_t)nami_log_read(&p, chunk, sizeof(chunk));
			if (n == 0u) {
				break;
			}
			uint32_t flen = exynos_usb_build_netlog_frame(frame, sizeof(frame),
			    g_usb.ncm_ctrl.host_mac, g_usb.nl_ipid++, chunk, n, !exynos_usb_is_ncm());
			if (flen == 0u) {
				break;
			}
			mbuf_t m = NULL;
			if (mbuf_allocpacket(MBUF_DONTWAIT, flen, NULL, &m) != 0 || m == NULL) {
				g_usb.nl_drops++;
				break;
			}
			if (mbuf_copyback(m, 0, flen, frame, MBUF_DONTWAIT) != 0) {
				mbuf_freem(m);
				g_usb.nl_drops++;
				break;
			}
			mbuf_pkthdr_setlen(m, flen);
			(void)exynos_usb_if_output(g_usb.ifp, m);
			g_usb.nl_frames++;
			g_usb.nl_bytes += n;
			__atomic_store_n(&g_usb.nl_pos, p, __ATOMIC_RELAXED);
		}
	}
}

/* ---- Dynamic portable sysctls (`nami.usb.*`) ---- */

static int
sysctl_exynos_usb_net(struct sysctl_oid *oidp __unused, void *arg1 __unused,
    int arg2 __unused, struct sysctl_req *req)
{
	char buf[16];
	int changed = 0;
	int cur = __atomic_load_n(&g_usb.net_want, __ATOMIC_ACQUIRE);
	strlcpy(buf, exynos_usb_net_mode_str(cur), sizeof(buf));
	int err = nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 0, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	int want = cur;
	if (!exynos_usb_parse_net_mode(buf, &want)) {
		return EINVAL;
	}
	__atomic_store_n(&g_usb.net_want, want, __ATOMIC_RELEASE);
	printf("NAMI EXYNOS-USB: net %s (active %s; apply with nami.usb.reattach=1)\n",
	    exynos_usb_net_mode_str(want),
	    exynos_usb_net_mode_str(__atomic_load_n(&g_usb.net_active, __ATOMIC_ACQUIRE)));
	return 0;
}

static int
sysctl_exynos_usb_state(struct sysctl_oid *oidp __unused, void *arg1 __unused,
    int arg2 __unused, struct sysctl_req *req)
{
	char buf[256];
	if (g_usb.dwc_va == 0) {
		snprintf(buf, sizeof(buf), "off (handoff=%s)",
		    exynos_usb_handoff_str(g_usb.handoff));
	} else {
		uint32_t dsts = exynos_dwc_rd32(&g_usb, DWC3_DSTS);
		uint32_t dctl = exynos_dwc_rd32(&g_usb, DWC3_DCTL);
		uint32_t spd  = dsts & DWC3_DSTS_CONNECTSPD_MASK;
		uint32_t lnk  = (dsts & DWC3_DSTS_USBLNKST_MASK) >> DWC3_DSTS_USBLNKST_SHIFT;
		uint32_t hlt  = (dsts & DWC3_DSTS_DEVCTRLHLT) ? 1u : 0u;
		uint32_t run  = (dctl & DWC3_DCTL_RUN_STOP) ? 1u : 0u;
		snprintf(buf, sizeof(buf),
		    "exynos-dwc3 id=0x%08x handoff=%s net=%s(want=%s) cfg=%d alt=%u up=%d "
		    "tx_busy=%d dsts=0x%08x(spd=%s,lnk=%s,hlt=%u) dctl=0x%08x(run=%u) "
		    "rx=%llu tx=%llu rst=%llu rearm=%llu reatt=%llu last=%s@0x%08x",
		    g_usb.gsnpsid, exynos_usb_handoff_str(g_usb.handoff),
		    exynos_usb_net_mode_str(__atomic_load_n(&g_usb.net_active, __ATOMIC_ACQUIRE)),
		    exynos_usb_net_mode_str(__atomic_load_n(&g_usb.net_want, __ATOMIC_ACQUIRE)),
		    g_usb.configured ? 1 : 0, (unsigned)g_usb.data_alt, g_usb.data_up ? 1 : 0,
		    g_usb.tx_busy ? 1 : 0, dsts, exynos_usb_speed_str(spd),
		    exynos_usb_link_state_str(lnk), hlt, dctl, run,
		    (unsigned long long)g_usb.rx_frames, (unsigned long long)g_usb.tx_frames,
		    (unsigned long long)g_usb.resets, (unsigned long long)g_usb.rearms,
		    (unsigned long long)g_usb.reattach_count,
		    g_usb.last_disc_reason ? g_usb.last_disc_reason : "none",
		    g_usb.last_disc_dsts);
	}
	return nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

static int
sysctl_exynos_usb_reattach(struct sysctl_oid *oidp __unused, void *arg1 __unused,
    int arg2 __unused, struct sysctl_req *req)
{
	int value = 0, changed = 0;
	int err = nami_kpi_sysctl_io_number(req, (long long)g_usb.reattach_count,
	    sizeof(value), &value, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	if (value < 0 || value > 1) {
		return EINVAL;
	}
	if (value == 0) {
		return 0;
	}
	if (g_usb.dwc_va == 0) {
		return ENXIO;
	}
	__atomic_store_n(&g_usb.reattach_req, 1, __ATOMIC_RELEASE);
	thread_wakeup(&g_usb.sleep_chan);
	for (int i = 0; i < 200; i++) {
		if (__atomic_load_n(&g_usb.reattach_req, __ATOMIC_ACQUIRE) == 0) {
			break;
		}
		uint64_t dl = 0;
		clock_interval_to_deadline(10u, NSEC_PER_MSEC, &dl);
		if (assert_wait_deadline(&g_usb.reattach_wait_chan, THREAD_ABORTSAFE, dl) == THREAD_WAITING) {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	return 0;
}

static int
sysctl_exynos_usb_bounded(struct sysctl_oid *oidp __unused, void *arg1,
    int arg2, struct sysctl_req *req)
{
	int *var = (int *)arg1;
	int lo = (int)(arg2 & 0xFFFF);
	int hi = (int)((arg2 >> 16) & 0xFFFF);
	int val = __atomic_load_n(var, __ATOMIC_RELAXED);
	int changed = 0;
	int err = nami_kpi_sysctl_io_number(req, val, sizeof(val), &val, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	if (val < lo || val > hi) {
		return EINVAL;
	}
	__atomic_store_n(var, val, __ATOMIC_RELEASE);
	return 0;
}

#define EXYNOS_RANGE(lo, hi) (((int)(hi) << 16) | ((int)(lo) & 0xFFFF))

static int
sysctl_exynos_usb_netlog_stats(struct sysctl_oid *oidp __unused, void *arg1 __unused,
    int arg2 __unused, struct sysctl_req *req)
{
	char buf[192];
	snprintf(buf, sizeof(buf),
	    "mode %d | frames %llu polled %llu | drops %llu pdrops %llu | bytes %llu | pos %llu",
	    g_usb.netlog_mode,
	    (unsigned long long)g_usb.nl_frames, (unsigned long long)g_usb.nl_polled,
	    (unsigned long long)g_usb.nl_drops, (unsigned long long)g_usb.nl_pdrops,
	    (unsigned long long)g_usb.nl_bytes, (unsigned long long)g_usb.nl_pos);
	return nami_kpi_sysctl_io_string(req, buf, sizeof(buf), 0, NULL);
}

static void
exynos_usb_register_sysctls(void)
{
	(void)nami_kpi_sysctl_add_proc("usb", "net", NAMI_SYSCTL_RW, "A",
	    NULL, 0, sysctl_exynos_usb_net,
	    "ExynosUSB: USB Ethernet protocol (ecm or ncm; apply with nami.usb.reattach=1)");
	(void)nami_kpi_sysctl_add_proc("usb", "state", NAMI_SYSCTL_RD, "A",
	    NULL, 0, sysctl_exynos_usb_state,
	    "ExynosUSB: DWC3 link/controller state and handoff diagnostics");
	(void)nami_kpi_sysctl_add_proc("usb", "reattach", NAMI_SYSCTL_RW, "I",
	    NULL, 0, sysctl_exynos_usb_reattach,
	    "ExynosUSB: write 1 to soft-reattach USB gadget; read returns count");
	(void)nami_kpi_sysctl_add_proc("usb", "ss", NAMI_SYSCTL_RW, "I",
	    &g_usb.superspeed, EXYNOS_RANGE(0, 1), sysctl_exynos_usb_bounded,
	    "ExynosUSB: 1 = SuperSpeed/SSP with HS fallback, 0 = force HS");
	(void)nami_kpi_sysctl_add_proc("usb", "rxring", NAMI_SYSCTL_RW, "I",
	    &g_usb.rxring, EXYNOS_RANGE(0, 1), sysctl_exynos_usb_bounded,
	    "ExynosUSB: 1 = circular RX TRB ring, 0 = single-TRB RX");
	(void)nami_kpi_sysctl_add_proc("usb", "txbatch", NAMI_SYSCTL_RW, "I",
	    &g_usb.txbatch, EXYNOS_RANGE(0, EXYNOS_TXB_MAX), sysctl_exynos_usb_bounded,
	    "ExynosUSB: frames per bulk-IN transfer (0/1 single, 2..16 batch/NCM)");
	(void)nami_kpi_sysctl_add_proc("usb", "netlog", NAMI_SYSCTL_RW, "I",
	    &g_usb.netlog_mode, EXYNOS_RANGE(0, 1), sysctl_exynos_usb_bounded,
	    "ExynosUSB: kernel UDP netlog to 192.168.7.1:6666 (1 on, 0 off)");
	(void)nami_kpi_sysctl_add_proc("usb", "remote_reboot", NAMI_SYSCTL_RW, "I",
	    &g_usb.remote_reboot, EXYNOS_RANGE(0, 1), sysctl_exynos_usb_bounded,
	    "ExynosUSB: UDP 5143 debug remote-reboot listener (1 on, 0 off)");
	(void)nami_kpi_sysctl_add_proc("usb", "netlog_stats", NAMI_SYSCTL_RD, "A",
	    NULL, 0, sysctl_exynos_usb_netlog_stats,
	    "ExynosUSB: UDP netlog counters");
	(void)nami_kpi_sysctl_add_quad("usb", "tx_frames", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.tx_frames, "");
	(void)nami_kpi_sysctl_add_quad("usb", "rx_frames", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.rx_frames, "");
	(void)nami_kpi_sysctl_add_quad("usb", "tx_xfers", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.tx_xfers, "");
	(void)nami_kpi_sysctl_add_quad("usb", "tx_drops", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.tx_drops, "");
	(void)nami_kpi_sysctl_add_quad("usb", "irqs", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.irqs, "");
	(void)nami_kpi_sysctl_add_quad("usb", "resets", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.resets, "");
	(void)nami_kpi_sysctl_add_quad("usb", "rearms", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.rearms, "");
	(void)nami_kpi_sysctl_add_quad("usb", "ncm_rx_ntbs", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.ncm_rx_ntbs, "");
	(void)nami_kpi_sysctl_add_quad("usb", "ncm_rx_bad", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.ncm_rx_bad, "");
	(void)nami_kpi_sysctl_add_quad("usb", "ncm_tx_ntbs", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.ncm_tx_ntbs, "");
	(void)nami_kpi_sysctl_add_quad("usb", "ncm_tx_dgrams", NAMI_SYSCTL_RD,
	    (int64_t *)&g_usb.ncm_tx_dgrams, "");
}

/* ---- Startup & hardware probe ---- */

static bool
exynos_usb_check_pd_on(const struct exynos_usb_fdt_info *info)
{
	if (info->pd_pa == 0ULL) {
		return true;
	}
	vm_size_t sz = (info->pd_size >= 0x20ULL) ? (vm_size_t)info->pd_size : 0x20u;
	vm_offset_t pd_va = nami_kpi_io_map(info->pd_pa, sz, NAMI_IO_MAP_DEVICE);
	if (pd_va == 0) {
		return true;
	}
	uint32_t st = *(volatile uint32_t *)(pd_va + EXYNOS_PD_STATUS_OFF);
	__asm__ volatile ("dmb oshld" ::: "memory");
	nami_kpi_io_unmap(pd_va, sz);
	/*
	 * Legacy Exynos PMU sets bits [3:0] (0xF) when on; GS101/GS201 PMU v2
	 * sets LOCAL_PWR_CFG bit 0 (0x1). Both read 0 when powered off.
	 */
	return (st & EXYNOS_PD_STATUS_ON_MASK) != 0u;
}

static bool
exynos_usb_alloc_dma(void)
{
	uint64_t fixed_pa = 0ULL;
	(void)PE_parse_boot_argn("namiusbdma", &fixed_pa, sizeof(fixed_pa));
	if (fixed_pa == 1ULL && g_usb.fdt.dma_pool_pa != 0ULL &&
	    g_usb.fdt.dma_pool_size >= EXYNOS_DMA_CORE_SIZE) {
		fixed_pa = g_usb.fdt.dma_pool_pa;
	}
	if (fixed_pa != 0ULL) {
		g_usb.dma_va = nami_kpi_io_map(fixed_pa, EXYNOS_DMA_CORE_SIZE,
		    NAMI_IO_MAP_WCOMB | NAMI_IO_MAP_PERMANENT);
		if (g_usb.dma_va == 0) {
			return false;
		}
		bzero((void *)g_usb.dma_va, EXYNOS_DMA_CORE_SIZE);
		g_usb.dma_pa       = fixed_pa;
		g_usb.dma_uncached = true;
		return true;
	}

	if (nami_kpi_alloc_contig(&g_usb.dma_va, EXYNOS_DMA_CORE_SIZE, PAGE_MASK, 0,
	    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO) != KERN_SUCCESS) {
		return false;
	}
	g_usb.dma_pa = nami_kpi_kvtophys(g_usb.dma_va);
	if (g_usb.dma_pa == 0ULL) {
		nami_kpi_kmem_free(g_usb.dma_va, EXYNOS_DMA_CORE_SIZE);
		g_usb.dma_va = 0;
		return false;
	}

	/* Optional fast-path TX batch, ECM RX ring, and NCM RX ring buffers */
	vm_offset_t va = 0;
	if (nami_kpi_alloc_contig(&va, EXYNOS_TXB_SIZE, PAGE_MASK, 0,
	    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO) == KERN_SUCCESS) {
		uint64_t pa = nami_kpi_kvtophys(va);
		if (pa != 0ULL) {
			g_usb.txb_va = va;
			g_usb.txb_pa = pa;
		} else {
			nami_kpi_kmem_free(va, EXYNOS_TXB_SIZE);
		}
	}
	va = 0;
	if (nami_kpi_alloc_contig(&va, EXYNOS_RXB_SIZE, PAGE_MASK, 0,
	    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO) == KERN_SUCCESS) {
		uint64_t pa = nami_kpi_kvtophys(va);
		if (pa != 0ULL) {
			g_usb.rxb_va = va;
			g_usb.rxb_pa = pa;
		} else {
			nami_kpi_kmem_free(va, EXYNOS_RXB_SIZE);
		}
	}
	va = 0;
	if (nami_kpi_alloc_contig(&va, EXYNOS_NCM_RX_SIZE, PAGE_MASK, 0,
	    NAMI_CONTIG_DATA | NAMI_CONTIG_ZERO) == KERN_SUCCESS) {
		uint64_t pa = nami_kpi_kvtophys(va);
		if (pa != 0ULL) {
			nami_kpi_dcache_op(pa, EXYNOS_NCM_RX_SIZE, NAMI_DCACHE_FLUSH | NAMI_DCACHE_PHYS);
			g_usb.ncm_rxb_va = va;
			g_usb.ncm_rxb_pa = pa;
		} else {
			nami_kpi_kmem_free(va, EXYNOS_NCM_RX_SIZE);
		}
	}
	return true;
}

static void
exynos_usb_startup(void)
{
	if (nami_kpi_abi_version() != NAMI_KPI_ABI_VERSION) {
		printf("NAMI EXYNOS-USB: KPI ABI mismatch; skipping\n");
		nami_iface_decline("nami_netlog_ops", "kpi-abi-mismatch");
		return;
	}

	int enabled = 1;
	(void)PE_parse_boot_argn("namiusb", &enabled, sizeof(enabled));
	if (enabled == 0) {
		printf("NAMI EXYNOS-USB: disabled via boot-arg namiusb=0\n");
		nami_iface_decline("nami_netlog_ops", "boot-arg-disabled");
		return;
	}

	bzero(&g_usb, sizeof(g_usb));
	g_usb.superspeed       = 1;
	g_usb.rxring           = 1;
	g_usb.txbatch          = 16;
	g_usb.netlog_mode      = 1;
	int dbg_arg = 0;
	(void)PE_parse_boot_argn("debug", &dbg_arg, sizeof(dbg_arg));
	g_usb.remote_reboot    = (dbg_arg != 0) ? 1 : 0;
	g_usb.net_want         = EXYNOS_USB_NET_ECM;
	g_usb.net_active       = EXYNOS_USB_NET_ECM;
	g_usb.last_disc_reason = "none";

	if (!exynos_usb_parse_fdt(&g_usb.fdt)) {
		printf("NAMI EXYNOS-USB: no Exynos/GS201 DWC3 node in FDT; skipping\n");
		nami_iface_decline("nami_netlog_ops", "no-fdt-node");
		return;
	}
	if (!g_usb.fdt.is_peripheral) {
		printf("NAMI EXYNOS-USB: DWC3 dr_mode is host-only; skipping\n");
		nami_iface_decline("nami_netlog_ops", "host-mode-only");
		return;
	}

	bool pd_on = exynos_usb_check_pd_on(&g_usb.fdt);
	if (!pd_on) {
		printf("NAMI EXYNOS-USB: HSI0 power domain at 0x%llx is off; skipping\n",
		    (unsigned long long)g_usb.fdt.pd_pa);
		nami_iface_decline("nami_netlog_ops", "pd-off");
		return;
	}

	g_usb.dwc_va = nami_kpi_io_map(g_usb.fdt.dwc3_pa, (vm_size_t)g_usb.fdt.dwc3_size,
	    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (g_usb.dwc_va == 0) {
		printf("NAMI EXYNOS-USB: DWC3 MMIO map failed (0x%llx)\n",
		    (unsigned long long)g_usb.fdt.dwc3_pa);
		nami_iface_decline("nami_netlog_ops", "mmio-map-failed");
		return;
	}

	g_usb.handoff = exynos_dwc3_classify_handoff(&g_dwc_io, &g_usb, pd_on, &g_usb.gsnpsid);
	if (g_usb.handoff == EXYNOS_USB_HANDOFF_UNPOWERED) {
		printf("NAMI EXYNOS-USB: invalid DWC3 GSNPSID 0x%08x; skipping\n", g_usb.gsnpsid);
		g_usb.dwc_va = 0;
		nami_iface_decline("nami_netlog_ops", "bad-gsnpsid");
		return;
	}

	/* Cold-only VBUS software override on Exynos USB2 PHY when is_not_vbus_pad is set. */
	if (g_usb.handoff == EXYNOS_USB_HANDOFF_COLD &&
	    g_usb.fdt.is_not_vbus_pad && g_usb.fdt.phy_usb2_pa != 0ULL) {
		vm_size_t psz = (g_usb.fdt.phy_usb2_size >= 0x100ULL)
		    ? (vm_size_t)g_usb.fdt.phy_usb2_size : 0x200u;
		g_usb.phy_usb2_va = nami_kpi_io_map(g_usb.fdt.phy_usb2_pa, psz,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		if (g_usb.phy_usb2_va != 0) {
			uint32_t lp = *(volatile uint32_t *)(g_usb.phy_usb2_va + EXYNOS_USBDRD_LINKPORT);
			lp |= EXYNOS_USBDRD_LINKPORT_VBUS_FORCE | EXYNOS_USBDRD_LINKPORT_VBUS_VAL;
			*(volatile uint32_t *)(g_usb.phy_usb2_va + EXYNOS_USBDRD_LINKPORT) = lp;
			__asm__ volatile ("dsb sy" ::: "memory");
		}
	}

	char net_arg[16] = { 0 };
	int boot_net = EXYNOS_USB_NET_ECM;
	if ((PE_parse_boot_arg_str("nami.usb.net", net_arg, sizeof(net_arg)) ||
	    PE_parse_boot_arg_str("namiusbnet", net_arg, sizeof(net_arg))) &&
	    exynos_usb_parse_net_mode(net_arg, &boot_net)) {
		__atomic_store_n(&g_usb.net_want, boot_net, __ATOMIC_RELEASE);
		__atomic_store_n(&g_usb.net_active, boot_net, __ATOMIC_RELEASE);
	}

	if (!exynos_usb_alloc_dma()) {
		printf("NAMI EXYNOS-USB: DMA allocation failed; skipping\n");
		nami_iface_decline("nami_netlog_ops", "dma-alloc-failed");
		return;
	}

	uint32_t ncm_cap = (g_usb.txb_va != 0 && g_usb.ncm_rxb_va != 0)
	    ? EXYNOS_NCM_NTB_DEFAULT_SIZE : EXYNOS_DMA_FRAME_MAX;
	exynos_ncm_ctrl_init(&g_usb.ncm_ctrl, ncm_cap, exynos_usb_host_mac);
	if (g_usb.txb_va == 0) {
		g_usb.txbatch = 0;
	}

	exynos_usb_register_sysctls();
	exynos_usb_if_create();

	int rc = exynos_dwc3_hw_init_device(&g_dwc_io, &g_usb, g_usb.handoff, &g_usb.fdt,
	    g_usb.dma_pa + EXYNOS_DMA_EVT_OFF, EXYNOS_DMA_EVT_SIZE, g_usb.superspeed != 0);
	if (rc != 0) {
		printf("NAMI EXYNOS-USB: DWC3 device init failed (rc=%d, handoff=%s)\n",
		    rc, exynos_usb_handoff_str(g_usb.handoff));
		nami_iface_decline("nami_netlog_ops", "dwc3-init-failed");
		return;
	}
	exynos_dwc3_evt_ring_init(&g_usb.evt_ring, EXYNOS_DMA_EVT_SIZE);
	exynos_usb_ep0_start_setup();

	rc = exynos_dwc3_hw_run_stop(&g_dwc_io, &g_usb, true);
	printf("NAMI EXYNOS-USB: DWC3 id=0x%08x handoff=%s net=%s pa=0x%llx dma=0x%llx run=%s (DSTS 0x%08x)\n",
	    g_usb.gsnpsid, exynos_usb_handoff_str(g_usb.handoff),
	    exynos_usb_net_mode_str(g_usb.net_active),
	    (unsigned long long)g_usb.fdt.dwc3_pa, (unsigned long long)g_usb.dma_pa,
	    rc == 0 ? "ok" : "timeout", exynos_dwc_rd32(&g_usb, DWC3_DSTS));

	uint32_t intid = g_usb.fdt.has_irq ? g_usb.fdt.irq_intid : 0u;
	if (intid == 0u) {
		(void)nami_soc_irq(NAMI_IRQ_USB_DWC3, &intid);
	}
	if (intid >= 32u) {
		g_usb.irq_on = (nami_kpi_irq_attach(intid,
		    NAMI_IRQ_LEVEL_HIGH | NAMI_IRQ_WAKE_SOURCE | NAMI_IRQ_WAKE_USB,
		    exynos_usb_irq, NULL) == 0);
		printf("NAMI EXYNOS-USB: IRQ INTID %u %s\n",
		    intid, g_usb.irq_on ? "attached" : "unavailable (poll)");
	}

	(void)nami_log_register_netlog(&g_exynos_usb_netlog_ops);

	thread_t th = THREAD_NULL;
	if (kernel_thread_start(exynos_usb_event_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
	if (g_usb.ifp != NULL &&
	    kernel_thread_start(exynos_usb_netlog_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_COMMS, "exynos-usb", exynos_usb_startup);
