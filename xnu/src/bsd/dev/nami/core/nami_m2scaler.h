/*
 * NamiOS vendor-neutral hardware 2D scaler / colorspace converter (M2Scaler)
 * interconnect (SYS-79b).
 *
 * Decouples the generic Apple `AppleM2ScalerCSCDriver` / `IOSurfaceAccelerator`
 * IOKit C++ shell (`iokit/Kernel/arm/nami/NamiM2Scaler.cpp`) from SoC-specific
 * hardware scaler/writeback backends (such as Qualcomm MDSS VIG1->LM2->WB2).
 *
 * Strictly additive in KPI ABI v2. Dual-compiles in XNU (KERNEL, C11 & C++20)
 * and standalone host tests (!KERNEL). Contains zero hardware- or vendor-
 * specific references.
 */
#ifndef _NAMI_M2SCALER_H_
#define _NAMI_M2SCALER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_M2SCALER_NAME_MAX        64u
#define NAMI_M2SCALER_DESC_MAX        128u
#define NAMI_M2SCALER_OPS_ABI_VERSION 1u

/* Color space matrix identifiers shared between the IOKit shell and HW backends. */
enum nami_m2scaler_csc {
	NAMI_M2_CSC_601_LIM   = 0,
	NAMI_M2_CSC_601_FULL  = 1,
	NAMI_M2_CSC_709_LIM   = 2,
	NAMI_M2_CSC_709_FULL  = 3,
	NAMI_M2_CSC_2020_LIM  = 4,
	NAMI_M2_CSC_2020_FULL = 5,
};

/* Surface pixel format class for chip-neutral hardware blit descriptors. */
enum nami_m2scaler_fmt {
	NAMI_M2_FMT_UNKNOWN = 0,
	NAMI_M2_FMT_BGRA8   = 1,
	NAMI_M2_FMT_RGBA8   = 2,
	NAMI_M2_FMT_ARGB8   = 3,
	NAMI_M2_FMT_ABGR8   = 4,
	NAMI_M2_FMT_NV12    = 5,
	NAMI_M2_FMT_P010    = 6,
};

/* Reason reported in nami_m2scaler_result.fallback_reason when HW declines a blit. */
enum nami_m2scaler_fb_reason {
	NAMI_M2_FB_NONE    = 0,
	NAMI_M2_FB_BUSY    = 1, /* Hardware pipeline busy (e.g. pipe owned by scanout) */
	NAMI_M2_FB_FMT     = 2, /* Unsupported pixel format or compression */
	NAMI_M2_FB_GEOM    = 3, /* Unsupported geometry or scale ratio */
	NAMI_M2_FB_OPTS    = 4, /* Unsupported transform options */
	NAMI_M2_FB_MMU     = 5, /* IOMMU mapping / slot acquisition failure */
	NAMI_M2_FB_TIMEOUT = 6, /* Hardware transfer timed out */
};

/* Bitflags for nami_m2scaler_blit_req.flags */
#define NAMI_M2_BLIT_NEAREST        (1u << 0)
#define NAMI_M2_BLIT_ALPHA_OVERRIDE (1u << 1)
#define NAMI_M2_BLIT_HW_COPY        (1u << 2) /* allow 1:1 same-format YUV through HW */

struct nami_m2scaler_caps {
	uint32_t valid;
	char     driver_name[NAMI_M2SCALER_NAME_MAX];
	char     hw_desc[NAMI_M2SCALER_DESC_MAX];
	uint32_t min_src_w;
	uint32_t min_src_h;
	uint32_t max_src_w;
	uint32_t max_src_h;
	uint32_t min_dst_w;
	uint32_t min_dst_h;
	uint32_t max_dst_w;
	uint32_t max_dst_h;
	uint32_t max_h_upscale;
	uint32_t max_h_downscale;
	uint32_t max_v_upscale;
	uint32_t max_v_downscale;
	uint32_t flags;
};

struct nami_m2scaler_plane_desc {
	uint32_t surface_id;
	uint32_t fmt;          /* enum nami_m2scaler_fmt */
	uint32_t width;
	uint32_t height;
	uint32_t off0;
	uint32_t stride0;
	uint32_t off1;
	uint32_t stride1;
	uint64_t mem_cookie;   /* opaque backing-memory token for IOMMU slot lookup */
	uint64_t cached_iova;  /* non-zero if caller already has a valid RO scanout IOVA */
	uint32_t csc;          /* enum nami_m2scaler_csc */
	uint32_t reserved;
};

struct nami_m2scaler_blit_req {
	struct nami_m2scaler_plane_desc src;
	struct nami_m2scaler_plane_desc dst;
	uint64_t src_x16;      /* 16.16 fixed-point source crop */
	uint64_t src_y16;
	uint64_t src_w16;
	uint64_t src_h16;
	uint32_t dst_x;
	uint32_t dst_y;
	uint32_t dst_w;
	uint32_t dst_h;
	uint32_t flags;        /* NAMI_M2_BLIT_* */
	uint32_t tune_bits;    /* runtime tuning bits from nami.display.m2scaler */
	uint8_t  alpha_val;
	uint8_t  pad[3];
};

struct nami_m2scaler_result {
	uint32_t stripes;         /* hardware stripes executed */
	uint32_t fallback_reason; /* enum nami_m2scaler_fb_reason on non-zero return */
};

/*
 * Vendor-neutral hardware 2D scaler backend operations table.
 * `query_caps` and `blit` are required; `get_faults` is optional (NULL -> 0).
 */
struct nami_m2scaler_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int      (*query_caps)(void *ctx, struct nami_m2scaler_caps *caps_out);
	int      (*blit)(void *ctx, const struct nami_m2scaler_blit_req *req,
	             struct nami_m2scaler_result *res_out);
	uint32_t (*get_faults)(void *ctx);
};

int         nami_m2scaler_register_ops(const struct nami_m2scaler_ops *ops, void *ctx);
void        nami_m2scaler_unregister_ops(void);
bool        nami_m2scaler_is_registered(void);
const char *nami_m2scaler_driver_name(void);
int         nami_m2scaler_query_caps(struct nami_m2scaler_caps *caps_out);
int         nami_m2scaler_blit(const struct nami_m2scaler_blit_req *req,
                struct nami_m2scaler_result *res_out);
uint32_t    nami_m2scaler_get_faults(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_M2SCALER_H_ */
