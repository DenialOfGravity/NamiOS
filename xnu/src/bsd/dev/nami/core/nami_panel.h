/*
 * NamiOS pluggable display panel interface (SYS-26).
 *
 * Separates panel-specific MIPI DSI / DCS command sequences, refresh-rate mode
 * tables, TE2 window programming, and OLED backlight/AAB calibration curves
 * (e.g. periph/nami_panel_s6e3hc2.c) from display controllers (qcom/SDE/DPU)
 * and the generic AppleCLCD / AppleARMBacklight IOKit shell.
 *
 * Layering:
 *   - Lives in core/ and never names any panel or SoC driver.
 *   - Panel drivers in periph/ register early via nami_panel_register_ops()
 *     (e.g. from STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, ...)).
 *   - Display controllers call nami_panel_select() once with FDT/board hints
 *     and supply a thin struct nami_dsi_host command transport callback.
 *   - When no panel driver matches (or NAMI_NO_DRIVERS=1), core/ cleanly keeps
 *     the warm bootloader panel state without panicking.
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 */
#ifndef _NAMI_PANEL_H_
#define _NAMI_PANEL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Standard MIPI DSI command data types. */
#define NAMI_DSI_DCS_SHORT_WRITE        0x05u /* 0-parameter DCS short write (len == 1) */
#define NAMI_DSI_DCS_SHORT_WRITE_PARAM  0x15u /* 1-parameter DCS short write (len == 2) */
#define NAMI_DSI_DCS_LONG_WRITE         0x39u /* N-byte DCS long write (len == 1..28) */

#define NAMI_PANEL_MAX_DRIVERS          16u
#define NAMI_PANEL_MAX_MODES            4u
#define NAMI_PANEL_MKT_ENTRIES          101u
#define NAMI_PANEL_AAB_CAP_POINTS       4u

/* Flags for nami_panel_ops.blank() */
#define NAMI_PANEL_BLANK_DISPLAY_OFF    (1u << 0) /* DCS display-off + zero brightness */
#define NAMI_PANEL_BLANK_SLEEP_IN       (1u << 1) /* DCS sleep-in + tSLPIN delay */

/* Flags for nami_panel_ops.unblank() */
#define NAMI_PANEL_UNBLANK_SLEEP_OUT    (1u << 0) /* DCS sleep-out + tSLPOUT + restore Hz */
#define NAMI_PANEL_UNBLANK_DISPLAY_ON   (1u << 1) /* DCS display-on */
#define NAMI_PANEL_UNBLANK_POST_TE2     (1u << 2) /* restore vendor TE2 window after sleep-out */

/* One MIPI DSI command issued by a panel driver to the active display controller. */
struct nami_dsi_cmd {
	uint8_t        dtype;   /* NAMI_DSI_DCS_* */
	uint8_t        flags;   /* 0 = high-speed, last packet */
	uint16_t       len;     /* payload byte length (1..28) */
	const uint8_t *payload; /* DCS opcode followed by parameters */
};

/* Thin DSI command transport supplied by the display controller (qcom/SDE, etc.). */
struct nami_dsi_host {
	void *ctx;
	bool (*send_cmd)(void *ctx, const struct nami_dsi_cmd *cmd);
	void (*sleep_ms)(void *ctx, uint32_t ms); /* optional; driver uses kernel sleep if NULL */
};

/* One supported panel display mode (resolution, refresh, physical dimensions, DSC). */
struct nami_panel_mode {
	uint32_t width;
	uint32_t height;
	uint32_t refresh_hz;
	uint64_t nominal_period_ns;
	uint32_t width_mm;
	uint32_t height_mm;
	uint8_t  bpc;
	uint8_t  dsc_bpp; /* 0 if uncompressed */
	uint16_t flags;
};

/* Optional CoreBrightness Auto-Adaptive Brightness (AAB) constraint/cap curve. */
struct nami_panel_aab_caps {
	bool     valid;
	uint32_t e2;
	uint32_t emax;
	uint32_t l0b;
	uint32_t l2;
	uint32_t lmax;
	uint16_t cap_e[NAMI_PANEL_AAB_CAP_POINTS];
	uint16_t cap_l[NAMI_PANEL_AAB_CAP_POINTS];
};

/* Panel backlight hardware limits, nits calibration, and optional marketing/AAB tables. */
struct nami_panel_backlight_caps {
	uint32_t                   min_level;           /* minimum non-zero DBV level */
	uint32_t                   max_level;           /* maximum DBV level */
	uint32_t                   min_nits;            /* integer floor luminance (nits) */
	uint32_t                   mid_nits_milli;      /* mid luminance * 1000 */
	uint32_t                   max_nits;            /* integer peak luminance (nits) */
	uint32_t                   current_max_ua;      /* current-for-max-backlight (mA * 1000) */
	uint32_t                   current_mid_ua;      /* current-for-mid-backlight (mA * 1000) */
	uint32_t                   current_hw_limit_ua; /* hardware-max-current-limit (mA * 1000) */
	struct nami_panel_aab_caps aab;
	const uint32_t            *marketing_table;     /* optional 16.16 nits curve (101 entries) */
	uint32_t                   marketing_table_len;
};

/* Match hints passed by the display controller to nami_panel_select(). */
struct nami_panel_probe_info {
	const char *board_panel;    /* optional device.toml [display].panel (e.g. "s6e3hc2") */
	const char *board_codename; /* optional device.toml [device].codename (e.g. "redfin") */
	const char *fdt_compat;     /* optional explicit FDT panel compatible */
	uint32_t    panel_width;    /* bootloader video width */
	uint32_t    panel_height;   /* bootloader video height */
};

#define NAMI_PANEL_OPS_ABI_VERSION 1u

/* Pluggable panel driver operations table (implemented in periph/nami_panel_*.c). */
struct nami_panel_ops {
	NAMI_ABI_HEADER;
	const char *name;
	const char *compatible;
	bool     (*probe)(const struct nami_panel_probe_info *info);
	bool     (*set_brightness)(const struct nami_dsi_host *dsi, uint32_t level);
	bool     (*set_refresh_hz)(const struct nami_dsi_host *dsi, uint32_t hz);
	bool     (*blank)(const struct nami_dsi_host *dsi, uint32_t flags);
	bool     (*unblank)(const struct nami_dsi_host *dsi, uint32_t hz, uint32_t flags);
	bool     (*set_te2)(const struct nami_dsi_host *dsi, uint32_t hz,
	                    uint32_t rise_override, uint32_t fall_override);
	uint32_t (*get_modes)(struct nami_panel_mode *modes, uint32_t max_modes);
	bool     (*get_backlight_caps)(struct nami_panel_backlight_caps *out);
};

/* Registration, selection, and lock-free active lookup (implemented in core/nami_display.c). */
int                          nami_panel_register_ops(const struct nami_panel_ops *ops);
uint32_t                     nami_panel_registered_count(void);
const struct nami_panel_ops *nami_panel_select(const struct nami_panel_probe_info *info);
const struct nami_panel_ops *nami_panel_active(void);

/* Safe wrappers over the active panel (return false/0/generic defaults if none matched). */
bool     nami_panel_set_brightness(const struct nami_dsi_host *dsi, uint32_t level);
bool     nami_panel_set_refresh_hz(const struct nami_dsi_host *dsi, uint32_t hz);
bool     nami_panel_blank(const struct nami_dsi_host *dsi, uint32_t flags);
bool     nami_panel_unblank(const struct nami_dsi_host *dsi, uint32_t hz, uint32_t flags);
bool     nami_panel_set_te2(const struct nami_dsi_host *dsi, uint32_t hz,
                            uint32_t rise_override, uint32_t fall_override);
uint32_t nami_panel_get_modes(struct nami_panel_mode *modes, uint32_t max_modes);
bool     nami_panel_get_backlight_caps(struct nami_panel_backlight_caps *out);

/* Generic DBV <-> nits helpers driven by panel backlight caps. */
uint32_t nami_panel_clamp_level(const struct nami_panel_backlight_caps *caps,
                                uint32_t level, uint32_t min_floor);
uint32_t nami_panel_nits_to_level(const struct nami_panel_backlight_caps *caps,
                                  uint64_t nits_q16, uint32_t max_nits_override);

void     nami_panel_format(char *buf, size_t len);

#ifndef KERNEL
void     nami_panel_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_PANEL_H_ */
