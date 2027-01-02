/*
 * SYS-79c: Pure-C Qualcomm MDSS / SDE DPU / DSI0 display hardware backend for
 * AppleCLCD / IOMobileFramebuffer (`core/nami_display.h` `nami_fb_hw_ops`).
 *
 * Owns all Qualcomm MDSS / DPU 5.x/6.x/7.x+ register programming:
 *   - MDSS MMIO window (`sweet_mdp_rd`/`sweet_mdp_wr`), DPU version probe, and
 *     `display.mdss` profile resolution (`nami_mdss_profile.h`, `SYS-60`, `SYS-77`)
 *   - DSI0 command-mode DMA packet transport (`dsi_rd`/`dsi_wr`, `dsiSend`)
 *   - INTF1 frame counter, autorefresh pause/resume, tear-check line clock scaling,
 *     and GIC SPI MDSS RD_PTR_IRQ hardware vsync interrupt (`DSP-08`, `GPU-25`)
 *   - Probed ABL warm-handoff pipe flipping (`SYS-67`), panel stride, and DMA0
 *     fallback preserving VIG1 for `AppleM2ScalerCSCDriver` (`DSP-07`)
 *   - Source Split 1..3-layer VIG0/DMA0..2 staging, DS0/DS1 destination scalers,
 *     DMA2 SmartDMA TIME_MX hardware corners, PP0/PP1 10->8-bit Bayer dither,
 *     VIG CSC_10BIT (NV12/P010 YUV & Apple 'w30r' XR10 EDR), UBWC fetch & layout
 *     (`nami_surface_mod_ops`), and DSPP0/DSPP1 3x3 PCC color management (`1116`)
 *   - Diagnostic `p mdp` commands (dump, smmu, mmu, wb proof, dither, test/scale/
 *     ssplit/dma/ca, restore)
 *
 * Compiled into QcomDisplayMDSS.kext (100% pure C, zero C++ / OSMetaClass).
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/arm64/nami_board.h>

#include "nami_display.h"
#include "nami_fdt.h"
#include "nami_gpu.h"
#include "nami_iface.h"
#include "nami_iommu.h"
#include "nami_kpi.h"
#include "nami_mdss_profile.h"
#include "nami_qcom_soc.h"
#include "nami_stall.h"
#include "nami_startup.h"
#include "nami_surface.h"

/* Intra-kext MDSS register accessors shared with nami_mdss_m2scaler.c */
uint32_t sweet_mdp_rd(uint32_t off);
void     sweet_mdp_wr(uint32_t off, uint32_t v);

/* Intra-kext VIG1/WB2 serialization defined in nami_mdss_m2scaler.c */
extern void sweet_m2scaler_hw_lock(void);
extern void sweet_m2scaler_hw_unlock(void);

/* Intra-kext sysctl backing variables shared with nami_fb_sysctl.c */
extern int sweet_ubwc_sspp;
extern int sweet_ubwc_mdss;
extern int sweet_ubwc_mdss2;
extern int sweet_ubwc_errclr;

uint32_t sweet_mdp_layers = 0x31u; /* DSP-01/02/05: bit 0=2L, 1=1L, 2=trace, 3=DMA0-2 1:1, 4=3L(DMA2), 5=VIG0 NV12/scaled */
uint32_t sweet_vsync_irq;
uint32_t sweet_scan_latch_irq = 1;
uint32_t sweet_vsync_irq_lead = 500; /* us before TE (nami.display.vsync_irq_lead) */
int      sweet_fb_vsync_irq(int mode);

void nami_mdss_fb_init(void);

#define SWEET_FB_LOGICAL_W      1125u
#define SWEET_FB_LOGICAL_H      2436u

static inline nami_iommu_domain_t *
mdp_iommu_dom(void)
{
	return nami_iommu_find(NAMI_IOMMU_DOMAIN_DISPLAY);
}

static inline uint64_t
sweet_fb_board_pa(nami_pa_id_t id)
{
	uint64_t pa = 0;
	return nami_soc_pa(id, &pa) ? pa : 0;
}

static inline uint64_t
fbgpu_front_address(void)
{
	const struct nami_gpu_scanout_ops *g = nami_gpu_scanout();
	return (g != NULL && g->front_address != NULL) ? g->front_address() : 0ULL;
}

static inline bool
fbgpu_is_scanout_address(uint64_t pa)
{
	const struct nami_gpu_scanout_ops *g = nami_gpu_scanout();
	return (g != NULL && g->is_scanout_address != NULL) ? g->is_scanout_address(pa) : false;
}

static inline void
fbgpu_show_front(bool blanked)
{
	const struct nami_gpu_scanout_ops *g = nami_gpu_scanout();
	if (g != NULL && g->show_front != NULL) {
		g->show_front(blanked);
	}
}

/* Bound base-kernel AppleCLCD shell upcalls */
static struct nami_fb_shell_cb mdss_shell_cb;
static void *mdss_shell_ctx;
static bool mdss_shell_bound;

static void
mdss_get_shell_geom(uint32_t *pw, uint32_t *ph, uint32_t *lw, uint32_t *lh, uint64_t *phys)
{
	uint32_t tpw = 0, tph = 0, tlw = SWEET_FB_LOGICAL_W, tlh = SWEET_FB_LOGICAL_H;
	uint64_t tphys = 0;
	if (mdss_shell_bound && mdss_shell_cb.get_geometry != NULL) {
		mdss_shell_cb.get_geometry(mdss_shell_ctx, &tpw, &tph, &tlw, &tlh, &tphys);
	}
	if (pw != NULL) {
		*pw = tpw;
	}
	if (ph != NULL) {
		*ph = tph;
	}
	if (lw != NULL) {
		*lw = tlw;
	}
	if (lh != NULL) {
		*lh = tlh;
	}
	if (phys != NULL) {
		*phys = tphys;
	}
}

/* --------------------------------------------------------------------------
 * Display MDSS profile resolution & DPU >= 7.0 parameterized offsets (SYS-60/77)
 * -------------------------------------------------------------------------- */

static const struct nami_mdss_profile *sweet_mdss_prof;
static bool sweet_mdss_prof_probed;

static const struct nami_mdss_profile *
sweet_mdss_profile(void)
{
	if (!__atomic_load_n(&sweet_mdss_prof_probed, __ATOMIC_ACQUIRE)) {
		static struct nami_mdss_profile adopted;
		struct nami_profile_info pinfo;
		memset(&pinfo, 0, sizeof(pinfo));
		const struct nami_mdss_profile *p = nami_mdss_profile_active(&pinfo);
		if (p != NULL && pinfo.data_size < sizeof(struct nami_mdss_profile)) {
			memset(&adopted, 0, sizeof(adopted));
			memcpy(&adopted, p, pinfo.data_size);
			p = &adopted;
		}
		__atomic_store_n(&sweet_mdss_prof, p, __ATOMIC_RELEASE);
		__atomic_store_n(&sweet_mdss_prof_probed, true, __ATOMIC_RELEASE);
		if (p != NULL) {
			printf("SWEET FB: display profile '%s' (soc '%s', DPU %u.%u, UBWC dec %u/enc %u hbb %u, "
			    "scaler %s, sid %#x/%#x, intf1 mdss+%#x, owner %s%s)\n",
			    p->name, p->soc, p->dpu_major, p->dpu_minor,
			    p->ubwc_dec_version, p->ubwc_enc_version, p->ubwc_hbb,
			    p->scaler_kind == NAMI_MDSS_SCALER_QSEED3LITE ? "qseed3lite" :
			    p->scaler_kind == NAMI_MDSS_SCALER_QSEED3 ? "qseed3" : "none",
			    p->mdp_smmu_sid, p->mdp_smmu_mask,
			    nami_mdss_intf_mdss_off(p, 1u), pinfo.owner,
			    p->silicon_verified ? "" : ", unverified");
		}
	}
	return __atomic_load_n(&sweet_mdss_prof, __ATOMIC_ACQUIRE);
}

static inline uint32_t
sweet_mdp_intf_off(uint32_t intf_idx)
{
	return nami_mdss_intf_mdss_off(sweet_mdss_profile(), intf_idx);
}

static inline uint32_t
sweet_mdp_intf_tear_intr_off(uint32_t intf_idx)
{
	return nami_mdss_intf_tear_intr_mdss_off(sweet_mdss_profile(), intf_idx);
}

static inline uint32_t
sweet_mdp_dsc_off(uint32_t dsc_idx)
{
	return nami_mdss_dsc_mdss_off(sweet_mdss_profile(), dsc_idx);
}

/* INTF1 (DSI0) & tear-check register offsets (parameterized via SYS-77) */
#define SWEET_INTF1                     (sweet_mdp_intf_off(1u))
#define INTF_FRAME_COUNT                0x0acu
#define INTF_TEAR_EN                    0x284u
#define INTF_TEAR_SYNC_VSYNC            0x288u
#define INTF_TEAR_SYNC_HEIGHT           0x28cu
#define INTF_TEAR_INIT_VAL              0x294u
#define INTF_TEAR_INT_COUNT             0x298u
#define INTF_TEAR_RD_PTR_IRQ            0x2a4u
#define INTF_TEAR_LINE_COUNT            0x2b0u
#define INTF_TEAR_AUTOREFRESH           0x2b4u

#define MDP_INTF1_TEAR_INTR_EN          (sweet_mdp_intf_tear_intr_off(1u) + 0x0u)
#define MDP_INTF1_TEAR_INTR_STATUS      (sweet_mdp_intf_tear_intr_off(1u) + 0x4u)
#define MDP_INTF1_TEAR_INTR_CLEAR       (sweet_mdp_intf_tear_intr_off(1u) + 0x8u)
#define MDP_TEAR_INTR_RD_PTR            (1u << 2)
#define MDSS_HW_INTR_STATUS             0x10u

/* DSI0 command-mode DMA registers */
#define DSI_CTRL                        0x004u
#define DSI_STATUS0                     0x008u
#define DSI_CMD_DMA_CTRL                0x03cu
#define DSI_DMA_CMD_OFFSET              0x048u
#define DSI_DMA_CMD_LENGTH              0x04cu
#define DSI_TRIG_CTRL                   0x084u
#define DSI_DMA_SW_TRIGGER              0x090u
#define DSI_INT_CTRL                    0x110u

/* MDP / SDE block offsets */
#define MDP_WINDOW                      0x200000u
#define MDP_CTL(n)                      (0x2000u + 0x200u * (n))
#define MDP_VIG(n)                      (0x5000u + 0x2000u * (n))
#define MDP_DMA(n)                      (0x25000u + 0x2000u * (n))
#define MDP_LM(n)                       (0x45000u + 0x1000u * (n))
#define MDP_DSPP(n)                     (0x55000u + 0x2000u * (n))
#define DSPP_PCC                        0x1700u
#define DSPP_GC                         0x17c0u
#define MDP_DSPP_TOP                    0x1300u
#define MDP_FLUSH_DSPP01                0x6000u
#define MDP_DS_TOP                      0x61000u
#define MDP_DS_TOP_OP_MODE              0x000u
#define MDP_DS_TOP_HW_VERSION           0x010u
#define MDP_DS(n)                       (0x61800u + 0x800u * (n))
#define MDP_PP(n)                       (0x71000u + 0x800u * (n))
#define MDP_PP_DITHER(n)                (MDP_PP(n) + 0x30e0u)
#define PP_DITHER_EN                    0x00u
#define PP_DITHER_BITDEPTH              0x04u
#define PP_DITHER_MATRIX0               0x08u
#define MDP_DSC(n)                      (sweet_mdp_dsc_off((uint32_t)(n)))
#define MDP_CTL_FLUSH                   0x018u
#define MDP_FLUSH_VIG0                  0x1u
#define MDP_FLUSH_VIG1                  0x2u
#define MDP_FLUSH_VIG01                 0x3u
#define MDP_FLUSH_DMA0                  (1u << 11)
#define MDP_FLUSH_DMA1                  (1u << 12)
#define MDP_FLUSH_DMA2                  (1u << 24)
#define MDP_FLUSH_DMA012                (MDP_FLUSH_DMA0 | MDP_FLUSH_DMA1 | MDP_FLUSH_DMA2)
#define MDP_FLUSH_LM01_CTL              0x200c0u
#define MDP_FLUSH_ALL                   0x200c3u
#define MDP_LM_OUT_SIZE                 0x004u
#define MDP_LM_BLEND0_OP                0x020u
#define MDP_LM_BLEND0_ALPHA             0x024u
#define MDP_LM_BLEND1_OP                0x038u
#define MDP_LM_BLEND1_ALPHA             0x03cu
#define MDP_LM_BLEND2_OP                0x050u
#define MDP_LM_BLEND2_ALPHA             0x054u
#define MDP_LM_BLEND3_OP                0x068u
#define MDP_LM_BLEND3_ALPHA             0x06cu
#define MDP_CTL_LAYER_EXT2(lm)          (0x070u + 4u * (lm))
#define MDP_BLEND_OPAQUE                0x00000400u
#define MDP_BLEND_PREMUL_OVER           0x00000600u
#define MDP_CTL_STAGE_VIG0              0x01000002u
#define MDP_CTL_STAGE_VIG01             0x0100001au
#define MDP_CTL_STAGE_DMA0              0x01080000u

#define SSPP_SRC_SIZE                   0x000u
#define SSPP_SRC_IMG                    0x004u
#define SSPP_SRC_XY                     0x008u
#define SSPP_OUT_SIZE                   0x00cu
#define SSPP_OUT_XY                     0x010u
#define SSPP_SRC0                       0x014u
#define SSPP_SRC1                       0x018u
#define SSPP_SRC2                       0x01cu
#define SSPP_SRC3                       0x020u
#define SSPP_YSTRIDE0                   0x024u
#define SSPP_YSTRIDE1                   0x028u
#define SSPP_FORMAT                     0x030u
#define SSPP_UNPACK                     0x034u
#define SSPP_OP_MODE                    0x038u
#define SSPP_UBWC_STATIC                0x044u
#define SSPP_FETCH_CONFIG               0x048u
#define SSPP_DANGER_LUT                 0x060u
#define SSPP_SAFE_LUT                   0x064u
#define SSPP_CREQ_LUT_0                 0x074u
#define SSPP_CREQ_LUT_1                 0x078u
#define SSPP_QOS_2                      0x0f4u
#define SSPP_PE(c, r)                   (0x100u + 0x10u * (c) + 4u * (r))
#define SSPP_UBWC_ERROR                 0x138u
#define SSPP_OUT_SIZE_REC1              0x160u
#define SSPP_OUT_XY_REC1                0x164u
#define SSPP_SRC_XY_REC1                0x168u
#define SSPP_SRC_SIZE_REC1              0x16cu
#define SSPP_MULTIRECT_OPMODE           0x170u
#define SSPP_FORMAT_REC1                0x174u
#define SSPP_UNPACK_REC1                0x178u
#define SSPP_OP_MODE_REC1               0x17cu

#define MDSS_UBWC_DEC_VERSION           0x058u
#define MDSS_UBWC_STATIC                0x144u
#define MDSS_UBWC_CTRL_2                0x150u
#define MDSS_UBWC_PRED_MODE             0x154u

#define QSEED                           0xa00u
#define QS_VERSION                      (QSEED + 0x00u)
#define QS_OP_MODE                      (QSEED + 0x04u)
#define QS_STEP_Y_H                     (QSEED + 0x10u)
#define QS_STEP_Y_V                     (QSEED + 0x14u)
#define QS_STEP_UV_H                    (QSEED + 0x18u)
#define QS_STEP_UV_V                    (QSEED + 0x1cu)
#define QS_PRELOAD                      (QSEED + 0x20u)
#define QS_SRC_SIZE                     (QSEED + 0x40u)
#define QS_SRC_SIZE_UV                  (QSEED + 0x44u)
#define QS_DST_SIZE                     (QSEED + 0x48u)
#define QS_INIT_Y_H                     (QSEED + 0x90u)
#define QS_INIT_Y_V                     (QSEED + 0x94u)
#define QS_INIT_UV_H                    (QSEED + 0x98u)
#define QS_INIT_UV_V                    (QSEED + 0x9cu)
#define DS_QS(r)                        ((r) - QSEED)
#define VIG_CSC_10_BASE                 0x1a00u

#define SSPP_FMT_NV12                   0x0192923fu
#define SSPP_FMT_P010                   0x0194d23fu
#define SSPP_FMT_XRGB2101010            0x000276ffu
#define SSPP_UNPACK_NV12                0x00000201u
#define SSPP_UNPACK_P010                0x00000201u
#define SSPP_UNPACK_W30R                0x03020001u

#define SWEET_SPLASH_LEN                0x2300000ULL
#define SWEET_MDP_SURF_STRIDE           4608u

/* WB2 / CDM0 diagnostic proof offsets */
#define MDP_INTR_EN                     0x01010u
#define MDP_INTR_STATUS                 0x01014u
#define MDP_INTR_CLEAR                  0x01018u
#define MDP_INTR_WB2_DONE               (1u << 4)
#define MDP_WB2                         0x66000u
#define MDP_CDM0                        0x7a200u
#define WB_DST_FORMAT                   0x000u
#define WB_DST_OP_MODE                  0x004u
#define WB_DST_PACK_PATTERN             0x008u
#define WB_DST0_ADDR                    0x00cu
#define WB_DST1_ADDR                    0x010u
#define WB_DST2_ADDR                    0x014u
#define WB_DST3_ADDR                    0x018u
#define WB_DST_YSTRIDE0                 0x01cu
#define WB_DST_YSTRIDE1                 0x020u
#define WB_DST_WRITE_CONFIG             0x048u
#define WB_OUT_SIZE                     0x074u
#define WB_ALPHA_X_VALUE                0x078u
#define WB_MUX                          0x150u
#define WB_CLK_CTRL                     0x178u
#define WB_DST_ADDR_SW_STATUS           0x2b0u
#define WB_OUT_IMAGE_SIZE               0x2c0u
#define WB_OUT_XY                       0x2c4u
#define CTL_TOP                         0x014u
#define CTL_START                       0x01cu
#define CTL_WB_ACTIVE                   0x0ecu
#define CTL_CDM_ACTIVE                  0x0f8u
#define CTL_WB_FLUSH                    0x108u
#define CTL_CDM_FLUSH                   0x114u
#define CDM_CSC_10_OPMODE               0x000u
#define CDM_CDWN2_OP_MODE               0x100u
#define CDM_CDWN2_CLAMP_OUT             0x104u
#define CDM_CDWN2_OUT_SIZE              0x130u
#define CDM_HDMI_PACK_OP_MODE           0x200u
#define CDM_MUX                         0x224u

enum {
	MDP_PIPE_VIG0  = 0,
	MDP_PIPE_VIG1  = 1,
	MDP_PIPE_DMA0  = 2,
	MDP_PIPE_DMA1  = 3,
	MDP_PIPE_DMA2  = 4,
	MDP_PIPE_COUNT = 5,
};

static inline uint32_t
sweet_mdp_pipe_base(uint32_t p)
{
	return p < 2u ? MDP_VIG(p) : MDP_DMA(p - 2u);
}

static inline uint32_t
sweet_mdp_pipe_flush(uint32_t p)
{
	static const uint32_t fl[MDP_PIPE_COUNT] = {
		MDP_FLUSH_VIG0, MDP_FLUSH_VIG1, MDP_FLUSH_DMA0, MDP_FLUSH_DMA1, MDP_FLUSH_DMA2,
	};
	return p < MDP_PIPE_COUNT ? fl[p] : 0u;
}

static inline uint32_t
sweet_mdp_ctl_stage_bits(uint32_t p, uint32_t stage)
{
	static const uint8_t sh[4] = { 0, 3, 18, 21 };
	return p < 4u ? (stage << sh[p]) : 0u;
}

static inline uint32_t
sweet_mdp_ctl_ext2_bits(uint32_t p, uint32_t stage)
{
	return p == MDP_PIPE_DMA2 ? (stage & 0xfu) : 0u;
}

static inline uint32_t
sweet_mdp_ctl_ext2_rec1_bits(uint32_t p, uint32_t stage)
{
	return p == MDP_PIPE_DMA2 ? ((stage & 0xfu) << 16) : 0u;
}

/* --------------------------------------------------------------------------
 * MDSS MMIO window accessors (shared with nami_mdss_m2scaler.c)
 * -------------------------------------------------------------------------- */

static volatile uint8_t *sweet_mdp_window_va;
static uint64_t sweet_mdp_window_pa;

static volatile uint32_t *
sweet_mdp_reg(uint32_t off)
{
	volatile uint8_t *va = __atomic_load_n(&sweet_mdp_window_va, __ATOMIC_ACQUIRE);
	if (va == NULL) {
		uint64_t pa = 0;
		if (!nami_soc_pa(NAMI_PA_MDSS, &pa) || pa == 0) {
			return NULL;
		}
		va = (volatile uint8_t *)nami_kpi_io_map(pa, MDP_WINDOW,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		if (va == NULL) {
			return NULL;
		}
		sweet_mdp_window_pa = pa;
		__atomic_store_n(&sweet_mdp_window_va, va, __ATOMIC_RELEASE);
	}
	return (volatile uint32_t *)(uintptr_t)(va + off);
}

uint32_t
sweet_mdp_rd(uint32_t off)
{
	if (off >= MDP_WINDOW || (off & 3u) || sweet_mdss_profile() == NULL) {
		return 0;
	}
	volatile uint32_t *r = sweet_mdp_reg(off);
	if (r == NULL) {
		return 0;
	}
	nami_mmio_enter("mdp_rd", sweet_mdp_window_pa + off);
	uint32_t v = *r;
	__asm__ volatile ("dmb oshld" ::: "memory");
	nami_mmio_exit();
	return v;
}

void
sweet_mdp_wr(uint32_t off, uint32_t v)
{
	if (off >= MDP_WINDOW || (off & 3u) || sweet_mdss_profile() == NULL) {
		return;
	}
	volatile uint32_t *r = sweet_mdp_reg(off);
	if (r == NULL) {
		return;
	}
	nami_mmio_enter("mdp_wr", sweet_mdp_window_pa + off);
	__asm__ volatile ("dmb oshst" ::: "memory");
	*r = v;
	__asm__ volatile ("dsb osh" ::: "memory");
	nami_mmio_exit();
}

/* --------------------------------------------------------------------------
 * DSI0 command-mode DMA transport
 * -------------------------------------------------------------------------- */

static volatile uint8_t *mdss_dsi_va;
static volatile uint32_t *mdss_bl_pkt_va;
static nami_kpi_mtx_t mdss_dsi_lock;

static nami_kpi_mtx_t
mdss_dsi_lock_get(void)
{
	nami_kpi_mtx_t l = __atomic_load_n(&mdss_dsi_lock, __ATOMIC_ACQUIRE);
	if (l == NULL) {
		nami_kpi_mtx_t nl = nami_kpi_mtx_alloc("nami_mdss_dsi");
		if (nl != NULL && !__atomic_compare_exchange_n(&mdss_dsi_lock, &l, nl, false,
		    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			nami_kpi_mtx_free(nl);
		} else {
			l = nl;
		}
	}
	return l;
}

static inline uint32_t
dsi_rd(volatile uint8_t *b, uint32_t o)
{
	nami_mmio_enter("dsi_rd", sweet_fb_board_pa(NAMI_PA_DSI0) + o);
	uint32_t v = *(volatile uint32_t *)(uintptr_t)(b + o);
	nami_mmio_exit();
	return v;
}

static inline void
dsi_wr(volatile uint8_t *b, uint32_t o, uint32_t v)
{
	nami_mmio_enter("dsi_wr", sweet_fb_board_pa(NAMI_PA_DSI0) + o);
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint32_t *)(uintptr_t)(b + o) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
	nami_mmio_exit();
}

static bool
mdss_dsi_init(__unused void *ctx, uint32_t *ctrl_out, uint32_t *status_out, uint32_t *trig_out)
{
	if (sweet_mdss_profile() == NULL) {
		return false;
	}
	uint64_t dsi0_pa = 0, bl_pkt_pa = 0;
	if (!nami_soc_pa(NAMI_PA_DSI0, &dsi0_pa) || !nami_soc_pa(NAMI_PA_DSI_PKT_MEM, &bl_pkt_pa)) {
		printf("SWEET BL: missing dsi0/dsi_pkt_mem board address, skipping\n");
		return false;
	}
	if (mdss_dsi_va == NULL) {
		mdss_dsi_va = (volatile uint8_t *)nami_kpi_io_map(dsi0_pa, 0x1000,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	}
	if (mdss_bl_pkt_va == NULL) {
		mdss_bl_pkt_va = (volatile uint32_t *)nami_kpi_io_map(bl_pkt_pa, 0x1000,
		    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	}
	(void)mdss_dsi_lock_get();
	if (mdss_dsi_va == NULL || mdss_bl_pkt_va == NULL) {
		return false;
	}
	if (ctrl_out != NULL) {
		*ctrl_out = dsi_rd(mdss_dsi_va, DSI_CTRL);
	}
	if (status_out != NULL) {
		*status_out = dsi_rd(mdss_dsi_va, DSI_STATUS0);
	}
	if (trig_out != NULL) {
		*trig_out = dsi_rd(mdss_dsi_va, DSI_TRIG_CTRL);
	}
	return true;
}

static bool
mdss_dsi_send(__unused void *ctx, const uint8_t *pkt, uint32_t size)
{
	if (mdss_dsi_va == NULL || mdss_bl_pkt_va == NULL || size < 4u || size > 32u || (size & 3u)) {
		return false;
	}
	nami_kpi_mtx_t l = mdss_dsi_lock_get();
	if (l != NULL) {
		nami_kpi_mtx_lock(l);
	}
	for (uint32_t i = 0; i < size / 4u; i++) {
		uint32_t w;
		memcpy(&w, pkt + 4u * i, 4u);
		mdss_bl_pkt_va[i] = w;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t ctrl = dsi_rd(mdss_dsi_va, DSI_CTRL);
	uint32_t trig = dsi_rd(mdss_dsi_va, DSI_TRIG_CTRL);
	uint32_t dma = dsi_rd(mdss_dsi_va, DSI_CMD_DMA_CTRL);
	if ((trig & 7u) != 4u) {
		dsi_wr(mdss_dsi_va, DSI_TRIG_CTRL, (trig & ~7u) | 4u);
	}
	dsi_wr(mdss_dsi_va, DSI_CTRL, ctrl | 4u | 1u);
	dsi_wr(mdss_dsi_va, DSI_INT_CTRL, dsi_rd(mdss_dsi_va, DSI_INT_CTRL) | 1u);
	uint64_t bl_pkt_pa = sweet_fb_board_pa(NAMI_PA_DSI_PKT_MEM);
	if (bl_pkt_pa == 0) {
		if (l != NULL) {
			nami_kpi_mtx_unlock(l);
		}
		return false;
	}
	dsi_wr(mdss_dsi_va, DSI_DMA_CMD_OFFSET, (uint32_t)bl_pkt_pa);
	dsi_wr(mdss_dsi_va, DSI_DMA_CMD_LENGTH, size);
	dsi_wr(mdss_dsi_va, DSI_CMD_DMA_CTRL, dma & ~(1u << 26));
	for (int i = 0; i < 200 && (dsi_rd(mdss_dsi_va, DSI_STATUS0) & 4u); i++) {
		nami_kpi_delay_us(100u);
	}
	dsi_wr(mdss_dsi_va, DSI_DMA_SW_TRIGGER, 1u);
	bool done = false;
	for (int i = 0; i < 50 && !done; i++) {
		done = (dsi_rd(mdss_dsi_va, DSI_INT_CTRL) & 1u) != 0;
		if (!done) {
			nami_kpi_delay_us(1000u);
		}
	}
	dsi_wr(mdss_dsi_va, DSI_INT_CTRL, dsi_rd(mdss_dsi_va, DSI_INT_CTRL) | 1u);
	dsi_wr(mdss_dsi_va, DSI_CMD_DMA_CTRL, dma);
	dsi_wr(mdss_dsi_va, DSI_CTRL, ctrl);
	if ((trig & 7u) != 4u) {
		dsi_wr(mdss_dsi_va, DSI_TRIG_CTRL, trig);
	}
	if (l != NULL) {
		nami_kpi_mtx_unlock(l);
	}
	return done;
}

static void
mdss_dsi_status(__unused void *ctx, uint32_t *ctrl_out, uint32_t *status_out)
{
	if (mdss_dsi_va == NULL) {
		return;
	}
	if (ctrl_out != NULL) {
		*ctrl_out = dsi_rd(mdss_dsi_va, DSI_CTRL);
	}
	if (status_out != NULL) {
		*status_out = dsi_rd(mdss_dsi_va, DSI_STATUS0);
	}
}

static bool
mdss_dsi_busy(__unused void *ctx)
{
	return mdss_dsi_va != NULL && (dsi_rd(mdss_dsi_va, DSI_STATUS0) & 4u) != 0;
}

/* --------------------------------------------------------------------------
 * Warm-handoff page-flip state (shared with GPU driver via nami_display_gpu_ops)
 * -------------------------------------------------------------------------- */

static nami_kpi_mtx_t sweet_flip_lock;
static bool sweet_flip_held;
static bool sweet_flip_on_dma;
static uint64_t sweet_flip_abs;
static struct nami_mdss_warm_pipes sweet_flip_warm;
static bool sweet_flip_warm_probed;

static nami_kpi_mtx_t
sweet_flip_lock_get(void)
{
	nami_kpi_mtx_t lock = __atomic_load_n(&sweet_flip_lock, __ATOMIC_ACQUIRE);
	if (lock == NULL) {
		nami_kpi_mtx_t nl = nami_kpi_mtx_alloc("nami_mdss_flip");
		if (nl != NULL && !__atomic_compare_exchange_n(&sweet_flip_lock, &lock, nl, false,
		    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			nami_kpi_mtx_free(nl);
		} else {
			lock = nl;
		}
	}
	return lock;
}

static void
sweet_flip_take(void)
{
	nami_kpi_mtx_t lock = sweet_flip_lock_get();
	if (lock != NULL) {
		nami_kpi_mtx_lock(lock);
	}
}

static void
sweet_flip_give(void)
{
	nami_kpi_mtx_t lock = __atomic_load_n(&sweet_flip_lock, __ATOMIC_ACQUIRE);
	if (lock != NULL) {
		nami_kpi_mtx_unlock(lock);
	}
}

static void
sweet_fb_mdp_hold(int on)
{
	sweet_flip_take();
	sweet_flip_held = on != 0;
	sweet_flip_give();
}

static void
sweet_fb_panel_dma(int on)
{
	sweet_flip_take();
	sweet_flip_on_dma = on != 0;
	sweet_flip_abs = 0;
	sweet_flip_give();
}

static void
sweet_fb_probe_warm_pipes_locked(void)
{
	if (sweet_flip_warm_probed) {
		return;
	}
	const struct nami_mdss_profile *prof = sweet_mdss_profile();
	uint32_t max_vigs = prof != NULL ? prof->num_vigs : 2u;
	uint32_t max_dmas = prof != NULL ? prof->num_dmas : 2u;
	uint32_t ctl_l0 = sweet_mdp_rd(MDP_CTL(0) + 0x00u);
	uint32_t ctl_l1 = sweet_mdp_rd(MDP_CTL(0) + 0x04u);
	uint32_t src0[4] = { 0, 0, 0, 0 };
	uint32_t out_sz[4] = { 0, 0, 0, 0 };
	for (uint32_t p = 0; p < 4u; p++) {
		if ((p < 2u && p >= max_vigs) || (p >= 2u && (p - 2u) >= max_dmas)) {
			continue;
		}
		uint32_t base = sweet_mdp_pipe_base(p);
		src0[p] = sweet_mdp_rd(base + SSPP_SRC0);
		out_sz[p] = sweet_mdp_rd(base + SSPP_OUT_SIZE);
	}
	nami_mdss_probe_warm_pipes(ctl_l0, ctl_l1, src0, out_sz, max_vigs, max_dmas, &sweet_flip_warm);
	sweet_flip_warm_probed = true;
}

static void
sweet_fb_panel_stride(uint32_t stride)
{
	if (sweet_mdss_profile() == NULL) {
		return;
	}
	sweet_flip_take();
	bool on_dma = sweet_flip_on_dma;
	uint32_t n_pipes = 0;
	if (on_dma) {
		sweet_mdp_wr(MDP_DMA(0) + SSPP_YSTRIDE0, stride);
		sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, MDP_FLUSH_DMA0);
	} else {
		sweet_fb_probe_warm_pipes_locked();
		n_pipes = sweet_flip_warm.count;
		for (uint32_t i = 0; i < n_pipes; i++) {
			sweet_mdp_wr(sweet_mdp_pipe_base(sweet_flip_warm.pipes[i]) + SSPP_YSTRIDE0, stride);
		}
		sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, sweet_flip_warm.flush_mask);
	}
	sweet_flip_give();
	printf("SWEET FB: panel stride %u%s\n", stride, on_dma ? " (dma0)" : (n_pipes == 1u ? " (1-pipe)" : ""));
}

static void
mdss_panel_stride(__unused void *ctx, uint32_t stride)
{
	sweet_fb_panel_stride(stride);
}

static void
mdss_panel_reset_front(__unused void *ctx)
{
	fbgpu_show_front(true);
	sweet_flip_take();
	sweet_flip_abs = 0;
	sweet_flip_give();
}

static bool
sweet_fb_flip(uint64_t from, uint64_t to)
{
	sweet_flip_take();
	if (sweet_flip_held) {
		sweet_flip_give();
		return false;
	}
	if (sweet_flip_on_dma) {
		sweet_mdp_wr(MDP_DMA(0) + SSPP_SRC0, (uint32_t)to);
		sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, MDP_FLUSH_DMA0);
	} else {
		sweet_fb_probe_warm_pipes_locked();
		for (uint32_t i = 0; i < sweet_flip_warm.count; i++) {
			uint32_t base = sweet_mdp_pipe_base(sweet_flip_warm.pipes[i]);
			uint32_t a = sweet_mdp_rd(base + SSPP_SRC0);
			sweet_mdp_wr(base + SSPP_SRC0, (uint32_t)(a - (uint32_t)from + (uint32_t)to));
		}
		sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, sweet_flip_warm.flush_mask);
	}
	sweet_flip_abs = mach_absolute_time();
	sweet_flip_give();
	return true;
}

static bool
mdss_flip(__unused void *ctx, uint64_t from_pa, uint64_t to_pa)
{
	return sweet_fb_flip(from_pa, to_pa);
}

static int
sweet_fb_flip_state(void)
{
	int st = NAMI_DISPLAY_FLIP_LATCHED;
	sweet_flip_take();
	uint32_t fbit = sweet_flip_on_dma ? MDP_FLUSH_DMA0 :
	    (sweet_flip_warm_probed && sweet_flip_warm.flush_mask != 0u ? sweet_flip_warm.flush_mask : MDP_FLUSH_VIG01);
	if (sweet_flip_abs != 0 && (sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) & fbit)) {
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - sweet_flip_abs, &ns);
		if (ns <= 34000000ULL) {
			st = NAMI_DISPLAY_FLIP_PENDING;
		} else {
			sweet_flip_abs = 0;
			st = NAMI_DISPLAY_FLIP_LATE;
		}
	}
	sweet_flip_give();
	return st;
}

static int
mdss_flip_state(__unused void *ctx)
{
	return sweet_fb_flip_state();
}

static bool
mdss_has_flip(__unused void *ctx)
{
	return sweet_mdss_profile() != NULL && sweet_flip_lock_get() != NULL && sweet_mdp_reg(0) != NULL;
}

/* --------------------------------------------------------------------------
 * Hardware vsync IRQ (GIC SPI 83 / INTF1 tear-check RD_PTR_IRQ, DSP-08)
 * -------------------------------------------------------------------------- */

static uint32_t sweet_mdss_intid;
static bool sweet_virq_attached, sweet_virq_any;
static volatile uint64_t sweet_virq_last;
static volatile uint32_t sweet_virq_last_fc;
static uint32_t sweet_virq_seq;
static volatile uint64_t sweet_virq_n, sweet_virq_empty, sweet_virq_stuck;
static volatile uint32_t sweet_virq_empty_run;
static volatile uint64_t sweet_virq_iv_sum, sweet_virq_iv_min = ~0ULL, sweet_virq_iv_max, sweet_virq_iv_n;
static uint64_t sweet_virq_base_n, sweet_virq_win_n;
static uint32_t sweet_virq_base_fc, sweet_virq_win_fc, sweet_virq_reen;
static uint64_t sweet_virq_tk_sum, sweet_virq_tk_max, sweet_virq_tk_n, sweet_virq_tk_far;
static uint32_t sweet_virq_thresh;
static volatile uint32_t sweet_virq_posted, sweet_virq_taken;
static bool sweet_virq_thread_on, sweet_virq_masked;
static uint32_t sweet_virq_masks;
static uint64_t sweet_virq_iv_cap;
static uint64_t sweet_virq_last_tick, sweet_virq_irq_ticks, sweet_virq_fb_ticks, sweet_virq_skip;
static uint32_t sweet_virq_te_reset;
static bool sweet_virq_te_hold;

static bool
sweet_virq_snapshot(uint64_t *last_out, uint32_t *fc_out)
{
	for (unsigned int tries = 0; tries < 8; tries++) {
		uint32_t s1 = __atomic_load_n(&sweet_virq_seq, __ATOMIC_ACQUIRE);
		if (s1 & 1u) {
			continue;
		}
		uint64_t t = sweet_virq_last;
		uint32_t fc = sweet_virq_last_fc;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&sweet_virq_seq, __ATOMIC_RELAXED) == s1) {
			*last_out = t;
			*fc_out = fc;
			return t != 0;
		}
	}
	return false;
}

static bool sweet_virq_half_te;
static uint32_t sweet_virq_div;

static void
sweet_virq_handler(__unused void *arg)
{
	uint64_t now = mach_absolute_time();
	uint32_t st = sweet_mdp_rd(MDP_INTF1_TEAR_INTR_STATUS) & sweet_mdp_rd(MDP_INTF1_TEAR_INTR_EN);
	if (st == 0) {
		sweet_virq_empty++;
		if (++sweet_virq_empty_run > 1000) {
			sweet_mdp_wr(MDP_INTF1_TEAR_INTR_EN, 0);
			nami_kpi_irq_set_mask(sweet_mdss_intid, true);
			sweet_vsync_irq = 0;
		}
		return;
	}
	sweet_virq_empty_run = 0;
	sweet_mdp_wr(MDP_INTF1_TEAR_INTR_CLEAR, st);
	if (sweet_mdp_rd(MDSS_HW_INTR_STATUS) & 1u) {
		sweet_virq_stuck++;
	}
	uint64_t last = sweet_virq_last;
	if (__improbable(sweet_virq_iv_cap == 0)) {
		nanoseconds_to_absolutetime(20 * NSEC_PER_MSEC, &sweet_virq_iv_cap);
	}
	if (last != 0 && now > last && now - last < sweet_virq_iv_cap) {
		uint64_t iv = now - last;
		sweet_virq_iv_sum += iv;
		sweet_virq_iv_n++;
		if (iv < sweet_virq_iv_min) {
			sweet_virq_iv_min = iv;
		}
		if (iv > sweet_virq_iv_max) {
			sweet_virq_iv_max = iv;
		}
	}
	uint32_t fc_now = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
	uint32_t seq = __atomic_load_n(&sweet_virq_seq, __ATOMIC_RELAXED);
	__atomic_store_n(&sweet_virq_seq, seq + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	sweet_virq_last_fc = fc_now;
	sweet_virq_last = now;
	__atomic_store_n(&sweet_virq_seq, seq + 2u, __ATOMIC_RELEASE);
	sweet_virq_n++;
	if (sweet_vsync_irq == 1) {
		if (!sweet_virq_half_te || ((++sweet_virq_div & 1u) == 0)) {
			sweet_virq_posted++;
			thread_wakeup((event_t)&sweet_virq_posted);
		}
	}
}

static uint32_t
sweet_virq_thresh_for(uint64_t per_abs)
{
	uint32_t init = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INIT_VAL) & 0xffffu;
	uint32_t vc = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC) & 0x7ffffu;
	uint64_t per = 0;
	uint64_t tper = (mdss_shell_bound && mdss_shell_cb.vsync_period_abs != NULL) ?
	    mdss_shell_cb.vsync_period_abs(mdss_shell_ctx) : 0;
	if (per_abs == 0) {
		per_abs = tper;
	} else if (tper != 0 && (per_abs > tper + tper / 50 || per_abs + tper / 50 < tper)) {
		/* Allow 2:1 TE panel (e.g. 120 Hz TE 8.33 ms on 60 Hz UI 16.67 ms) so RD_PTR_IRQ never exceeds panel TE */
		uint64_t half_tper = tper / 2;
		if (per_abs <= half_tper + half_tper / 20 && per_abs + half_tper / 20 >= half_tper) {
			sweet_virq_half_te = true;
		} else {
			sweet_virq_half_te = false;
			per_abs = tper;
		}
	}
	absolutetime_to_nanoseconds(per_abs, &per);
	if (vc == 0 || per < 4000000 || per > 40000000) {
		return init + 1u;
	}
	uint64_t lines = per * 192 / ((uint64_t)vc * 10000);
	uint64_t lead = (uint64_t)sweet_vsync_irq_lead * 192 / ((uint64_t)vc * 10);
	if (lead < 16) {
		lead = 16;
	}
	if (lead + 1 >= lines) {
		return init + 1u;
	}
	return init + (uint32_t)(lines - lead);
}

static void
sweet_virq_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		assert_wait((event_t)&sweet_virq_posted, THREAD_UNINT);
		if (sweet_virq_posted == sweet_virq_taken) {
			thread_block(THREAD_CONTINUE_NULL);
		} else {
			nami_kpi_clear_wait(current_thread(), THREAD_AWAKENED);
		}
		sweet_virq_taken = sweet_virq_posted;
		if (sweet_vsync_irq == 1 && mdss_shell_bound && mdss_shell_cb.vsync_irq_fire != NULL) {
			mdss_shell_cb.vsync_irq_fire(mdss_shell_ctx);
		}
	}
}

int
sweet_fb_vsync_irq(int mode)
{
	if (mode < 0 || mode > 2) {
		return EINVAL;
	}
	if (!mdss_shell_bound || sweet_mdss_profile() == NULL) {
		return ENODEV;
	}
	if (mode != 0 && !sweet_virq_attached) {
		if (sweet_mdss_intid == 0 && !nami_soc_irq(NAMI_IRQ_MDSS, &sweet_mdss_intid)) {
			printf("SWEET VIRQ: missing mdss board IRQ, staying on poll\n");
			return ENODEV;
		}
		sweet_mdp_wr(MDP_INTF1_TEAR_INTR_EN, 0);
		sweet_mdp_wr(MDP_INTF1_TEAR_INTR_CLEAR, 0xf);
		sweet_virq_attached = (nami_kpi_irq_attach(sweet_mdss_intid, NAMI_IRQ_LEVEL_HIGH,
		    sweet_virq_handler, NULL) == 0);
		if (!sweet_virq_attached) {
			printf("SWEET VIRQ: INTID %u not attached\n", sweet_mdss_intid);
			return EIO;
		}
		sweet_virq_any = (nami_kpi_irq_set_affinity(sweet_mdss_intid, NAMI_IRQ_AFFINITY_ANY) == 0);
	}
	if (mode == 1 && !sweet_virq_thread_on) {
		thread_t th = THREAD_NULL;
		if (nami_kpi_kernel_thread_start_priority(sweet_virq_thread, NULL, 93, &th) != KERN_SUCCESS) {
			printf("SWEET VIRQ: no thread\n");
			return ENOMEM;
		}
		thread_set_thread_name(th, "sweet_vsync_irq");
		thread_deallocate(th);
		sweet_virq_thread_on = true;
	}
	uint32_t init = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INIT_VAL) & 0xffffu;
	if (mode == 1) {
		sweet_virq_thresh = sweet_virq_thresh_for(0);
		sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_RD_PTR_IRQ, sweet_virq_thresh);
	} else if (sweet_virq_thresh != 0) {
		sweet_virq_thresh = 0;
		sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_RD_PTR_IRQ, init + 1u);
	}
	sweet_virq_irq_ticks = sweet_virq_fb_ticks = sweet_virq_skip = 0;
	sweet_virq_te_reset = 0;
	sweet_virq_te_hold = false;
	sweet_virq_masked = false;
	sweet_virq_masks = 0;
	if (mode != 0) {
		sweet_virq_empty_run = 0;
		sweet_virq_last = 0;
		sweet_virq_iv_sum = sweet_virq_iv_max = sweet_virq_iv_n = 0;
		sweet_virq_iv_min = ~0ULL;
		sweet_virq_tk_sum = sweet_virq_tk_max = sweet_virq_tk_n = sweet_virq_tk_far = 0;
		sweet_virq_base_n = sweet_virq_win_n = sweet_virq_n;
		sweet_virq_base_fc = sweet_virq_win_fc = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
		sweet_vsync_irq = (uint32_t)mode;
		sweet_mdp_wr(MDP_INTF1_TEAR_INTR_CLEAR, 0xf);
		sweet_mdp_wr(MDP_INTF1_TEAR_INTR_EN, MDP_TEAR_INTR_RD_PTR);
		nami_kpi_irq_set_mask(sweet_mdss_intid, false);
	} else {
		sweet_vsync_irq = 0;
		if (sweet_virq_attached) {
			nami_kpi_irq_set_mask(sweet_mdss_intid, true);
		}
		sweet_mdp_wr(MDP_INTF1_TEAR_INTR_EN, 0);
		sweet_mdp_wr(MDP_INTF1_TEAR_INTR_CLEAR, 0xf);
	}
	printf("SWEET VIRQ: mode %d (DSP-08: 0 off, 1 IRQ tick, 2 count only), INTID %u %s, irqs %llu so far, INTF1 frame "
	    "count %u, rd_ptr irq line %u (lead %u us)\n", mode, sweet_mdss_intid,
	    sweet_virq_attached ? (sweet_virq_any ? "attached (1-of-N)" : "attached") : "not attached",
	    sweet_virq_n, sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT), sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_RD_PTR_IRQ),
	    sweet_vsync_irq_lead);
	return 0;
}

static int
mdss_vsync_irq_set_mode(__unused void *ctx, int mode)
{
	return sweet_fb_vsync_irq(mode);
}

static void
mdss_vsync_irq_mask(__unused void *ctx, bool mask, bool clear_stale)
{
	if (!sweet_virq_attached) {
		return;
	}
	if (mask) {
		nami_kpi_irq_set_mask(sweet_mdss_intid, true);
		sweet_virq_masked = true;
		sweet_virq_masks++;
	} else {
		sweet_virq_masked = false;
		if (clear_stale) {
			sweet_mdp_wr(MDP_INTF1_TEAR_INTR_CLEAR, 0xf);
			sweet_virq_last = 0;
		}
		nami_kpi_irq_set_mask(sweet_mdss_intid, false);
	}
}

static bool
mdss_vsync_irq_get_state(__unused void *ctx, struct nami_fb_vsync_irq_state *out)
{
	if (out == NULL) {
		return false;
	}
	uint64_t t = 0;
	uint32_t fc = 0;
	bool valid = sweet_virq_snapshot(&t, &fc);
	out->last_abs = t;
	out->last_fc = fc;
	out->count = sweet_virq_n;
	out->mode = sweet_vsync_irq;
	out->thresh = sweet_virq_thresh;
	out->masked = sweet_virq_masked;
	out->latch_irq_en = sweet_scan_latch_irq != 0;
	if (sweet_mdss_profile() != NULL) {
		out->tear_init = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INIT_VAL) & 0xffffu;
		out->tear_vsync = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC) & 0x7ffffu;
	}
	return valid;
}

static void
mdss_vsync_irq_note_tick(__unused void *ctx, uint64_t now, uint64_t period, bool panel_on, bool in_irq)
{
	uint64_t last = sweet_virq_last;
	if (in_irq && sweet_virq_last_tick != 0 && period != 0 && now - sweet_virq_last_tick < period / 2) {
		sweet_virq_skip++;
		return;
	}
	sweet_virq_last_tick = now;
	if (sweet_vsync_irq == 1) {
		if (in_irq) {
			sweet_virq_irq_ticks++;
		} else {
			sweet_virq_fb_ticks++;
			if (sweet_virq_masked && panel_on) {
				sweet_virq_masked = false;
				sweet_mdp_wr(MDP_INTF1_TEAR_INTR_CLEAR, 0xf);
				sweet_virq_last = 0;
				nami_kpi_irq_set_mask(sweet_mdss_intid, false);
			}
		}
	}
	if (sweet_vsync_irq == 0 || last == 0 || now < last) {
		return;
	}
	uint64_t d = now - last;
	if (period != 0 && d > 2 * period) {
		sweet_virq_tk_far++;
		return;
	}
	sweet_virq_tk_sum += d;
	sweet_virq_tk_n++;
	if (d > sweet_virq_tk_max) {
		sweet_virq_tk_max = d;
	}
}

static void
mdss_vsync_irq_5s_line(__unused void *ctx, bool power_off, uint64_t chords)
{
	if (sweet_vsync_irq == 0) {
		return;
	}
	if (!power_off && sweet_mdp_rd(MDP_INTF1_TEAR_INTR_EN) != MDP_TEAR_INTR_RD_PTR) {
		sweet_mdp_wr(MDP_INTF1_TEAR_INTR_CLEAR, 0xf);
		sweet_mdp_wr(MDP_INTF1_TEAR_INTR_EN, MDP_TEAR_INTR_RD_PTR);
		sweet_virq_reen++;
	}
	uint64_t n = sweet_virq_n, ivn = sweet_virq_iv_n;
	uint32_t fc = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
	uint32_t rdl = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_RD_PTR_IRQ);
	if (sweet_vsync_irq == 1 && !power_off && sweet_virq_thresh != 0) {
		uint32_t init = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INIT_VAL) & 0xffffu;
		if (n == sweet_virq_win_n && fc != sweet_virq_win_fc) {
			sweet_virq_thresh = init + 1u;
			sweet_virq_te_reset++;
			sweet_virq_te_hold = true;
			sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_RD_PTR_IRQ, sweet_virq_thresh);
		} else if (sweet_virq_te_hold) {
			sweet_virq_te_hold = false;
		} else {
			uint32_t want = sweet_virq_thresh_for(ivn >= 64 ? sweet_virq_iv_sum / ivn : 0);
			if (want > sweet_virq_thresh + 1u || want + 1u < sweet_virq_thresh || rdl != sweet_virq_thresh) {
				sweet_virq_thresh = want;
				sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_RD_PTR_IRQ, want);
			}
		}
		rdl = sweet_virq_thresh;
	}
	uint64_t avg = 0, mn = 0, mx = 0, tka = 0, tkm = 0;
	uint64_t fper = (mdss_shell_bound && mdss_shell_cb.fc_period_ns != NULL) ?
	    mdss_shell_cb.fc_period_ns(mdss_shell_ctx) : 0;
	absolutetime_to_nanoseconds(ivn ? sweet_virq_iv_sum / ivn : 0, &avg);
	absolutetime_to_nanoseconds(ivn ? sweet_virq_iv_min : 0, &mn);
	absolutetime_to_nanoseconds(sweet_virq_iv_max, &mx);
	absolutetime_to_nanoseconds(sweet_virq_tk_n ? sweet_virq_tk_sum / sweet_virq_tk_n : 0, &tka);
	absolutetime_to_nanoseconds(sweet_virq_tk_max, &tkm);
	printf("SWEET VIRQ 5s: mode %u | irq +%llu fc +%u | since on: irq %llu fc %u diff %lld | interval avg %llu.%03llu "
	    "min %llu.%03llu max %llu.%03llu ms | tick after edge avg %llu max %llu us (%llu ticks, %llu far) | ticks irq %llu "
	    "timer %llu skip %llu | line %u lead %u us te-reset %u masks %u | chords %llu period %llu ns | empty %llu stuck %llu "
	    "reenabled %u\n", sweet_vsync_irq,
	    n - sweet_virq_win_n, fc - sweet_virq_win_fc, n - sweet_virq_base_n,
	    fc - sweet_virq_base_fc, (long long)(n - sweet_virq_base_n) - (long long)(uint32_t)(fc - sweet_virq_base_fc),
	    avg / 1000000, avg / 1000 % 1000, mn / 1000000, mn / 1000 % 1000, mx / 1000000, mx / 1000 % 1000, tka / 1000,
	    tkm / 1000, sweet_virq_tk_n, sweet_virq_tk_far, sweet_virq_irq_ticks, sweet_virq_fb_ticks, sweet_virq_skip, rdl,
	    sweet_vsync_irq_lead, sweet_virq_te_reset, sweet_virq_masks, chords, fper, sweet_virq_empty,
	    sweet_virq_stuck, sweet_virq_reen);
	sweet_virq_irq_ticks = sweet_virq_fb_ticks = sweet_virq_skip = 0;
	sweet_virq_win_n = n;
	sweet_virq_win_fc = fc;
	sweet_virq_iv_sum = sweet_virq_iv_max = sweet_virq_iv_n = 0;
	sweet_virq_iv_min = ~0ULL;
	sweet_virq_tk_sum = sweet_virq_tk_max = sweet_virq_tk_n = sweet_virq_tk_far = 0;
}

/* --------------------------------------------------------------------------
 * INTF1 frame counter, autorefresh, tear-check scaling, p fc
 * -------------------------------------------------------------------------- */

static uint32_t
mdss_frame_count(__unused void *ctx)
{
	return sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
}

static uint32_t
mdss_autorefresh_get(__unused void *ctx)
{
	return sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH);
}

static void
mdss_autorefresh_set(__unused void *ctx, bool pause, uint32_t *saved_val)
{
	if (saved_val == NULL) {
		return;
	}
	if (pause) {
		uint32_t ar = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH);
		if (ar & (1u << 31)) {
			*saved_val = ar;
			sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH, ar & ~(1u << 31));
		}
	} else {
		if (*saved_val & (1u << 31)) {
			sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH, *saved_val);
		}
	}
}

static void
mdss_scale_tear_vsync(__unused void *ctx, uint32_t old_hz, uint32_t new_hz, uint32_t *base_tear_vsync)
{
	if (old_hz == new_hz || new_hz == 0) {
		return;
	}
	uint32_t v = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC);
	uint32_t cnt = v & 0x7ffffu;
	uint32_t base = base_tear_vsync != NULL ? *base_tear_vsync : 0u;
	if (base == 0 && old_hz == 60u && cnt != 0) {
		base = cnt;
		if (base_tear_vsync != NULL) {
			*base_tear_vsync = base;
		}
	}
	uint32_t ncnt = (new_hz == 60u && base != 0) ? base :
	    (base != 0 ? (base * 60u) / new_hz : (cnt * old_hz) / new_hz);
	if (cnt != 0 && ncnt != 0) {
		sweet_mdp_wr(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC, (v & ~0x7ffffu) | ncnt);
	}
	printf("SWEET FB: hz %u: tear-check vsync %#x -> %#x\n", new_hz, v,
	    sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC));
}

static void
mdss_fc_diag_log(__unused void *ctx, uint32_t hz)
{
	uint32_t a0 = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INT_COUNT);
	uint32_t f0 = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
	uint64_t t0 = mach_absolute_time();
	nami_kpi_sleep_ms(1000u);
	uint32_t a1 = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INT_COUNT);
	uint32_t f1 = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	uint64_t te = (uint16_t)((a1 >> 16) - (a0 >> 16));
	uint64_t fr = (uint32_t)(f1 - f0);
	uint64_t te10 = ns ? te * 10000000000ULL / ns : 0;
	uint64_t fr10 = ns ? fr * 10000000000ULL / ns : 0;
	uint32_t vs = sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_VSYNC);
	printf("SWEET FB: fc: te %llu frames in %llu ms = %llu.%llu Hz (int_count %08x -> %08x); intf frame_count "
	    "%u -> %u = %llu.%llu Hz; panel set to %u Hz\n", te, ns / 1000000, te10 / 10, te10 % 10, a0, a1, f0, f1,
	    fr10 / 10, fr10 % 10, hz);
	printf("SWEET FB: fc: tear en %x vsync %08x (count %u = line %llu ns) height %x init %x line %x autorefresh %08x\n",
	    sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_EN), vs, vs & 0x7ffffu,
	    (uint64_t)(vs & 0x7ffffu) * 1000000000ULL / 19200000,
	    sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_SYNC_HEIGHT), sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_INIT_VAL),
	    sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_LINE_COUNT), sweet_mdp_rd(SWEET_INTF1 + INTF_TEAR_AUTOREFRESH));
}

/* --------------------------------------------------------------------------
 * UBWC surface-modifier callback (`nami_surface_mod_ops`, SYS-55 / SYS-60)
 * -------------------------------------------------------------------------- */

static int
sweet_qcom_ubwc_compute_layout(__unused void *ctx, uint32_t width, uint32_t height,
    uint32_t pixel_format, uint64_t max_bytes, struct nami_display_mod_layout *out)
{
	const struct nami_mdss_profile *prof = sweet_mdss_profile();
	if (prof == NULL || prof->ubwc_enc_version == 0 || prof->ubwc_hbb < 13u ||
	    nami_surface_scan_mod_boot() == 0 || pixel_format != 0x42475241u /* 'BGRA' */) {
		return ENOTSUP;
	}
	uint32_t mp  = (((width + 15u) / 16u) + 63u) & ~63u;
	uint32_t mr  = (((height + 3u) / 4u) + 15u) & ~15u;
	uint32_t msz = (mp * mr + 4095u) & ~4095u;
	uint32_t dp  = (width * 4u + 255u) & ~255u;
	uint32_t dr  = (height + 15u) & ~15u;
	uint64_t total = (uint64_t)msz + (((uint64_t)dp * dr + 4095ULL) & ~4095ULL);
	if (dp > 0xffffu || dp < width * 4u || (max_bytes != 0 && total > max_bytes)) {
		return EOVERFLOW;
	}
	out->modifier     = NAMI_DISP_MOD_QCOM_UBWC;
	out->version      = prof->ubwc_enc_version;
	out->meta_offset  = 0;
	out->meta_pitch   = mp;
	out->meta_size    = msz;
	out->data_offset  = msz;
	out->data_pitch   = dp;
	out->vendor_param = prof->ubwc_hbb;
	out->total_size   = total;
	return 0;
}

static const struct nami_surface_mod_ops sweet_qcom_ubwc_mod_ops = {
	NAMI_OPS_INIT(NAMI_SURFACE_MOD_OPS_ABI_VERSION, struct nami_surface_mod_ops),
	.name           = "qcom-ubwc",
	.modifier       = NAMI_DISP_MOD_QCOM_UBWC,
	.compute_layout = sweet_qcom_ubwc_compute_layout,
};

/* --------------------------------------------------------------------------
 * MDP pipe / DS / UBWC / dither / Source Split state & register programming
 * -------------------------------------------------------------------------- */

static uint32_t sweet_mdp_ds_mode;
static uint32_t sweet_mdp_lm_half = 540u;
static uint32_t sweet_mdp_ds_phase = 0u;
static uint32_t sweet_mdp_dither_mode = 2u;
static int32_t  sweet_mdp_dither_applied = -1;

static const uint16_t sweet_mdp_regs[] = {
	SSPP_SRC_SIZE, SSPP_SRC_IMG, SSPP_SRC_XY, SSPP_OUT_SIZE, SSPP_OUT_XY, SSPP_SRC0, SSPP_YSTRIDE0,
	SSPP_PE(0, 0), SSPP_PE(0, 1), SSPP_PE(0, 2), SSPP_PE(1, 0), SSPP_PE(1, 1), SSPP_PE(1, 2),
	SSPP_PE(2, 0), SSPP_PE(2, 1), SSPP_PE(2, 2),
	QS_OP_MODE, QS_STEP_Y_H, QS_STEP_Y_V, QS_STEP_UV_H, QS_STEP_UV_V, QS_PRELOAD, QS_SRC_SIZE, QS_SRC_SIZE_UV,
	QS_DST_SIZE, QS_INIT_Y_H, QS_INIT_Y_V, QS_INIT_UV_H, QS_INIT_UV_V,
};
#define SWEET_MDP_NREGS (sizeof(sweet_mdp_regs) / sizeof(sweet_mdp_regs[0]))
enum { MR_SRC_SIZE, MR_SRC_IMG, MR_SRC_XY, MR_OUT_SIZE, MR_OUT_XY, MR_SRC0, MR_YSTRIDE0 };

static struct {
	nami_kpi_mtx_t lock;
	bool           active;
	bool           scan;
	uint32_t       old[2][SWEET_MDP_NREGS];
	bool           ufmt;
	bool           usaved;
	uint32_t       uold[2][7];
	uint32_t       old_ctl[2];
	uint32_t       cur_ctl[2];
	uint32_t       old_ctl_ext2[2];
	uint32_t       cur_ctl_ext2[2];
	uint32_t       old_lm[2][8];
	uint32_t       old_lm_out[2];
	bool           ds_on;
	uint32_t       ds_switches;
	uint32_t       ssplit_mode;
	bool           pipe_ubwc[MDP_PIPE_COUNT];
	struct {
		bool     valid, ubwc, alpha, isYuv, isP010, isW30r, yuvFull;
		uint16_t edrGain;
		uint8_t  yuvStd;
		uint32_t sx, sy, sw, sh, dx, dy, dw, dh, surf_w, surf_h, stride, uvStride, meta;
	}              pipe_cfg[MDP_PIPE_COUNT];
	bool           dma_inited[3];
	bool           dma_used;
	bool           hw_corners_staged;
	bool           panel_dma;
	vm_offset_t    smmu_va[6];
	uint64_t       smmu_pa[6];
} sweet_mdp;

static bool
sweet_mdp_lock_ready(void)
{
	nami_kpi_mtx_t l = __atomic_load_n(&sweet_mdp.lock, __ATOMIC_ACQUIRE);
	if (l == NULL) {
		nami_kpi_mtx_t nl = nami_kpi_mtx_alloc("nami_mdss_mdp");
		if (nl != NULL && !__atomic_compare_exchange_n(&sweet_mdp.lock, &l, nl, false,
		    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			nami_kpi_mtx_free(nl);
		} else {
			l = nl;
		}
	}
	return l != NULL;
}

static struct {
	uint32_t frames, linear, switches, skipped, corners, errs[2];
	uint64_t win;
	bool     logged;
} sweet_ubwc_st;

static struct {
	uint32_t base[MDP_PIPE_COUNT], before[MDP_PIPE_COUNT];
	uint8_t  clr[MDP_PIPE_COUNT];
	bool     boot, did[MDP_PIPE_COUNT];
} sweet_ubwc_err;

static const char *const sweet_ubwc_clr_name[4] = { "-", "ok", "sticky", "odd" };

static uint32_t
sweet_ubwc_sspp_static(uint32_t fmt, uint32_t *ver)
{
	const struct nami_mdss_profile *prof = sweet_mdss_profile();
	const uint32_t swz = prof != NULL ? prof->ubwc_swizzle : 6u;
	const uint32_t hbb_val = (prof != NULL && prof->ubwc_hbb >= 13u) ? prof->ubwc_hbb : 14u;
	const uint32_t hbb = hbb_val - 13u;
	uint32_t v = sweet_mdp_rd(MDSS_UBWC_DEC_VERSION) >> 28;
	if (v == 0 && prof != NULL) {
		v = prof->ubwc_dec_version;
	}
	*ver = v;
	if (sweet_ubwc_sspp != 0) {
		return (uint32_t)sweet_ubwc_sspp;
	}
	uint32_t fast = (fmt & (1u << 8)) ? 1u << 31 : 0;
	switch (v) {
	case 1:
		return fast | (swz & 1u) | (1u << 8) | (hbb << 4);
	case 2:
		return fast | swz | (hbb << 4);
	case 4:
		return 1u << 30;
	default:
		return (1u << 30) | swz | (hbb << 4);
	}
}

static void
sweet_ubwc_mdss_setup(uint32_t ver)
{
	const struct nami_mdss_profile *prof = sweet_mdss_profile();
	const uint32_t hbb_val = (prof != NULL && prof->ubwc_hbb >= 13u) ? prof->ubwc_hbb : 14u;
	const uint32_t swz = prof != NULL ? prof->ubwc_swizzle : 6u;
	const uint32_t hbb = hbb_val - 13u;
	uint32_t cur = sweet_mdp_rd(MDSS_UBWC_STATIC), want = cur;
	if (sweet_ubwc_mdss == 1) {
		want = cur;
	} else if (sweet_ubwc_mdss != 0) {
		want = (uint32_t)sweet_ubwc_mdss;
	} else if (prof != NULL && prof->mdss_ubwc_static != 0 &&
	    (prof->ubwc_static_force || cur == 0)) {
		want = prof->mdss_ubwc_static;
	} else if (cur == 0) {
		want = ver == 4 ? (swz & 1u) | (hbb << 4) | (1u << 10) :
		       ver == 2 ? (swz & 1u) | (hbb << 4) :
		       swz | (1u << 3) | (hbb << 4) | (1u << 10);
	}
	if (want != cur) {
		sweet_mdp_wr(MDSS_UBWC_STATIC, want);
	}
	bool has_ctrl2 = (prof != NULL) ? prof->ubwc_has_ctrl2 : (ver == 4);
	bool force_ctrl2 = (sweet_ubwc_mdss2 & 0x100) != 0;
	uint32_t c2 = 0, pm = 0;
	bool w2 = false;
	if (has_ctrl2 || force_ctrl2) {
		c2 = sweet_mdp_rd(MDSS_UBWC_CTRL_2);
		pm = sweet_mdp_rd(MDSS_UBWC_PRED_MODE);
		uint32_t wantC2 = force_ctrl2 ? ((uint32_t)sweet_ubwc_mdss2 & 0xfu) :
		    (prof != NULL ? prof->ubwc_ctrl2 : 1u);
		uint32_t wantPm = force_ctrl2 ? (((uint32_t)sweet_ubwc_mdss2 >> 4) & 0xfu) :
		    (prof != NULL ? prof->ubwc_pred_mode : 0u);
		w2 = (c2 != wantC2 || pm != wantPm);
		if (w2) {
			sweet_mdp_wr(MDSS_UBWC_CTRL_2, wantC2);
			sweet_mdp_wr(MDSS_UBWC_PRED_MODE, wantPm);
		}
	}
	if (!sweet_ubwc_st.logged || want != cur || w2) {
		sweet_ubwc_st.logged = true;
		printf("SWEET MDP: ubwc: decoder version %u (MDSS +0x58 %#x), MDSS UBWC_STATIC %#x -> %#x\n", ver,
		    sweet_mdp_rd(MDSS_UBWC_DEC_VERSION), cur, want);
		printf("SWEET MDP: ubwc: MDSS static swizzle %u static %u hbb %u macrotile %u enc3.0-bit %u | ctrl2 %u -> %u pred %u -> %u"
		    " | gpu hbb %u macrotile %u | sspp fetch hbb %u\n", want & 7u, (want >> 3) & 1u, 13u + ((want >> 4) & 7u),
		    (want >> 12) & 1u, (want >> 10) & 1u, c2, (has_ctrl2 || force_ctrl2) ? sweet_mdp_rd(MDSS_UBWC_CTRL_2) : 0u,
		    pm, (has_ctrl2 || force_ctrl2) ? sweet_mdp_rd(MDSS_UBWC_PRED_MODE) : 0u,
		    hbb_val, prof != NULL ? prof->ubwc_macrotile : 0u, hbb_val);
	}
}

static void
sweet_ubwc_err_clear(uint32_t p)
{
	if (p >= MDP_PIPE_COUNT) {
		return;
	}
	uint32_t r = sweet_mdp_pipe_base(p) + SSPP_UBWC_ERROR;
	uint32_t v = sweet_mdp_rd(r);
	if (sweet_ubwc_errclr == 2) {
		sweet_mdp_wr(r, v);
	} else {
		sweet_mdp_wr(r, 1u << 31);
		if (sweet_ubwc_errclr == 1) {
			sweet_mdp_wr(r, 0);
		}
	}
	uint32_t a = sweet_mdp_rd(r);
	sweet_ubwc_err.before[p] = v;
	sweet_ubwc_err.base[p] = a;
	sweet_ubwc_err.did[p] = true;
	sweet_ubwc_err.clr[p] = v == 0 ? sweet_ubwc_err.clr[p] :
	    ((a & ~v) == 0 && a != v ? 1u : (a == v ? 2u : 3u));
}

static const char *
sweet_ubwc_err_dec(uint32_t v, char *b, size_t n)
{
	if (v == 0) {
		return "";
	}
	snprintf(b, n, " [%s%s f16=%#x lo=%#x hi=%#x]", (v & 1u) ? "err" : "-", (v >> 31) ? " b31" : "",
	    (v >> 16) & 0xffu, (v >> 1) & 0x7fffu, (v >> 24) & 0x7fu);
	return b;
}

static void
sweet_ubwc_err_boot(void)
{
	if (sweet_ubwc_err.boot) {
		return;
	}
	sweet_ubwc_err.boot = true;
	const struct nami_mdss_profile *prof = sweet_mdss_profile();
	bool has_ctrl2 = (prof != NULL && prof->ubwc_has_ctrl2);
	char d0[48], d1[48];
	uint32_t e0 = sweet_mdp_rd(MDP_VIG(0) + SSPP_UBWC_ERROR);
	uint32_t e1 = sweet_mdp_rd(MDP_VIG(1) + SSPP_UBWC_ERROR);
	printf("SWEET MDP: ubwc boot: error vig0 %#x%s vig1 %#x%s | MDSS dec %#x static %#x ctrl2 %#x pred %#x | vig0 static %#x"
	    " fetch %#x op %#x\n", e0, sweet_ubwc_err_dec(e0, d0, sizeof(d0)), e1, sweet_ubwc_err_dec(e1, d1, sizeof(d1)),
	    sweet_mdp_rd(MDSS_UBWC_DEC_VERSION), sweet_mdp_rd(MDSS_UBWC_STATIC),
	    has_ctrl2 ? sweet_mdp_rd(MDSS_UBWC_CTRL_2) : 0u,
	    has_ctrl2 ? sweet_mdp_rd(MDSS_UBWC_PRED_MODE) : 0u, sweet_mdp_rd(MDP_VIG(0) + SSPP_UBWC_STATIC),
	    sweet_mdp_rd(MDP_VIG(0) + SSPP_FETCH_CONFIG), sweet_mdp_rd(MDP_VIG(0) + SSPP_OP_MODE));
}

static void
sweet_mdp_ubwc_fmt(bool on, uint32_t surf_id, uint32_t meta_pitch)
{
	static const uint16_t r[7] = {
		SSPP_SRC2, SSPP_YSTRIDE1, SSPP_FORMAT, SSPP_UNPACK, SSPP_OP_MODE, SSPP_UBWC_STATIC, SSPP_FETCH_CONFIG,
	};
	if (on == sweet_mdp.ufmt) {
		return;
	}
	if (on && !sweet_mdp.usaved) {
		for (uint32_t p = 0; p < 2u; p++) {
			for (uint32_t i = 0; i < 7u; i++) {
				sweet_mdp.uold[p][i] = sweet_mdp_rd(MDP_VIG(p) + r[i]);
			}
		}
		sweet_mdp.usaved = true;
	}
	if (!sweet_mdp.usaved) {
		return;
	}
	uint32_t ver = 0;
	uint32_t st = on ? sweet_ubwc_sspp_static(sweet_mdp.uold[0][2], &ver) : 0u;
	if (on) {
		sweet_ubwc_mdss_setup(ver);
	}
	for (uint32_t p = 0; p < 2u; p++) {
		uint32_t b = MDP_VIG(p);
		if (!on) {
			for (uint32_t i = 0; i < 7u; i++) {
				sweet_mdp_wr(b + r[i], sweet_mdp.uold[p][i]);
			}
			continue;
		}
		sweet_mdp_wr(b + SSPP_YSTRIDE1, (sweet_mdp.uold[p][1] & 0xffff0000u) | meta_pitch);
		sweet_mdp_wr(b + SSPP_FORMAT, (sweet_mdp.uold[p][2] & ~(3u << 30)) | (2u << 30));
		sweet_mdp_wr(b + SSPP_UNPACK, 0x03010002u);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[p][4] | 1u);
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, st);
		const struct nami_mdss_profile *prof = sweet_mdss_profile();
		uint32_t hbb = (prof != NULL && prof->ubwc_hbb >= 13u) ? prof->ubwc_hbb : 14u;
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, 0x87u | ((uint32_t)(hbb - 13u) << 18));
		sweet_ubwc_err_clear(p);
	}
	sweet_mdp.ufmt = on;
	sweet_mdp.pipe_ubwc[0] = sweet_mdp.pipe_ubwc[1] = on;
	sweet_ubwc_st.switches++;
	static uint32_t logs;
	if (logs < 16u) {
		logs++;
		if (on) {
			printf("SWEET MDP: ubwc: error clear (mode %d) vig0 %#x -> %#x (%s) vig1 %#x -> %#x (%s)\n", sweet_ubwc_errclr,
			    sweet_ubwc_err.before[0], sweet_ubwc_err.base[0], sweet_ubwc_clr_name[sweet_ubwc_err.clr[0] & 3u],
			    sweet_ubwc_err.before[1], sweet_ubwc_err.base[1], sweet_ubwc_clr_name[sweet_ubwc_err.clr[1] & 3u]);
		}
		printf("SWEET MDP: ubwc: pipes %s (surface %u, format %#x -> %#x, unpack %#x, op %#x, static %#x, fetch %#x)\n",
		    on ? "compressed" : "linear again", surf_id, sweet_mdp.uold[0][2], sweet_mdp_rd(MDP_VIG(0) + SSPP_FORMAT),
		    sweet_mdp_rd(MDP_VIG(0) + SSPP_UNPACK), sweet_mdp_rd(MDP_VIG(0) + SSPP_OP_MODE),
		    sweet_mdp_rd(MDP_VIG(0) + SSPP_UBWC_STATIC), sweet_mdp_rd(MDP_VIG(0) + SSPP_FETCH_CONFIG));
	}
}

static void
sweet_mdp_scan_addr_frame(const struct nami_fb_hw_frame *f)
{
	bool u = f->legacy_ubwc_live != 0;
	if (u || sweet_mdp.ufmt) {
		sweet_mdp_ubwc_fmt(u, f->legacy_surf_id, f->legacy_ubwc_meta_pitch);
	}
	for (uint32_t p = 0; p < 2u; p++) {
		uint32_t b = MDP_VIG(p);
		if (u) {
			sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[p][MR_YSTRIDE0] & 0xffff0000u) | f->legacy_ubwc_data_pitch);
			sweet_mdp_wr(b + SSPP_SRC2, f->legacy_pa + f->legacy_ubwc_meta);
			sweet_mdp_wr(b + SSPP_SRC0, f->legacy_pa + f->legacy_ubwc_data);
		} else {
			sweet_mdp_wr(b + SSPP_SRC0, f->legacy_pa);
		}
	}
	if (u) {
		sweet_ubwc_st.frames++;
	} else if (sweet_ubwc_st.switches != 0) {
		sweet_ubwc_st.linear++;
	}
}

static void
sweet_mdp_ubwc_restore(void)
{
	if (sweet_mdp.ufmt) {
		sweet_mdp_ubwc_fmt(false, 0, 0);
	}
	sweet_mdp.usaved = false;
}

static void
sweet_mdp_pipes(const char *what)
{
	for (uint32_t p = 0; p < 2u; p++) {
		uint32_t b = MDP_VIG(p);
		printf("SWEET MDP: %s: vig%u size %x img %x xy %x out %x/%x addr %x stride %x fmt %x pe %x | qseed v%x op %x "
		    "step %x/%x init %x/%x src %x dst %x\n", what, p, sweet_mdp_rd(b + SSPP_SRC_SIZE),
		    sweet_mdp_rd(b + SSPP_SRC_IMG), sweet_mdp_rd(b + SSPP_SRC_XY), sweet_mdp_rd(b + SSPP_OUT_SIZE),
		    sweet_mdp_rd(b + SSPP_OUT_XY), sweet_mdp_rd(b + SSPP_SRC0), sweet_mdp_rd(b + SSPP_YSTRIDE0),
		    sweet_mdp_rd(b + SSPP_FORMAT), sweet_mdp_rd(b + SSPP_PE(0, 2)), sweet_mdp_rd(b + QS_VERSION),
		    sweet_mdp_rd(b + QS_OP_MODE), sweet_mdp_rd(b + QS_STEP_Y_H), sweet_mdp_rd(b + QS_STEP_Y_V),
		    sweet_mdp_rd(b + QS_INIT_Y_H), sweet_mdp_rd(b + QS_INIT_Y_V), sweet_mdp_rd(b + QS_SRC_SIZE),
		    sweet_mdp_rd(b + QS_DST_SIZE));
	}
}

static void
sweet_mdp_flush(const char *what, uint32_t mask)
{
	uint32_t f0 = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT), i;
	uint64_t t0 = mach_absolute_time(), ns = 0;
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, mask);
	for (i = 0; i < 100u && (sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) & mask); i++) {
		nami_kpi_sleep_ms(1u);
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	printf("SWEET MDP: %s: flush %#x %s after %llu us, intf1 frames +%u, ctl0 flush %x\n", what, mask,
	    i < 100u ? "latched" : "NOT latched", ns / 1000, sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT) - f0,
	    sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH));
}

static void
sweet_mdp_pp_dither_apply(bool enable)
{
	int32_t want = enable ? 1 : 0;
	if (sweet_mdp_dither_applied == want) {
		return;
	}
	static const uint32_t bayer4x4[4] = { 0x5d7fu, 0x91b3u, 0x6e4cu, 0xa280u };
	for (uint32_t n = 0; n < 2u; n++) {
		uint32_t b = MDP_PP_DITHER(n);
		if (enable) {
			sweet_mdp_wr(b + PP_DITHER_BITDEPTH, 0xffu);
			for (uint32_t i = 0; i < 4u; i++) {
				sweet_mdp_wr(b + PP_DITHER_MATRIX0 + 4u * i, bayer4x4[i]);
			}
			sweet_mdp_wr(b + PP_DITHER_EN, 1u);
		} else {
			sweet_mdp_wr(b + PP_DITHER_EN, 0u);
		}
	}
	sweet_mdp_dither_applied = want;
}

static bool
sweet_mdp_ds_check(uint32_t panel_w, uint32_t panel_h)
{
	const struct nami_mdss_profile *prof = sweet_mdss_profile();
	if (prof == NULL || !prof->has_dest_scaler || prof->scaler_kind != NAMI_MDSS_SCALER_QSEED3LITE) {
		printf("SWEET MDP: dest scalers skipped for profile '%s' (scaler %u): VIG scaling\n",
		    prof != NULL ? prof->name : "none", prof != NULL ? prof->scaler_kind : 0u);
		return false;
	}
	uint32_t ver = sweet_mdp_rd(MDP_DS_TOP + MDP_DS_TOP_HW_VERSION);
	uint32_t q0 = sweet_mdp_rd(MDP_DS(0) + DS_QS(QS_VERSION));
	uint32_t q1 = sweet_mdp_rd(MDP_DS(1) + DS_QS(QS_VERSION));
	uint32_t o0 = sweet_mdp_rd(MDP_LM(0) + MDP_LM_OUT_SIZE);
	uint32_t o1 = sweet_mdp_rd(MDP_LM(1) + MDP_LM_OUT_SIZE);
	uint32_t half = panel_w / 2u;
	uint32_t want = (panel_h << 16) | half;
	bool ok = ver == 0x10000000u && q0 == 0x3000u && q1 == 0x3000u && o0 == want && o1 == want &&
	    (sweet_mdp_rd(MDP_DS_TOP + MDP_DS_TOP_OP_MODE) & 3u) == 0 && sweet_mdp_lm_half <= 2048u;
	if (!ok) {
		printf("SWEET MDP: dest scalers refused (DSP-04): ds ver %#x qs %#x/%#x lm out %#x/%#x (want %#x): VIG scaling\n",
		    ver, q0, q1, o0, o1, want);
		return false;
	}
	sweet_mdp.old_lm_out[0] = o0;
	sweet_mdp.old_lm_out[1] = o1;
	return true;
}

static void
sweet_mdp_ds_set(bool on)
{
	if (on == sweet_mdp.ds_on || sweet_mdp_ds_mode == 0) {
		return;
	}
	if (on) {
		uint32_t lw = 0, lh = 0;
		mdss_get_shell_geom(NULL, NULL, &lw, &lh, NULL);
		if (lw == 0) {
			lw = SWEET_FB_LOGICAL_W;
		}
		if (lh == 0) {
			lh = SWEET_FB_LOGICAL_H;
		}
		uint32_t dw = sweet_mdp.old_lm_out[0] & 0xffffu;
		uint32_t dh = sweet_mdp.old_lm_out[0] >> 16;
		uint32_t step_x = (uint32_t)(((1ULL << 21) * lw + dw) / (2u * dw));
		uint32_t step_y = (uint32_t)(((1ULL << 21) * lh + dh / 2u) / dh);
		uint32_t dst = (dh << 16) | dw;
		for (uint32_t n = 0; n < 2u; n++) {
			uint32_t b = MDP_DS(n);
			uint32_t lmw = (sweet_mdp_ds_phase != 0 && (lw & 1u)) ?
			    (n == 0 ? (lw >> 1) : ((lw + 1u) >> 1)) : sweet_mdp_lm_half;
			uint32_t init_x = (sweet_mdp_ds_phase != 0 && (lw & 1u) && n == 1u) ? (1u << 20) : 0u;
			uint32_t src = (lh << 16) | lmw;
			sweet_mdp_wr(b + DS_QS(QS_STEP_Y_H), step_x & 0xffffffu);
			sweet_mdp_wr(b + DS_QS(QS_STEP_UV_H), step_x & 0xffffffu);
			sweet_mdp_wr(b + DS_QS(QS_STEP_Y_V), step_y & 0xffffffu);
			sweet_mdp_wr(b + DS_QS(QS_STEP_UV_V), step_y & 0xffffffu);
			sweet_mdp_wr(b + DS_QS(QS_INIT_Y_H), init_x);
			sweet_mdp_wr(b + DS_QS(QS_INIT_UV_H), init_x);
			sweet_mdp_wr(b + DS_QS(QS_INIT_Y_V), 0);
			sweet_mdp_wr(b + DS_QS(QS_INIT_UV_V), 0);
			sweet_mdp_wr(b + DS_QS(QS_PRELOAD), 0x03040304u);
			sweet_mdp_wr(b + DS_QS(QS_SRC_SIZE), src);
			sweet_mdp_wr(b + DS_QS(QS_SRC_SIZE_UV), src);
			sweet_mdp_wr(b + DS_QS(QS_DST_SIZE), dst);
			sweet_mdp_wr(b + DS_QS(QS_OP_MODE),
			    (sweet_mdp_rd(b + DS_QS(QS_OP_MODE)) & 0xff000000u) | (3u << 16) | 1u);
			sweet_mdp_wr(MDP_LM(n) + MDP_LM_OUT_SIZE, src);
		}
		sweet_mdp_wr(MDP_DS_TOP + MDP_DS_TOP_OP_MODE, 3u);
	} else {
		sweet_mdp_wr(MDP_DS_TOP + MDP_DS_TOP_OP_MODE, 0);
		for (uint32_t n = 0; n < 2u; n++) {
			uint32_t b = MDP_DS(n);
			sweet_mdp_wr(b + DS_QS(QS_OP_MODE), sweet_mdp_rd(b + DS_QS(QS_OP_MODE)) & 0xff000000u);
			sweet_mdp_wr(MDP_LM(n) + MDP_LM_OUT_SIZE, sweet_mdp.old_lm_out[n]);
		}
	}
	sweet_mdp.ds_on = on;
	sweet_mdp.ds_switches++;
}

static void
sweet_mdp_dma_init(uint32_t d)
{
	if (d >= 3u || sweet_mdp.dma_inited[d]) {
		return;
	}
	static const uint16_t qregs[5] = {
		SSPP_DANGER_LUT, SSPP_SAFE_LUT, SSPP_CREQ_LUT_0, SSPP_CREQ_LUT_1, SSPP_QOS_2,
	};
	uint32_t v0 = MDP_VIG(0), db = MDP_DMA(d);
	for (uint32_t i = 0; i < 5u; i++) {
		sweet_mdp_wr(db + qregs[i], sweet_mdp_rd(v0 + qregs[i]));
	}
	sweet_mdp.dma_inited[d] = true;
	printf("SWEET MDP: dma%u QoS init from vig0 (danger %#x safe %#x creq %#x/%#x qos2 %#x)\n", d,
	    sweet_mdp_rd(db + SSPP_DANGER_LUT), sweet_mdp_rd(db + SSPP_SAFE_LUT),
	    sweet_mdp_rd(db + SSPP_CREQ_LUT_0), sweet_mdp_rd(db + SSPP_CREQ_LUT_1), sweet_mdp_rd(db + SSPP_QOS_2));
}

static bool
sweet_mdp_take(const char *what)
{
	if (sweet_mdp.active) {
		printf("SWEET MDP: %s: a test still owns the pipes (p mdp restore)\n", what);
		return false;
	}
	uint32_t pw = 0, ph = 0;
	uint64_t fphys = 0;
	mdss_get_shell_geom(&pw, &ph, NULL, NULL, &fphys);
	uint64_t splash_pa = sweet_fb_board_pa(NAMI_PA_SPLASH_FB);
	if (splash_pa == 0 || fphys != splash_pa) {
		printf("SWEET MDP: %s: panel memory %#llx is not board splash region (%#llx)\n", what, fphys,
		    (unsigned long long)splash_pa);
		return false;
	}
	if (sweet_mdp.panel_dma) {
		uint32_t a = sweet_mdp_rd(MDP_DMA(0) + SSPP_SRC0);
		uint32_t out = sweet_mdp_rd(MDP_DMA(0) + SSPP_OUT_SIZE);
		if (((a < splash_pa || a >= splash_pa + SWEET_SPLASH_LEN) && !fbgpu_is_scanout_address(a)) ||
		    (out & 0xffffu) == 0 || (out >> 16) == 0 || sweet_mdp_rd(MDP_DMA(0) + SSPP_SRC_SIZE) == 0) {
			printf("SWEET MDP: %s: dma0 (addr %x out %x) unexpected: left alone\n", what, a, out);
			return false;
		}
		sweet_fb_mdp_hold(1);
		if (mdss_shell_bound && mdss_shell_cb.set_busy != NULL) {
			mdss_shell_cb.set_busy(mdss_shell_ctx, true);
		}
		for (uint32_t i = 0; i < 50u && (sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) & MDP_FLUSH_DMA0); i++) {
			nami_kpi_sleep_ms(1u);
		}
		sweet_mdp.cur_ctl[0] = sweet_mdp_rd(MDP_CTL(0) + 0x00u);
		sweet_mdp.cur_ctl[1] = sweet_mdp_rd(MDP_CTL(0) + 0x04u);
		sweet_mdp.cur_ctl_ext2[0] = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0));
		sweet_mdp.cur_ctl_ext2[1] = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1));
	} else {
		for (uint32_t p = 0; p < 2u; p++) {
			uint32_t a = sweet_mdp_rd(MDP_VIG(p) + SSPP_SRC0);
			uint32_t out = sweet_mdp_rd(MDP_VIG(p) + SSPP_OUT_SIZE);
			if (((a < splash_pa || a >= splash_pa + SWEET_SPLASH_LEN) && !fbgpu_is_scanout_address(a)) ||
			    (out & 0xffffu) == 0 || (out >> 16) == 0 || sweet_mdp_rd(MDP_VIG(p) + SSPP_SRC_SIZE) == 0) {
				printf("SWEET MDP: %s: vig%u (addr %x out %x) is not ABL's set-up: left alone\n", what, p, a, out);
				return false;
			}
		}
		sweet_ubwc_err_boot();
		sweet_fb_mdp_hold(1);
		if (mdss_shell_bound && mdss_shell_cb.set_busy != NULL) {
			mdss_shell_cb.set_busy(mdss_shell_ctx, true);
		}
		for (uint32_t i = 0; i < 50u && (sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) & MDP_FLUSH_VIG01); i++) {
			nami_kpi_sleep_ms(1u);
		}
		for (uint32_t p = 0; p < 2u; p++) {
			for (uint32_t i = 0; i < SWEET_MDP_NREGS; i++) {
				sweet_mdp.old[p][i] = sweet_mdp_rd(MDP_VIG(p) + sweet_mdp_regs[i]);
			}
		}
		static const uint16_t uregs[7] = {
			SSPP_SRC2, SSPP_YSTRIDE1, SSPP_FORMAT, SSPP_UNPACK, SSPP_OP_MODE, SSPP_UBWC_STATIC, SSPP_FETCH_CONFIG,
		};
		if (!sweet_mdp.usaved) {
			for (uint32_t p = 0; p < 2u; p++) {
				for (uint32_t i = 0; i < 7u; i++) {
					sweet_mdp.uold[p][i] = sweet_mdp_rd(MDP_VIG(p) + uregs[i]);
				}
			}
			sweet_mdp.usaved = true;
		}
		sweet_mdp.old_ctl[0] = sweet_mdp_rd(MDP_CTL(0) + 0x00u);
		sweet_mdp.old_ctl[1] = sweet_mdp_rd(MDP_CTL(0) + 0x04u);
		sweet_mdp.cur_ctl[0] = sweet_mdp.old_ctl[0];
		sweet_mdp.cur_ctl[1] = sweet_mdp.old_ctl[1];
		sweet_mdp.old_ctl_ext2[0] = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0));
		sweet_mdp.old_ctl_ext2[1] = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1));
		sweet_mdp.cur_ctl_ext2[0] = sweet_mdp.old_ctl_ext2[0];
		sweet_mdp.cur_ctl_ext2[1] = sweet_mdp.old_ctl_ext2[1];
		for (uint32_t m = 0; m < 2u; m++) {
			uint32_t lm = MDP_LM(m);
			sweet_mdp.old_lm[m][0] = sweet_mdp_rd(lm + MDP_LM_BLEND0_OP);
			sweet_mdp.old_lm[m][1] = sweet_mdp_rd(lm + MDP_LM_BLEND0_ALPHA);
			sweet_mdp.old_lm[m][2] = sweet_mdp_rd(lm + MDP_LM_BLEND1_OP);
			sweet_mdp.old_lm[m][3] = sweet_mdp_rd(lm + MDP_LM_BLEND1_ALPHA);
			sweet_mdp.old_lm[m][4] = sweet_mdp_rd(lm + MDP_LM_BLEND2_OP);
			sweet_mdp.old_lm[m][5] = sweet_mdp_rd(lm + MDP_LM_BLEND2_ALPHA);
			sweet_mdp.old_lm[m][6] = sweet_mdp_rd(lm + MDP_LM_BLEND3_OP);
			sweet_mdp.old_lm[m][7] = sweet_mdp_rd(lm + MDP_LM_BLEND3_ALPHA);
		}
	}
	sweet_mdp.ssplit_mode = 0;
	for (uint32_t i = 0; i < MDP_PIPE_COUNT; i++) {
		sweet_mdp.pipe_ubwc[i] = false;
		sweet_mdp.pipe_cfg[i].valid = false;
	}
	sweet_mdp.dma_used = false;
	sweet_mdp.hw_corners_staged = false;
	sweet_mdp_dither_applied = -1;
	sweet_mdp.ds_on = false;
	if (sweet_mdp_ds_mode != 0 && !sweet_mdp_ds_check(pw, ph)) {
		sweet_mdp_ds_mode = 0;
		sweet_mdp_layers &= ~8u;
		sweet_mdp_lm_half = pw ? (pw / 2u) : 540u;
		sweet_fb_mdp_hold(0);
		if (mdss_shell_bound && mdss_shell_cb.set_busy != NULL) {
			mdss_shell_cb.set_busy(mdss_shell_ctx, false);
		}
		return false;
	}
	sweet_mdp.active = true;
	sweet_mdp_pipes("saved");
	return true;
}

static void
sweet_mdp_restore_locked(const char *why)
{
	if (!sweet_mdp.active) {
		printf("SWEET MDP: restore (%s): nothing to put back\n", why);
		return;
	}
	if (mdss_shell_bound && mdss_shell_cb.mdp_timer_cancel != NULL) {
		mdss_shell_cb.mdp_timer_cancel(mdss_shell_ctx);
	}
	uint32_t dw = (sweet_mdp.old[0][MR_OUT_SIZE] & 0xffffu) + (sweet_mdp.old[1][MR_OUT_SIZE] & 0xffffu);
	uint32_t dh = sweet_mdp.old[0][MR_OUT_SIZE] >> 16;
	if ((sweet_mdp_layers & 8u) && sweet_mdp.ssplit_mode != 0 && dw != 0 && dh != 0) {
		sweet_mdp_ds_set(false);
		sweet_mdp_dma_init(0);
		uint32_t db = MDP_DMA(0);
		uint32_t src_sz = (dh << 16) | dw;
		uint32_t stride = sweet_mdp.old[0][MR_YSTRIDE0] & 0xffffu;
		uint32_t addr = (uint32_t)fbgpu_front_address();
		if (addr == 0) {
			addr = sweet_mdp.old[0][MR_SRC0];
		}
		sweet_mdp_wr(db + SSPP_YSTRIDE0, stride);
		sweet_mdp_wr(db + SSPP_YSTRIDE1, sweet_mdp.uold[0][1]);
		sweet_mdp_wr(db + SSPP_SRC0, addr);
		sweet_mdp_wr(db + SSPP_SRC2, 0);
		sweet_mdp_wr(db + SSPP_FORMAT, sweet_mdp.uold[0][2] & ~(3u << 30));
		sweet_mdp_wr(db + SSPP_UNPACK, sweet_mdp.uold[0][3]);
		sweet_mdp_wr(db + SSPP_OP_MODE, sweet_mdp.uold[0][4] & ~1u);
		sweet_mdp_wr(db + SSPP_UBWC_STATIC, sweet_mdp.uold[0][5]);
		sweet_mdp_wr(db + SSPP_FETCH_CONFIG, sweet_mdp.uold[0][6]);
		sweet_mdp_wr(db + SSPP_SRC_IMG, src_sz);
		sweet_mdp_wr(db + SSPP_SRC_XY, 0);
		sweet_mdp_wr(db + SSPP_SRC_SIZE, src_sz);
		sweet_mdp_wr(db + SSPP_OUT_XY, 0);
		sweet_mdp_wr(db + SSPP_OUT_SIZE, src_sz);
		for (uint32_t c = 0; c < 3u; c++) {
			sweet_mdp_wr(db + SSPP_PE(c, 0), 0);
			sweet_mdp_wr(db + SSPP_PE(c, 1), 0);
			sweet_mdp_wr(db + SSPP_PE(c, 2), src_sz);
		}
		for (uint32_t d = 1u; d < 3u; d++) {
			uint32_t dbx = MDP_DMA(d);
			sweet_mdp_wr(dbx + SSPP_MULTIRECT_OPMODE, 0);
			sweet_mdp_wr(dbx + SSPP_SRC_SIZE, 0);
			sweet_mdp_wr(dbx + SSPP_OUT_SIZE, 0);
			sweet_mdp_wr(dbx + SSPP_SRC0, 0);
			sweet_mdp_wr(dbx + SSPP_SRC1, 0);
		}
		sweet_mdp.hw_corners_staged = false;
		sweet_mdp_dither_applied = -1;
		sweet_mdp_wr(MDP_CTL(0) + 0x00u, MDP_CTL_STAGE_DMA0);
		sweet_mdp_wr(MDP_CTL(0) + 0x04u, MDP_CTL_STAGE_DMA0);
		sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0), 0);
		sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1), 0);
		for (uint32_t m = 0; m < 2u; m++) {
			uint32_t lm = MDP_LM(m);
			sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, sweet_mdp.old_lm[m][0]);
			sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, sweet_mdp.old_lm[m][1]);
			sweet_mdp_wr(lm + MDP_LM_BLEND1_OP, sweet_mdp.old_lm[m][2]);
			sweet_mdp_wr(lm + MDP_LM_BLEND1_ALPHA, sweet_mdp.old_lm[m][3]);
			sweet_mdp_wr(lm + MDP_LM_BLEND2_OP, sweet_mdp.old_lm[m][4]);
			sweet_mdp_wr(lm + MDP_LM_BLEND2_ALPHA, sweet_mdp.old_lm[m][5]);
			sweet_mdp_wr(lm + MDP_LM_BLEND3_OP, sweet_mdp.old_lm[m][6]);
			sweet_mdp_wr(lm + MDP_LM_BLEND3_ALPHA, sweet_mdp.old_lm[m][7]);
		}
		sweet_mdp.ufmt = false;
		sweet_mdp.ssplit_mode = 0;
		sweet_mdp.dma_used = true;
		sweet_mdp.panel_dma = true;
		for (uint32_t i = 0; i < MDP_PIPE_COUNT; i++) {
			sweet_mdp.pipe_ubwc[i] = false;
			sweet_mdp.pipe_cfg[i].valid = false;
		}
		sweet_mdp.cur_ctl[0] = MDP_CTL_STAGE_DMA0;
		sweet_mdp.cur_ctl[1] = MDP_CTL_STAGE_DMA0;
		sweet_mdp.cur_ctl_ext2[0] = 0;
		sweet_mdp.cur_ctl_ext2[1] = 0;
		sweet_mdp_flush("restore-dma0", MDP_FLUSH_DMA012 | MDP_FLUSH_LM01_CTL);
		sweet_fb_panel_dma(1);
	} else {
		sweet_m2scaler_hw_lock();
		for (uint32_t p = 0; p < 2u; p++) {
			for (uint32_t i = 0; i < SWEET_MDP_NREGS; i++) {
				sweet_mdp_wr(MDP_VIG(p) + sweet_mdp_regs[i], sweet_mdp.old[p][i]);
			}
		}
		uint32_t fmask = MDP_FLUSH_VIG01;
		if (sweet_mdp.ssplit_mode != 0) {
			static const uint16_t uregs[7] = {
				SSPP_SRC2, SSPP_YSTRIDE1, SSPP_FORMAT, SSPP_UNPACK, SSPP_OP_MODE,
				SSPP_UBWC_STATIC, SSPP_FETCH_CONFIG,
			};
			for (uint32_t p = 0; p < 2u; p++) {
				for (uint32_t i = 0; i < 7u; i++) {
					sweet_mdp_wr(MDP_VIG(p) + uregs[i], sweet_mdp.uold[p][i]);
				}
				sweet_mdp_wr(MDP_VIG(p) + SSPP_SRC1, 0);
				sweet_mdp_wr(MDP_VIG(p) + VIG_CSC_10_BASE, 0);
			}
			sweet_mdp.ufmt = false;
			sweet_mdp_ds_set(false);
			sweet_mdp_wr(MDP_CTL(0) + 0x00u, sweet_mdp.old_ctl[0]);
			sweet_mdp_wr(MDP_CTL(0) + 0x04u, sweet_mdp.old_ctl[1]);
			sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0), sweet_mdp.old_ctl_ext2[0]);
			sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1), sweet_mdp.old_ctl_ext2[1]);
			for (uint32_t m = 0; m < 2u; m++) {
				uint32_t lm = MDP_LM(m);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, sweet_mdp.old_lm[m][0]);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, sweet_mdp.old_lm[m][1]);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_OP, sweet_mdp.old_lm[m][2]);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_ALPHA, sweet_mdp.old_lm[m][3]);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_OP, sweet_mdp.old_lm[m][4]);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_ALPHA, sweet_mdp.old_lm[m][5]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_OP, sweet_mdp.old_lm[m][6]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_ALPHA, sweet_mdp.old_lm[m][7]);
			}
			sweet_mdp.ssplit_mode = 0;
			sweet_mdp.hw_corners_staged = false;
			for (uint32_t i = 0; i < MDP_PIPE_COUNT; i++) {
				sweet_mdp.pipe_ubwc[i] = false;
				sweet_mdp.pipe_cfg[i].valid = false;
			}
			sweet_mdp.cur_ctl[0] = sweet_mdp.old_ctl[0];
			sweet_mdp.cur_ctl[1] = sweet_mdp.old_ctl[1];
			sweet_mdp.cur_ctl_ext2[0] = sweet_mdp.old_ctl_ext2[0];
			sweet_mdp.cur_ctl_ext2[1] = sweet_mdp.old_ctl_ext2[1];
			fmask = MDP_FLUSH_ALL;
			if (sweet_mdp.dma_used) {
				for (uint32_t d = 0; d < 3u; d++) {
					uint32_t db = MDP_DMA(d);
					sweet_mdp_wr(db + SSPP_MULTIRECT_OPMODE, 0);
					sweet_mdp_wr(db + SSPP_SRC_SIZE, 0);
					sweet_mdp_wr(db + SSPP_OUT_SIZE, 0);
					sweet_mdp_wr(db + SSPP_SRC0, 0);
					sweet_mdp_wr(db + SSPP_SRC1, 0);
				}
				sweet_mdp.dma_used = false;
				fmask |= MDP_FLUSH_DMA012;
			}
		}
		sweet_mdp_ubwc_restore();
		sweet_mdp.panel_dma = false;
		sweet_fb_panel_dma(0);
		sweet_mdp_flush("restore", fmask);
		sweet_m2scaler_hw_unlock();
	}
	sweet_mdp_pipes("restored");
	sweet_mdp.active = false;
	sweet_mdp.scan = false;
	if (mdss_shell_bound && mdss_shell_cb.set_busy != NULL) {
		mdss_shell_cb.set_busy(mdss_shell_ctx, false);
	}
	sweet_fb_mdp_hold(0);
	if (mdss_shell_bound && mdss_shell_cb.dirty_kick != NULL) {
		mdss_shell_cb.dirty_kick(mdss_shell_ctx);
	}
	printf("SWEET MDP: restored (%s), presents resume\n", why);
}

static bool
sweet_mdp_scale_regs(uint32_t pa, uint32_t stride, bool quiet, uint32_t sw, uint32_t sh)
{
	uint32_t ver = sweet_mdp_rd(MDP_VIG(0) + QS_VERSION), ver1 = sweet_mdp_rd(MDP_VIG(1) + QS_VERSION);
	uint32_t dw0 = sweet_mdp.old[0][MR_OUT_SIZE] & 0xffffu, dw1 = sweet_mdp.old[1][MR_OUT_SIZE] & 0xffffu;
	uint32_t dh = sweet_mdp.old[0][MR_OUT_SIZE] >> 16, W = dw0 + dw1;
	if (ver < 0x2000u || ver != ver1 || dh == 0 || W == 0 || dh != (sweet_mdp.old[1][MR_OUT_SIZE] >> 16) ||
	    stride < sw * 4u || stride > 0xffffu) {
		printf("SWEET MDP: scale: scaler version %x/%x, outputs %x/%x or stride %u not handled\n", ver, ver1,
		    sweet_mdp.old[0][MR_OUT_SIZE], sweet_mdp.old[1][MR_OUT_SIZE], stride);
		return false;
	}
	bool one_to_one = (sw == W && sh == dh);
	uint64_t step_x = ((1ULL << 21) * sw + W / 2u) / W;
	uint64_t step_y = ((1ULL << 21) * sh + dh / 2u) / dh;
	for (uint32_t p = 0; p < 2u; p++) {
		uint32_t b = MDP_VIG(p), dw = p ? dw1 : dw0;
		uint32_t sx, phase = 0, cw;
		if (one_to_one) {
			sx = p ? dw0 : 0;
			cw = dw;
		} else {
			uint64_t pos = (uint64_t)(p ? dw0 : 0) * step_x;
			sx = (uint32_t)(pos >> 21);
			phase = (uint32_t)(pos & 0x1fffffu);
			cw = (uint32_t)((pos + (uint64_t)(dw - 1u) * step_x) >> 21) - sx + 2u;
			if (sx + cw > sw) {
				cw = sw - sx;
			}
		}
		uint32_t src = (sh << 16) | cw;
		sweet_mdp_wr(b + SSPP_SRC0, pa);
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[p][MR_YSTRIDE0] & 0xffff0000u) | stride);
		sweet_mdp_wr(b + SSPP_SRC_IMG, (sh << 16) | sw);
		sweet_mdp_wr(b + SSPP_SRC_XY, sx);
		sweet_mdp_wr(b + SSPP_SRC_SIZE, src);
		for (uint32_t c = 0; c < 3u; c++) {
			sweet_mdp_wr(b + SSPP_PE(c, 0), 0);
			sweet_mdp_wr(b + SSPP_PE(c, 1), 0);
			sweet_mdp_wr(b + SSPP_PE(c, 2), src);
		}
		uint32_t op = 0;
		if (one_to_one) {
			sweet_mdp_wr(b + QS_OP_MODE, 0);
		} else {
			op = 1u | (3u << 16) | (1u << 14) | (1u << 31);
			if (sweet_mdp_rd(b + SSPP_FORMAT) & (1u << 8)) {
				op |= (1u << 10) | (1u << 29);
			}
			sweet_mdp_wr(b + QS_STEP_Y_H, (uint32_t)step_x & 0xffffffu);
			sweet_mdp_wr(b + QS_STEP_UV_H, (uint32_t)step_x & 0xffffffu);
			sweet_mdp_wr(b + QS_STEP_Y_V, (uint32_t)step_y & 0xffffffu);
			sweet_mdp_wr(b + QS_STEP_UV_V, (uint32_t)step_y & 0xffffffu);
			sweet_mdp_wr(b + QS_INIT_Y_H, phase);
			sweet_mdp_wr(b + QS_INIT_UV_H, phase);
			sweet_mdp_wr(b + QS_INIT_Y_V, 0);
			sweet_mdp_wr(b + QS_INIT_UV_V, 0);
			sweet_mdp_wr(b + QS_PRELOAD, 0x03040304u);
			sweet_mdp_wr(b + QS_SRC_SIZE, src);
			sweet_mdp_wr(b + QS_SRC_SIZE_UV, src);
			sweet_mdp_wr(b + QS_DST_SIZE, (dh << 16) | dw);
			sweet_mdp_wr(b + QS_OP_MODE, op);
		}
		if (!quiet) {
			printf("SWEET MDP: scale: vig%u source x %u w %u phase %#x -> %ux%u, step %#llx/%#llx op %#x\n", p, sx, cw,
			    phase, dw, dh, step_x, step_y, op);
		}
	}
	return true;
}

static uint32_t
sweet_mdp_ssplit_stage(uint32_t mode, uint32_t ctl0, uint32_t ctl1, uint32_t ext2_0, uint32_t ext2_1, bool use_ds)
{
	if (mode == 1u) {
		if (ctl0 == 0 && ctl1 == 0 && ext2_0 == 0 && ext2_1 == 0) {
			ctl0 = MDP_CTL_STAGE_VIG0;
			ctl1 = MDP_CTL_STAGE_VIG0;
		}
	} else if (mode == 2u) {
		if (ctl0 == 0 && ctl1 == 0 && ext2_0 == 0 && ext2_1 == 0) {
			ctl0 = MDP_CTL_STAGE_VIG01;
			ctl1 = MDP_CTL_STAGE_VIG01;
		}
	} else if (mode == 0u) {
		ctl0 = sweet_mdp.old_ctl[0];
		ctl1 = sweet_mdp.old_ctl[1];
		ext2_0 = sweet_mdp.old_ctl_ext2[0];
		ext2_1 = sweet_mdp.old_ctl_ext2[1];
	}
	bool want_ds = (mode != 0u && use_ds && sweet_mdp_ds_mode != 0);
	if (sweet_mdp.ssplit_mode == mode && sweet_mdp.ds_on == want_ds &&
	    sweet_mdp.cur_ctl[0] == ctl0 && sweet_mdp.cur_ctl[1] == ctl1 &&
	    sweet_mdp.cur_ctl_ext2[0] == ext2_0 && sweet_mdp.cur_ctl_ext2[1] == ext2_1) {
		return 0;
	}
	sweet_mdp_wr(MDP_CTL(0) + 0x00u, ctl0);
	sweet_mdp_wr(MDP_CTL(0) + 0x04u, ctl1);
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(0), ext2_0);
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_LAYER_EXT2(1), ext2_1);
	if (sweet_mdp.ds_on != want_ds) {
		sweet_mdp_ds_set(want_ds);
	}
	if (sweet_mdp.ssplit_mode != mode) {
		if (mode >= 1u && mode <= 4u) {
			for (uint32_t m = 0; m < 2u; m++) {
				uint32_t lm = MDP_LM(m);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, MDP_BLEND_OPAQUE);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, 0x00ff0000u);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_OP, mode >= 2u ? MDP_BLEND_PREMUL_OVER : MDP_BLEND_OPAQUE);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_ALPHA, 0x00ff0000u);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_OP, mode >= 3u ? MDP_BLEND_PREMUL_OVER : MDP_BLEND_OPAQUE);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_ALPHA, 0x00ff0000u);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_OP, mode >= 4u ? MDP_BLEND_PREMUL_OVER : sweet_mdp.old_lm[m][6]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_ALPHA, mode >= 4u ? 0x00ff0000u : sweet_mdp.old_lm[m][7]);
			}
		} else {
			for (uint32_t m = 0; m < 2u; m++) {
				uint32_t lm = MDP_LM(m);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, sweet_mdp.old_lm[m][0]);
				sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, sweet_mdp.old_lm[m][1]);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_OP, sweet_mdp.old_lm[m][2]);
				sweet_mdp_wr(lm + MDP_LM_BLEND1_ALPHA, sweet_mdp.old_lm[m][3]);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_OP, sweet_mdp.old_lm[m][4]);
				sweet_mdp_wr(lm + MDP_LM_BLEND2_ALPHA, sweet_mdp.old_lm[m][5]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_OP, sweet_mdp.old_lm[m][6]);
				sweet_mdp_wr(lm + MDP_LM_BLEND3_ALPHA, sweet_mdp.old_lm[m][7]);
			}
		}
	}
	sweet_mdp.ssplit_mode = mode;
	sweet_mdp.cur_ctl[0] = ctl0;
	sweet_mdp.cur_ctl[1] = ctl1;
	sweet_mdp.cur_ctl_ext2[0] = ext2_0;
	sweet_mdp.cur_ctl_ext2[1] = ext2_1;
	return MDP_FLUSH_LM01_CTL;
}

static uint32_t
sweet_mdp_ssplit_exit_to_dual(const struct nami_fb_hw_frame *f)
{
	static const uint16_t uregs[7] = {
		SSPP_SRC2, SSPP_YSTRIDE1, SSPP_FORMAT, SSPP_UNPACK, SSPP_OP_MODE, SSPP_UBWC_STATIC, SSPP_FETCH_CONFIG,
	};
	for (uint32_t p = 0; p < 2u; p++) {
		uint32_t b = MDP_VIG(p);
		sweet_mdp_wr(b + SSPP_OUT_SIZE, sweet_mdp.old[p][MR_OUT_SIZE]);
		sweet_mdp_wr(b + SSPP_OUT_XY, sweet_mdp.old[p][MR_OUT_XY]);
		for (uint32_t i = 0; i < 7u; i++) {
			sweet_mdp_wr(b + uregs[i], sweet_mdp.uold[p][i]);
		}
		sweet_mdp_wr(b + SSPP_SRC1, 0);
		sweet_mdp_wr(b + VIG_CSC_10_BASE, 0);
	}
	sweet_mdp.ufmt = false;
	for (uint32_t i = 0; i < MDP_PIPE_COUNT; i++) {
		sweet_mdp.pipe_ubwc[i] = false;
		sweet_mdp.pipe_cfg[i].valid = false;
	}
	(void)sweet_mdp_scale_regs(f->legacy_pa, f->legacy_stride, true, f->legacy_w, f->legacy_h);
	if (f->legacy_ubwc_live) {
		sweet_mdp_scan_addr_frame(f);
	}
	(void)sweet_mdp_ssplit_stage(0, 0, 0, 0, 0, true);
	uint32_t fl = MDP_FLUSH_ALL;
	if (sweet_mdp.dma_used) {
		for (uint32_t d = 0; d < 3u; d++) {
			uint32_t db = MDP_DMA(d);
			sweet_mdp_wr(db + SSPP_MULTIRECT_OPMODE, 0);
			sweet_mdp_wr(db + SSPP_SRC_SIZE, 0);
			sweet_mdp_wr(db + SSPP_OUT_SIZE, 0);
			sweet_mdp_wr(db + SSPP_SRC0, 0);
			sweet_mdp_wr(db + SSPP_SRC1, 0);
		}
		sweet_mdp.dma_used = false;
		sweet_mdp.hw_corners_staged = false;
		fl |= MDP_FLUSH_DMA012;
	}
	return fl;
}

static void
sweet_mdp_vig_csc10(uint32_t b, bool enable, bool full_range, uint8_t csc_std)
{
	uint32_t c = b + VIG_CSC_10_BASE;
	if (!enable) {
		sweet_mdp_wr(c, 0u);
		return;
	}
	static const uint32_t m_601l[5] = {
		0x0254u | (0x0000u << 16), 0x0331u | (0x0254u << 16),
		0x1f37u | (0x1e60u << 16), 0x0254u | (0x0409u << 16), 0x0000u,
	};
	static const uint32_t m_601f[5] = {
		0x0200u | (0x0000u << 16), 0x02ceu | (0x0200u << 16),
		0x1f50u | (0x1e92u << 16), 0x0200u | (0x038bu << 16), 0x0000u,
	};
	static const uint32_t m_709l[5] = {
		0x0254u | (0x0000u << 16), 0x0395u | (0x0254u << 16),
		0x1f92u | (0x1eefu << 16), 0x0254u | (0x0439u << 16), 0x0000u,
	};
	static const uint32_t m_709f[5] = {
		0x0200u | (0x0000u << 16), 0x0326u | (0x0200u << 16),
		0x1fa0u | (0x1f10u << 16), 0x0200u | (0x03b6u << 16), 0x0000u,
	};
	static const uint32_t m_2020l[5] = {
		0x0254u | (0x0000u << 16), 0x035bu | (0x0254u << 16),
		0x1fa0u | (0x1eb3u << 16), 0x0254u | (0x0449u << 16), 0x0000u,
	};
	static const uint32_t m_2020f[5] = {
		0x0200u | (0x0000u << 16), 0x02f3u | (0x0200u << 16),
		0x1facu | (0x1edbu << 16), 0x0200u | (0x03c3u << 16), 0x0000u,
	};
	const uint32_t *m = csc_std == 2u ? (full_range ? m_2020f : m_2020l) :
	    (csc_std == 1u ? (full_range ? m_709f : m_709l) : (full_range ? m_601f : m_601l));
	for (uint32_t i = 0; i < 5u; i++) {
		sweet_mdp_wr(c + 0x04u + 4u * i, m[i]);
	}
	if (full_range) {
		sweet_mdp_wr(c + 0x18u, 0x000003ffu);
		sweet_mdp_wr(c + 0x1cu, 0x000003ffu);
		sweet_mdp_wr(c + 0x20u, 0x000003ffu);
	} else {
		sweet_mdp_wr(c + 0x18u, (0x040u << 16) | 0x3acu);
		sweet_mdp_wr(c + 0x1cu, (0x040u << 16) | 0x3c0u);
		sweet_mdp_wr(c + 0x20u, (0x040u << 16) | 0x3c0u);
	}
	sweet_mdp_wr(c + 0x24u, 0x000003ffu);
	sweet_mdp_wr(c + 0x28u, 0x000003ffu);
	sweet_mdp_wr(c + 0x2cu, 0x000003ffu);
	sweet_mdp_wr(c + 0x30u, full_range ? 0x0000u : 0xffc0u);
	sweet_mdp_wr(c + 0x34u, 0xfe00u);
	sweet_mdp_wr(c + 0x38u, 0xfe00u);
	sweet_mdp_wr(c + 0x3cu, 0u);
	sweet_mdp_wr(c + 0x40u, 0u);
	sweet_mdp_wr(c + 0x44u, 0u);
	sweet_mdp_wr(c, 3u);
}

static void
sweet_mdp_vig_csc10_w30r(uint32_t b, uint16_t gainQ9)
{
	uint32_t c = b + VIG_CSC_10_BASE;
	uint32_t k = (1027u * gainQ9 + 256u) / 512u;
	const uint32_t m_xr10[5] = { k, 0x0000u, k, 0x0000u, k };
	for (uint32_t i = 0; i < 5u; i++) {
		sweet_mdp_wr(c + 0x04u + 4u * i, m_xr10[i]);
	}
	sweet_mdp_wr(c + 0x18u, (0x180u << 16) | 0x37eu);
	sweet_mdp_wr(c + 0x1cu, (0x180u << 16) | 0x37eu);
	sweet_mdp_wr(c + 0x20u, (0x180u << 16) | 0x37eu);
	sweet_mdp_wr(c + 0x24u, 0x000003ffu);
	sweet_mdp_wr(c + 0x28u, 0x000003ffu);
	sweet_mdp_wr(c + 0x2cu, 0x000003ffu);
	sweet_mdp_wr(c + 0x30u, 0xfe80u);
	sweet_mdp_wr(c + 0x34u, 0xfe80u);
	sweet_mdp_wr(c + 0x38u, 0xfe80u);
	sweet_mdp_wr(c + 0x3cu, 0u);
	sweet_mdp_wr(c + 0x40u, 0u);
	sweet_mdp_wr(c + 0x44u, 0u);
	sweet_mdp_wr(c, 1u);
}

static void
sweet_mdp_pipe_cfg(uint32_t p, const struct nami_fb_hw_layer *ly, bool alpha)
{
	bool is_dma = p >= MDP_PIPE_DMA0;
	uint32_t ref = is_dma ? 0u : p;
	uint32_t b = sweet_mdp_pipe_base(p);
	if (is_dma) {
		sweet_mdp_dma_init(p - MDP_PIPE_DMA0);
		sweet_mdp.dma_used = true;
		if (p == MDP_PIPE_DMA2 && sweet_mdp.hw_corners_staged) {
			sweet_mdp_wr(b + SSPP_MULTIRECT_OPMODE, 0);
			sweet_mdp.hw_corners_staged = false;
		}
	}
	bool yuv = (ly->fmt_kind == NAMI_FB_LY_FMT_NV12 || ly->fmt_kind == NAMI_FB_LY_FMT_P010) && !is_dma;
	bool p010 = yuv && (ly->fmt_kind == NAMI_FB_LY_FMT_P010);
	bool w30r = !yuv && (ly->fmt_kind == NAMI_FB_LY_FMT_W30R) && !is_dma;
	bool ubwc = !yuv && !w30r && (ly->ubwc_live != 0);
	uint32_t stride = yuv ? ly->y_stride : (ubwc ? ly->ubwc_data_pitch : ly->bytes_per_row);
	uint32_t uvStride = yuv ? ly->uv_stride : 0u;
	uint32_t meta = ubwc ? ly->ubwc_meta_pitch : 0u;
	uint16_t edrGain = w30r ? (ly->edr_gain_q9 ? ly->edr_gain_q9 : 512u) : 512u;
	if (sweet_mdp.pipe_cfg[p].valid && sweet_mdp.pipe_cfg[p].ubwc == ubwc &&
	    sweet_mdp.pipe_cfg[p].alpha == alpha && sweet_mdp.pipe_cfg[p].isYuv == yuv &&
	    sweet_mdp.pipe_cfg[p].isP010 == p010 && sweet_mdp.pipe_cfg[p].isW30r == w30r &&
	    sweet_mdp.pipe_cfg[p].edrGain == edrGain && sweet_mdp.pipe_cfg[p].yuvFull == (ly->yuv_full != 0) &&
	    sweet_mdp.pipe_cfg[p].yuvStd == ly->yuv_std &&
	    sweet_mdp.pipe_cfg[p].sx == ly->sx && sweet_mdp.pipe_cfg[p].sy == ly->sy &&
	    sweet_mdp.pipe_cfg[p].sw == ly->sw && sweet_mdp.pipe_cfg[p].sh == ly->sh &&
	    sweet_mdp.pipe_cfg[p].dx == ly->dx && sweet_mdp.pipe_cfg[p].dy == ly->dy &&
	    sweet_mdp.pipe_cfg[p].dw == ly->dw && sweet_mdp.pipe_cfg[p].dh == ly->dh &&
	    sweet_mdp.pipe_cfg[p].surf_w == ly->surf_w && sweet_mdp.pipe_cfg[p].surf_h == ly->surf_h &&
	    sweet_mdp.pipe_cfg[p].stride == stride && sweet_mdp.pipe_cfg[p].uvStride == uvStride &&
	    sweet_mdp.pipe_cfg[p].meta == meta) {
		if (yuv) {
			sweet_mdp_wr(b + SSPP_SRC0, ly->iova + ly->y_off);
			sweet_mdp_wr(b + SSPP_SRC1, ly->iova + ly->uv_off);
		} else if (ubwc) {
			sweet_mdp_wr(b + SSPP_SRC0, ly->iova + ly->ubwc_data_off);
			sweet_mdp_wr(b + SSPP_SRC2, ly->iova + ly->ubwc_meta_off);
			sweet_ubwc_st.frames++;
		} else {
			sweet_mdp_wr(b + SSPP_SRC0, ly->iova + ly->offset);
		}
		return;
	}
	sweet_mdp.pipe_cfg[p].valid = true;
	sweet_mdp.pipe_cfg[p].ubwc = ubwc;
	sweet_mdp.pipe_cfg[p].alpha = alpha;
	sweet_mdp.pipe_cfg[p].isYuv = yuv;
	sweet_mdp.pipe_cfg[p].isP010 = p010;
	sweet_mdp.pipe_cfg[p].isW30r = w30r;
	sweet_mdp.pipe_cfg[p].edrGain = edrGain;
	sweet_mdp.pipe_cfg[p].yuvFull = ly->yuv_full != 0;
	sweet_mdp.pipe_cfg[p].yuvStd = ly->yuv_std;
	sweet_mdp.pipe_cfg[p].sx = ly->sx;
	sweet_mdp.pipe_cfg[p].sy = ly->sy;
	sweet_mdp.pipe_cfg[p].sw = ly->sw;
	sweet_mdp.pipe_cfg[p].sh = ly->sh;
	sweet_mdp.pipe_cfg[p].dx = ly->dx;
	sweet_mdp.pipe_cfg[p].dy = ly->dy;
	sweet_mdp.pipe_cfg[p].dw = ly->dw;
	sweet_mdp.pipe_cfg[p].dh = ly->dh;
	sweet_mdp.pipe_cfg[p].surf_w = ly->surf_w;
	sweet_mdp.pipe_cfg[p].surf_h = ly->surf_h;
	sweet_mdp.pipe_cfg[p].stride = stride;
	sweet_mdp.pipe_cfg[p].uvStride = uvStride;
	sweet_mdp.pipe_cfg[p].meta = meta;
	uint32_t base_fmt = (sweet_mdp.uold[ref][2] & ~(3u << 30)) | (alpha ? (1u << 8) : 0u);
	if (yuv) {
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (uvStride << 16) | stride);
		sweet_mdp_wr(b + SSPP_YSTRIDE1, 0);
		sweet_mdp_wr(b + SSPP_SRC0, ly->iova + ly->y_off);
		sweet_mdp_wr(b + SSPP_SRC1, ly->iova + ly->uv_off);
		sweet_mdp_wr(b + SSPP_SRC2, 0);
		sweet_mdp_wr(b + SSPP_FORMAT, p010 ? SSPP_FMT_P010 : SSPP_FMT_NV12);
		sweet_mdp_wr(b + SSPP_UNPACK, p010 ? SSPP_UNPACK_P010 : SSPP_UNPACK_NV12);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[ref][4] & ~1u);
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, sweet_mdp.uold[ref][5]);
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, sweet_mdp.uold[ref][6]);
		sweet_mdp.pipe_ubwc[p] = false;
		sweet_mdp_vig_csc10(b, true, ly->yuv_full != 0, ly->yuv_std);
	} else if (w30r) {
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[ref][MR_YSTRIDE0] & 0xffff0000u) | ly->bytes_per_row);
		sweet_mdp_wr(b + SSPP_YSTRIDE1, 0);
		sweet_mdp_wr(b + SSPP_SRC0, ly->iova + ly->offset);
		sweet_mdp_wr(b + SSPP_SRC1, 0);
		sweet_mdp_wr(b + SSPP_SRC2, 0);
		sweet_mdp_wr(b + SSPP_FORMAT, SSPP_FMT_XRGB2101010);
		sweet_mdp_wr(b + SSPP_UNPACK, SSPP_UNPACK_W30R);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[ref][4] & ~1u);
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, sweet_mdp.uold[ref][5]);
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, sweet_mdp.uold[ref][6]);
		sweet_mdp.pipe_ubwc[p] = false;
		sweet_mdp_vig_csc10_w30r(b, edrGain);
	} else if (ubwc) {
		uint32_t ver = 0;
		uint32_t st = sweet_ubwc_sspp_static(base_fmt, &ver);
		if (!sweet_mdp.pipe_ubwc[p]) {
			sweet_ubwc_mdss_setup(ver);
			sweet_ubwc_err_clear(p);
			sweet_ubwc_st.switches++;
		}
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[ref][MR_YSTRIDE0] & 0xffff0000u) | ly->ubwc_data_pitch);
		sweet_mdp_wr(b + SSPP_YSTRIDE1, (sweet_mdp.uold[ref][1] & 0xffff0000u) | ly->ubwc_meta_pitch);
		sweet_mdp_wr(b + SSPP_SRC0, ly->iova + ly->ubwc_data_off);
		sweet_mdp_wr(b + SSPP_SRC1, 0);
		sweet_mdp_wr(b + SSPP_SRC2, ly->iova + ly->ubwc_meta_off);
		sweet_mdp_wr(b + SSPP_FORMAT, base_fmt | (2u << 30));
		sweet_mdp_wr(b + SSPP_UNPACK, 0x03010002u);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[ref][4] | 1u);
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, st);
		const struct nami_mdss_profile *prof = sweet_mdss_profile();
		uint32_t hbb = (prof != NULL && prof->ubwc_hbb >= 13u) ? prof->ubwc_hbb : 14u;
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, 0x87u | ((uint32_t)(hbb - 13u) << 18));
		sweet_mdp.pipe_ubwc[p] = true;
		sweet_ubwc_st.frames++;
		if (!is_dma) {
			sweet_mdp_vig_csc10(b, false, false, 0u);
		}
	} else {
		sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[ref][MR_YSTRIDE0] & 0xffff0000u) | ly->bytes_per_row);
		sweet_mdp_wr(b + SSPP_YSTRIDE1, sweet_mdp.uold[ref][1]);
		sweet_mdp_wr(b + SSPP_SRC0, ly->iova + ly->offset);
		sweet_mdp_wr(b + SSPP_SRC1, 0);
		sweet_mdp_wr(b + SSPP_SRC2, 0);
		sweet_mdp_wr(b + SSPP_FORMAT, base_fmt);
		sweet_mdp_wr(b + SSPP_UNPACK, sweet_mdp.uold[ref][3]);
		sweet_mdp_wr(b + SSPP_OP_MODE, sweet_mdp.uold[ref][4] & ~1u);
		sweet_mdp_wr(b + SSPP_UBWC_STATIC, sweet_mdp.uold[ref][5]);
		sweet_mdp_wr(b + SSPP_FETCH_CONFIG, sweet_mdp.uold[ref][6]);
		sweet_mdp.pipe_ubwc[p] = false;
		if (!is_dma) {
			sweet_mdp_vig_csc10(b, false, false, 0u);
		}
	}
	uint32_t src_sz = (ly->sh << 16) | ly->sw;
	uint32_t uv_sz = ((ly->sh >> 1) << 16) | (ly->sw >> 1);
	uint32_t dst_sz = (ly->dh << 16) | ly->dw;
	sweet_mdp_wr(b + SSPP_SRC_IMG, (ly->surf_h << 16) | ly->surf_w);
	sweet_mdp_wr(b + SSPP_SRC_XY, (ly->sy << 16) | ly->sx);
	sweet_mdp_wr(b + SSPP_SRC_SIZE, src_sz);
	sweet_mdp_wr(b + SSPP_OUT_XY, (ly->dy << 16) | ly->dx);
	sweet_mdp_wr(b + SSPP_OUT_SIZE, dst_sz);
	for (uint32_t c = 0; c < 3u; c++) {
		sweet_mdp_wr(b + SSPP_PE(c, 0), 0);
		sweet_mdp_wr(b + SSPP_PE(c, 1), 0);
		sweet_mdp_wr(b + SSPP_PE(c, 2), (yuv && c == 1u) ? uv_sz : src_sz);
	}
	if (is_dma) {
		return;
	}
	if (!yuv && ly->sw == ly->dw && ly->sh == ly->dh) {
		sweet_mdp_wr(b + QS_OP_MODE, 0);
	} else {
		uint64_t step_x = ((1ULL << 21) * ly->sw + ly->dw / 2u) / ly->dw;
		uint64_t step_y = ((1ULL << 21) * ly->sh + ly->dh / 2u) / ly->dh;
		uint32_t op = 1u | (3u << 16) | (1u << 31);
		if (yuv) {
			op |= (1u << 12) | (3u << 24);
		} else {
			op |= (1u << 14);
			if (!w30r && (alpha || (base_fmt & (1u << 8)))) {
				op |= (1u << 10) | (1u << 29);
			}
		}
		sweet_mdp_wr(b + QS_STEP_Y_H, (uint32_t)step_x & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_UV_H, (uint32_t)(yuv ? (step_x >> 1) : step_x) & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_Y_V, (uint32_t)step_y & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_UV_V, (uint32_t)(yuv ? (step_y >> 1) : step_y) & 0xffffffu);
		sweet_mdp_wr(b + QS_INIT_Y_H, 0);
		sweet_mdp_wr(b + QS_INIT_UV_H, 0);
		sweet_mdp_wr(b + QS_INIT_Y_V, 0);
		sweet_mdp_wr(b + QS_INIT_UV_V, 0);
		sweet_mdp_wr(b + QS_PRELOAD, 0x03040304u);
		sweet_mdp_wr(b + QS_SRC_SIZE, src_sz);
		sweet_mdp_wr(b + QS_SRC_SIZE_UV, yuv ? uv_sz : src_sz);
		sweet_mdp_wr(b + QS_DST_SIZE, dst_sz);
		sweet_mdp_wr(b + QS_OP_MODE, op);
	}
}

static uint32_t
sweet_mdp_stage_layers(const struct nami_fb_hw_frame *f, struct nami_fb_hw_flip_out *out)
{
	uint32_t nl = f->nl;
	uint32_t ctl0 = 0x01000000u, ctl1 = 0x01000000u;
	uint32_t ext2_0 = 0u, ext2_1 = 0u, fmask = 0u;
	uint32_t ndma = 0u, nvig = 0u;
	for (uint32_t i = 0; i < nl; i++) {
		const struct nami_fb_hw_layer *li = &f->ly[i];
		uint32_t pi = li->pipe;
		sweet_mdp_pipe_cfg(pi, li, i > 0u);
		uint32_t st = 2u + i;
		if (li->dx < sweet_mdp_lm_half) {
			ctl0 |= sweet_mdp_ctl_stage_bits(pi, st);
			ext2_0 |= sweet_mdp_ctl_ext2_bits(pi, st);
		}
		if (li->dx + li->dw > sweet_mdp_lm_half) {
			ctl1 |= sweet_mdp_ctl_stage_bits(pi, st);
			ext2_1 |= sweet_mdp_ctl_ext2_bits(pi, st);
		}
		fmask |= sweet_mdp_pipe_flush(pi);
		if (pi >= MDP_PIPE_DMA0) {
			ndma++;
		} else {
			nvig++;
		}
	}
	uint32_t stage_mode = nl;
	bool hw_c = f->corners.enable && nl >= 1u && nl <= 2u;
	for (uint32_t i = 0; hw_c && i < nl; i++) {
		if (f->ly[i].pipe == MDP_PIPE_DMA2) {
			hw_c = false;
		}
	}
	if (hw_c) {
		uint32_t b = MDP_DMA(2);
		if (!sweet_mdp.hw_corners_staged) {
			sweet_mdp_dma_init(2);
			sweet_mdp.dma_used = true;
			uint32_t cw = f->corners.w, ch = f->corners.h, ce = f->corners.ext;
			uint32_t csz = (ce << 16) | cw;
			uint32_t fmt = (sweet_mdp.uold[0][2] & ~(3u << 30)) | (1u << 8);
			uint32_t unp = sweet_mdp.uold[0][3];
			uint32_t op = sweet_mdp.uold[0][4] & ~1u;
			sweet_mdp_wr(b + SSPP_YSTRIDE0, (f->corners.stride << 16) | f->corners.stride);
			sweet_mdp_wr(b + SSPP_YSTRIDE1, 0);
			sweet_mdp_wr(b + SSPP_SRC0, f->corners.pa);
			sweet_mdp_wr(b + SSPP_SRC1, f->corners.pa + f->corners.bot_off);
			sweet_mdp_wr(b + SSPP_SRC2, 0);
			sweet_mdp_wr(b + SSPP_SRC3, 0);
			sweet_mdp_wr(b + SSPP_SRC_IMG, csz);
			sweet_mdp_wr(b + SSPP_SRC_XY, 0);
			sweet_mdp_wr(b + SSPP_SRC_SIZE, csz);
			sweet_mdp_wr(b + SSPP_OUT_XY, 0);
			sweet_mdp_wr(b + SSPP_OUT_SIZE, csz);
			sweet_mdp_wr(b + SSPP_FORMAT, fmt);
			sweet_mdp_wr(b + SSPP_UNPACK, unp);
			sweet_mdp_wr(b + SSPP_OP_MODE, op);
			sweet_mdp_wr(b + SSPP_UBWC_STATIC, sweet_mdp.uold[0][5]);
			sweet_mdp_wr(b + SSPP_FETCH_CONFIG, sweet_mdp.uold[0][6]);
			for (uint32_t c = 0; c < 3u; c++) {
				sweet_mdp_wr(b + SSPP_PE(c, 0), 0);
				sweet_mdp_wr(b + SSPP_PE(c, 1), 0);
				sweet_mdp_wr(b + SSPP_PE(c, 2), csz);
			}
			sweet_mdp_wr(b + SSPP_SRC_XY_REC1, 0);
			sweet_mdp_wr(b + SSPP_SRC_SIZE_REC1, csz);
			sweet_mdp_wr(b + SSPP_OUT_XY_REC1, (ch - ce) << 16);
			sweet_mdp_wr(b + SSPP_OUT_SIZE_REC1, csz);
			sweet_mdp_wr(b + SSPP_FORMAT_REC1, fmt);
			sweet_mdp_wr(b + SSPP_UNPACK_REC1, unp);
			sweet_mdp_wr(b + SSPP_OP_MODE_REC1, op);
			sweet_mdp_wr(b + SSPP_MULTIRECT_OPMODE, 0x7u);
			sweet_mdp.pipe_ubwc[MDP_PIPE_DMA2] = false;
			sweet_mdp.pipe_cfg[MDP_PIPE_DMA2].valid = false;
			sweet_mdp.hw_corners_staged = true;
			fmask |= MDP_FLUSH_DMA2;
		}
		uint32_t st0 = 2u + nl;
		uint32_t st1 = 3u + nl;
		uint32_t cbits = sweet_mdp_ctl_ext2_bits(MDP_PIPE_DMA2, st0) |
		    sweet_mdp_ctl_ext2_rec1_bits(MDP_PIPE_DMA2, st1);
		ext2_0 |= cbits;
		ext2_1 |= cbits;
		stage_mode = nl + 2u;
		if (out != NULL) {
			out->hw_corners_used = true;
		}
	} else if (sweet_mdp.hw_corners_staged) {
		sweet_mdp_wr(MDP_DMA(2) + SSPP_MULTIRECT_OPMODE, 0);
		sweet_mdp.hw_corners_staged = false;
		fmask |= MDP_FLUSH_DMA2;
	}
	fmask |= sweet_mdp_ssplit_stage(stage_mode, ctl0, ctl1, ext2_0, ext2_1, true);
	bool has_p010 = false;
	for (uint32_t i = 0; i < nl; i++) {
		const struct nami_fb_hw_layer *li = &f->ly[i];
		if (li->pipe < MDP_PIPE_DMA0) {
			if (li->fmt_kind == NAMI_FB_LY_FMT_NV12 || li->fmt_kind == NAMI_FB_LY_FMT_P010) {
				if (out != NULL) {
					out->vig_yuv_cnt++;
				}
				if (li->fmt_kind == NAMI_FB_LY_FMT_P010) {
					if (out != NULL) {
						out->vig_p010_cnt++;
					}
					has_p010 = true;
				}
			} else if (li->fmt_kind == NAMI_FB_LY_FMT_W30R) {
				if (out != NULL) {
					out->vig_p010_cnt++;
					if (li->edr_active != 0) {
						out->edr_seen = true;
					}
					if (li->sw != li->dw || li->sh != li->dh) {
						out->vig_scale_cnt++;
					}
				}
				has_p010 = true;
			} else if (li->sw != li->dw || li->sh != li->dh) {
				if (out != NULL) {
					out->vig_scale_cnt++;
				}
			}
		}
	}
	if (sweet_mdp_dither_mode == 1u) {
		sweet_mdp_pp_dither_apply(true);
	} else if (sweet_mdp_dither_mode == 2u) {
		sweet_mdp_pp_dither_apply(has_p010);
	} else {
		sweet_mdp_pp_dither_apply(false);
	}
	if (out != NULL) {
		out->dma_cnt = ndma;
		out->vig_cnt = nvig;
	}
	return fmask;
}

/* --------------------------------------------------------------------------
 * Direct scanout HW ops (enter / flip / check_latch / leave / 5s stats)
 * -------------------------------------------------------------------------- */

static bool
mdss_scanout_enter(__unused void *ctx, const struct nami_fb_hw_frame *frame,
    struct nami_fb_hw_flip_out *out)
{
	if (frame == NULL || !sweet_mdp_lock_ready()) {
		return false;
	}
	nami_kpi_mtx_lock(sweet_mdp.lock);
	bool ok = sweet_mdp_take("scanout");
	if (ok) {
		sweet_mdp.scan = true;
		uint32_t mode = (frame->nl >= 1u && frame->nl <= NAMI_FB_HW_MAX_LAYERS) ? frame->nl : 0u;
		if (mode >= 1u) {
			uint32_t f = sweet_mdp_stage_layers(frame, out);
			sweet_mdp_flush(mode == 3u ? "scanout ssplit3" :
			    mode == 2u ? "scanout ssplit2" : "scanout ssplit1", f);
			if (out != NULL) {
				out->flush_mask = f;
			}
		} else if (!sweet_mdp_scale_regs(frame->legacy_pa, frame->legacy_stride, true,
		    frame->legacy_w, frame->legacy_h)) {
			sweet_mdp_restore_locked("scanout geometry refused");
			ok = false;
		} else {
			if (frame->legacy_ubwc_live) {
				sweet_mdp_scan_addr_frame(frame);
			}
			sweet_mdp_flush("scanout on", MDP_FLUSH_VIG01);
			if (out != NULL) {
				out->flush_mask = MDP_FLUSH_VIG01;
			}
		}
	}
	nami_kpi_mtx_unlock(sweet_mdp.lock);
	return ok;
}

static void
mdss_scanout_flip(__unused void *ctx, const struct nami_fb_hw_frame *frame,
    struct nami_fb_hw_flip_out *out)
{
	if (frame == NULL) {
		return;
	}
	uint32_t fmask = MDP_FLUSH_VIG01;
	if (frame->nl >= 1u && frame->nl <= NAMI_FB_HW_MAX_LAYERS) {
		fmask = sweet_mdp_stage_layers(frame, out);
	} else if (sweet_mdp.ssplit_mode != 0) {
		fmask = sweet_mdp_ssplit_exit_to_dual(frame);
	} else if (frame->legacy_ubwc_live || sweet_mdp.ufmt) {
		sweet_mdp_scan_addr_frame(frame);
	} else {
		sweet_mdp_wr(MDP_VIG(0) + SSPP_SRC0, frame->legacy_pa);
		sweet_mdp_wr(MDP_VIG(1) + SSPP_SRC0, frame->legacy_pa);
	}
	uint64_t vn = sweet_virq_n;
	uint32_t fc = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, fmask | (frame->cm_flush_pcc ? MDP_FLUSH_DSPP01 : 0u));
	if (out != NULL) {
		out->flush_mask = fmask;
		out->frame_count = fc;
		out->virq_n = vn;
	}
}

static bool
mdss_scanout_check_latch(__unused void *ctx, uint32_t flip_frame, uint32_t flush_mask,
    uint64_t flip_virq_n, uint32_t *frames_out, bool *bits_clear_out)
{
	uint32_t frames = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT) - flip_frame;
	uint32_t chkMask = flush_mask ? flush_mask : MDP_FLUSH_VIG01;
	bool bits = (sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) & chkMask) == 0;
	bool vsyncPassed = sweet_scan_latch_irq != 0 && sweet_vsync_irq == 1 &&
	    sweet_virq_n != flip_virq_n;
	if (frames_out != NULL) {
		*frames_out = frames;
	}
	if (bits_clear_out != NULL) {
		*bits_clear_out = bits;
	}
	return frames >= 2u || ((frames >= 1u || vsyncPassed) && bits);
}

static void
mdss_scanout_leave(__unused void *ctx, const char *why, bool was_geom)
{
	if (!sweet_mdp_lock_ready()) {
		return;
	}
	nami_kpi_mtx_lock(sweet_mdp.lock);
	if (was_geom && sweet_mdp.active && sweet_mdp.scan) {
		sweet_mdp_restore_locked(why);
	}
	nami_kpi_mtx_unlock(sweet_mdp.lock);
}

static bool
mdss_scanout_is_ssplit(__unused void *ctx)
{
	return sweet_mdp.ssplit_mode != 0;
}

static void
mdss_scanout_5s_stats(__unused void *ctx, uint32_t *ubwc_skipped_io, uint32_t *ubwc_corners_io,
    uint32_t *ssplit_mode_out, uint32_t *ds_mode_out, bool *ds_on_out, uint32_t *ds_sw_out)
{
	if (nami_surface_scan_mod_boot() != 0) {
		uint32_t skipped = ubwc_skipped_io != NULL ? *ubwc_skipped_io : 0u;
		uint32_t corners = ubwc_corners_io != NULL ? *ubwc_corners_io : 0u;
		if (sweet_ubwc_st.frames != 0 || skipped != 0) {
			uint32_t e[2], nw[2], ch[2];
			char d[2][48];
			for (uint32_t p = 0; p < 2u; p++) {
				e[p] = sweet_mdp_rd(MDP_VIG(p) + SSPP_UBWC_ERROR);
				bool had = sweet_ubwc_err.did[p];
				nw[p] = had ? (e[p] & ~sweet_ubwc_err.base[p]) : 0u;
				ch[p] = (had && sweet_ubwc_err.clr[p] >= 2u) ? (e[p] ^ sweet_ubwc_err.base[p]) : 0u;
				(void)sweet_ubwc_err_dec(nw[p], d[p], sizeof(d[p]));
				if (nw[p] == 0) {
					d[p][0] = 0;
				}
			}
			printf("SWEET SCANOUT: 5s ubwc: frames %u linear %u switches %u not-presented %u corners-skipped %u | error vig0 %#x vig1 %#x\n",
			    sweet_ubwc_st.frames, sweet_ubwc_st.linear, sweet_ubwc_st.switches, skipped, corners, e[0], e[1]);
			printf("SWEET SCANOUT: 5s ubwc err: vig0 raw %#x new %#x%s chg %#x clr %s | vig1 raw %#x new %#x%s chg %#x clr %s\n",
			    e[0], nw[0], d[0], ch[0], sweet_ubwc_clr_name[sweet_ubwc_err.clr[0] & 3u],
			    e[1], nw[1], d[1], ch[1], sweet_ubwc_clr_name[sweet_ubwc_err.clr[1] & 3u]);
			if (sweet_mdp.dma_used) {
				uint32_t ed0 = sweet_mdp_rd(MDP_DMA(0) + SSPP_UBWC_ERROR);
				uint32_t ed1 = sweet_mdp_rd(MDP_DMA(1) + SSPP_UBWC_ERROR);
				uint32_t ed2 = sweet_mdp_rd(MDP_DMA(2) + SSPP_UBWC_ERROR);
				if (ed0 != 0 || ed1 != 0 || ed2 != 0 || (sweet_mdp_layers & 4u)) {
					printf("SWEET SCANOUT: 5s ubwc dma err: dma0 %#x dma1 %#x dma2 %#x\n", ed0, ed1, ed2);
				}
				sweet_ubwc_err_clear(MDP_PIPE_DMA0);
				sweet_ubwc_err_clear(MDP_PIPE_DMA1);
				sweet_ubwc_err_clear(MDP_PIPE_DMA2);
			}
			if (sweet_mdp.usaved) {
				sweet_ubwc_err_clear(0);
				sweet_ubwc_err_clear(1);
			}
			sweet_ubwc_st.frames = sweet_ubwc_st.linear = sweet_ubwc_st.switches = 0;
			if (ubwc_skipped_io != NULL) {
				*ubwc_skipped_io = 0;
			}
			if (ubwc_corners_io != NULL) {
				*ubwc_corners_io = 0;
			}
		}
	}
	if (ssplit_mode_out != NULL) {
		*ssplit_mode_out = sweet_mdp.ssplit_mode;
	}
	if (ds_mode_out != NULL) {
		*ds_mode_out = sweet_mdp_ds_mode;
	}
	if (ds_on_out != NULL) {
		*ds_on_out = sweet_mdp.ds_on;
	}
	if (ds_sw_out != NULL) {
		*ds_sw_out = sweet_mdp.ds_switches;
	}
}

/* --------------------------------------------------------------------------
 * Color management (DSPP0/DSPP1 3x3 PCC, 1116)
 * -------------------------------------------------------------------------- */

static uint32_t
mdss_cm_enc(int32_t c, uint32_t neg, uint32_t *clamped)
{
	if (c >= 0) {
		return (uint32_t)c;
	}
	switch (neg) {
	case 1:
		return (uint32_t)c;
	case 2:
		return (1u << 17) | ((uint32_t)(-c) & 0x1ffffu);
	default:
		if (clamped != NULL) {
			(*clamped)++;
		}
		return 0;
	}
}

static bool
mdss_cm_write(__unused void *ctx, bool enable, const int32_t c[9], bool swap, uint32_t neg, uint32_t *clamped_out)
{
	if (sweet_mdss_profile() == NULL) {
		return false;
	}
	uint32_t enc[9], clamped = 0;
	for (uint32_t i = 0; i < 9u; i++) {
		enc[i] = mdss_cm_enc(c[i], neg, &clamped);
	}
	for (uint32_t n = 0; n < 2u; n++) {
		uint32_t b = MDP_DSPP(n) + DSPP_PCC;
		if (!enable) {
			sweet_mdp_wr(b, 0);
			continue;
		}
		for (uint32_t p = 0; p < 3u; p++) {
			sweet_mdp_wr(b + 0x4u + 4u * p, 0);
			for (uint32_t k = 0; k < 7u; k++) {
				sweet_mdp_wr(b + 0x34u + 0xcu * k + 4u * p, 0);
			}
		}
		for (uint32_t o = 0; o < 3u; o++) {
			for (uint32_t i = 0; i < 3u; i++) {
				uint32_t off = swap ? (0x10u + 4u * i + 0xcu * o) : (0x10u + 4u * o + 0xcu * i);
				sweet_mdp_wr(b + off, enc[3u * o + i]);
			}
		}
		sweet_mdp_wr(b, 1u);
	}
	if (clamped_out != NULL) {
		*clamped_out = clamped;
	}
	return true;
}

static void
mdss_cm_lone_flush(__unused void *ctx)
{
	sweet_mdp_wr(MDP_CTL(0) + MDP_CTL_FLUSH, sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH) | MDP_FLUSH_DSPP01);
}

static void
mdss_cm_check_flush(__unused void *ctx, uint32_t *ctl_flush_out, uint32_t *pcc0_en_out, uint32_t *pcc1_en_out)
{
	if (ctl_flush_out != NULL) {
		*ctl_flush_out = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH);
	}
	if (pcc0_en_out != NULL) {
		*pcc0_en_out = sweet_mdp_rd(MDP_DSPP(0) + DSPP_PCC);
	}
	if (pcc1_en_out != NULL) {
		*pcc1_en_out = sweet_mdp_rd(MDP_DSPP(1) + DSPP_PCC);
	}
}

static void
mdss_cm_dump(__unused void *ctx, const char *why)
{
	for (uint32_t n = 0; n < 2u; n++) {
		uint32_t b = MDP_DSPP(n), p = b + DSPP_PCC, g = b + DSPP_GC, nz = 0;
		for (uint32_t o = 0x34u; o < 0x88u; o += 4u) {
			nz += sweet_mdp_rd(p + o) != 0;
		}
		printf("SWEET CM: dump (%s) DSPP%u @%#x: PCC en %x const %x %x %x | coef +10.. %x %x %x %x %x %x %x %x %x | "
		    "2nd-order non-zero %u | GC en %x idx %x %x %x swap %x | IGC op %x dither %x | PA op %x | gamut op %x\n",
		    why, n, b, sweet_mdp_rd(p), sweet_mdp_rd(p + 0x4u), sweet_mdp_rd(p + 0x8u), sweet_mdp_rd(p + 0xcu),
		    sweet_mdp_rd(p + 0x10u), sweet_mdp_rd(p + 0x14u), sweet_mdp_rd(p + 0x18u), sweet_mdp_rd(p + 0x1cu),
		    sweet_mdp_rd(p + 0x20u), sweet_mdp_rd(p + 0x24u), sweet_mdp_rd(p + 0x28u), sweet_mdp_rd(p + 0x2cu),
		    sweet_mdp_rd(p + 0x30u), nz, sweet_mdp_rd(g), sweet_mdp_rd(g + 0x8u), sweet_mdp_rd(g + 0x10u),
		    sweet_mdp_rd(g + 0x18u), sweet_mdp_rd(g + 0x1cu), sweet_mdp_rd(b), sweet_mdp_rd(b + 0x82cu),
		    sweet_mdp_rd(b + 0x800u), sweet_mdp_rd(b + 0x1000u));
	}
	char t[160];
	size_t o = 0;
	for (uint32_t r = MDP_DSPP_TOP; r < MDP_DSPP_TOP + 0x80u && o + 16u < sizeof(t); r += 4u) {
		uint32_t v = sweet_mdp_rd(r);
		if (v != 0) {
			int k = snprintf(t + o, sizeof(t) - o, " +%x=%x", r - MDP_DSPP_TOP, v);
			if (k > 0) {
				o += (size_t)k;
			}
		}
	}
	printf("SWEET CM: dump (%s) CTL0 layer0 %x layer1 %x top %x flush %x | DSPP top:%s\n", why,
	    sweet_mdp_rd(MDP_CTL(0) + 0x0u), sweet_mdp_rd(MDP_CTL(0) + 0x4u), sweet_mdp_rd(MDP_CTL(0) + 0x14u),
	    sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH), o ? t : " (all zero)");
}

/* --------------------------------------------------------------------------
 * Diagnostic `p mdp ...` commands (dump, smmu, wb proof, tests, restore)
 * -------------------------------------------------------------------------- */

static void
sweet_mdp_block(const char *name, uint32_t base, uint32_t len)
{
	char line[200];
	int n = snprintf(line, sizeof(line), "SWEET MDP: %s +%05x:", name, base), k = 0, lines = 0;
	for (uint32_t o = 0; o < len; o += 4u) {
		uint32_t v = sweet_mdp_rd(base + o);
		if (v == 0) {
			continue;
		}
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %x=%x", o, v);
		if (++k == 8) {
			printf("%s\n", line);
			lines++;
			n = snprintf(line, sizeof(line), "SWEET MDP: %s  ", name);
			k = 0;
		}
	}
	if (k != 0 || lines == 0) {
		printf("%s%s\n", line, k == 0 ? " (all zero)" : "");
	}
}

static void
sweet_mdp_dump(void)
{
	printf("SWEET MDP: dump: mdss %08x intf1 frames %u ctl0 flush %x\n", sweet_mdp_rd(0),
	    sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT), sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH));
	sweet_mdp_block("mdss", 0, 0x60u);
	sweet_mdp_block("top", 0x1000u, 0x494u);
	for (uint32_t c = 0; c < 4u; c++) {
		uint32_t b = MDP_CTL(c);
		printf("SWEET MDP: ctl%u: layer %x %x %x %x ext2 %x %x top %x flush %x dsc %x intf %x\n", c, sweet_mdp_rd(b),
		    sweet_mdp_rd(b + 4u), sweet_mdp_rd(b + 8u), sweet_mdp_rd(b + 0xcu),
		    sweet_mdp_rd(b + MDP_CTL_LAYER_EXT2(0)), sweet_mdp_rd(b + MDP_CTL_LAYER_EXT2(1)),
		    sweet_mdp_rd(b + 0x14u), sweet_mdp_rd(b + MDP_CTL_FLUSH), sweet_mdp_rd(b + 0xe8u), sweet_mdp_rd(b + 0xf4u));
	}
	sweet_mdp_block("ctl0", MDP_CTL(0), 0x1e4u);
	sweet_mdp_block("vig0", MDP_VIG(0), 0x1f8u);
	sweet_mdp_block("vig0.qseed", MDP_VIG(0) + QSEED, 0xa0u);
	sweet_mdp_block("vig1", MDP_VIG(1), 0x1f8u);
	sweet_mdp_block("vig1.qseed", MDP_VIG(1) + QSEED, 0xa0u);
	for (uint32_t d = 0; d < 3u; d++) {
		uint32_t b = MDP_DMA(d);
		printf("SWEET MDP: dma%u: size %x xy %x out %x addr %x stride %x fmt %x\n", d, sweet_mdp_rd(b + SSPP_SRC_SIZE),
		    sweet_mdp_rd(b + SSPP_SRC_XY), sweet_mdp_rd(b + SSPP_OUT_SIZE), sweet_mdp_rd(b + SSPP_SRC0),
		    sweet_mdp_rd(b + SSPP_YSTRIDE0), sweet_mdp_rd(b + SSPP_FORMAT));
	}
	sweet_mdp_block("lm0", MDP_LM(0), 0x320u);
	sweet_mdp_block("lm1", MDP_LM(1), 0x320u);
	sweet_mdp_block("ds_top", MDP_DS_TOP, 0x18u);
	sweet_mdp_block("ds0", MDP_DS(0), 0xa0u);
	sweet_mdp_block("ds1", MDP_DS(1), 0xa0u);
	sweet_mdp_block("pp0", MDP_PP(0), 0xd4u);
	sweet_mdp_block("pp1", MDP_PP(1), 0xd4u);
	sweet_mdp_block("dsc0", MDP_DSC(0), 0x140u);
	sweet_mdp_block("dsc1", MDP_DSC(1), 0x140u);
	sweet_mdp_block("intf1", SWEET_INTF1, 0x2b8u);
}

static volatile uint32_t *
sweet_smmu_reg(uint64_t pa)
{
	uint64_t page = pa & ~0xfffULL;
	for (uint32_t i = 0; i < 6u; i++) {
		if (sweet_mdp.smmu_va[i] == 0) {
			sweet_mdp.smmu_va[i] = nami_kpi_io_map(page, 0x1000,
			    NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
			sweet_mdp.smmu_pa[i] = page;
		}
		if (sweet_mdp.smmu_va[i] != 0 && sweet_mdp.smmu_pa[i] == page) {
			return (volatile uint32_t *)(uintptr_t)(sweet_mdp.smmu_va[i] + (pa & 0xfffu));
		}
	}
	return NULL;
}

static uint32_t
sweet_smmu_rd(uint64_t pa)
{
	volatile uint32_t *r = sweet_smmu_reg(pa);
	uint32_t v = r != NULL ? *r : 0xdeadbeefu;
	__asm__ volatile ("dmb oshld" ::: "memory");
	return v;
}

static bool
sweet_smmu_desc(uint64_t pa, uint64_t *out)
{
	vm_offset_t va = nami_kpi_io_map(pa & ~0xfffULL, 0x1000, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_READONLY);
	if (va == 0) {
		return false;
	}
	*out = *(volatile uint64_t *)(uintptr_t)(va + (pa & 0xff8u));
	nami_kpi_io_unmap(va, 0x1000);
	return true;
}

static void
sweet_smmu_walk(uint64_t cb, uint64_t iova)
{
	uint32_t tcr = sweet_smmu_rd(cb + 0x30u), t0sz = tcr & 0x3fu;
	uint64_t table = ((uint64_t)sweet_smmu_rd(cb + 0x24u) << 32 | sweet_smmu_rd(cb + 0x20u)) &
	    0x0000fffffffff000ULL;
	if (((tcr >> 14) & 3u) != 0 || t0sz < 16u || t0sz > 39u) {
		printf("SWEET MDP: smmu walk: TCR %#x not a 4 KB-granule stage 1 handled here\n", tcr);
		return;
	}
	for (uint32_t level = t0sz >= 34u ? 2u : (t0sz >= 25u ? 1u : 0u); level <= 3u; level++) {
		uint32_t shift = 39u - 9u * level;
		uint64_t d = 0, at = table + 8u * ((iova >> shift) & 0x1ffu);
		if (!sweet_smmu_desc(at, &d)) {
			printf("SWEET MDP: smmu walk: table page %#llx not mappable\n", at);
			return;
		}
		printf("SWEET MDP: smmu walk %#llx L%u [%#llx] = %#llx\n", iova, level, at, d);
		if (!(d & 1u) || level == 3u || !(d & 2u)) {
			return;
		}
		table = d & 0x0000fffffffff000ULL;
	}
}

static void
sweet_mdp_smmu(bool walk)
{
	uint32_t mdp_sid = 0, mdp_mask = 0;
	if (!nami_mdss_resolve_mdp_stream(sweet_mdss_profile(), &mdp_sid, &mdp_mask)) {
		printf("SWEET MDP: smmu: no matching display.mdss profile\n");
		return;
	}
	uint64_t g0 = sweet_fb_board_pa(NAMI_PA_APPS_SMMU);
	if (g0 == 0) {
		printf("SWEET MDP: missing apps_smmu board address\n");
		return;
	}
	uint32_t id0 = sweet_smmu_rd(g0 + 0x20u), id1 = sweet_smmu_rd(g0 + 0x24u);
	uint32_t nsmr = id0 & 0xffu, ncb = id1 & 0xffu, psize = (id1 >> 31) ? 0x10000u : 0x1000u;
	uint32_t npage = 1u << (((id1 >> 28) & 7u) + 1u), valid = 0, hits = 0;
	printf("SWEET MDP: smmu: cr0 %x idr0 %x idr1 %x: %u SMRs, %u banks, page %#x, banks at +%#x (mdp sid %#x mask %#x)\n",
	    sweet_smmu_rd(g0), id0, id1, nsmr, ncb, psize, npage * psize, mdp_sid, mdp_mask);
	for (uint32_t i = 0; i < nsmr && i < 128u; i++) {
		uint32_t smr = sweet_smmu_rd(g0 + 0x800u + 4u * i);
		if (!(smr >> 31)) {
			continue;
		}
		valid++;
		uint32_t id = smr & 0x7fffu, mask = (smr >> 16) & 0x7fffu;
		if (((id ^ mdp_sid) & ~(mask | mdp_mask) & 0x7ffeu) != 0) {
			continue;
		}
		hits++;
		uint32_t s2cr = sweet_smmu_rd(g0 + 0xc00u + 4u * i), type = (s2cr >> 16) & 3u, cb = s2cr & 0xffu;
		printf("SWEET MDP: smmu: SMR%u %#x (id %#x mask %#x) S2CR %#x (%s, bank %u)\n", i, smr, id, mask, s2cr,
		    type == 0 ? "translate" : (type == 1 ? "bypass" : "fault"), cb);
		if (type != 0 || cb >= ncb) {
			continue;
		}
		uint64_t b = g0 + (uint64_t)(npage + cb) * psize;
		uint32_t sctlr = sweet_smmu_rd(b);
		printf("SWEET MDP: smmu: bank %u CBAR %#x CBA2R %#x SCTLR %#x (M %u) TCR %#x TCR2 %#x TTBR0 %08x%08x MAIR0 %#x "
		    "FSR %#x FAR %08x%08x\n", cb, sweet_smmu_rd(g0 + psize + 4u * cb),
		    sweet_smmu_rd(g0 + psize + 0x800u + 4u * cb), sctlr, sctlr & 1u, sweet_smmu_rd(b + 0x30u),
		    sweet_smmu_rd(b + 0x10u), sweet_smmu_rd(b + 0x24u), sweet_smmu_rd(b + 0x20u),
		    sweet_smmu_rd(b + 0x38u), sweet_smmu_rd(b + 0x58u), sweet_smmu_rd(b + 0x64u),
		    sweet_smmu_rd(b + 0x60u));
		if (walk && (sctlr & 1u)) {
			sweet_smmu_walk(b, sweet_fb_board_pa(NAMI_PA_SPLASH_FB));
		}
	}
	printf("SWEET MDP: smmu: %u valid SMRs, %u take MDP streams\n", valid, hits);
}

static bool
sweet_mdp_test(void)
{
	uint32_t w = (sweet_mdp.old[0][MR_OUT_SIZE] & 0xffffu) + (sweet_mdp.old[1][MR_OUT_SIZE] & 0xffffu);
	uint32_t h = sweet_mdp.old[0][MR_OUT_SIZE] >> 16;
	uint32_t stride = sweet_mdp.old[0][MR_YSTRIDE0] & 0xffffu;
	uint64_t test_pa = sweet_fb_board_pa(NAMI_PA_MDSS_CARVE);
	if (test_pa == 0 || !mdss_shell_bound || mdss_shell_cb.fill_pattern == NULL ||
	    !mdss_shell_cb.fill_pattern(mdss_shell_ctx, test_pa, w, h, stride, w / 2u, 0, false, NULL)) {
		printf("SWEET MDP: test: no pattern (%ux%u, stride %u)\n", w, h, stride);
		return false;
	}
	uint32_t base = sweet_mdp.old[0][MR_SRC0];
	for (uint32_t p = 0; p < 2u; p++) {
		sweet_mdp_wr(MDP_VIG(p) + SSPP_SRC0, (uint32_t)test_pa + (sweet_mdp.old[p][MR_SRC0] - base));
	}
	sweet_mdp_flush("test", MDP_FLUSH_VIG01);
	sweet_mdp_pipes("test");
	return true;
}

static bool
sweet_mdp_scale(void)
{
	uint64_t test_pa = sweet_fb_board_pa(NAMI_PA_MDSS_CARVE);
	if (test_pa == 0 || !mdss_shell_bound || mdss_shell_cb.fill_pattern == NULL ||
	    !mdss_shell_cb.fill_pattern(mdss_shell_ctx, test_pa, SWEET_FB_LOGICAL_W, SWEET_FB_LOGICAL_H,
	        SWEET_MDP_SURF_STRIDE, SWEET_FB_LOGICAL_W / 2u + 1u, 0, false, NULL)) {
		printf("SWEET MDP: scale: no pattern\n");
		return false;
	}
	if (!sweet_mdp_scale_regs((uint32_t)test_pa, SWEET_MDP_SURF_STRIDE, false,
	    SWEET_FB_LOGICAL_W, SWEET_FB_LOGICAL_H)) {
		return false;
	}
	sweet_mdp_flush("scale", MDP_FLUSH_VIG01);
	sweet_mdp_pipes("scale");
	return true;
}

static bool
sweet_mdp_ssplit_test(void)
{
	uint32_t pw = (sweet_mdp.old[0][MR_OUT_SIZE] & 0xffffu) + (sweet_mdp.old[1][MR_OUT_SIZE] & 0xffffu);
	uint32_t ph = sweet_mdp.old[0][MR_OUT_SIZE] >> 16;
	if (pw == 0 || ph == 0) {
		return false;
	}
	uint32_t dw = sweet_mdp_ds_mode ? SWEET_FB_LOGICAL_W : pw;
	uint32_t dh = sweet_mdp_ds_mode ? SWEET_FB_LOGICAL_H : ph;
	struct nami_fb_hw_layer ly;
	uint32_t seed = 0, ref_id = 0;
	memset(&ly, 0, sizeof(ly));
	if (mdss_shell_bound && mdss_shell_cb.get_slot_surface != NULL &&
	    mdss_shell_cb.get_slot_surface(mdss_shell_ctx, 0, true, &ly, &seed, &ref_id)) {
		ly.dw = dw;
		ly.dh = dh;
		sweet_mdp_pipe_cfg(0, &ly, false);
		uint32_t f = MDP_FLUSH_VIG0 | sweet_mdp_ssplit_stage(1, 0, 0, 0, 0, true);
		sweet_mdp_flush("ssplit", f);
		sweet_mdp_pipes("ssplit");
		printf("SWEET MDP: ssplit: VIG0 alone on slot0 surf %u (%s) %ux%u -> %ux%u across LM0+LM1 (ds %u, CTL0 %#x/%#x)\n",
		    ly.surf_id, ly.ubwc_live ? "UBWC" : "linear", ly.surf_w, ly.surf_h, dw, dh,
		    sweet_mdp.ds_on ? 1u : 0u, sweet_mdp_rd(MDP_CTL(0)), sweet_mdp_rd(MDP_CTL(0) + 4u));
		if (mdss_shell_cb.release_slot_surface != NULL) {
			mdss_shell_cb.release_slot_surface(mdss_shell_ctx, ref_id);
		}
		return true;
	}
	uint64_t test_pa = sweet_fb_board_pa(NAMI_PA_MDSS_CARVE);
	if (test_pa == 0 || !mdss_shell_bound || mdss_shell_cb.fill_pattern == NULL ||
	    !mdss_shell_cb.fill_pattern(mdss_shell_ctx, test_pa, SWEET_FB_LOGICAL_W, SWEET_FB_LOGICAL_H,
	        SWEET_MDP_SURF_STRIDE, SWEET_FB_LOGICAL_W / 2u + 1u, 0, false, NULL)) {
		printf("SWEET MDP: ssplit: no pattern\n");
		return false;
	}
	uint32_t sw = SWEET_FB_LOGICAL_W, sh = SWEET_FB_LOGICAL_H;
	uint32_t b = MDP_VIG(0);
	uint32_t src = (sh << 16) | sw, dst = (dh << 16) | dw;
	sweet_mdp_wr(b + SSPP_SRC0, (uint32_t)test_pa);
	sweet_mdp_wr(b + SSPP_YSTRIDE0, (sweet_mdp.old[0][MR_YSTRIDE0] & 0xffff0000u) | SWEET_MDP_SURF_STRIDE);
	sweet_mdp_wr(b + SSPP_SRC_IMG, src);
	sweet_mdp_wr(b + SSPP_SRC_XY, 0);
	sweet_mdp_wr(b + SSPP_SRC_SIZE, src);
	sweet_mdp_wr(b + SSPP_OUT_XY, 0);
	sweet_mdp_wr(b + SSPP_OUT_SIZE, dst);
	for (uint32_t c = 0; c < 3u; c++) {
		sweet_mdp_wr(b + SSPP_PE(c, 0), 0);
		sweet_mdp_wr(b + SSPP_PE(c, 1), 0);
		sweet_mdp_wr(b + SSPP_PE(c, 2), src);
	}
	if (sw == dw && sh == dh) {
		sweet_mdp_wr(b + QS_OP_MODE, 0);
	} else {
		uint64_t step_x = ((1ULL << 21) * sw + dw / 2u) / dw;
		uint64_t step_y = ((1ULL << 21) * sh + dh / 2u) / dh;
		sweet_mdp_wr(b + QS_STEP_Y_H, (uint32_t)step_x & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_UV_H, (uint32_t)step_x & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_Y_V, (uint32_t)step_y & 0xffffffu);
		sweet_mdp_wr(b + QS_STEP_UV_V, (uint32_t)step_y & 0xffffffu);
		sweet_mdp_wr(b + QS_INIT_Y_H, 0);
		sweet_mdp_wr(b + QS_INIT_UV_H, 0);
		sweet_mdp_wr(b + QS_INIT_Y_V, 0);
		sweet_mdp_wr(b + QS_INIT_UV_V, 0);
		sweet_mdp_wr(b + QS_PRELOAD, 0x03040304u);
		sweet_mdp_wr(b + QS_SRC_SIZE, src);
		sweet_mdp_wr(b + QS_SRC_SIZE_UV, src);
		sweet_mdp_wr(b + QS_DST_SIZE, dst);
		sweet_mdp_wr(b + QS_OP_MODE, 1u | (3u << 16) | (1u << 14) | (1u << 31));
	}
	uint32_t f = MDP_FLUSH_VIG0 | sweet_mdp_ssplit_stage(1, 0, 0, 0, 0, true);
	sweet_mdp_flush("ssplit", f);
	sweet_mdp_pipes("ssplit");
	printf("SWEET MDP: ssplit: VIG0 alone %ux%u -> %ux%u across LM0+LM1 (ds %u, CTL0 %#x/%#x)\n",
	    sw, sh, dw, dh, sweet_mdp.ds_on ? 1u : 0u, sweet_mdp_rd(MDP_CTL(0)), sweet_mdp_rd(MDP_CTL(0) + 4u));
	return true;
}

static bool
sweet_mdp_dma_test(bool force_linear)
{
	uint32_t pw = (sweet_mdp.old[0][MR_OUT_SIZE] & 0xffffu) + (sweet_mdp.old[1][MR_OUT_SIZE] & 0xffffu);
	uint32_t ph = sweet_mdp.old[0][MR_OUT_SIZE] >> 16;
	if (pw == 0 || ph == 0) {
		return false;
	}
	uint32_t dw = sweet_mdp_ds_mode ? SWEET_FB_LOGICAL_W : pw;
	uint32_t dh = sweet_mdp_ds_mode ? SWEET_FB_LOGICAL_H : ph;
	struct nami_fb_hw_layer ly;
	uint32_t seed = 0, ref_id = 0;
	memset(&ly, 0, sizeof(ly));
	if (!force_linear && mdss_shell_bound && mdss_shell_cb.get_slot_surface != NULL &&
	    mdss_shell_cb.get_slot_surface(mdss_shell_ctx, 0, true, &ly, &seed, &ref_id)) {
		if (ly.surf_w == dw && ly.surf_h == dh) {
			ly.sw = dw;
			ly.sh = dh;
			ly.dw = dw;
			ly.dh = dh;
			sweet_mdp_pipe_cfg(MDP_PIPE_DMA0, &ly, false);
			uint32_t f = MDP_FLUSH_DMA0 | sweet_mdp_ssplit_stage(1, MDP_CTL_STAGE_DMA0, MDP_CTL_STAGE_DMA0, 0, 0, true);
			sweet_mdp_flush("dma", f);
			uint32_t db = MDP_DMA(0);
			printf("SWEET MDP: dma0 on slot0 surf %u (%s) %ux%u 1:1 across LM0+LM1 (ds %u, CTL0 %#x/%#x, dma0 addr %#x fmt %#x err %#x)\n",
			    ly.surf_id, ly.ubwc_live ? "UBWC" : "linear", dw, dh, sweet_mdp.ds_on ? 1u : 0u,
			    sweet_mdp_rd(MDP_CTL(0)), sweet_mdp_rd(MDP_CTL(0) + 4u),
			    sweet_mdp_rd(db + SSPP_SRC0), sweet_mdp_rd(db + SSPP_FORMAT), sweet_mdp_rd(db + SSPP_UBWC_ERROR));
			if (mdss_shell_cb.release_slot_surface != NULL) {
				mdss_shell_cb.release_slot_surface(mdss_shell_ctx, ref_id);
			}
			return true;
		}
		if (mdss_shell_cb.release_slot_surface != NULL) {
			mdss_shell_cb.release_slot_surface(mdss_shell_ctx, ref_id);
		}
	}
	sweet_mdp_dma_init(0);
	sweet_mdp.dma_used = true;
	uint32_t db = MDP_DMA(0);
	uint32_t src_sz = (ph << 16) | pw;
	uint32_t stride = sweet_mdp.old[0][MR_YSTRIDE0] & 0xffffu;
	uint32_t addr = sweet_mdp.old[0][MR_SRC0];
	sweet_mdp_wr(db + SSPP_YSTRIDE0, stride);
	sweet_mdp_wr(db + SSPP_YSTRIDE1, sweet_mdp.uold[0][1]);
	sweet_mdp_wr(db + SSPP_SRC0, addr);
	sweet_mdp_wr(db + SSPP_SRC2, 0);
	sweet_mdp_wr(db + SSPP_FORMAT, sweet_mdp.uold[0][2] & ~(3u << 30));
	sweet_mdp_wr(db + SSPP_UNPACK, sweet_mdp.uold[0][3]);
	sweet_mdp_wr(db + SSPP_OP_MODE, sweet_mdp.uold[0][4] & ~1u);
	sweet_mdp_wr(db + SSPP_UBWC_STATIC, sweet_mdp.uold[0][5]);
	sweet_mdp_wr(db + SSPP_FETCH_CONFIG, sweet_mdp.uold[0][6]);
	sweet_mdp_wr(db + SSPP_SRC_IMG, src_sz);
	sweet_mdp_wr(db + SSPP_SRC_XY, 0);
	sweet_mdp_wr(db + SSPP_SRC_SIZE, src_sz);
	sweet_mdp_wr(db + SSPP_OUT_XY, 0);
	sweet_mdp_wr(db + SSPP_OUT_SIZE, src_sz);
	for (uint32_t c = 0; c < 3u; c++) {
		sweet_mdp_wr(db + SSPP_PE(c, 0), 0);
		sweet_mdp_wr(db + SSPP_PE(c, 1), 0);
		sweet_mdp_wr(db + SSPP_PE(c, 2), src_sz);
	}
	uint32_t f = MDP_FLUSH_DMA0 | sweet_mdp_ssplit_stage(1, MDP_CTL_STAGE_DMA0, MDP_CTL_STAGE_DMA0, 0, 0, false);
	sweet_mdp_flush("dma-lin", f);
	printf("SWEET MDP: dma0 linear on %#x stride %u %ux%u 1:1 across LM0+LM1 (ds %u, CTL0 %#x/%#x, dma0 fmt %#x err %#x)\n",
	    addr, stride, pw, ph, sweet_mdp.ds_on ? 1u : 0u, sweet_mdp_rd(MDP_CTL(0)), sweet_mdp_rd(MDP_CTL(0) + 4u),
	    sweet_mdp_rd(db + SSPP_FORMAT), sweet_mdp_rd(db + SSPP_UBWC_ERROR));
	return true;
}

static bool
sweet_mdp_ca(uint32_t slot)
{
	struct nami_fb_hw_layer ly;
	uint32_t seed = 0, ref_id = 0;
	memset(&ly, 0, sizeof(ly));
	if (!mdss_shell_bound || mdss_shell_cb.get_slot_surface == NULL ||
	    !mdss_shell_cb.get_slot_surface(mdss_shell_ctx, slot, true, &ly, &seed, &ref_id)) {
		uint64_t pa = 0;
		bool ok = mdss_shell_bound && mdss_shell_cb.fill_pattern != NULL &&
		    mdss_shell_cb.fill_pattern(mdss_shell_ctx, 0, SWEET_FB_LOGICAL_W, SWEET_FB_LOGICAL_H,
		        SWEET_MDP_SURF_STRIDE, SWEET_FB_LOGICAL_W / 2u + 1u, slot, true, &pa) &&
		    sweet_mdp_scale_regs((uint32_t)pa, SWEET_MDP_SURF_STRIDE, false,
		        SWEET_FB_LOGICAL_W, SWEET_FB_LOGICAL_H);
		if (!ok) {
			printf("SWEET MDP: ca: no surface and no memory in scanout slot %u (PA %#llx; boot-arg sweetscanout=1|2)\n",
			    slot, pa);
			return false;
		}
		sweet_mdp_flush("ca", MDP_FLUSH_VIG01);
		sweet_mdp_pipes("ca");
		printf("SWEET MDP: ca: slot %u is empty: the test pattern from its memory (PA %#llx) on screen\n", slot, pa);
		return true;
	}
	if (ly.ubwc_live) {
		printf("SWEET MDP: ca: slot %u = surface %u is UBWC-compressed: not shown as linear rows (1111)\n",
		    slot, ly.surf_id);
		if (mdss_shell_cb.release_slot_surface != NULL) {
			mdss_shell_cb.release_slot_surface(mdss_shell_ctx, ref_id);
		}
		return false;
	}
	if (mdss_shell_cb.release_slot_surface != NULL) {
		mdss_shell_cb.release_slot_surface(mdss_shell_ctx, ref_id);
	}
	bool ok = sweet_mdp_scale_regs(ly.iova, ly.bytes_per_row, false, SWEET_FB_LOGICAL_W, SWEET_FB_LOGICAL_H);
	if (ok) {
		sweet_mdp_flush("ca", MDP_FLUSH_VIG01);
		sweet_mdp_pipes("ca");
		printf("SWEET MDP: ca: slot %u = surface %u (PA %#x, %u-byte rows, seed %u) on screen\n",
		    slot, ly.surf_id, ly.iova, ly.bytes_per_row, seed);
	}
	return ok;
}

static uint32_t
sweet_wb_run_once(uint32_t srcPa, uint32_t srcUvPa, uint32_t srcStride, uint32_t srcUvStride,
    bool srcYuv, uint32_t dstPa, uint32_t dstUvPa, uint32_t dstStride, uint32_t dstUvStride,
    bool dstYuv, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, uint32_t *usOut)
{
	uint32_t v = MDP_VIG(1), lm = MDP_LM(2), c = MDP_CTL(1), wb = MDP_WB2, cdm = MDP_CDM0;
	uint32_t src_sz = (sh << 16) | sw, uv_sz = ((sh >> 1) << 16) | (sw >> 1), dst_sz = (dh << 16) | dw;

	sweet_mdp_wr(v + SSPP_SRC_IMG, src_sz);
	sweet_mdp_wr(v + SSPP_SRC_SIZE, src_sz);
	sweet_mdp_wr(v + SSPP_SRC_XY, 0);
	sweet_mdp_wr(v + SSPP_OUT_SIZE, dst_sz);
	sweet_mdp_wr(v + SSPP_OUT_XY, 0);
	sweet_mdp_wr(v + SSPP_SRC0, srcPa);
	sweet_mdp_wr(v + SSPP_SRC1, srcYuv ? srcUvPa : 0u);
	sweet_mdp_wr(v + SSPP_SRC2, 0);
	sweet_mdp_wr(v + SSPP_YSTRIDE0, srcYuv ? ((srcUvStride << 16) | srcStride) : srcStride);
	sweet_mdp_wr(v + SSPP_YSTRIDE1, 0);
	sweet_mdp_wr(v + SSPP_FORMAT, srcYuv ? SSPP_FMT_NV12 : 0x000237ffu);
	sweet_mdp_wr(v + SSPP_UNPACK, srcYuv ? SSPP_UNPACK_NV12 : 0x03020001u);
	sweet_mdp_wr(v + SSPP_OP_MODE, 0);
	for (uint32_t k = 0; k < 3u; k++) {
		sweet_mdp_wr(v + SSPP_PE(k, 0), 0);
		sweet_mdp_wr(v + SSPP_PE(k, 1), 0);
		sweet_mdp_wr(v + SSPP_PE(k, 2), (srcYuv && k == 1u) ? uv_sz : src_sz);
	}
	sweet_mdp_vig_csc10(v, srcYuv, false, 1u);

	uint64_t step_x = ((1ULL << 21) * sw + dw / 2u) / dw;
	uint64_t step_y = ((1ULL << 21) * sh + dh / 2u) / dh;
	uint32_t qop = 1u | (3u << 16) | (1u << 31);
	if (srcYuv) {
		qop |= (1u << 12) | (3u << 24);
	} else {
		qop |= (1u << 14) | (1u << 10) | (1u << 29);
	}
	sweet_mdp_wr(v + QS_STEP_Y_H, (uint32_t)step_x & 0xffffffu);
	sweet_mdp_wr(v + QS_STEP_UV_H, (uint32_t)(srcYuv ? (step_x >> 1) : step_x) & 0xffffffu);
	sweet_mdp_wr(v + QS_STEP_Y_V, (uint32_t)step_y & 0xffffffu);
	sweet_mdp_wr(v + QS_STEP_UV_V, (uint32_t)(srcYuv ? (step_y >> 1) : step_y) & 0xffffffu);
	sweet_mdp_wr(v + QS_INIT_Y_H, 0);
	sweet_mdp_wr(v + QS_INIT_UV_H, 0);
	sweet_mdp_wr(v + QS_INIT_Y_V, 0);
	sweet_mdp_wr(v + QS_INIT_UV_V, 0);
	sweet_mdp_wr(v + QS_PRELOAD, 0x03040304u);
	sweet_mdp_wr(v + QS_SRC_SIZE, src_sz);
	sweet_mdp_wr(v + QS_SRC_SIZE_UV, srcYuv ? uv_sz : src_sz);
	sweet_mdp_wr(v + QS_DST_SIZE, dst_sz);
	sweet_mdp_wr(v + QS_OP_MODE, qop);

	sweet_mdp_wr(lm + 0x00u, 0);
	sweet_mdp_wr(lm + MDP_LM_OUT_SIZE, dst_sz);
	sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, MDP_BLEND_OPAQUE);
	sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, 0x00ff0000u);

	if (dstYuv) {
		sweet_mdp_wr(cdm + CDM_CDWN2_OUT_SIZE, dst_sz);
		sweet_mdp_wr(cdm + CDM_CDWN2_CLAMP_OUT, 0x03ff0000u);
		sweet_mdp_wr(cdm + CDM_CDWN2_OP_MODE, 0xafu);
		sweet_mdp_wr(cdm + CDM_HDMI_PACK_OP_MODE, 0u);
		sweet_mdp_wr(cdm + CDM_MUX, (sweet_mdp_rd(cdm + CDM_MUX) & ~0xfu) | 2u);
		sweet_mdp_wr(cdm + CDM_CSC_10_OPMODE, 0x5u);
	} else {
		sweet_mdp_wr(cdm + CDM_CSC_10_OPMODE, 0u);
		sweet_mdp_wr(cdm + CDM_CDWN2_OP_MODE, 0u);
		sweet_mdp_wr(cdm + CDM_MUX, (sweet_mdp_rd(cdm + CDM_MUX) & ~0xfu) | 0xfu);
	}

	sweet_mdp_wr(wb + WB_CLK_CTRL, 1u);
	sweet_mdp_wr(wb + WB_MUX, (sweet_mdp_rd(wb + WB_MUX) & ~0xfu) | 2u);
	sweet_mdp_wr(wb + WB_ALPHA_X_VALUE, 0xffu);
	sweet_mdp_wr(wb + WB_DST_FORMAT, dstYuv ? SSPP_FMT_NV12 : (0x000237ffu | (1u << 14)));
	sweet_mdp_wr(wb + WB_DST_OP_MODE, 0u);
	sweet_mdp_wr(wb + WB_DST_PACK_PATTERN, dstYuv ? SSPP_UNPACK_NV12 : 0x03020001u);
	sweet_mdp_wr(wb + WB_DST0_ADDR, dstPa);
	sweet_mdp_wr(wb + WB_DST1_ADDR, dstYuv ? dstUvPa : 0u);
	sweet_mdp_wr(wb + WB_DST2_ADDR, 0u);
	sweet_mdp_wr(wb + WB_DST3_ADDR, 0u);
	sweet_mdp_wr(wb + WB_DST_YSTRIDE0, dstYuv ? ((dstUvStride << 16) | dstStride) : dstStride);
	sweet_mdp_wr(wb + WB_DST_YSTRIDE1, 0u);
	sweet_mdp_wr(wb + WB_DST_WRITE_CONFIG, 0u);
	sweet_mdp_wr(wb + WB_DST_ADDR_SW_STATUS, 0u);
	sweet_mdp_wr(wb + WB_OUT_IMAGE_SIZE, dst_sz);
	sweet_mdp_wr(wb + WB_OUT_XY, 0u);
	sweet_mdp_wr(wb + WB_OUT_SIZE, dst_sz);

	sweet_mdp_wr(c + 0x00u, 0u);
	sweet_mdp_wr(c + 0x04u, 0u);
	sweet_mdp_wr(c + 0x08u, 0x01000010u);
	sweet_mdp_wr(c + 0x48u, 0u);
	sweet_mdp_wr(c + 0x78u, 0u);
	sweet_mdp_wr(c + CTL_TOP, (1u << 17));
	sweet_mdp_wr(c + CTL_WB_ACTIVE, (1u << 2));
	sweet_mdp_wr(c + CTL_CDM_ACTIVE, dstYuv ? 1u : 0u);
	sweet_mdp_wr(c + CTL_WB_FLUSH, (1u << 2));
	if (dstYuv) {
		sweet_mdp_wr(c + CTL_CDM_FLUSH, 1u);
	}
	uint32_t flush = (1u << 1) | (1u << 8) | (1u << 16) | (1u << 17) | (dstYuv ? (1u << 26) : 0u);
	sweet_mdp_wr(MDP_INTR_CLEAR, MDP_INTR_WB2_DONE);
	uint64_t t0 = mach_absolute_time();
	sweet_mdp_wr(c + MDP_CTL_FLUSH, flush);
	sweet_mdp_wr(c + CTL_START, 1u);

	uint32_t rem = flush;
	bool wb_done = false;
	for (uint32_t i = 0; i < 5000u; i++) {
		uint32_t ist = sweet_mdp_rd(MDP_INTR_STATUS);
		rem = sweet_mdp_rd(c + MDP_CTL_FLUSH);
		if ((ist & MDP_INTR_WB2_DONE) != 0 && rem == 0) {
			wb_done = true;
			break;
		}
		nami_kpi_delay_us(10u);
	}
	if (wb_done) {
		sweet_mdp_wr(MDP_INTR_CLEAR, MDP_INTR_WB2_DONE);
	} else {
		rem |= 0x80000000u;
	}
	uint64_t t1 = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	*usOut = (uint32_t)(ns / 1000ULL);
	return rem;
}

static void
sweet_mdp_wb_proof(void)
{
	if ((sweet_mdp_rd(MDP_CTL(0) + 0x00u) & (0x7u << 3)) ||
	    (sweet_mdp_rd(MDP_CTL(0) + 0x04u) & (0x7u << 3))) {
		printf("SWEET MDP WB: VIG1 is staged on CTL0, aborting\n");
		return;
	}
	const size_t bufsz = 65536u;
	const size_t totalsz = bufsz * 2u;
	uint64_t poolPa = 0;
	if (nami_gpu_pool_alloc(totalsz, &poolPa) != 0 || poolPa < 0x80000000ULL || poolPa + totalsz > 0x100000000ULL) {
		printf("SWEET MDP WB: gpu pool alloc failed (pa=%#llx)\n", poolPa);
		if (poolPa != 0) {
			nami_gpu_pool_free(poolPa, totalsz);
		}
		return;
	}
	vm_offset_t mapVa = nami_kpi_io_map(poolPa, totalsz, NAMI_IO_MAP_WCOMB);
	if (mapVa == 0) {
		printf("SWEET MDP WB: map failed (pa=%#llx)\n", poolPa);
		nami_gpu_pool_free(poolPa, totalsz);
		return;
	}
	uint32_t srcPa = (uint32_t)poolPa, dstPa = (uint32_t)(poolPa + bufsz);
	uint8_t *srcVa = (uint8_t *)(uintptr_t)mapVa;
	uint8_t *dstVa = srcVa + bufsz;
	sweet_m2scaler_hw_lock();
	if ((sweet_mdp_rd(MDP_CTL(0) + 0x00u) & (0x7u << 3)) ||
	    (sweet_mdp_rd(MDP_CTL(0) + 0x04u) & (0x7u << 3))) {
		sweet_m2scaler_hw_unlock();
		nami_kpi_io_unmap(mapVa, totalsz);
		nami_gpu_pool_free(poolPa, totalsz);
		printf("SWEET MDP WB: VIG1 is staged on CTL0, aborting\n");
		return;
	}
	printf("SWEET MDP WB: starting M2Scaler proof (VIG1->LM2->PP2->CTL1->WB2) srcPA=%#x dstPA=%#x\n", srcPa, dstPa);

	uint32_t v = MDP_VIG(1), lm = MDP_LM(2), c = MDP_CTL(1), wb = MDP_WB2, cdm = MDP_CDM0;
	uint32_t sv_src_sz = sweet_mdp_rd(v + SSPP_SRC_SIZE), sv_src_img = sweet_mdp_rd(v + SSPP_SRC_IMG);
	uint32_t sv_src_xy = sweet_mdp_rd(v + SSPP_SRC_XY), sv_out_sz = sweet_mdp_rd(v + SSPP_OUT_SIZE);
	uint32_t sv_out_xy = sweet_mdp_rd(v + SSPP_OUT_XY), sv_src0 = sweet_mdp_rd(v + SSPP_SRC0);
	uint32_t sv_src1 = sweet_mdp_rd(v + SSPP_SRC1), sv_ystr0 = sweet_mdp_rd(v + SSPP_YSTRIDE0);
	uint32_t sv_fmt = sweet_mdp_rd(v + SSPP_FORMAT), sv_unp = sweet_mdp_rd(v + SSPP_UNPACK);
	uint32_t sv_op = sweet_mdp_rd(v + SSPP_OP_MODE), sv_qsop = sweet_mdp_rd(v + QS_OP_MODE);
	uint32_t sv_csc = sweet_mdp_rd(v + VIG_CSC_10_BASE);
	uint32_t sv_lm_op = sweet_mdp_rd(lm + 0x00u), sv_lm_sz = sweet_mdp_rd(lm + MDP_LM_OUT_SIZE);
	uint32_t sv_lm_b0 = sweet_mdp_rd(lm + MDP_LM_BLEND0_OP), sv_lm_a0 = sweet_mdp_rd(lm + MDP_LM_BLEND0_ALPHA);
	uint32_t sv_wb_mux = sweet_mdp_rd(wb + WB_MUX), sv_wb_clk = sweet_mdp_rd(wb + WB_CLK_CTRL);
	uint32_t sv_cdm_op = sweet_mdp_rd(cdm + CDM_CSC_10_OPMODE), sv_cdm_cdwn = sweet_mdp_rd(cdm + CDM_CDWN2_OP_MODE);
	uint32_t sv_cdm_mux = sweet_mdp_rd(cdm + CDM_MUX);
	uint32_t sv_c_top = sweet_mdp_rd(c + CTL_TOP), sv_c_l2 = sweet_mdp_rd(c + 0x08u);
	uint32_t sv_c_wb = sweet_mdp_rd(c + CTL_WB_ACTIVE), sv_c_cdm = sweet_mdp_rd(c + CTL_CDM_ACTIVE);

	memset(srcVa, 0, bufsz);
	memset(dstVa, 0x5a, bufsz);
	uint32_t *sp32 = (uint32_t *)(void *)srcVa;
	for (uint32_t y = 0; y < 64u; y++) {
		for (uint32_t x = 0; x < 64u; x++) {
			uint32_t px = (y < 32u) ? (x < 32u ? 0xffff0000u : 0xff00ff00u)
			                        : (x < 32u ? 0xff0000ffu : 0xffffffffu);
			sp32[y * 64u + x] = px;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t us1 = 0;
	uint32_t rem1 = sweet_wb_run_once(srcPa, 0, 64u * 4u, 0, false,
	    dstPa, 0, 32u * 4u, 0, false, 64u, 64u, 32u, 32u, &us1);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t *dp32 = (uint32_t *)(void *)dstVa;
	printf("SWEET MDP WB T1 (BGRA 64->32): flush_rem=%#x us=%u | TL=%#010x TR=%#010x BL=%#010x BR=%#010x (exp ff0000,00ff00,0000ff,ffffff)\n",
	    rem1, us1, dp32[4 * 32 + 4], dp32[4 * 32 + 28], dp32[28 * 32 + 4], dp32[28 * 32 + 28]);

	memset(srcVa, 0, bufsz);
	memset(dstVa, 0x5a, bufsz);
	uint8_t *ypl = srcVa, *uvpl = srcVa + 4096;
	for (uint32_t y = 0; y < 64u; y++) {
		for (uint32_t x = 0; x < 64u; x++) {
			ypl[y * 64u + x] = (y < 32u) ? (x < 32u ? 63u : 173u) : (x < 32u ? 32u : 235u);
		}
	}
	for (uint32_t y = 0; y < 32u; y++) {
		for (uint32_t x = 0; x < 32u; x++) {
			uint8_t cb = (y < 16u) ? (x < 16u ? 102u : 42u) : (x < 16u ? 240u : 128u);
			uint8_t cr = (y < 16u) ? (x < 16u ? 240u : 26u) : (x < 16u ? 118u : 128u);
			uvpl[y * 64u + x * 2u + 0u] = cb;
			uvpl[y * 64u + x * 2u + 1u] = cr;
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t us2 = 0;
	uint32_t rem2 = sweet_wb_run_once(srcPa, srcPa + 4096u, 64u, 64u, true,
	    dstPa, 0, 32u * 4u, 0, false, 64u, 64u, 32u, 32u, &us2);
	__asm__ volatile ("dsb sy" ::: "memory");
	printf("SWEET MDP WB T2 (NV12 64->32 BGRA): flush_rem=%#x us=%u | TL=%#010x TR=%#010x BL=%#010x BR=%#010x (exp ~ff0000,~00ff00,~0000ff,~ffffff)\n",
	    rem2, us2, dp32[4 * 32 + 4], dp32[4 * 32 + 28], dp32[28 * 32 + 4], dp32[28 * 32 + 28]);

	memset(srcVa, 0, bufsz);
	memset(dstVa, 0x5a, bufsz);
	for (uint32_t y = 0; y < 64u; y++) {
		for (uint32_t x = 0; x < 64u; x++) {
			sp32[y * 64u + x] = (y < 32u) ? (x < 32u ? 0xffff0000u : 0xff00ff00u)
			                              : (x < 32u ? 0xff0000ffu : 0xffffffffu);
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t us3 = 0;
	uint32_t rem3 = sweet_wb_run_once(srcPa, 0, 64u * 4u, 0, false,
	    dstPa, dstPa + 4096u, 64u, 64u, true, 64u, 64u, 32u, 32u, &us3);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint8_t *dy = dstVa, *duv = dstVa + 4096;
	printf("SWEET MDP WB T3 (BGRA 64->32 NV12 CDM): flush_rem=%#x us=%u | TL=(Y=%u,Cb=%u,Cr=%u) TR=(Y=%u,Cb=%u,Cr=%u) BL=(Y=%u,Cb=%u,Cr=%u) BR=(Y=%u,Cb=%u,Cr=%u)\n",
	    rem3, us3,
	    dy[4 * 64 + 4], duv[2 * 64 + 4], duv[2 * 64 + 5],
	    dy[4 * 64 + 28], duv[2 * 64 + 28], duv[2 * 64 + 29],
	    dy[28 * 64 + 4], duv[14 * 64 + 4], duv[14 * 64 + 5],
	    dy[28 * 64 + 28], duv[14 * 64 + 28], duv[14 * 64 + 29]);

	sweet_mdp_wr(c + CTL_WB_ACTIVE, sv_c_wb);
	sweet_mdp_wr(c + CTL_CDM_ACTIVE, sv_c_cdm);
	sweet_mdp_wr(c + 0x08u, sv_c_l2);
	sweet_mdp_wr(c + CTL_TOP, sv_c_top);
	sweet_mdp_wr(wb + WB_MUX, sv_wb_mux);
	sweet_mdp_wr(wb + WB_CLK_CTRL, sv_wb_clk);
	sweet_mdp_wr(cdm + CDM_CSC_10_OPMODE, sv_cdm_op);
	sweet_mdp_wr(cdm + CDM_CDWN2_OP_MODE, sv_cdm_cdwn);
	sweet_mdp_wr(cdm + CDM_MUX, sv_cdm_mux);
	sweet_mdp_wr(lm + 0x00u, sv_lm_op);
	sweet_mdp_wr(lm + MDP_LM_OUT_SIZE, sv_lm_sz);
	sweet_mdp_wr(lm + MDP_LM_BLEND0_OP, sv_lm_b0);
	sweet_mdp_wr(lm + MDP_LM_BLEND0_ALPHA, sv_lm_a0);
	sweet_mdp_wr(v + SSPP_SRC_SIZE, sv_src_sz);
	sweet_mdp_wr(v + SSPP_SRC_IMG, sv_src_img);
	sweet_mdp_wr(v + SSPP_SRC_XY, sv_src_xy);
	sweet_mdp_wr(v + SSPP_OUT_SIZE, sv_out_sz);
	sweet_mdp_wr(v + SSPP_OUT_XY, sv_out_xy);
	sweet_mdp_wr(v + SSPP_SRC0, sv_src0);
	sweet_mdp_wr(v + SSPP_SRC1, sv_src1);
	sweet_mdp_wr(v + SSPP_YSTRIDE0, sv_ystr0);
	sweet_mdp_wr(v + SSPP_FORMAT, sv_fmt);
	sweet_mdp_wr(v + SSPP_UNPACK, sv_unp);
	sweet_mdp_wr(v + SSPP_OP_MODE, sv_op);
	sweet_mdp_wr(v + QS_OP_MODE, sv_qsop);
	sweet_mdp_wr(v + VIG_CSC_10_BASE, sv_csc);
	sweet_mdp.pipe_cfg[MDP_PIPE_VIG1].valid = false;
	sweet_m2scaler_hw_unlock();

	nami_kpi_io_unmap(mapVa, totalsz);
	nami_gpu_pool_free(poolPa, totalsz);
}

static void
mdss_mdp_cmd(__unused void *ctx, const char *s, const char *end)
{
	if (sweet_mdss_profile() == NULL) {
		printf("SWEET MDP: not a matching Qualcomm MDSS display block: refused\n");
		return;
	}
	const char *q = s;
	while (q < end && *q == ' ') {
		q++;
	}
	const char *w = q;
	while (q < end && *q >= 'a' && *q <= 'z') {
		q++;
	}
	size_t wl = (size_t)(q - w);
	while (q < end && *q == ' ') {
		q++;
	}
	uint32_t num[2] = { 0, 0 }, nums = 0;
	while (nums < 2u && q < end && *q >= '0' && *q <= '9') {
		while (q < end && *q >= '0' && *q <= '9') {
			num[nums] = num[nums] * 10u + (uint32_t)(*q++ - '0');
		}
		nums++;
		while (q < end && *q == ' ') {
			q++;
		}
	}
	bool ca = wl == 2u && !strncmp(w, "ca", 2);
	uint32_t slot = ca && nums >= 1u ? num[0] : 0u;
	uint32_t secs = ca ? (nums >= 2u ? num[1] : 10u) : (nums >= 1u ? num[0] : 10u);
	if (secs > 600u) {
		secs = 600u;
	}
	if (!sweet_mdp_lock_ready()) {
		return;
	}
	nami_kpi_mtx_lock(sweet_mdp.lock);
	if (wl == 4u && !strncmp(w, "dump", 4)) {
		sweet_mdp_dump();
	} else if (wl == 4u && !strncmp(w, "smmu", 4)) {
		sweet_mdp_smmu(end - q >= 4 && !strncmp(q, "walk", 4));
	} else if (wl == 3u && !strncmp(w, "mmu", 3)) {
		nami_kpi_mtx_unlock(sweet_mdp.lock);
		nami_iommu_domain_t *mdom = mdp_iommu_dom();
		if (nums >= 1u && num[0] == 1u) {
			(void)nami_iommu_enable(mdom);
		} else if (nums >= 1u && num[0] == 0u) {
			(void)nami_iommu_disable(mdom);
		}
		nami_iommu_log_status(mdom);
		return;
	} else if ((wl == 4u && !strncmp(w, "test", 4)) || (wl == 5u && !strncmp(w, "scale", 5)) ||
	    (wl == 6u && !strncmp(w, "ssplit", 6)) || (wl == 3u && !strncmp(w, "dma", 3)) ||
	    (wl == 6u && !strncmp(w, "dmalin", 6)) || ca) {
		bool scale = wl == 5u;
		bool ssplit = wl == 6u && !strncmp(w, "ssplit", 6);
		bool dma = (wl == 3u && !strncmp(w, "dma", 3)) || (wl == 6u && !strncmp(w, "dmalin", 6));
		bool dmalin = wl == 6u && !strncmp(w, "dmalin", 6);
		const char *what = ca ? "ca" : dma ? (dmalin ? "dmalin" : "dma") : ssplit ? "ssplit" : scale ? "scale" : "test";
		if (!ca && !ssplit && !dma && mdss_shell_bound && mdss_shell_cb.slot_has_surface != NULL) {
			uint64_t slot0 = 0;
			uint32_t sid0 = 0;
			if (mdss_shell_cb.slot_has_surface(mdss_shell_ctx, 0, &slot0, &sid0)) {
				printf("SWEET MDP: %s: scanout slot 0 (%#llx) holds surface %u: use p mdp ca\n", what, slot0, sid0);
				nami_kpi_mtx_unlock(sweet_mdp.lock);
				return;
			}
		}
		if (sweet_mdp_take(what)) {
			bool ran = ca ? sweet_mdp_ca(slot) :
			    dma ? sweet_mdp_dma_test(dmalin) :
			    ssplit ? sweet_mdp_ssplit_test() :
			    scale ? sweet_mdp_scale() : sweet_mdp_test();
			if (!ran) {
				sweet_mdp_restore_locked("failed");
			} else if (secs != 0 && mdss_shell_bound && mdss_shell_cb.mdp_timer_arm != NULL) {
				mdss_shell_cb.mdp_timer_arm(mdss_shell_ctx, secs);
				printf("SWEET MDP: %s on screen for %u s (p mdp restore puts it back sooner)\n", what, secs);
			} else {
				printf("SWEET MDP: %s on screen until p mdp restore\n", what);
			}
		}
	} else if (wl == 2u && !strncmp(w, "wb", 2)) {
		sweet_mdp_wb_proof();
	} else if (wl == 6u && !strncmp(w, "dither", 6)) {
		bool awake = (mdss_shell_bound && mdss_shell_cb.is_display_awake != NULL) ?
		    mdss_shell_cb.is_display_awake(mdss_shell_ctx) : false;
		if (nums >= 1u && num[0] <= 2u) {
			sweet_mdp_dither_mode = num[0];
			sweet_mdp_dither_applied = -1;
			if (sweet_mdp_dither_mode <= 1u && awake) {
				sweet_mdp_pp_dither_apply(sweet_mdp_dither_mode == 1u);
			}
		}
		if (awake) {
			uint32_t b0 = MDP_PP_DITHER(0), b1 = MDP_PP_DITHER(1);
			printf("SWEET MDP: pp_dither mode=%u applied=%d | PP0 en=%x depth=%x mat=%x/%x/%x/%x | PP1 en=%x depth=%x\n",
			    sweet_mdp_dither_mode, sweet_mdp_dither_applied,
			    sweet_mdp_rd(b0 + PP_DITHER_EN), sweet_mdp_rd(b0 + PP_DITHER_BITDEPTH),
			    sweet_mdp_rd(b0 + PP_DITHER_MATRIX0), sweet_mdp_rd(b0 + PP_DITHER_MATRIX0 + 4u),
			    sweet_mdp_rd(b0 + PP_DITHER_MATRIX0 + 8u), sweet_mdp_rd(b0 + PP_DITHER_MATRIX0 + 12u),
			    sweet_mdp_rd(b1 + PP_DITHER_EN), sweet_mdp_rd(b1 + PP_DITHER_BITDEPTH));
		} else {
			printf("SWEET MDP: pp_dither mode=%u applied=%d (display blanked)\n",
			    sweet_mdp_dither_mode, sweet_mdp_dither_applied);
		}
	} else if (wl == 7u && !strncmp(w, "dsphase", 7)) {
		if (nums >= 1u && num[0] != 0) {
			printf("SWEET MDP: dsphase=1 refused (SM7250 DPU 6.2 requires symmetric LM0==LM1=563; asymmetric 562|563 hangs CTL0/INTF1)\n");
		}
		printf("SWEET MDP: dsphase=%u lm_half=%u (ds_on=%u)\n", sweet_mdp_ds_phase, sweet_mdp_lm_half,
		    sweet_mdp.ds_on ? 1u : 0u);
	} else if (wl == 7u && !strncmp(w, "restore", 7)) {
		if (sweet_mdp.scan) {
			printf("SWEET MDP: restore: the direct scanout owns the pipes (p scanout 0)\n");
		} else {
			sweet_mdp_restore_locked("poke");
		}
	} else {
		printf("SWEET MDP: p mdp dump | smmu [walk] | mmu [0|1] | wb | dither [0|1|2] | dsphase [0|1] | test [SECS] | scale [SECS] | ssplit [SECS] | dma [SECS] | dmalin [SECS] | ca [SLOT [SECS]] | restore\n");
	}
	nami_kpi_mtx_unlock(sweet_mdp.lock);
}

static void
mdss_mdp_timer_fired(__unused void *ctx)
{
	if (!sweet_mdp_lock_ready()) {
		return;
	}
	nami_kpi_mtx_lock(sweet_mdp.lock);
	if (sweet_mdp.active) {
		sweet_mdp_restore_locked("timer");
	}
	nami_kpi_mtx_unlock(sweet_mdp.lock);
}

/* --------------------------------------------------------------------------
 * Probe, geometry configuration, diagnostics & platform cpufreq hooks
 * -------------------------------------------------------------------------- */

static int
mdss_fb_probe(__unused void *ctx, struct nami_fb_hw_info *out)
{
	const struct nami_mdss_profile *mdssProf = sweet_mdss_profile();
	if (mdssProf == NULL || sweet_fb_board_pa(NAMI_PA_MDSS) == 0) {
		return ENODEV;
	}
	uint32_t hwVer = sweet_mdp_rd(0u);
	uint8_t hwMaj = 0u, hwMin = 0u;
	bool hwOk = nami_mdss_detect_dpu_version(hwVer, &hwMaj, &hwMin);
	bool verMatch = hwOk && hwMaj == mdssProf->dpu_major && hwMin == mdssProf->dpu_minor;
	printf("SWEET FB: MDSS_HW_VERSION %#010x (detected DPU %u.%u vs profile %u.%u%s; "
	    "INTF1 mdss+%#x [mdp+%#x], tear_intr mdss+%#x, dpu7+=%d)\n",
	    hwVer, hwMaj, hwMin, mdssProf->dpu_major, mdssProf->dpu_minor,
	    !hwOk ? " INVALID" : (verMatch ? " match" : " MISMATCH"),
	    sweet_mdp_intf_off(1u), nami_mdss_intf_off(mdssProf, 1u),
	    sweet_mdp_intf_tear_intr_off(1u), nami_mdss_is_dpu7_plus(mdssProf) ? 1 : 0);

	(void)nami_surface_mod_register(&sweet_qcom_ubwc_mod_ops, NULL);

	if (out != NULL) {
		memset(out, 0, sizeof(*out));
		out->max_scaler_linewidth = mdssProf->max_scaler_linewidth ? mdssProf->max_scaler_linewidth : 2560u;
		out->scanout_align        = 64u;
		out->scanout_max_pa       = (1ULL << 32);
		(void)nami_soc_pa(NAMI_PA_MDSS_CARVE, &out->scanout_carve_pa);
		(void)nami_soc_pa(NAMI_PA_SPLASH_FB, &out->splash_pa);
		out->caps_mods            = NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_QCOM_UBWC;
		out->has_dest_scaler      = mdssProf->has_dest_scaler;
		out->has_dsi_cmd          = true;
		out->has_vsync_irq        = true;
		strlcpy(out->driver_name, "qcom-dpu", sizeof(out->driver_name));
	}
	return 0;
}

static void
mdss_bind_shell(__unused void *ctx, const struct nami_fb_shell_cb *cb, void *shell)
{
	if (cb != NULL) {
		mdss_shell_cb = *cb;
		mdss_shell_ctx = shell;
		mdss_shell_bound = true;
	} else {
		memset(&mdss_shell_cb, 0, sizeof(mdss_shell_cb));
		mdss_shell_ctx = NULL;
		mdss_shell_bound = false;
	}
}

static bool
mdss_ds_eligible(__unused void *ctx, uint32_t panel_w, uint32_t panel_h, uint32_t log_w, uint32_t log_h)
{
	const struct nami_mdss_profile *p = sweet_mdss_profile();
	return nami_mdss_ds_eligible(panel_w, panel_h, log_w, log_h, p != NULL && p->has_dest_scaler);
}

static void
mdss_configure_canvas(__unused void *ctx, uint32_t panel_w, uint32_t panel_h,
    uint32_t log_w, uint32_t log_h, bool want_ds)
{
	const struct nami_mdss_profile *p = sweet_mdss_profile();
	if (log_w == panel_w && log_h == panel_h) {
		sweet_mdp_ds_mode = 0;
		sweet_mdp_lm_half = panel_w / 2u;
		sweet_mdp_layers |= 8u;
	} else if (want_ds && nami_mdss_ds_eligible(panel_w, panel_h, log_w, log_h, p != NULL && p->has_dest_scaler)) {
		sweet_mdp_ds_phase = 0;
		sweet_mdp_ds_mode = 1;
		sweet_mdp_lm_half = (log_w + 1u) >> 1;
		sweet_mdp_layers |= 8u;
	} else {
		sweet_mdp_ds_mode = 0;
		sweet_mdp_lm_half = panel_w / 2u;
	}
}

static bool
mdss_ds_active(__unused void *ctx)
{
	return sweet_mdp_ds_mode != 0;
}

static uint32_t
mdss_get_lm_half(__unused void *ctx)
{
	return sweet_mdp_lm_half;
}

static uint32_t
mdss_get_layers_mask(__unused void *ctx)
{
	return sweet_mdp_layers;
}

static void
mdss_set_dither_boot(__unused void *ctx, uint32_t mode)
{
	if (mode <= 2u) {
		sweet_mdp_dither_mode = mode;
	}
}

static void
mdss_invalidate_corners_stage(__unused void *ctx)
{
	sweet_mdp.hw_corners_staged = false;
}

static void
mdss_get_diag_state(__unused void *ctx, bool *active_out, bool *scan_out,
    uint32_t *intf_fc_out, uint32_t *ctl0_flush_out)
{
	if (active_out != NULL) {
		*active_out = sweet_mdp.active;
	}
	if (scan_out != NULL) {
		*scan_out = sweet_mdp.scan;
	}
	if (intf_fc_out != NULL) {
		*intf_fc_out = sweet_mdp_rd(SWEET_INTF1 + INTF_FRAME_COUNT);
	}
	if (ctl0_flush_out != NULL) {
		*ctl0_flush_out = sweet_mdp_rd(MDP_CTL(0) + MDP_CTL_FLUSH);
	}
}

static void
mdss_notify_frame(__unused void *ctx)
{
	sweet_cpufreq_frame();
}

static void
mdss_notify_display_changed(__unused void *ctx)
{
	sweet_cpufreq_display_changed();
}

static const struct nami_fb_hw_ops mdss_fb_hw_ops = {
	NAMI_OPS_INIT(NAMI_FB_HW_OPS_ABI_VERSION, struct nami_fb_hw_ops),
	.name                     = "qcom-dpu",
	.probe                    = mdss_fb_probe,
	.bind_shell               = mdss_bind_shell,
	.has_flip                 = mdss_has_flip,
	.ds_eligible              = mdss_ds_eligible,
	.configure_canvas         = mdss_configure_canvas,
	.ds_active                = mdss_ds_active,
	.get_lm_half              = mdss_get_lm_half,
	.get_layers_mask          = mdss_get_layers_mask,
	.dsi_init                 = mdss_dsi_init,
	.dsi_send                 = mdss_dsi_send,
	.dsi_status               = mdss_dsi_status,
	.dsi_busy                 = mdss_dsi_busy,
	.frame_count              = mdss_frame_count,
	.autorefresh_get          = mdss_autorefresh_get,
	.autorefresh_set          = mdss_autorefresh_set,
	.scale_tear_vsync         = mdss_scale_tear_vsync,
	.fc_diag_log              = mdss_fc_diag_log,
	.vsync_irq_set_mode       = mdss_vsync_irq_set_mode,
	.vsync_irq_mask           = mdss_vsync_irq_mask,
	.vsync_irq_get_state      = mdss_vsync_irq_get_state,
	.vsync_irq_note_tick      = mdss_vsync_irq_note_tick,
	.vsync_irq_5s_line        = mdss_vsync_irq_5s_line,
	.panel_stride             = mdss_panel_stride,
	.panel_reset_front        = mdss_panel_reset_front,
	.flip                     = mdss_flip,
	.flip_state               = mdss_flip_state,
	.scanout_enter            = mdss_scanout_enter,
	.scanout_flip             = mdss_scanout_flip,
	.scanout_check_latch      = mdss_scanout_check_latch,
	.scanout_leave            = mdss_scanout_leave,
	.scanout_is_ssplit        = mdss_scanout_is_ssplit,
	.scanout_5s_stats         = mdss_scanout_5s_stats,
	.set_dither_boot          = mdss_set_dither_boot,
	.invalidate_corners_stage = mdss_invalidate_corners_stage,
	.cm_write                 = mdss_cm_write,
	.cm_lone_flush            = mdss_cm_lone_flush,
	.cm_check_flush           = mdss_cm_check_flush,
	.cm_dump                  = mdss_cm_dump,
	.mdp_cmd                  = mdss_mdp_cmd,
	.mdp_timer_fired          = mdss_mdp_timer_fired,
	.get_diag_state           = mdss_get_diag_state,
	.notify_frame             = mdss_notify_frame,
	.notify_display_changed   = mdss_notify_display_changed,
};

/*
 * Register Qualcomm MDSS hardware framebuffer ops during pre-root NAMI_PHASE_BUS
 * (after NAMI_PHASE_PROFILE and before StartIOKitMatching() -> AppleCLCD::start()).
 */
void
nami_mdss_fb_init(void)
{
	const struct nami_mdss_profile *prof = sweet_mdss_profile();
	if (prof == NULL) {
		printf("SWEET FB: no matching display.mdss profile (board soc '%s', FDT '%s'): not starting\n",
		    nami_board_soc(), nami_fdt_compatible());
		nami_iface_decline("nami_fb_hw_ops", "chip-absent");
		return;
	}
	(void)nami_fb_hw_register(&mdss_fb_hw_ops, NULL);
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_BUS, "fb_mdss", nami_mdss_fb_init);

#endif /* ARM64_BOARD_CONFIG_NAMI */
