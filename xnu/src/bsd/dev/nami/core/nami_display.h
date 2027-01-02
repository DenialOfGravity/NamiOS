/*
 * NamiOS display shared state, vendor-neutral scanout modifier caps, DPU
 * backend interconnect, and driver interface (SYS-12 step 6, SYS-22, SYS-26).
 *
 * Generic display state (display_off, pm_idle_flags, bl_nits, fb_sleep_blank),
 * scanout modifier negotiation (nami_display_caps), DPU backend operations
 * (nami_dpu_ops with warm linear framebuffer fallback), framebuffer hardware
 * backend ops (nami_fb_hw_ops), and pluggable panel selection (core/nami_panel.h)
 * live in core/ so IOPMrootDomain, sweet_motion, SweetMesa, NamiFramebuffer, and
 * NamiSurface do not link directly against hardware display drivers
 * (qcom/nami_mdss_fb.c or periph/nami_panel_*.c).
 *
 * Driver-to-core contract:
 *   1. Register display runtime hooks via nami_display_register() (optional).
 *   2. Register a hardware DPU backend via nami_dpu_register() (optional).
 *      When no DPU driver registers, core/ falls back to the warm bootloader
 *      linear framebuffer ("warm-linear-fb", NAMI_DISP_MOD_LINEAR only).
 *   3. Register static hardware geometry and supported scanout modifiers via
 *      nami_display_caps_register(). NAMI_DISP_MOD_LINEAR is always forced on
 *      as the universal baseline; optional modifiers (Qualcomm UBWC, ARM AFBC,
 *      NVIDIA block-linear) are advertised in supported_mods and negotiated
 *      with GPU capabilities (core/nami_gpu.h) and runtime policy.
 *   4. Panel drivers in periph/ register via nami_panel_register_ops()
 *      (core/nami_panel.h) and are selected at display startup.
 */
#ifndef _NAMI_DISPLAY_H_
#define _NAMI_DISPLAY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nami_abi.h"
#include "nami_panel.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Vendor-neutral scanout surface modifiers (SYS-22, SYS-43). */
#define NAMI_DISP_MOD_LINEAR     (1u << 0)  /* universal linear scanout (always supported) */
#define NAMI_DISP_MOD_QCOM_UBWC  (1u << 1)  /* Qualcomm UBWC compressed scanout */
#define NAMI_DISP_MOD_ARM_AFBC   (1u << 2)  /* ARM AFBC compressed scanout */
#define NAMI_DISP_MOD_NV_BLOCK   (1u << 3)  /* NVIDIA block-linear scanout */
#define NAMI_DISP_MOD_ARM_AFRC   (1u << 4)  /* ARM Fixed-Rate Compression scanout */
#define NAMI_DISP_MOD_AMD_DCC    (1u << 5)  /* AMD Delta Color Compression scanout (Exynos Xclipse/RDNA) */
#define NAMI_DISP_MOD_COMPRESSED (NAMI_DISP_MOD_QCOM_UBWC | NAMI_DISP_MOD_ARM_AFBC | \
                                  NAMI_DISP_MOD_NV_BLOCK | NAMI_DISP_MOD_ARM_AFRC | \
                                  NAMI_DISP_MOD_AMD_DCC)
#define NAMI_DISP_MOD_ALL        (NAMI_DISP_MOD_LINEAR | NAMI_DISP_MOD_COMPRESSED)

#define NAMI_DISP_NAME_MAX       64

/* Scanout geometry baselines & refresh-rate list limits (DSP-24). */
#define NAMI_DISPLAY_SLOT_LEN_LINEAR_MIN  0xab8000ULL  /* 4608 x 2436, 16 KiB pages */
#define NAMI_DISPLAY_SLOT_LEN_COMP_MIN    0xc00000ULL  /* 390 pt UBWC baseline */
#define NAMI_DISPLAY_MAX_REFRESH_RATES    8u

struct nami_display_refresh_list {
	uint32_t count;
	uint32_t rates[NAMI_DISPLAY_MAX_REFRESH_RATES];     /* sorted ascending Hz, unique */
	uint64_t period_ns[NAMI_DISPLAY_MAX_REFRESH_RATES]; /* nominal period (ns) per rate */
};

#define NAMI_DISPLAY_CAPS_ABI_VERSION    1u
#define NAMI_DPU_OPS_ABI_VERSION         1u
#define NAMI_DISPLAY_OPS_ABI_VERSION     1u
#define NAMI_SURFACE_MOD_OPS_ABI_VERSION 1u
#define NAMI_FB_HW_OPS_ABI_VERSION       1u

struct nami_display_caps {
	NAMI_ABI_HEADER;
	uint32_t valid;                           /* non-zero once populated by an active display driver */
	char     driver_name[NAMI_DISP_NAME_MAX]; /* human-readable display controller name (e.g. "qcom-dpu") */
	uint32_t panel_width;                     /* native panel pixels */
	uint32_t panel_height;
	uint32_t logical_width;                   /* presented logical pixels */
	uint32_t logical_height;
	uint32_t max_refresh_hz;                  /* peak panel refresh rate */
	uint32_t supported_mods;                  /* NAMI_DISP_MOD_* bitmask supported by DPU (LINEAR always set) */
	uint32_t enabled_mods;                    /* NAMI_DISP_MOD_* bitmask currently enabled by runtime policy */
	/* Optional scanout memory policy advertised by DPU driver (SYS-44; 0 = platform default / unbounded). */
	uint64_t scanout_max_pa;                  /* max physical DMA address (0 = IOMMU / unbounded; 1ULL<<32 for 32-bit bypass) */
	uint64_t scanout_slot_len;                /* bytes per scanout slot (0 = auto-sized from logical/panel geometry) */
	uint64_t scanout_carve_pa;                /* optional bootloader carve-out PA for slot 0 (0 = none) */
	uint32_t scanout_align;                   /* required row stride alignment in bytes (0 = default 64 B) */
};

/* Linear / modifier-tagged frame descriptor for nami_dpu_ops.present_surface() (SYS-26). */
struct nami_dpu_surface {
	const void *pixels;       /* kernel VA of pixel data (required for warm linear FB fallback) */
	uint64_t    phys_addr;    /* physical address (optional for DMA-capable DPU backends) */
	uint32_t    width;
	uint32_t    height;
	uint32_t    stride;       /* bytes per row */
	uint32_t    pixel_format; /* FourCC (e.g. 0x42475241 = 'BGRA') */
	uint32_t    modifier;     /* NAMI_DISP_MOD_* (0 treated as NAMI_DISP_MOD_LINEAR) */
	uint32_t    dst_x;        /* destination origin in panel pixels */
	uint32_t    dst_y;
};

/* Pluggable display controller / DPU backend interface (SYS-26). */
struct nami_dpu_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int  (*present_surface)(void *ctx, const struct nami_dpu_surface *surf);
	int  (*wait_vsync)(void *ctx, uint64_t *ts_abs_out, uint64_t *seq_out);
	int  (*set_power)(void *ctx, bool on);
	int  (*send_dsi_cmd)(void *ctx, const struct nami_dsi_cmd *cmd);
	bool (*get_caps)(void *ctx, struct nami_display_caps *out);
};

/* Computed compressed/tiled scanout modifier layout (SYS-55). */
struct nami_display_mod_layout {
	uint32_t modifier;     /* NAMI_DISP_MOD_* (QCOM_UBWC, ARM_AFBC, ARM_AFRC, AMD_DCC, NV_BLOCK) */
	uint32_t version;      /* Vendor modifier version (e.g. UBWC 3, AFBC 1.2) */
	uint32_t meta_offset;  /* Metadata/aux plane byte offset from surface base */
	uint32_t meta_pitch;   /* Metadata/aux plane stride in bytes */
	uint32_t meta_size;    /* Metadata/aux plane size in bytes */
	uint32_t data_offset;  /* Primary pixel plane byte offset from surface base */
	uint32_t data_pitch;   /* Primary pixel plane stride in bytes */
	uint32_t vendor_param; /* Vendor-specific tiling param (e.g. UBWC HBB, AFBC superblock) */
	uint64_t total_size;   /* Total bytes required for all planes */
};

/*
 * Pluggable display surface-modifier layout backend (SYS-55).
 * Hardware display kexts register this callback so generic NamiSurface never
 * hardcodes vendor compression/tiling arithmetic (UBWC, AFBC, AFRC, DCC, etc.).
 */
struct nami_surface_mod_ops {
	NAMI_ABI_HEADER;
	const char *name;
	uint32_t    modifier;  /* NAMI_DISP_MOD_* handled by this backend */
	int (*compute_layout)(void *ctx, uint32_t width, uint32_t height,
	                      uint32_t pixel_format, uint64_t max_bytes,
	                      struct nami_display_mod_layout *out);
};

extern volatile int sweet_display_off;
extern uint32_t     sweet_pm_idle_flags;
extern uint32_t     sweet_bl_nits;
extern uint32_t     sweet_bl_fix;
extern uint32_t     sweet_fb_sleep_blank;
extern uint32_t     sweet_pace_trace;
extern int          sweet_ubwc_disp;
extern int          sweet_display_fit_x;
extern int          sweet_display_fit_y;
extern int          sweet_display_fit_w;
extern int          sweet_display_fit_h;

struct nami_display_ops {
	NAMI_ABI_HEADER;
	void (*logical_size)(uint32_t *w, uint32_t *h);
	void (*pace_trace_touch)(int finger, bool down, bool was, uint64_t now);
	void (*touch_trace_event)(uint64_t irq, uint64_t hid);
};

int      nami_display_register(const struct nami_display_ops *ops);
void     nami_display_logical_size(uint32_t *w, uint32_t *h);
void     nami_display_pace_trace_touch(int finger, bool down, bool was, uint64_t now);
void     nami_display_touch_trace_event(uint64_t irq, uint64_t hid);
void     sweet_hid_touch_set_ready(bool ready);
void     nami_display_notify_frame_presented(void);
uint64_t nami_display_frame_count(void);

int      nami_display_caps_register(const struct nami_display_caps *caps);
bool     nami_display_caps_get(struct nami_display_caps *out);
void     nami_display_caps_format(const struct nami_display_caps *caps, char *buf, size_t len);
uint32_t nami_display_supported_mods(void);
uint32_t nami_display_enabled_mods(void);
bool     nami_display_mod_enabled(uint32_t mod);
int      nami_display_mod_set(uint32_t mod, bool on);
int      nami_display_mods_set_mask(uint32_t mask);

/* Geometry, stride, scanout slot sizing, and refresh-rate list helpers (DSP-24). */
uint32_t nami_display_calc_gpu_rowbytes(uint32_t width, uint32_t row_align);
uint64_t nami_display_calc_slot_len(uint32_t panel_w, uint32_t panel_h,
                                    uint32_t logical_w, uint32_t logical_h,
                                    uint32_t row_align, uint32_t supported_mods,
                                    bool compress_enabled);
uint64_t nami_display_hz_to_period_ns(uint32_t hz);
uint32_t nami_display_hz_to_period_us(uint32_t hz);
uint32_t nami_display_hz_to_period_ms(uint32_t hz);
void     nami_display_build_refresh_list(const struct nami_panel_mode *modes, uint32_t nmodes,
                                         uint32_t cap_max_hz, uint32_t board_hz,
                                         struct nami_display_refresh_list *out);
bool     nami_display_refresh_list_contains(const struct nami_display_refresh_list *list, uint32_t hz);
uint32_t nami_display_refresh_list_max(const struct nami_display_refresh_list *list);
uint64_t nami_display_refresh_list_period_ns(const struct nami_display_refresh_list *list, uint32_t hz);
uint32_t nami_display_refresh_list_pick(const struct nami_display_refresh_list *list,
                                        uint32_t requested_hz, bool has_request);

/* DPU backend registration & warm linear framebuffer fallback (SYS-26, DSP-24). */
int         nami_dpu_register(const struct nami_dpu_ops *ops, void *ctx);
int         nami_dpu_register_fallback(const struct nami_dpu_ops *ops, void *ctx);
bool        nami_dpu_has_hardware_driver(void);
void        nami_dpu_warm_fb_configure(void *fb_kva, uint64_t fb_pa,
                                       uint32_t width, uint32_t height, uint32_t stride);
bool        nami_dpu_is_fallback(void);
const char *nami_dpu_driver_name(void);
int         nami_dpu_present_surface(const struct nami_dpu_surface *surf);
int         nami_dpu_wait_vsync(uint64_t *ts_abs_out, uint64_t *seq_out);
int         nami_dpu_set_power(bool on);
int         nami_dpu_send_dsi_cmd(const struct nami_dsi_cmd *cmd);
bool        nami_dpu_get_caps(struct nami_display_caps *out);

/* Vendor-neutral surface-modifier layout callback registry (SYS-55). */
int         nami_surface_mod_register(const struct nami_surface_mod_ops *ops, void *ctx);
bool        nami_display_has_mod_ops(void);
uint32_t    nami_display_mod_ops_modifier(void);
int         nami_display_compute_mod_layout(uint32_t width, uint32_t height,
                                            uint32_t pixel_format, uint64_t max_bytes,
                                            struct nami_display_mod_layout *out);

/*
 * What the display driver does for the GPU driver (SYS-62): gate submissions on what is on screen, do the register
 * writes of a page flip (the GPU driver owns the panel buffers, nami_gpu_scanout_ops in nami_gpu.h), and optional
 * trace hooks. Registered once at boot and never replaced. No table, or a NULL member: no display to wait for.
 */
#define NAMI_DISPLAY_GPU_OPS_ABI_VERSION 1u

/* submit_gate() and pace_trace() flags */
#define NAMI_DISPLAY_SUBMIT_WRITES      (1u << 0)  /* writes a display surface; bits 8..31 = its id */
#define NAMI_DISPLAY_SUBMIT_FLAGGING    (1u << 1)  /* this process marks its display submissions */

/* flip_state() */
#define NAMI_DISPLAY_FLIP_PENDING       0
#define NAMI_DISPLAY_FLIP_LATCHED       1
#define NAMI_DISPLAY_FLIP_LATE          2          /* taken as latched after a timeout */

struct nami_display_gpu_ops {
	NAMI_ABI_HEADER;
	/* May sleep. A submission of the process that swaps waits for the screen; 0, or a frame number to wait for. */
	uint32_t (*submit_gate)(uint32_t flags);
	bool     (*direct_scanout)(void);                /* surfaces go to the panel without the GPU */
	/* May sleep. Before the GPU writes (writes[i] != 0) surfaces that may be on screen. */
	void     (*surfaces_wait)(const uint32_t *ids, const uint8_t *writes, uint32_t n);
	void     (*gpu_progress)(void);                  /* interrupt context: a fence may have landed */
	/*
	 * Page flip between the GPU's panel buffers, with the GPU driver's lock held: neither may sleep for long or
	 * call the GPU driver. false: the display driver holds the scanout (or cannot flip); nothing was changed.
	 */
	bool     (*flip)(uint64_t from_pa, uint64_t to_pa);
	int      (*flip_state)(void);                    /* NAMI_DISPLAY_FLIP_* */
	/* Trace hooks, called only when the matching trace is on or cheap enough to ignore it. */
	void     (*touch_trace_submit)(int pid, uint64_t now);
	void     (*pace_trace_submit)(int pid, uint32_t flags, uint64_t entry, uint64_t released);
	void     (*swap_trace)(char event, uint32_t arg);
};

extern const struct nami_display_gpu_ops *nami_display_gpu_ops_ptr;

const struct nami_display_gpu_ops *nami_display_gpu_ops_get(void);
int nami_display_gpu_register(const struct nami_display_gpu_ops *ops);

static inline const struct nami_display_gpu_ops *
nami_display_gpu(void)
{
	return nami_display_gpu_ops_get();
}

/* --------------------------------------------------------------------------
 * Hardware framebuffer/DPU scanout backend ops (SYS-79c).
 *
 * Allows the generic base-kernel AppleCLCD / IOMobileFramebuffer /
 * AppleARMBacklight IOKit C++ shell (`iokit/Kernel/arm/nami/NamiFramebuffer.cpp`)
 * to remain 100% vendor-neutral while pure-C hardware display kexts (such as
 * `qcom/nami_mdss_fb.c` in QcomDisplayMDSS) own all MDSS/DPU/DSI/SSPP/LM/CTL/
 * INTF/DSPP/vsync-IRQ register programming.
 *
 * When no hardware backend is registered (driverless or non-matching SoC boot),
 * every dispatch wrapper below degrades cleanly to a safe no-op / ENODEV so
 * AppleCLCD falls back to warm-linear-fb without panicking.
 * -------------------------------------------------------------------------- */

#define NAMI_FB_HW_MAX_LAYERS  3u

/* Chip-neutral scanout pipe roles (mapped by backend to hardware pipes, e.g. VIG/DMA). */
#define NAMI_FB_PIPE_SCALER0   0u
#define NAMI_FB_PIPE_SCALER1   1u
#define NAMI_FB_PIPE_DMA0      2u
#define NAMI_FB_PIPE_DMA1      3u
#define NAMI_FB_PIPE_DMA2      4u

/* Chip-neutral scanout layer pixel format classes. */
#define NAMI_FB_LY_FMT_BGRA    0u
#define NAMI_FB_LY_FMT_NV12    1u
#define NAMI_FB_LY_FMT_P010    2u
#define NAMI_FB_LY_FMT_W30R    3u

/* Hardware display capabilities reported by nami_fb_hw_ops.probe(). */
struct nami_fb_hw_info {
	uint32_t max_scaler_linewidth; /* e.g. 2560 for QSEED3LITE (0 = default 2560) */
	uint32_t scanout_align;        /* row stride alignment in bytes (e.g. 64) */
	uint64_t scanout_max_pa;       /* max scanout PA (0 = unbounded, 1ULL<<32 = 32-bit) */
	uint64_t scanout_carve_pa;     /* optional splash carveout PA for slot 0 */
	uint64_t splash_pa;            /* bootloader splash framebuffer PA */
	uint32_t caps_mods;            /* NAMI_DISP_MOD_* bitmask supported */
	bool     has_dest_scaler;
	bool     has_dsi_cmd;
	bool     has_vsync_irq;
	char     driver_name[NAMI_DISP_NAME_MAX];
};

/* Chip-neutral per-layer scanout programming descriptor. */
struct nami_fb_hw_layer {
	uint32_t iova;
	uint32_t surf_id;
	uint32_t surf_w;
	uint32_t surf_h;
	uint32_t bytes_per_row;
	uint32_t offset;
	uint32_t sx, sy, sw, sh;
	uint32_t dx, dy, dw, dh;
	uint32_t y_off, uv_off;
	uint32_t y_stride, uv_stride;
	uint32_t ubwc_data_off;
	uint32_t ubwc_meta_off;
	uint32_t ubwc_data_pitch;
	uint32_t ubwc_meta_pitch;
	uint16_t edr_gain_q9;
	uint8_t  fmt_kind;       /* NAMI_FB_LY_FMT_* */
	uint8_t  yuv_std;        /* 0=BT.601, 1=BT.709, 2=BT.2020 */
	uint8_t  pipe;           /* NAMI_FB_PIPE_* */
	uint8_t  ubwc_live;
	uint8_t  yuv_full;
	uint8_t  alpha;
	uint8_t  edr_active;
};

/* Chip-neutral hardware corner-strip overlay descriptor. */
struct nami_fb_hw_corners {
	uint32_t pa;
	uint32_t w, h, ext, stride, bot_off;
	bool     enable;
};

/* Complete scanout frame submitted to scanout_enter() / scanout_flip(). */
struct nami_fb_hw_frame {
	uint32_t nl; /* 0 = legacy full-screen dual-pipe slot surface, 1..3 = multi-layer */
	struct nami_fb_hw_layer   ly[NAMI_FB_HW_MAX_LAYERS];
	/* Legacy single-surface fields (used when nl == 0) */
	uint32_t legacy_pa;
	uint32_t legacy_surf_id;
	uint32_t legacy_w, legacy_h, legacy_stride;
	uint32_t legacy_ubwc_data, legacy_ubwc_meta;
	uint32_t legacy_ubwc_data_pitch, legacy_ubwc_meta_pitch;
	uint8_t  legacy_ubwc_live;
	uint8_t  cm_flush_pcc;   /* OR DSPP/PCC flush bits atomically with CTL flush */
	uint8_t  reserved[2];
	struct nami_fb_hw_corners corners;
};

/* Result returned by scanout_enter() / scanout_flip(). */
struct nami_fb_hw_flip_out {
	uint32_t flush_mask;
	uint32_t frame_count;
	uint64_t virq_n;
	uint32_t dma_cnt;
	uint32_t vig_cnt;
	uint32_t vig_scale_cnt;
	uint32_t vig_yuv_cnt;
	uint32_t vig_p010_cnt;
	bool     hw_corners_used;
	bool     edr_seen;
};

/* Snapshot of hardware vsync IRQ & tear-check timing state. */
struct nami_fb_vsync_irq_state {
	uint64_t last_abs;
	uint32_t last_fc;
	uint64_t count;
	uint32_t mode;          /* 0=off, 1=IRQ tick, 2=count only */
	uint32_t thresh;        /* RD_PTR_IRQ threshold (0 = default) */
	uint32_t tear_init;     /* tear-check init line value */
	uint32_t tear_vsync;    /* tear-check vsync line clock count */
	bool     masked;
	bool     latch_irq_en;
};

/* Upcall table provided by the base AppleCLCD shell to the HW backend. */
struct nami_fb_shell_cb {
	uint64_t (*vsync_period_abs)(void *shell);
	uint64_t (*fc_period_ns)(void *shell);
	void     (*vsync_irq_fire)(void *shell);
	void     (*dirty_kick)(void *shell);
	bool     (*is_display_awake)(void *shell);
	bool     (*is_scanout_live)(void *shell);
	void     (*get_geometry)(void *shell, uint32_t *pw, uint32_t *ph,
	                         uint32_t *lw, uint32_t *lh, uint64_t *phys);
	void     (*set_busy)(void *shell, bool busy);
	void     (*mdp_timer_arm)(void *shell, uint32_t secs);
	void     (*mdp_timer_cancel)(void *shell);
	/* Diagnostic p mdp test/scale/ssplit/dma/ca helpers backed by IOKit surfaces */
	bool     (*slot_has_surface)(void *shell, uint32_t slot, uint64_t *pa_out, uint32_t *id_out);
	bool     (*fill_pattern)(void *shell, uint64_t pa, uint32_t w, uint32_t h,
	                         uint32_t stride, uint32_t seam, uint32_t slot, bool use_slot_mem,
	                         uint64_t *out_pa);
	bool     (*get_slot_surface)(void *shell, uint32_t slot, bool flush_cpu,
	                             struct nami_fb_hw_layer *out, uint32_t *seed_out,
	                             uint32_t *ref_id_out);
	void     (*release_slot_surface)(void *shell, uint32_t ref_id);
};

/* Pluggable hardware framebuffer/DPU backend interface (SYS-79c). */
struct nami_fb_hw_ops {
	NAMI_ABI_HEADER;
	const char *name;
	/* Lifecycle & probe */
	int      (*probe)(void *ctx, struct nami_fb_hw_info *out);
	void     (*bind_shell)(void *ctx, const struct nami_fb_shell_cb *cb, void *shell);
	bool     (*has_flip)(void *ctx);
	/* Destination scaler & pipe capabilities */
	bool     (*ds_eligible)(void *ctx, uint32_t panel_w, uint32_t panel_h,
	                        uint32_t log_w, uint32_t log_h);
	void     (*configure_canvas)(void *ctx, uint32_t panel_w, uint32_t panel_h,
	                             uint32_t log_w, uint32_t log_h, bool want_ds);
	bool     (*ds_active)(void *ctx);
	uint32_t (*get_lm_half)(void *ctx);
	uint32_t (*get_layers_mask)(void *ctx);
	/* DSI command transport */
	bool     (*dsi_init)(void *ctx, uint32_t *ctrl_out, uint32_t *status_out, uint32_t *trig_out);
	bool     (*dsi_send)(void *ctx, const uint8_t *pkt, uint32_t size);
	void     (*dsi_status)(void *ctx, uint32_t *ctrl_out, uint32_t *status_out);
	bool     (*dsi_busy)(void *ctx);
	/* Frame counter, autorefresh, tear-check, vsync IRQ */
	uint32_t (*frame_count)(void *ctx);
	uint32_t (*autorefresh_get)(void *ctx);
	void     (*autorefresh_set)(void *ctx, bool pause, uint32_t *saved_val);
	void     (*scale_tear_vsync)(void *ctx, uint32_t old_hz, uint32_t new_hz,
	                             uint32_t *base_tear_vsync);
	void     (*fc_diag_log)(void *ctx, uint32_t hz);
	int      (*vsync_irq_set_mode)(void *ctx, int mode);
	void     (*vsync_irq_mask)(void *ctx, bool mask, bool clear_stale);
	bool     (*vsync_irq_get_state)(void *ctx, struct nami_fb_vsync_irq_state *out);
	void     (*vsync_irq_note_tick)(void *ctx, uint64_t now, uint64_t period,
	                                bool panel_on, bool in_irq);
	void     (*vsync_irq_5s_line)(void *ctx, bool power_off, uint64_t chords);
	/* Panel stride & GPU page-flip */
	void     (*panel_stride)(void *ctx, uint32_t stride);
	void     (*panel_reset_front)(void *ctx);
	bool     (*flip)(void *ctx, uint64_t from_pa, uint64_t to_pa);
	int      (*flip_state)(void *ctx);
	/* Direct scanout enter / flip / latch / leave */
	bool     (*scanout_enter)(void *ctx, const struct nami_fb_hw_frame *frame,
	                          struct nami_fb_hw_flip_out *out);
	void     (*scanout_flip)(void *ctx, const struct nami_fb_hw_frame *frame,
	                         struct nami_fb_hw_flip_out *out);
	bool     (*scanout_check_latch)(void *ctx, uint32_t flip_frame, uint32_t flush_mask,
	                                uint64_t flip_virq_n, uint32_t *frames_out,
	                                bool *bits_clear_out);
	void     (*scanout_leave)(void *ctx, const char *why, bool was_geom);
	bool     (*scanout_is_ssplit)(void *ctx);
	void     (*scanout_5s_stats)(void *ctx, uint32_t *ubwc_skipped_io,
	                             uint32_t *ubwc_corners_io, uint32_t *ssplit_mode_out,
	                             uint32_t *ds_mode_out, bool *ds_on_out, uint32_t *ds_sw_out);
	void     (*set_dither_boot)(void *ctx, uint32_t mode);
	void     (*invalidate_corners_stage)(void *ctx);
	/* Color management (DSPP PCC) */
	bool     (*cm_write)(void *ctx, bool enable, const int32_t c[9], bool swap,
	                     uint32_t neg, uint32_t *clamped_out);
	void     (*cm_lone_flush)(void *ctx);
	void     (*cm_check_flush)(void *ctx, uint32_t *ctl_flush_out,
	                           uint32_t *pcc0_en_out, uint32_t *pcc1_en_out);
	void     (*cm_dump)(void *ctx, const char *why);
	/* Diagnostics & platform hooks */
	void     (*mdp_cmd)(void *ctx, const char *s, const char *end);
	void     (*mdp_timer_fired)(void *ctx);
	void     (*get_diag_state)(void *ctx, bool *active_out, bool *scan_out,
	                           uint32_t *intf_fc_out, uint32_t *ctl0_flush_out);
	void     (*notify_frame)(void *ctx);
	void     (*notify_display_changed)(void *ctx);
};

int         nami_fb_hw_register(const struct nami_fb_hw_ops *ops, void *ctx);
void        nami_fb_hw_unregister(void);
bool        nami_fb_hw_is_registered(void);
const char *nami_fb_hw_driver_name(void);

int         nami_fb_hw_probe(struct nami_fb_hw_info *out);
void        nami_fb_hw_bind_shell(const struct nami_fb_shell_cb *cb, void *shell);
bool        nami_fb_hw_has_flip(void);
bool        nami_fb_hw_ds_eligible(uint32_t panel_w, uint32_t panel_h,
                                   uint32_t log_w, uint32_t log_h);
void        nami_fb_hw_configure_canvas(uint32_t panel_w, uint32_t panel_h,
                                        uint32_t log_w, uint32_t log_h, bool want_ds);
bool        nami_fb_hw_ds_active(void);
uint32_t    nami_fb_hw_get_lm_half(void);
uint32_t    nami_fb_hw_get_layers_mask(void);
bool        nami_fb_hw_dsi_init(uint32_t *ctrl_out, uint32_t *status_out, uint32_t *trig_out);
bool        nami_fb_hw_dsi_send(const uint8_t *pkt, uint32_t size);
void        nami_fb_hw_dsi_status(uint32_t *ctrl_out, uint32_t *status_out);
bool        nami_fb_hw_dsi_busy(void);
uint32_t    nami_fb_hw_frame_count(void);
uint32_t    nami_fb_hw_autorefresh_get(void);
void        nami_fb_hw_autorefresh_set(bool pause, uint32_t *saved_val);
void        nami_fb_hw_scale_tear_vsync(uint32_t old_hz, uint32_t new_hz,
                                        uint32_t *base_tear_vsync);
void        nami_fb_hw_fc_diag_log(uint32_t hz);
int         nami_fb_hw_vsync_irq_set_mode(int mode);
void        nami_fb_hw_vsync_irq_mask(bool mask, bool clear_stale);
bool        nami_fb_hw_vsync_irq_get_state(struct nami_fb_vsync_irq_state *out);
void        nami_fb_hw_vsync_irq_note_tick(uint64_t now, uint64_t period,
                                           bool panel_on, bool in_irq);
void        nami_fb_hw_vsync_irq_5s_line(bool power_off, uint64_t chords);
void        nami_fb_hw_panel_stride(uint32_t stride);
void        nami_fb_hw_panel_reset_front(void);
bool        nami_fb_hw_flip(uint64_t from_pa, uint64_t to_pa);
int         nami_fb_hw_flip_state(void);
bool        nami_fb_hw_scanout_enter(const struct nami_fb_hw_frame *frame,
                                     struct nami_fb_hw_flip_out *out);
void        nami_fb_hw_scanout_flip(const struct nami_fb_hw_frame *frame,
                                    struct nami_fb_hw_flip_out *out);
bool        nami_fb_hw_scanout_check_latch(uint32_t flip_frame, uint32_t flush_mask,
                                           uint64_t flip_virq_n, uint32_t *frames_out,
                                           bool *bits_clear_out);
void        nami_fb_hw_scanout_leave(const char *why, bool was_geom);
bool        nami_fb_hw_scanout_is_ssplit(void);
void        nami_fb_hw_scanout_5s_stats(uint32_t *ubwc_skipped_io, uint32_t *ubwc_corners_io,
                                        uint32_t *ssplit_mode_out, uint32_t *ds_mode_out,
                                        bool *ds_on_out, uint32_t *ds_sw_out);
void        nami_fb_hw_set_dither_boot(uint32_t mode);
void        nami_fb_hw_invalidate_corners_stage(void);
bool        nami_fb_hw_cm_write(bool enable, const int32_t c[9], bool swap,
                                uint32_t neg, uint32_t *clamped_out);
void        nami_fb_hw_cm_lone_flush(void);
void        nami_fb_hw_cm_check_flush(uint32_t *ctl_flush_out,
                                      uint32_t *pcc0_en_out, uint32_t *pcc1_en_out);
void        nami_fb_hw_cm_dump(const char *why);
void        nami_fb_hw_mdp_cmd(const char *s, const char *end);
void        nami_fb_hw_mdp_timer_fired(void);
void        nami_fb_hw_get_diag_state(bool *active_out, bool *scan_out,
                                      uint32_t *intf_fc_out, uint32_t *ctl0_flush_out);
void        nami_fb_hw_notify_frame(void);
void        nami_fb_hw_notify_display_changed(void);

#ifndef KERNEL
void        nami_display_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_DISPLAY_H_ */
