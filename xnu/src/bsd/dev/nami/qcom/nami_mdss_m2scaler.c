/*
 * SYS-79b: Pure-C Qualcomm MDSS DPU writeback scaler backend for
 * AppleM2ScalerCSCDriver (`core/nami_m2scaler.h`).
 *
 * Drives the MDSS DPU 6.2/6.x writeback pipeline:
 *   VIG1 (QSEED3LITE/QSEED3 + CSC_10BIT) -> LM2 -> PP2 -> [CDM0 (CSC_10BIT + CDWN2)] -> CTL1 -> WB2
 *
 * Completely isolated from live 90 Hz display scanout on CTL0 (DMA0..2 + VIG0 + LM0/1 + PP0/1).
 * Uses RW dynamic slots in the display IOMMU domain via core/nami_iommu.h and polls WB2_DONE
 * (MDP_SSPP_TOP0_INTR bit 4). Compiled into QcomDisplayMDSS.kext (100% pure C).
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
#include <mach/mach_time.h>
#include <pexpert/arm64/nami_board.h>

#include "nami_fdt.h"
#include "nami_iface.h"
#include "nami_iommu.h"
#include "nami_kpi.h"
#include "nami_m2scaler.h"
#include "nami_mdss_profile.h"
#include "nami_startup.h"

/* Intra-kext MDSS register accessors provided by QcomDisplayMDSS (NamiFramebuffer.cpp). */
extern uint32_t sweet_mdp_rd(uint32_t off);
extern void     sweet_mdp_wr(uint32_t off, uint32_t v);

/* Intra-kext VIG1/WB2 serialization exported for NamiFramebuffer.cpp within QcomDisplayMDSS. */
void sweet_m2scaler_hw_lock(void);
void sweet_m2scaler_hw_unlock(void);
void nami_mdss_m2scaler_init(void);

static inline nami_iommu_domain_t *
m2_iommu_dom(void)
{
	return nami_iommu_find(NAMI_IOMMU_DOMAIN_DISPLAY);
}

/* ---- SM7250 DPU 6.2 Register Offsets (from MDSS base 0x0ae00000) ---- */
#define M2_INTR_EN              0x01010u
#define M2_INTR_STATUS          0x01014u
#define M2_INTR_CLEAR           0x01018u
#define M2_INTR_WB2_DONE        (1u << 4)

#define M2_CTL(n)               (0x02000u + 0x200u * (n))
#define M2_CTL_LAYER(lm)        (0x000u + 4u * (lm))
#define M2_CTL_TOP              0x014u
#define M2_CTL_FLUSH            0x018u
#define M2_CTL_START            0x01cu
#define M2_CTL_SW_RESET         0x030u
#define M2_CTL_WB_ACTIVE        0x0ecu
#define M2_CTL_CDM_ACTIVE       0x0f8u
#define M2_CTL_WB_FLUSH         0x108u
#define M2_CTL_CDM_FLUSH        0x114u

#define M2_VIG1                 0x07000u
#define M2_SSPP_SRC_SIZE        0x000u
#define M2_SSPP_SRC_IMG         0x004u
#define M2_SSPP_SRC_XY          0x008u
#define M2_SSPP_OUT_SIZE        0x00cu
#define M2_SSPP_OUT_XY          0x010u
#define M2_SSPP_SRC0            0x014u
#define M2_SSPP_SRC1            0x018u
#define M2_SSPP_SRC2            0x01cu
#define M2_SSPP_YSTRIDE0        0x024u
#define M2_SSPP_YSTRIDE1        0x028u
#define M2_SSPP_FORMAT          0x030u
#define M2_SSPP_UNPACK          0x034u
#define M2_SSPP_OP_MODE         0x038u
#define M2_SSPP_PE(k, r)        (0x100u + 0x10u * (k) + 4u * (r))

#define M2_QS_BASE              0x00a00u
#define M2_QS_OP_MODE           (M2_QS_BASE + 0x004u)
#define M2_QS_STEP_Y_H          (M2_QS_BASE + 0x010u)
#define M2_QS_STEP_Y_V          (M2_QS_BASE + 0x014u)
#define M2_QS_STEP_UV_H         (M2_QS_BASE + 0x018u)
#define M2_QS_STEP_UV_V         (M2_QS_BASE + 0x01cu)
#define M2_QS_PRELOAD           (M2_QS_BASE + 0x020u)
#define M2_QS_SRC_SIZE          (M2_QS_BASE + 0x040u)
#define M2_QS_SRC_SIZE_UV       (M2_QS_BASE + 0x044u)
#define M2_QS_DST_SIZE          (M2_QS_BASE + 0x048u)
#define M2_QS_INIT_Y_H          (M2_QS_BASE + 0x090u)
#define M2_QS_INIT_Y_V          (M2_QS_BASE + 0x094u)
#define M2_QS_INIT_UV_H         (M2_QS_BASE + 0x098u)
#define M2_QS_INIT_UV_V         (M2_QS_BASE + 0x09cu)
#define M2_VIG_CSC_10           0x01a00u

#define M2_LM2                  0x47000u
#define M2_LM_OUT_SIZE          0x004u
#define M2_LM_BLEND0_OP         0x020u
#define M2_LM_BLEND0_ALPHA      0x024u
#define M2_BLEND_OPAQUE         0x00000400u

#define M2_WB2                  0x66000u
#define M2_WB_DST_FORMAT        0x000u
#define M2_WB_DST_OP_MODE       0x004u
#define M2_WB_DST_PACK_PATTERN  0x008u
#define M2_WB_DST0_ADDR         0x00cu
#define M2_WB_DST1_ADDR         0x010u
#define M2_WB_DST2_ADDR         0x014u
#define M2_WB_DST3_ADDR         0x018u
#define M2_WB_DST_YSTRIDE0      0x01cu
#define M2_WB_DST_YSTRIDE1      0x020u
#define M2_WB_DST_WRITE_CONFIG  0x048u
#define M2_WB_OUT_SIZE          0x074u
#define M2_WB_ALPHA_X_VALUE     0x078u
#define M2_WB_MUX               0x150u
#define M2_WB_CLK_CTRL          0x178u
#define M2_WB_DST_ADDR_SW_STAT  0x2b0u
#define M2_WB_OUT_IMAGE_SIZE    0x2c0u
#define M2_WB_OUT_XY            0x2c4u

/* NOTE: CDM0 ends at 0x0ae7a428 (len 0x228, CDM_MUX at +0x224). Never access past +0x224! */
#define M2_CDM0                 0x7a200u
#define M2_CDM_CSC_10_OPMODE    0x000u
#define M2_CDM_CSC_10_COEFF0    0x004u
#define M2_CDM_CDWN2_OP_MODE    0x100u
#define M2_CDM_CDWN2_CLAMP_OUT  0x104u
#define M2_CDM_CDWN2_OUT_SIZE   0x130u
#define M2_CDM_HDMI_PACK_OP     0x200u
#define M2_CDM_MUX              0x224u

/* DPU pixel format registers (verified on SM7250 DPU 6.2) */
#define M2_FMT_RGBA8            0x000237ffu     /* 8888 4bpp */
#define M2_FMT_RGBA8_ALPHAX     (0x000237ffu | (1u << 14)) /* WB2 DST_ALPHA_X fill */
#define M2_FMT_NV12             0x0192923fu     /* 2-plane 4:2:0 Y + interleaved CbCr */
#define M2_FMT_P010             0x0194d23fu     /* 10-bit 2-plane 4:2:0 MSB-aligned P010 */
#define M2_UNPACK_BGRA          0x03020001u     /* mem B,G,R,A -> C1=B,C0=G,C2=R,C3=A */
#define M2_UNPACK_RGBA          0x03010002u     /* mem R,G,B,A -> C2=R,C0=G,C1=B,C3=A */
#define M2_UNPACK_ARGB          0x02000103u     /* mem A,R,G,B */
#define M2_UNPACK_ABGR          0x01000203u     /* mem A,B,G,R */
#define M2_UNPACK_NV12          0x00000201u     /* Cb, Cr interleaved (NV12 / P010) */

#define M2_MAX_STRIPE_W         1920u
#define M2_MODE_PRELOAD_H(m)    (((uint32_t)(m) >> 8) & 0x7fu)

static nami_kpi_mtx_t *sweet_m2_hw_lock = NULL;
static bool m2_cdm_was_active = true;
static const struct nami_mdss_profile *sweet_m2_mdss_prof = NULL;
static bool sweet_m2_mdss_probed = false;

static const struct nami_mdss_profile *
sweet_m2_profile(void)
{
	if (!__atomic_load_n(&sweet_m2_mdss_probed, __ATOMIC_ACQUIRE)) {
		const struct nami_mdss_profile *p = nami_mdss_profile_active(NULL);
		__atomic_store_n(&sweet_m2_mdss_prof, p, __ATOMIC_RELEASE);
		__atomic_store_n(&sweet_m2_mdss_probed, true, __ATOMIC_RELEASE);
	}
	return __atomic_load_n(&sweet_m2_mdss_prof, __ATOMIC_ACQUIRE);
}

static nami_kpi_mtx_t *
m2_get_hw_lock(void)
{
	nami_kpi_mtx_t *l = __atomic_load_n(&sweet_m2_hw_lock, __ATOMIC_ACQUIRE);
	if (l != NULL) {
		return l;
	}
	nami_kpi_mtx_t *nl = nami_kpi_mtx_alloc("nami_m2_hw");
	if (nl == NULL) {
		return NULL;
	}
	nami_kpi_mtx_t *expected = NULL;
	if (!__atomic_compare_exchange_n(&sweet_m2_hw_lock, &expected, nl, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		nami_kpi_mtx_free(nl);
		return expected;
	}
	return nl;
}

void
sweet_m2scaler_hw_lock(void)
{
	nami_kpi_mtx_t *l = m2_get_hw_lock();
	if (l != NULL) {
		nami_kpi_mtx_lock(l);
	}
}

void
sweet_m2scaler_hw_unlock(void)
{
	m2_cdm_was_active = true; /* force CDM0 flush after any external VIG1/WB2/CDM0 user (e.g. p mdp wb) */
	nami_kpi_mtx_t *l = __atomic_load_n(&sweet_m2_hw_lock, __ATOMIC_ACQUIRE);
	if (l != NULL) {
		nami_kpi_mtx_unlock(l);
	}
}

/* ---- Color space matrices (S4.9 13-bit signed packed pairs, verified against DPU 6.2) ---- */
static const uint32_t m2_vig_csc_mat[6][5] = {
	[NAMI_M2_CSC_601_LIM]   = { 0x00000254u, 0x02540331u, 0x1e601f37u, 0x04090254u, 0x00000000u },
	[NAMI_M2_CSC_601_FULL]  = { 0x00000200u, 0x020002ceu, 0x1e921f50u, 0x038b0200u, 0x00000000u },
	[NAMI_M2_CSC_709_LIM]   = { 0x00000254u, 0x02540395u, 0x1eef1f92u, 0x04390254u, 0x00000000u },
	[NAMI_M2_CSC_709_FULL]  = { 0x00000200u, 0x02000326u, 0x1f101fa0u, 0x03b60200u, 0x00000000u },
	[NAMI_M2_CSC_2020_LIM]  = { 0x00000254u, 0x0254035bu, 0x1eb31fa0u, 0x04490254u, 0x00000000u },
	[NAMI_M2_CSC_2020_FULL] = { 0x00000200u, 0x020002f3u, 0x1edb1facu, 0x03c30200u, 0x00000000u },
};

static const uint32_t m2_cdm_csc_mat[6][5] = {
	[NAMI_M2_CSC_601_LIM]   = { 0x01020083u, 0x1fb50032u, 0x00e11f6cu, 0x1f4500e1u, 0x00001fdcu },
	[NAMI_M2_CSC_601_FULL]  = { 0x012d0099u, 0x1faa003au, 0x01001f56u, 0x1f2a0100u, 0x00001fd6u },
	[NAMI_M2_CSC_709_LIM]   = { 0x013a005du, 0x1fcc0020u, 0x00e11f53u, 0x1f3400e1u, 0x00001febu },
	[NAMI_M2_CSC_709_FULL]  = { 0x016e006du, 0x1fc50025u, 0x01001f3bu, 0x1f170100u, 0x00001fe9u },
	[NAMI_M2_CSC_2020_LIM]  = { 0x013a005du, 0x1fcc0020u, 0x00e11f53u, 0x1f3400e1u, 0x00001febu },
	[NAMI_M2_CSC_2020_FULL] = { 0x016e006du, 0x1fc50025u, 0x01001f3bu, 0x1f170100u, 0x00001fe9u },
};

static void
m2_write_vig_csc(bool enable, uint32_t kind)
{
	uint32_t c = M2_VIG1 + M2_VIG_CSC_10;
	if (!enable) {
		sweet_mdp_wr(c, 0u);
		return;
	}
	if (kind > NAMI_M2_CSC_2020_FULL) {
		kind = NAMI_M2_CSC_709_LIM;
	}
	bool full = (kind == NAMI_M2_CSC_601_FULL || kind == NAMI_M2_CSC_709_FULL ||
	    kind == NAMI_M2_CSC_2020_FULL);
	const uint32_t *m = m2_vig_csc_mat[kind];
	for (uint32_t i = 0; i < 5u; i++) {
		sweet_mdp_wr(c + 0x04u + 4u * i, m[i]);
	}
	if (full) {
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
	sweet_mdp_wr(c + 0x30u, full ? 0x0000u : 0xffc0u);
	sweet_mdp_wr(c + 0x34u, 0xfe00u);
	sweet_mdp_wr(c + 0x38u, 0xfe00u);
	sweet_mdp_wr(c + 0x3cu, 0u);
	sweet_mdp_wr(c + 0x40u, 0u);
	sweet_mdp_wr(c + 0x44u, 0u);
	sweet_mdp_wr(c + 0x00u, 3u); /* VIG_CSC_10_EN (bit 0) | SRC_DATAFMT_YUV (bit 1) */
}

static void
m2_write_cdm_csc(bool enable, uint32_t kind)
{
	uint32_t cdm = M2_CDM0;
	if (!enable) {
		sweet_mdp_wr(cdm + M2_CDM_CSC_10_OPMODE, 0u);
		sweet_mdp_wr(cdm + M2_CDM_CDWN2_OP_MODE, 0u);
		sweet_mdp_wr(cdm + M2_CDM_MUX, (sweet_mdp_rd(cdm + M2_CDM_MUX) & ~0xfu) | 0xfu);
		return;
	}
	if (kind > NAMI_M2_CSC_2020_FULL) {
		kind = NAMI_M2_CSC_601_LIM;
	}
	bool full = (kind == NAMI_M2_CSC_601_FULL || kind == NAMI_M2_CSC_709_FULL ||
	    kind == NAMI_M2_CSC_2020_FULL);
	const uint32_t *m = m2_cdm_csc_mat[kind];
	uint32_t c = cdm + M2_CDM_CSC_10_COEFF0;
	for (uint32_t i = 0; i < 5u; i++) {
		sweet_mdp_wr(c + 4u * i, m[i]);
	}
	/* Pre-clamp [0..0x3ff] for R, G, B */
	sweet_mdp_wr(c + 0x14u, 0x000003ffu);
	sweet_mdp_wr(c + 0x18u, 0x000003ffu);
	sweet_mdp_wr(c + 0x1cu, 0x000003ffu);
	/* Post-clamp for Y, Cb, Cr */
	if (full) {
		sweet_mdp_wr(c + 0x20u, 0x000003ffu);
		sweet_mdp_wr(c + 0x24u, 0x000003ffu);
		sweet_mdp_wr(c + 0x28u, 0x000003ffu);
	} else {
		sweet_mdp_wr(c + 0x20u, (0x040u << 16) | 0x3acu);
		sweet_mdp_wr(c + 0x24u, (0x040u << 16) | 0x3c0u);
		sweet_mdp_wr(c + 0x28u, (0x040u << 16) | 0x3c0u);
	}
	/* Pre-bias: 0 */
	sweet_mdp_wr(c + 0x2cu, 0u);
	sweet_mdp_wr(c + 0x30u, 0u);
	sweet_mdp_wr(c + 0x34u, 0u);
	/* Post-bias: Y (+64 limited / 0 full), Cb (+512), Cr (+512) */
	sweet_mdp_wr(c + 0x38u, full ? 0x0000u : 0x0040u);
	sweet_mdp_wr(c + 0x3cu, 0x0200u);
	sweet_mdp_wr(c + 0x40u, 0x0200u);
	sweet_mdp_wr(cdm + M2_CDM_CSC_10_OPMODE, 0x5u); /* EN | DST_FMT_YUV */
}

static bool
m2_fmt_to_unpack(uint32_t fmt, uint32_t *unpack_out, bool *is_yuv_out, bool *is_p010_out)
{
	*is_yuv_out = false;
	*is_p010_out = false;
	switch (fmt) {
	case NAMI_M2_FMT_BGRA8:
		*unpack_out = M2_UNPACK_BGRA;
		return true;
	case NAMI_M2_FMT_RGBA8:
		*unpack_out = M2_UNPACK_RGBA;
		return true;
	case NAMI_M2_FMT_ARGB8:
		*unpack_out = M2_UNPACK_ARGB;
		return true;
	case NAMI_M2_FMT_ABGR8:
		*unpack_out = M2_UNPACK_ABGR;
		return true;
	case NAMI_M2_FMT_NV12:
		*unpack_out = M2_UNPACK_NV12;
		*is_yuv_out = true;
		return true;
	case NAMI_M2_FMT_P010:
		*unpack_out = M2_UNPACK_NV12;
		*is_yuv_out = true;
		*is_p010_out = true;
		return true;
	default:
		return false;
	}
}

/* ---- Hardware Stripe Execution on VIG1 -> LM2 -> PP2 -> [CDM0] -> CTL1 -> WB2 ---- */
static bool
m2_hw_run_stripe(uint32_t srcIova, const struct nami_m2scaler_plane_desc *sg,
    uint32_t srcUnpack, bool srcYuv, bool srcP010,
    uint32_t srcXInt, uint32_t srcYInt, uint32_t srcCropW, uint32_t srcCropH,
    int32_t initX, int32_t initY, uint32_t stepX, uint32_t stepY,
    uint32_t dstIova, const struct nami_m2scaler_plane_desc *dg,
    uint32_t dstUnpack, bool dstYuv,
    uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH,
    uint8_t alphaVal, bool nearest, uint32_t tuneBits)
{
	uint32_t v = M2_VIG1, lm = M2_LM2, c = M2_CTL(1), wb = M2_WB2, cdm = M2_CDM0;

	uint32_t src_img = (sg->height << 16) | sg->width;
	uint32_t src_sz = (srcCropH << 16) | srcCropW;
	uint32_t src_xy = (srcYInt << 16) | srcXInt;
	uint32_t uv_sz = ((srcCropH >> 1) << 16) | (srcCropW >> 1);
	uint32_t dst_sz = (dstH << 16) | dstW;

	/* Program VIG1 */
	sweet_mdp_wr(v + M2_SSPP_SRC_IMG, src_img);
	sweet_mdp_wr(v + M2_SSPP_SRC_SIZE, src_sz);
	sweet_mdp_wr(v + M2_SSPP_SRC_XY, src_xy);
	sweet_mdp_wr(v + M2_SSPP_OUT_SIZE, dst_sz);
	sweet_mdp_wr(v + M2_SSPP_OUT_XY, 0u);
	sweet_mdp_wr(v + M2_SSPP_SRC0, srcIova + sg->off0);
	sweet_mdp_wr(v + M2_SSPP_SRC1, srcYuv ? (srcIova + sg->off1) : 0u);
	sweet_mdp_wr(v + M2_SSPP_SRC2, 0u);
	sweet_mdp_wr(v + M2_SSPP_YSTRIDE0, srcYuv ? ((sg->stride1 << 16) | sg->stride0) : sg->stride0);
	sweet_mdp_wr(v + M2_SSPP_YSTRIDE1, 0u);
	sweet_mdp_wr(v + M2_SSPP_FORMAT, srcP010 ? M2_FMT_P010 : (srcYuv ? M2_FMT_NV12 : M2_FMT_RGBA8));
	sweet_mdp_wr(v + M2_SSPP_UNPACK, srcUnpack);
	sweet_mdp_wr(v + M2_SSPP_OP_MODE, 0u);
	for (uint32_t k = 0; k < 3u; k++) {
		sweet_mdp_wr(v + M2_SSPP_PE(k, 0), 0u);
		sweet_mdp_wr(v + M2_SSPP_PE(k, 1), 0u);
		sweet_mdp_wr(v + M2_SSPP_PE(k, 2), (srcYuv && k == 1u) ? uv_sz : src_sz);
	}
	m2_write_vig_csc(srcYuv, sg->csc);

	/* QSEED3LITE on VIG1 (bypass only on exact 1:1 RGB without subpixel phase) */
	uint32_t qop = 0u;
	if (srcYuv || srcCropW != dstW || srcCropH != dstH || initX != 0 || initY != 0) {
		uint32_t y_filt = nearest ? 1u : 3u;
		qop = 1u | (y_filt << 16) | (1u << 31);
		if (srcYuv) {
			qop |= (1u << 12) | (y_filt << 24);
		} else {
			qop |= (1u << 14) | (1u << 10) | (1u << 29);
		}
	}
	sweet_mdp_wr(v + M2_QS_STEP_Y_H, stepX & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_STEP_UV_H, (srcYuv ? (stepX >> 1) : stepX) & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_STEP_Y_V, stepY & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_STEP_UV_V, (srcYuv ? (stepY >> 1) : stepY) & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_INIT_Y_H, (uint32_t)initX & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_INIT_UV_H, (uint32_t)(srcYuv ? (initX >> 1) : initX) & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_INIT_Y_V, (uint32_t)initY & 0xffffffu);
	sweet_mdp_wr(v + M2_QS_INIT_UV_V, (uint32_t)(srcYuv ? (initY >> 1) : initY) & 0xffffffu);
	/* SYS-04 / SYS-60: preload from display.mdss profile (5/3 on SM7250/SM7150 QSEED3LITE, 4/4 on SM8150 QSEED3) */
	const struct nami_mdss_profile *prof = sweet_m2_profile();
	uint32_t defPreH = (prof != NULL && prof->m2_preload_h != 0u) ? prof->m2_preload_h : 5u;
	uint32_t defPreV = (prof != NULL && prof->m2_preload_v != 0u) ? prof->m2_preload_v : 3u;
	uint32_t preH = M2_MODE_PRELOAD_H(tuneBits) ? M2_MODE_PRELOAD_H(tuneBits) : defPreH;
	uint32_t preV = defPreV & 0xffu;
	sweet_mdp_wr(v + M2_QS_PRELOAD, (preV << 24) | (preH << 16) | (preV << 8) | preH); /* UV v, UV h, Y v, Y h */
	sweet_mdp_wr(v + M2_QS_SRC_SIZE, src_sz);
	sweet_mdp_wr(v + M2_QS_SRC_SIZE_UV, srcYuv ? uv_sz : src_sz);
	sweet_mdp_wr(v + M2_QS_DST_SIZE, dst_sz);
	sweet_mdp_wr(v + M2_QS_OP_MODE, qop);

	/* LM2: single opaque VIG1 stage */
	sweet_mdp_wr(lm + 0x00u, 0u);
	sweet_mdp_wr(lm + M2_LM_OUT_SIZE, dst_sz);
	sweet_mdp_wr(lm + M2_LM_BLEND0_OP, M2_BLEND_OPAQUE);
	sweet_mdp_wr(lm + M2_LM_BLEND0_ALPHA, 0x00ff0000u);

	/* CDM0 (optional RGB -> NV12 4:2:0) */
	if (dstYuv) {
		sweet_mdp_wr(cdm + M2_CDM_CDWN2_OUT_SIZE, dst_sz);
		sweet_mdp_wr(cdm + M2_CDM_CDWN2_CLAMP_OUT, 0x03ff0000u);
		/* EN(0) | H(1) | V(2) | H_AVG(1<<3) | V_AVG(1<<5) | 8BIT(7) = 0xaf */
		sweet_mdp_wr(cdm + M2_CDM_CDWN2_OP_MODE, 0xafu);
		sweet_mdp_wr(cdm + M2_CDM_HDMI_PACK_OP, 0u);
		sweet_mdp_wr(cdm + M2_CDM_MUX, (sweet_mdp_rd(cdm + M2_CDM_MUX) & ~0xfu) | 2u); /* PP2 */
		m2_write_cdm_csc(true, dg->csc);
	} else {
		m2_write_cdm_csc(false, dg->csc);
	}

	/* WB2 bound to PP2; advance destination pointers to (dstX, dstY) sub-rect */
	uint32_t wbAddr0, wbAddr1 = 0;
	if (dstYuv) {
		wbAddr0 = dstIova + dg->off0 + dstY * dg->stride0 + dstX;
		wbAddr1 = dstIova + dg->off1 + (dstY >> 1) * dg->stride1 + dstX;
	} else {
		wbAddr0 = dstIova + dg->off0 + dstY * dg->stride0 + dstX * 4u;
	}
	sweet_mdp_wr(wb + M2_WB_CLK_CTRL, 1u);
	sweet_mdp_wr(wb + M2_WB_MUX, (sweet_mdp_rd(wb + M2_WB_MUX) & ~0xfu) | 2u); /* PP2 */
	sweet_mdp_wr(wb + M2_WB_ALPHA_X_VALUE, (uint32_t)alphaVal);
	sweet_mdp_wr(wb + M2_WB_DST_FORMAT, dstYuv ? M2_FMT_NV12 : M2_FMT_RGBA8_ALPHAX);
	sweet_mdp_wr(wb + M2_WB_DST_OP_MODE, 0u);
	sweet_mdp_wr(wb + M2_WB_DST_PACK_PATTERN, dstUnpack);
	sweet_mdp_wr(wb + M2_WB_DST0_ADDR, wbAddr0);
	sweet_mdp_wr(wb + M2_WB_DST1_ADDR, wbAddr1);
	sweet_mdp_wr(wb + M2_WB_DST2_ADDR, 0u);
	sweet_mdp_wr(wb + M2_WB_DST3_ADDR, 0u);
	sweet_mdp_wr(wb + M2_WB_DST_YSTRIDE0, dstYuv ? ((dg->stride1 << 16) | dg->stride0) : dg->stride0);
	sweet_mdp_wr(wb + M2_WB_DST_YSTRIDE1, 0u);
	sweet_mdp_wr(wb + M2_WB_DST_WRITE_CONFIG, 0u);
	sweet_mdp_wr(wb + M2_WB_DST_ADDR_SW_STAT, 0u);
	sweet_mdp_wr(wb + M2_WB_OUT_IMAGE_SIZE, dst_sz);
	sweet_mdp_wr(wb + M2_WB_OUT_XY, 0u);
	sweet_mdp_wr(wb + M2_WB_OUT_SIZE, dst_sz);

	/* CTL1: VIG1@STAGE_0 on LM2, active WB2 (+ CDM0 if dstYuv), CMD mode, flush & start */
	sweet_mdp_wr(c + M2_CTL_LAYER(0), 0u);
	sweet_mdp_wr(c + M2_CTL_LAYER(1), 0u);
	sweet_mdp_wr(c + M2_CTL_LAYER(2), 0x01000010u); /* BORDER_OUT | VIG1@STAGE_0 */
	sweet_mdp_wr(c + 0x48u, 0u);
	sweet_mdp_wr(c + 0x78u, 0u);
	sweet_mdp_wr(c + M2_CTL_TOP, (1u << 17));
	sweet_mdp_wr(c + M2_CTL_WB_ACTIVE, (1u << 2));
	bool needCdmFlush = dstYuv || m2_cdm_was_active;
	sweet_mdp_wr(c + M2_CTL_CDM_ACTIVE, dstYuv ? 1u : 0u);
	sweet_mdp_wr(c + M2_CTL_WB_FLUSH, (1u << 2));
	if (needCdmFlush) {
		sweet_mdp_wr(c + M2_CTL_CDM_FLUSH, 1u);
	}
	uint32_t flush = (1u << 1) | (1u << 8) | (1u << 16) | (1u << 17) | (needCdmFlush ? (1u << 26) : 0u);
	sweet_mdp_wr(M2_INTR_CLEAR, M2_INTR_WB2_DONE);
	__asm__ volatile ("dsb sy" ::: "memory");
	sweet_mdp_wr(c + M2_CTL_FLUSH, flush);
	sweet_mdp_wr(c + M2_CTL_START, 1u);

	/* Poll real WB2_DONE (MDP_INTR_STATUS bit 4) + CTL1_FLUSH == 0 (up to 50 ms).
	 * Short spin (300 us) keeps small thumbnails at 35-300 us; multi-ms 1080p/4K
	 * frames yield via nami_kpi_sleep_ms(1) instead of burning 100% CPU while DMA runs. */
	bool done = false;
	uint64_t deadline = 0;
	clock_interval_to_deadline(50, NSEC_PER_MSEC, &deadline);
	for (uint32_t i = 0; ; i++) {
		uint32_t ist = sweet_mdp_rd(M2_INTR_STATUS);
		uint32_t rem = sweet_mdp_rd(c + M2_CTL_FLUSH);
		if ((ist & M2_INTR_WB2_DONE) != 0 && rem == 0) {
			done = true;
			break;
		}
		if (mach_absolute_time() >= deadline) {
			break;
		}
		if (i < 30u) {
			nami_kpi_delay_us(10u);
		} else {
			nami_kpi_sleep_ms(1u);
		}
	}
	if (done) {
		sweet_mdp_wr(M2_INTR_CLEAR, M2_INTR_WB2_DONE);
		m2_cdm_was_active = dstYuv;
		__asm__ volatile ("dsb sy" ::: "memory");
	} else {
		printf("SWEET M2: WB2_DONE timeout! ctl1_flush=%#x intr=%#x faults=%u (%ux%u->%ux%u dstYuv=%d prevCdm=%d)\n",
		    sweet_mdp_rd(c + M2_CTL_FLUSH), sweet_mdp_rd(M2_INTR_STATUS), nami_iommu_faults(m2_iommu_dom()),
		    srcCropW, srcCropH, dstW, dstH, dstYuv ? 1 : 0, m2_cdm_was_active ? 1 : 0);
		/* Reset CTL1 so one hung transfer cannot wedge subsequent WB2 frames */
		sweet_mdp_wr(c + M2_CTL_SW_RESET, 1u);
		for (uint32_t i = 0; i < 200u && (sweet_mdp_rd(c + M2_CTL_SW_RESET) & 1u); i++) {
			nami_kpi_delay_us(10u);
		}
		m2_cdm_was_active = true;
	}
	return done;
}

static int
mdss_m2scaler_query_caps(__unused void *ctx, struct nami_m2scaler_caps *caps)
{
	const struct nami_mdss_profile *prof = sweet_m2_profile();
	if (prof == NULL || prof->scaler_kind == NAMI_MDSS_SCALER_NONE) {
		return ENODEV;
	}
	strlcpy(caps->driver_name, "qcom-mdss", sizeof(caps->driver_name));
	snprintf(caps->hw_desc, sizeof(caps->hw_desc),
	    "profile '%s', scaler %s, VIG1->LM2->PP2->[CDM0]->CTL1->WB2",
	    prof->name,
	    prof->scaler_kind == NAMI_MDSS_SCALER_QSEED3LITE ? "qseed3lite" : "qseed3");
	caps->min_src_w = 16u;
	caps->min_src_h = 16u;
	caps->max_src_w = 8192u;
	caps->max_src_h = 8192u;
	caps->min_dst_w = 16u;
	caps->min_dst_h = 16u;
	caps->max_dst_w = 8192u;
	caps->max_dst_h = 8192u;
	caps->max_h_upscale = 16u;
	caps->max_h_downscale = 4u;
	caps->max_v_upscale = 16u;
	caps->max_v_downscale = 4u;
	return 0;
}

static int
mdss_m2scaler_blit(__unused void *ctx, const struct nami_m2scaler_blit_req *req,
    struct nami_m2scaler_result *res)
{
	const struct nami_mdss_profile *prof = sweet_m2_profile();
	if (prof == NULL || prof->scaler_kind == NAMI_MDSS_SCALER_NONE) {
		if (res != NULL) {
			res->fallback_reason = NAMI_M2_FB_BUSY;
		}
		return ENODEV;
	}

	const struct nami_m2scaler_plane_desc *sg = &req->src;
	const struct nami_m2scaler_plane_desc *dg = &req->dst;
	uint32_t srcUnpack = 0, dstUnpack = 0;
	bool srcYuv = false, srcP010 = false, dstYuv = false, dstP010 = false;
	if (!m2_fmt_to_unpack(sg->fmt, &srcUnpack, &srcYuv, &srcP010) ||
	    !m2_fmt_to_unpack(dg->fmt, &dstUnpack, &dstYuv, &dstP010) || dstP010) {
		if (res != NULL) {
			res->fallback_reason = NAMI_M2_FB_FMT;
		}
		return ENOTSUP;
	}

	/* Acquire display IOMMU IOVAs outside HW lock (pinning may sleep) */
	nami_iommu_domain_t *mdom = m2_iommu_dom();
	uint32_t srcIova = 0, dstIova = 0;
	int srcSlot = -1, dstSlot = -1;
	if (sg->cached_iova != 0 && sg->cached_iova < 0x100000000ULL) {
		srcIova = (uint32_t)sg->cached_iova;
	} else {
		uint64_t srcIova64 = 0;
		if (nami_iommu_acquire_surface(mdom, sg->surface_id, sg->mem_cookie,
		    NAMI_IOMMU_PROT_READ, &srcIova64, &srcSlot) != 0 || srcIova64 > 0xffffffffULL) {
			if (srcSlot >= 0) {
				nami_iommu_release_slot(mdom, srcSlot);
			}
			if (res != NULL) {
				res->fallback_reason = NAMI_M2_FB_MMU;
			}
			return ENOMEM;
		}
		srcIova = (uint32_t)srcIova64;
	}
	/* Always map dst RW via dynamic CB2 slot (scanout PAs are mapped RO!). */
	uint64_t dstIova64 = 0;
	if (nami_iommu_acquire_surface(mdom, dg->surface_id, dg->mem_cookie,
	    NAMI_IOMMU_PROT_RW, &dstIova64, &dstSlot) != 0 || dstIova64 > 0xffffffffULL) {
		if (dstSlot >= 0) {
			nami_iommu_release_slot(mdom, dstSlot);
		}
		if (srcSlot >= 0) {
			nami_iommu_release_slot(mdom, srcSlot);
		}
		if (res != NULL) {
			res->fallback_reason = NAMI_M2_FB_MMU;
		}
		return ENOMEM;
	}
	dstIova = (uint32_t)dstIova64;

	nami_kpi_mtx_t *hwLock = m2_get_hw_lock();
	if (hwLock == NULL) {
		if (dstSlot >= 0) {
			nami_iommu_release_slot(mdom, dstSlot);
		}
		if (srcSlot >= 0) {
			nami_iommu_release_slot(mdom, srcSlot);
		}
		if (res != NULL) {
			res->fallback_reason = NAMI_M2_FB_BUSY;
		}
		return ENOMEM;
	}

	nami_kpi_mtx_lock(hwLock);

	/* Ensure MDSS is alive and VIG1 is NOT staged on CTL0 (live panel or display-off splash) */
	uint32_t mdssRev = sweet_mdp_rd(0x0000u);
	uint32_t ctl0L0 = sweet_mdp_rd(M2_CTL(0) + M2_CTL_LAYER(0));
	uint32_t ctl0L1 = sweet_mdp_rd(M2_CTL(0) + M2_CTL_LAYER(1));
	if (mdssRev == 0u || mdssRev == 0xffffffffu || (((ctl0L0 | ctl0L1) & (7u << 3)) != 0)) {
		nami_kpi_mtx_unlock(hwLock);
		if (dstSlot >= 0) {
			nami_iommu_release_slot(mdom, dstSlot);
		}
		if (srcSlot >= 0) {
			nami_iommu_release_slot(mdom, srcSlot);
		}
		if (res != NULL) {
			res->fallback_reason = NAMI_M2_FB_BUSY;
		}
		return EBUSY;
	}

	uint64_t srcX16 = req->src_x16, srcY16 = req->src_y16;
	uint64_t srcW16 = req->src_w16, srcH16 = req->src_h16;
	uint32_t dstX = req->dst_x, dstY = req->dst_y, dstW = req->dst_w, dstH = req->dst_h;
	uint8_t alphaVal = (req->flags & NAMI_M2_BLIT_ALPHA_OVERRIDE) ? req->alpha_val : 0xffu;
	bool nearest = (req->flags & NAMI_M2_BLIT_NEAREST) != 0;

	/* Exact vertical QSEED3LITE step & init phase */
	uint64_t stepY64 = ((srcH16 << 5) + (dstH >> 1)) / dstH;
	uint32_t srcYInt = (uint32_t)(srcY16 >> 16);
	uint32_t srcYFrac = (uint32_t)(srcY16 & 0xffffULL);
	if (srcYuv && (srcYInt & 1u)) {
		srcYInt &= ~1u;
		srcYFrac += 0x10000u;
	}
	uint64_t srcCropH64 = ((uint64_t)srcYFrac + srcH16 + 0xffffULL) >> 16;
	uint32_t maxCropH = sg->height - srcYInt;
	uint32_t srcCropH = (srcCropH64 > maxCropH) ? maxCropH : (uint32_t)srcCropH64;
	if (srcYuv) {
		srcCropH = (srcCropH + 1u) & ~1u;
		if (srcCropH > maxCropH) {
			srcCropH = maxCropH & ~1u;
		}
	}
	int32_t initY = (int32_t)(srcYFrac << 5);

	/* Exact horizontal step (Q21) */
	uint64_t stepX64 = ((srcW16 << 5) + (dstW >> 1)) / dstW;

	/* Horizontal striping when srcCropW or dstW > M2_MAX_STRIPE_W */
	uint32_t maxStripeDstW = M2_MAX_STRIPE_W;
	uint32_t maxDstForSrcLimit = (uint32_t)(((uint64_t)M2_MAX_STRIPE_W << 21) / (stepX64 ? stepX64 : 1ULL));
	if (maxDstForSrcLimit < maxStripeDstW) {
		maxStripeDstW = maxDstForSrcLimit;
	}
	maxStripeDstW &= ~1u;
	if (maxStripeDstW < 16u) {
		maxStripeDstW = 16u;
	}

	bool allOk = (srcCropH >= 16u);
	bool timedOut = false;
	uint32_t stripes = 0;
	for (uint32_t dx = 0; dx < dstW && allOk;) {
		uint32_t sdw = dstW - dx;
		if (sdw > maxStripeDstW) {
			sdw = maxStripeDstW;
			if (dstW - (dx + sdw) < 16u) {
				sdw = ((dstW - dx) >> 1) & ~1u;
			}
		}
		uint64_t sX16 = srcX16 + ((uint64_t)dx * srcW16) / dstW;
		uint64_t sW16 = ((uint64_t)sdw * srcW16 + dstW - 1u) / dstW;
		if ((sX16 >> 16) >= sg->width) {
			allOk = false;
			break;
		}
		uint32_t sXInt = (uint32_t)(sX16 >> 16);
		uint32_t sXFrac = (uint32_t)(sX16 & 0xffffULL);
		if (srcYuv && (sXInt & 1u)) {
			sXInt &= ~1u;
			sXFrac += 0x10000u;
		}
		uint64_t sCropW64 = ((uint64_t)sXFrac + sW16 + 0xffffULL) >> 16;
		uint32_t maxCropW = sg->width - sXInt;
		uint32_t sCropW = (sCropW64 > maxCropW) ? maxCropW : (uint32_t)sCropW64;
		if (sCropW < 16u) {
			sCropW = 16u;
		}
		if (sCropW > maxCropW) {
			sCropW = maxCropW;
		}
		if (srcYuv) {
			sCropW = (sCropW + 1u) & ~1u;
			if (sCropW > maxCropW) {
				sCropW = maxCropW & ~1u;
			}
		}
		if (sCropW < 16u || srcCropH < 16u) {
			allOk = false;
			break;
		}
		int32_t initX = (int32_t)(sXFrac << 5);
		allOk = m2_hw_run_stripe(srcIova, sg, srcUnpack, srcYuv, srcP010,
		    sXInt, srcYInt, sCropW, srcCropH,
		    initX, initY, (uint32_t)stepX64, (uint32_t)stepY64,
		    dstIova, dg, dstUnpack, dstYuv,
		    dstX + dx, dstY, sdw, dstH,
		    alphaVal, nearest, req->tune_bits);
		if (!allOk) {
			timedOut = true;
		}
		stripes++;
		dx += sdw;
	}

	nami_kpi_mtx_unlock(hwLock);

	if (dstSlot >= 0) {
		nami_iommu_release_slot(mdom, dstSlot);
	}
	if (srcSlot >= 0) {
		nami_iommu_release_slot(mdom, srcSlot);
	}

	if (res != NULL) {
		res->stripes = stripes;
		if (!allOk) {
			res->fallback_reason = timedOut ? NAMI_M2_FB_TIMEOUT : NAMI_M2_FB_GEOM;
		}
	}
	if (!allOk) {
		return timedOut ? ETIMEDOUT : ENOTSUP;
	}
	return 0;
}

static uint32_t
mdss_m2scaler_get_faults(__unused void *ctx)
{
	return nami_iommu_faults(m2_iommu_dom());
}

static const struct nami_m2scaler_ops mdss_m2scaler_ops = {
	NAMI_OPS_INIT(NAMI_M2SCALER_OPS_ABI_VERSION, struct nami_m2scaler_ops),
	.name       = "qcom-mdss",
	.query_caps = mdss_m2scaler_query_caps,
	.blit       = mdss_m2scaler_blit,
	.get_faults = mdss_m2scaler_get_faults,
};

void
nami_mdss_m2scaler_init(void)
{
	const struct nami_mdss_profile *prof = sweet_m2_profile();
	if (prof == NULL || prof->scaler_kind == NAMI_MDSS_SCALER_NONE) {
		printf("SWEET M2: no matching display.mdss profile (board soc '%s', FDT '%s'): not starting\n",
		    nami_board_soc(), nami_fdt_compatible());
		nami_iface_decline("nami_m2scaler_ops", "chip-absent");
		return;
	}
	(void)m2_get_hw_lock();
	(void)nami_m2scaler_register_ops(&mdss_m2scaler_ops, NULL);
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_GRAPHICS, "m2scaler_mdss", nami_mdss_m2scaler_init);

#endif /* ARM64_BOARD_CONFIG_NAMI */
