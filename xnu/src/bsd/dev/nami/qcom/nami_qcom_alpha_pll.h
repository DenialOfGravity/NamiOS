/*
 * nami_qcom_alpha_pll.h — Shared Qualcomm Alpha-PLL programming helper
 * supporting Lucid (SM7250), Fabia (SM7150), and Trion (SM8150) families
 * (SYS-60 Step 4).
 *
 * Register maps and enable/disable sequences match upstream Linux v6.14
 * (`drivers/clk/qcom/clk-alpha-pll.c`, `videocc-sm7150.c`, `videocc-sm8150.c`)
 * and SM7250 silicon-verified VideoCC/CAMCC sequences.
 *
 * Header-only and I/O-callback driven so drivers keep their own clock/AHB
 * safety gates (e.g. Venus `sv_vcc_gate`) and host unit tests can verify exact
 * register sequences against mock register windows.
 *
 * Dual-compiles in XNU (KERNEL), standalone !in_tree SDK kexts, and host tests.
 */
#ifndef _NAMI_QCOM_ALPHA_PLL_H_
#define _NAMI_QCOM_ALPHA_PLL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum nami_qcom_alpha_pll_type {
	NAMI_ALPHA_PLL_NONE  = 0u,
	NAMI_ALPHA_PLL_LUCID = 1u, /* SM7250 VideoCC PLL0, CAMCC PLL0/1/3 */
	NAMI_ALPHA_PLL_FABIA = 2u, /* SM7150 VideoCC PLL0, CAMCC PLL0/1/3 */
	NAMI_ALPHA_PLL_TRION = 3u, /* SM8150 VideoCC PLL0, CAMCC PLL0/1/3 */
};

/* Common PLL_MODE / OPMODE / USER_CTL bit definitions across Lucid, Fabia, Trion. */
#define NAMI_ALPHA_PLL_OUTCTRL       (1u << 0)
#define NAMI_ALPHA_PLL_RESET_N       (1u << 2)
#define NAMI_ALPHA_PLL_VOTE_FSM_ENA  (1u << 20)
#define NAMI_ALPHA_PLL_UPDATE_BYPASS (1u << 23)
#define NAMI_ALPHA_PLL_PCAL_DONE     (1u << 27)
#define NAMI_ALPHA_PLL_LOCK_DET      (1u << 31)

#define NAMI_ALPHA_PLL_OPMODE_STANDBY 0u
#define NAMI_ALPHA_PLL_OPMODE_RUN     1u
#define NAMI_ALPHA_PLL_OUT_MASK       0x7u
#define NAMI_ALPHA_PLL_CAL_L_DEFAULT  0x44u

/*
 * Static per-SoC Alpha-PLL configuration (embedded inside data profiles).
 * Optional registers (`*_u1`, `test_ctl*`) are written only when supported by
 * the PLL family and non-zero.
 */
struct nami_qcom_alpha_pll_cfg {
	uint8_t  type;             /* enum nami_qcom_alpha_pll_type */
	uint8_t  reserved[3];
	uint32_t offset;           /* byte offset inside CC block (e.g. 0x42c) */
	uint32_t l;                /* default L_VAL */
	uint32_t alpha;            /* 16-bit fractional ALPHA / FRAC value */
	uint32_t cal_l;            /* CAL_L_VAL (0x44 for Lucid/Trion; 0 for Fabia) */
	uint32_t config_ctl;       /* CONFIG_CTL */
	uint32_t config_ctl_u;     /* CONFIG_CTL_U */
	uint32_t config_ctl_u1;    /* CONFIG_CTL_U1 (Lucid/Trion only) */
	uint32_t user_ctl;         /* USER_CTL */
	uint32_t user_ctl_u;       /* USER_CTL_U */
	uint32_t user_ctl_u1;      /* USER_CTL_U1 (Lucid/Trion only) */
	uint32_t test_ctl;         /* TEST_CTL (written if non-zero) */
	uint32_t test_ctl_u;       /* TEST_CTL_U (written if non-zero) */
	uint32_t test_ctl_u1;      /* TEST_CTL_U1 (Lucid/Trion only; written if non-zero) */
};

/* Resolved register offsets relative to the PLL base (`cfg->offset`). */
struct nami_qcom_alpha_pll_regmap {
	uint32_t mode;
	uint32_t l_val;
	uint32_t cal_l;
	uint32_t user_ctl;
	uint32_t user_ctl_u;
	uint32_t user_ctl_u1;
	uint32_t config_ctl;
	uint32_t config_ctl_u;
	uint32_t config_ctl_u1;
	uint32_t test_ctl;
	uint32_t test_ctl_u;
	uint32_t test_ctl_u1;
	uint32_t status;
	uint32_t opmode;
	uint32_t frac;
	bool     has_cal_l;
	bool     has_u1;
};

/* Caller-supplied CC-relative register accessors (preserving caller bus gates). */
struct nami_qcom_alpha_pll_io {
	uint32_t (*rd)(void *ctx, uint32_t cc_off);
	int      (*wr)(void *ctx, uint32_t cc_off, uint32_t val, const char *why);
	int      (*upd)(void *ctx, uint32_t cc_off, uint32_t mask, uint32_t val, const char *why);
	int      (*poll)(void *ctx, uint32_t cc_off, uint32_t mask, uint32_t want, uint32_t ms);
};

static inline const char *
nami_qcom_alpha_pll_type_name(uint8_t type)
{
	switch (type) {
	case NAMI_ALPHA_PLL_LUCID: return "lucid";
	case NAMI_ALPHA_PLL_FABIA: return "fabia";
	case NAMI_ALPHA_PLL_TRION: return "trion";
	default:                   return "none";
	}
}

/*
 * Populate `out` with the register offsets for `type` (Linux v6.14
 * `clk_alpha_pll_regs[CLK_ALPHA_PLL_TYPE_{FABIA,TRION,LUCID}]`).
 * Returns false for unsupported/unknown PLL types.
 */
static inline bool
nami_qcom_alpha_pll_regs(uint8_t type, struct nami_qcom_alpha_pll_regmap *out)
{
	if (out == NULL) {
		return false;
	}
	switch (type) {
	case NAMI_ALPHA_PLL_FABIA:
		out->mode          = 0x00u;
		out->l_val         = 0x04u;
		out->cal_l         = 0x00u;
		out->user_ctl      = 0x0cu;
		out->user_ctl_u    = 0x10u;
		out->user_ctl_u1   = 0x00u;
		out->config_ctl    = 0x14u;
		out->config_ctl_u  = 0x18u;
		out->config_ctl_u1 = 0x00u;
		out->test_ctl      = 0x1cu;
		out->test_ctl_u    = 0x20u;
		out->test_ctl_u1   = 0x00u;
		out->status        = 0x24u;
		out->opmode        = 0x2cu;
		out->frac          = 0x38u;
		out->has_cal_l     = false;
		out->has_u1        = false;
		return true;
	case NAMI_ALPHA_PLL_LUCID:
	case NAMI_ALPHA_PLL_TRION:
		out->mode          = 0x00u;
		out->l_val         = 0x04u;
		out->cal_l         = 0x08u;
		out->user_ctl      = 0x0cu;
		out->user_ctl_u    = 0x10u;
		out->user_ctl_u1   = 0x14u;
		out->config_ctl    = 0x18u;
		out->config_ctl_u  = 0x1cu;
		out->config_ctl_u1 = 0x20u;
		out->test_ctl      = 0x24u;
		out->test_ctl_u    = 0x28u;
		out->test_ctl_u1   = 0x2cu;
		out->status        = 0x30u;
		out->opmode        = 0x38u;
		out->frac          = 0x40u;
		out->has_cal_l     = true;
		out->has_u1        = true;
		return true;
	default:
		return false;
	}
}

/*
 * Return true when the PLL is currently in hardware FSM vote mode.
 */
static inline bool
nami_qcom_alpha_pll_in_fsm_mode(const struct nami_qcom_alpha_pll_cfg *cfg,
    const struct nami_qcom_alpha_pll_io *io, void *ctx)
{
	if (cfg == NULL || io == NULL || io->rd == NULL) {
		return false;
	}
	return (io->rd(ctx, cfg->offset) & NAMI_ALPHA_PLL_VOTE_FSM_ENA) != 0u;
}

/*
 * Configure, enable, and lock a Qualcomm Lucid, Fabia, or Trion Alpha-PLL.
 *
 * - `l_override`: when non-zero, overrides `cfg->l` (e.g. SM7250 efuse L-value).
 * - `alpha_override` / `use_alpha_override`: override `cfg->alpha` when requested.
 * - Refuses FSM vote mode, mismatched already-running PLLs, or unexpected MODE bits
 *   rather than disturbing an active clock source.
 *
 * Returns 0 on success, -EINVAL on invalid cfg/io, -EIO on unexpected state or
 * bus-gate error, or -ETIMEDOUT if LOCK_DET fails to assert within `lock_timeout_ms`.
 */
static inline int
nami_qcom_alpha_pll_enable(const struct nami_qcom_alpha_pll_cfg *cfg,
    const struct nami_qcom_alpha_pll_io *io, void *ctx,
    uint32_t l_override, uint32_t alpha_override, bool use_alpha_override,
    uint32_t lock_timeout_ms)
{
	struct nami_qcom_alpha_pll_regmap r;
	if (cfg == NULL || io == NULL ||
	    io->rd == NULL || io->wr == NULL || io->upd == NULL || io->poll == NULL) {
		return -EINVAL;
	}
	if (!nami_qcom_alpha_pll_regs(cfg->type, &r)) {
		return -EINVAL;
	}

	uint32_t base = cfg->offset;
	uint32_t l_val = (l_override != 0u) ? l_override : cfg->l;
	uint32_t alpha_val = use_alpha_override ? alpha_override : cfg->alpha;
	if (l_val == 0u) {
		return -EINVAL;
	}

	uint32_t m = io->rd(ctx, base + r.mode);
	uint32_t op = io->rd(ctx, base + r.opmode);
	if ((m & NAMI_ALPHA_PLL_VOTE_FSM_ENA) != 0u) {
		return -EIO;
	}
	if (((op & NAMI_ALPHA_PLL_OPMODE_RUN) != 0u) && ((m & NAMI_ALPHA_PLL_OUTCTRL) != 0u)) {
		if ((io->rd(ctx, base + r.l_val) & 0xffffu) == l_val &&
		    (alpha_val == 0u || (io->rd(ctx, base + r.frac) & 0xffffu) == (alpha_val & 0xffffu))) {
			return 0;
		}
		return -EIO;
	}
	uint32_t allowed_idle = NAMI_ALPHA_PLL_RESET_N | NAMI_ALPHA_PLL_UPDATE_BYPASS |
	    NAMI_ALPHA_PLL_LOCK_DET | NAMI_ALPHA_PLL_PCAL_DONE;
	if (((m & ~allowed_idle) != 0u) || ((op & NAMI_ALPHA_PLL_OPMODE_RUN) != 0u)) {
		return -EIO;
	}

	if (io->wr(ctx, base + r.l_val, l_val, "pll L") != 0) {
		return -EIO;
	}
	if (alpha_val != 0u || (io->rd(ctx, base + r.frac) & 0xffffu) != 0u) {
		if (io->wr(ctx, base + r.frac, alpha_val, "pll ALPHA") != 0) {
			return -EIO;
		}
	}
	if (r.has_cal_l) {
		uint32_t cal = (cfg->cal_l != 0u) ? cfg->cal_l : NAMI_ALPHA_PLL_CAL_L_DEFAULT;
		if (io->wr(ctx, base + r.cal_l, cal, "pll CAL_L") != 0) {
			return -EIO;
		}
	}
	if (io->wr(ctx, base + r.config_ctl, cfg->config_ctl, "pll CFG") != 0 ||
	    io->wr(ctx, base + r.config_ctl_u, cfg->config_ctl_u, "pll CFG_U") != 0) {
		return -EIO;
	}
	if (r.has_u1 && cfg->config_ctl_u1 != 0u) {
		if (io->wr(ctx, base + r.config_ctl_u1, cfg->config_ctl_u1, "pll CFG_U1") != 0) {
			return -EIO;
		}
	}
	if (io->wr(ctx, base + r.user_ctl, cfg->user_ctl, "pll USER") != 0 ||
	    io->wr(ctx, base + r.user_ctl_u, cfg->user_ctl_u, "pll USER_U") != 0) {
		return -EIO;
	}
	if (r.has_u1 && cfg->user_ctl_u1 != 0u) {
		if (io->wr(ctx, base + r.user_ctl_u1, cfg->user_ctl_u1, "pll USER_U1") != 0) {
			return -EIO;
		}
	}
	if (cfg->test_ctl != 0u) {
		if (io->wr(ctx, base + r.test_ctl, cfg->test_ctl, "pll TEST") != 0) {
			return -EIO;
		}
	}
	if (cfg->test_ctl_u != 0u) {
		if (io->wr(ctx, base + r.test_ctl_u, cfg->test_ctl_u, "pll TEST_U") != 0) {
			return -EIO;
		}
	}
	if (r.has_u1 && cfg->test_ctl_u1 != 0u) {
		if (io->wr(ctx, base + r.test_ctl_u1, cfg->test_ctl_u1, "pll TEST_U1") != 0) {
			return -EIO;
		}
	}

	if (io->upd(ctx, base + r.mode, NAMI_ALPHA_PLL_UPDATE_BYPASS,
	        NAMI_ALPHA_PLL_UPDATE_BYPASS, "pll UPDATE_BYPASS") != 0 ||
	    io->upd(ctx, base + r.mode, NAMI_ALPHA_PLL_OUTCTRL, 0u, "pll OUTCTRL off") != 0 ||
	    io->wr(ctx, base + r.opmode, NAMI_ALPHA_PLL_OPMODE_STANDBY, "pll STANDBY") != 0 ||
	    io->upd(ctx, base + r.mode, NAMI_ALPHA_PLL_RESET_N,
	        NAMI_ALPHA_PLL_RESET_N, "pll RESET_N") != 0 ||
	    io->wr(ctx, base + r.opmode, NAMI_ALPHA_PLL_OPMODE_RUN, "pll RUN") != 0) {
		return -EIO;
	}

	if (io->poll(ctx, base + r.mode, NAMI_ALPHA_PLL_LOCK_DET,
	        NAMI_ALPHA_PLL_LOCK_DET, lock_timeout_ms) != 0) {
		(void)io->wr(ctx, base + r.opmode, NAMI_ALPHA_PLL_OPMODE_STANDBY, "pll STANDBY");
		return -ETIMEDOUT;
	}

	if (io->upd(ctx, base + r.user_ctl, NAMI_ALPHA_PLL_OUT_MASK,
	        NAMI_ALPHA_PLL_OUT_MASK, "pll outputs") != 0 ||
	    io->upd(ctx, base + r.mode, NAMI_ALPHA_PLL_OUTCTRL,
	        NAMI_ALPHA_PLL_OUTCTRL, "pll OUTCTRL") != 0) {
		return -EIO;
	}
	return 0;
}

/*
 * Disable a Qualcomm Lucid, Fabia, or Trion Alpha-PLL and return it to STANDBY.
 * No-op when in FSM mode or already disabled.
 */
static inline int
nami_qcom_alpha_pll_disable(const struct nami_qcom_alpha_pll_cfg *cfg,
    const struct nami_qcom_alpha_pll_io *io, void *ctx)
{
	struct nami_qcom_alpha_pll_regmap r;
	if (cfg == NULL || io == NULL ||
	    io->rd == NULL || io->wr == NULL || io->upd == NULL) {
		return -EINVAL;
	}
	if (!nami_qcom_alpha_pll_regs(cfg->type, &r)) {
		return -EINVAL;
	}

	uint32_t base = cfg->offset;
	uint32_t m = io->rd(ctx, base + r.mode);
	if ((m & NAMI_ALPHA_PLL_VOTE_FSM_ENA) != 0u ||
	    ((m & NAMI_ALPHA_PLL_OUTCTRL) == 0u &&
	     (io->rd(ctx, base + r.opmode) & NAMI_ALPHA_PLL_OPMODE_RUN) == 0u)) {
		return 0;
	}

	(void)io->upd(ctx, base + r.mode, NAMI_ALPHA_PLL_OUTCTRL, 0u, "pll OUTCTRL off");
	(void)io->upd(ctx, base + r.user_ctl, NAMI_ALPHA_PLL_OUT_MASK, 0u, "pll outputs off");
	(void)io->wr(ctx, base + r.opmode, NAMI_ALPHA_PLL_OPMODE_STANDBY, "pll STANDBY");
	if (cfg->type == NAMI_ALPHA_PLL_TRION) {
		(void)io->upd(ctx, base + r.mode, NAMI_ALPHA_PLL_RESET_N,
		    NAMI_ALPHA_PLL_RESET_N, "pll RESET_N");
	}
	return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_QCOM_ALPHA_PLL_H_ */
