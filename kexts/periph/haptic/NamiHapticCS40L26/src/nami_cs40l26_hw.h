/*
 * nami_cs40l26_hw.h — Pure-C / C++20 hardware framing, register map, DSP
 * mailbox encoding, F0/ReDC/gain/boost clamping, and live FDT discovery for
 * Cirrus Logic CS40L26A/B smart LRA haptic drivers (SYS-78 Phase 5).
 *
 * Grounded in upstream Linux drivers/input/misc/cs40l26.c &
 * include/linux/input/cs40l26.h and Pixel 7 Pro (cheetah MP) merged DTB
 * (/hsi2c@10970000/cs40l26a@43).
 *
 * Zero XNU-private dependencies; dual-compiles cleanly in portable XNU kexts
 * (C11) and host ASan+UBSan C11 / C++20 unit tests.
 */
#ifndef _NAMI_CS40L26_HW_H_
#define _NAMI_CS40L26_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nami_fdt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Hardware Register Map (32-bit big-endian I2C register addressing & data)
 * ========================================================================== */

#define CS40L26_REG_DEVID                 0x00000000u
#define CS40L26_REG_REVID                 0x00000004u

#define CS40L26_DEVID_MASK                0x00FFFFFFu
#define CS40L26_DEVID_A                   0x0040A260u /* CS40L26A (cheetah) */
#define CS40L26_DEVID_B                   0x0040A261u /* CS40L26B */
#define CS40L26_DEVID_M                   0x0040A262u /* CS40L26A-2 / M variant */

#define CS40L26_REVID_MASK                0x000000FFu
#define CS40L26_REVID_A0                  0xA0u
#define CS40L26_REVID_A1                  0xA1u
#define CS40L26_REVID_B0                  0xB0u
#define CS40L26_REVID_B1                  0xB1u
#define CS40L26_REVID_B2                  0xB2u

#define CS40L26_REG_GLOBAL_ENABLES        0x00002014u
#define CS40L26_GLOBAL_EN_BIT             (1u << 0)

#define CS40L26_REG_ERROR_RELEASE         0x00002034u
#define CS40L26_ERROR_RELEASE_CLEAR       0x00000000u
#define CS40L26_ERROR_RELEASE_PULSE       0xFFFFFFFFu

#define CS40L26_REG_PWRMGT_CTL            0x00002900u
#define CS40L26_PWRMGT_MEM_RDY_BIT        (1u << 1)
#define CS40L26_REG_PWRMGT_STS            0x00002904u
#define CS40L26_PWRMGT_BOOT_DONE_BIT      (1u << 0)

/* Class-H/D Boost Converter & Brownout Prevention (VPBR) */
#define CS40L26_REG_VBST_CTL_1            0x00003800u
#define CS40L26_VBST_CTL_1_MASK           0x000000FFu
#define CS40L26_REG_VBST_CTL_2            0x00003804u
#define CS40L26_BST_DCM_EN_BIT            (1u << 0)
#define CS40L26_BST_EXPL_MODE_DIS_BIT     (1u << 1)
#define CS40L26_REG_BST_IPK_CTL           0x00003808u
#define CS40L26_BST_IPK_MASK              0x000000FFu
#define CS40L26_REG_VPBR_CONFIG           0x00003850u
#define CS40L26_VPBR_THLD_MASK            0x0000001Fu
#define CS40L26_VPBR_ENABLE_BIT           (1u << 16)

/* Primary Interrupt Block (IRQ1_EINT_1..5 W1C status, IRQ1_MASK_1..5 masks) */
#define CS40L26_REG_IRQ1_EINT_1           0x00010010u
#define CS40L26_REG_IRQ1_EINT_2           0x00010014u
#define CS40L26_REG_IRQ1_EINT_3           0x00010018u
#define CS40L26_REG_IRQ1_EINT_4           0x0001001Cu
#define CS40L26_REG_IRQ1_EINT_5           0x00010020u
#define CS40L26_IRQ1_EINT_COUNT           5u
#define CS40L26_REG_IRQ1_EINT(idx)        (CS40L26_REG_IRQ1_EINT_1 + ((uint32_t)(idx) * 4u))

#define CS40L26_REG_IRQ1_MASK_1           0x00010110u
#define CS40L26_REG_IRQ1_MASK_2           0x00010114u
#define CS40L26_REG_IRQ1_MASK_3           0x00010118u
#define CS40L26_REG_IRQ1_MASK_4           0x0001011Cu
#define CS40L26_REG_IRQ1_MASK_5           0x00010120u
#define CS40L26_REG_IRQ1_MASK(idx)        (CS40L26_REG_IRQ1_MASK_1 + ((uint32_t)(idx) * 4u))

/* IRQ1_EINT_1 fault and event bits */
#define CS40L26_IRQ1_AMP_ERR              (1u << 0)
#define CS40L26_IRQ1_TEMP_ERR             (1u << 1)
#define CS40L26_IRQ1_BST_SHORT_ERR        (1u << 2)
#define CS40L26_IRQ1_BST_DCM_UVP_ERR      (1u << 3)
#define CS40L26_IRQ1_BST_OVP_ERR          (1u << 4)
#define CS40L26_IRQ1_FAULT_MASK           (CS40L26_IRQ1_AMP_ERR | \
                                           CS40L26_IRQ1_TEMP_ERR | \
                                           CS40L26_IRQ1_BST_SHORT_ERR | \
                                           CS40L26_IRQ1_BST_DCM_UVP_ERR | \
                                           CS40L26_IRQ1_BST_OVP_ERR)
#define CS40L26_IRQ1_VIRTUAL2_MBOX_WR     (1u << 21)
#define CS40L26_IRQ1_WKSRC_STS_ANY        (1u << 31)

/* Halo Core DSP Virtual Mailboxes & Control Registers */
#define CS40L26_REG_DSP_VIRTUAL1_MBOX_1   0x00013020u /* AP -> DSP command mailbox */
#define CS40L26_REG_DSP_VIRTUAL2_MBOX_1   0x00013024u /* DSP -> AP status mailbox */

#define CS40L26_REG_HALO_STATE            0x02B80080u
#define CS40L26_HALO_STATE_SHUTDOWN       0u
#define CS40L26_HALO_STATE_BOOT           1u
#define CS40L26_HALO_STATE_STANDBY        2u

#define CS40L26_REG_DSP_GAIN_CTL          0x02B80180u
#define CS40L26_REG_DSP_TIMEOUT_MS        0x02B80184u
#define CS40L26_REG_DSP_F0_STORED         0x02B80200u
#define CS40L26_REG_DSP_REDC_STORED       0x02B80204u
#define CS40L26_REG_A1_PM_STATE_LOCKS     0x02B80340u
#define CS40L26_REG_DSP1_CCM_CORE_CONTROL 0x02BC1000u

/* ==========================================================================
 * DSP Mailbox Command Encodings (written to CS40L26_REG_DSP_VIRTUAL1_MBOX_1)
 * ========================================================================== */

#define CS40L26_MBOX_CMD_INDEX_MASK       0x00FFFFFFu
#define CS40L26_MBOX_CMD_TYPE_MASK        0xFF000000u

#define CS40L26_MBOX_CMD_RAM_BASE         0x01000000u
#define CS40L26_MBOX_CMD_ROM_BASE         0x01800000u
#define CS40L26_MBOX_CMD_OWT_BASE         0x01C00000u

#define CS40L26_ROM_INDEX_MAX             26u
#define CS40L26_RAM_INDEX_MAX             255u
#define CS40L26_OWT_INDEX_MAX             255u

/* Built-in ROM waveform slots (click / tick / sustained buzz) */
#define CS40L26_ROM_WF_CLICK              1u
#define CS40L26_ROM_WF_TICK               2u
#define CS40L26_ROM_WF_BUZZ               10u

/* Power-management & control mailbox commands */
#define CS40L26_MBOX_CMD_HIBERNATE        0x02000001u
#define CS40L26_MBOX_CMD_WAKEUP           0x02000002u
#define CS40L26_MBOX_CMD_PREVENT_HIBER    0x02000003u
#define CS40L26_MBOX_CMD_ALLOW_HIBER      0x02000004u
#define CS40L26_MBOX_CMD_STOP_PLAYBACK    0x05000000u
#define CS40L26_MBOX_CMD_F0_EST           0x07000001u
#define CS40L26_MBOX_CMD_REDC_EST         0x07000002u

/* ==========================================================================
 * Parameter Defaults & Safe Physical Clamping Bounds
 * ========================================================================== */

#define CS40L26_DEFAULT_I2C_KHZ           400u
#define CS40L26_MAX_ON_MS                 1500u
#define CS40L26_MAX_DURATION_MS           2000u
#define CS40L26_DEFAULT_REQ_MS            60u
#define CS40L26_STRENGTH_MIN              1u
#define CS40L26_STRENGTH_MAX              127u

/* F0 resonant frequency in Q10.14 Hz (145 Hz = 0x00244000, cheetah MP DT) */
#define CS40L26_F0_Q14_SHIFT              14u
#define CS40L26_F0_MIN_HZ                 50u
#define CS40L26_F0_MAX_HZ                 300u
#define CS40L26_F0_DEFAULT_HZ             145u
#define CS40L26_F0_DEFAULT_Q14            (CS40L26_F0_DEFAULT_HZ << CS40L26_F0_Q14_SHIFT)

/* ReDC coil resistance fixed-point (cheetah MP DT: 0x68000) */
#define CS40L26_REDC_MIN                  0x00010000u
#define CS40L26_REDC_MAX                  0x00400000u
#define CS40L26_REDC_DEFAULT              0x00068000u

/* Boost voltage (5.0V..11.0V, 50 mV step) & peak current (1.6A..4.8A, 50 mA step) */
#define CS40L26_BOOST_MIN_MV              5000u
#define CS40L26_BOOST_MAX_MV              11000u
#define CS40L26_BOOST_STEP_MV             50u
#define CS40L26_BOOST_DEFAULT_MV          11000u

#define CS40L26_BST_IPK_MIN_MA            1600u
#define CS40L26_BST_IPK_MAX_MA            4800u
#define CS40L26_BST_IPK_STEP_MA           50u
#define CS40L26_BST_IPK_BASE_CODE         0x10u
#define CS40L26_BST_IPK_DEFAULT_MA        2500u

/* VPBR brownout threshold (2600..3500 mV, 100 mV step) */
#define CS40L26_VPBR_MIN_MV               2600u
#define CS40L26_VPBR_MAX_MV               3500u
#define CS40L26_VPBR_STEP_MV              100u
#define CS40L26_VPBR_DEFAULT_MV           3000u

/* Gain Q1.15 bounds (1%..100%) */
#define CS40L26_GAIN_Q15_MIN              0x0100u
#define CS40L26_GAIN_Q15_MAX              0x7FFFu

/* ==========================================================================
 * Types
 * ========================================================================== */

enum cs40l26_wf_bank {
	CS40L26_BANK_ROM = 0,
	CS40L26_BANK_RAM = 1,
	CS40L26_BANK_OWT = 2,
};

enum cs40l26_pm_op {
	CS40L26_PM_HIBERNATE     = 0,
	CS40L26_PM_WAKEUP        = 1,
	CS40L26_PM_PREVENT_HIBER = 2,
	CS40L26_PM_ALLOW_HIBER   = 3,
};

struct cs40l26_waveform_plan {
	uint32_t bank;       /* enum cs40l26_wf_bank */
	uint32_t index;      /* waveform slot in bank */
	uint32_t mbox_cmd;   /* encoded 32-bit DSP_VIRTUAL1_MBOX_1 trigger word */
	uint32_t gain_pct;   /* 1..100 */
	uint32_t gain_q15;   /* CS40L26_GAIN_Q15_MIN..CS40L26_GAIN_Q15_MAX */
	uint32_t timeout_ms; /* 1..CS40L26_MAX_DURATION_MS */
};

struct cs40l26_irq_snapshot {
	uint32_t eint[CS40L26_IRQ1_EINT_COUNT];
	uint32_t fault_mask; /* bits from CS40L26_IRQ1_FAULT_MASK */
	bool     mbox_event; /* CS40L26_IRQ1_VIRTUAL2_MBOX_WR set */
	bool     any_active;
};

struct cs40l26_fdt_info {
	uint64_t bus_pa;
	uint32_t bus_phandle;
	uint32_t bus_khz;
	uint8_t  i2c_addr;
	bool     has_rst_gpio;
	uint32_t rst_phandle;
	uint64_t rst_ctrl_pa;
	uint32_t rst_pin;
	bool     rst_active_low;
	bool     has_irq;
	uint32_t irq_intid;
	bool     has_vdd_supply;
	char     vdd_supply[32];
	uint32_t vdd_min_mv;
	/* Cirrus tuning properties (clamped to safe silicon ranges) */
	uint32_t f0_q14;
	uint32_t redc_raw;
	uint32_t boost_mv;
	uint32_t bst_ipk_ma;
	uint32_t vpbr_thld_mv;
	bool     vpbr_enable;
	bool     bst_dcm_en;
	bool     bst_expl_mode_disable;
	bool     is_variant_b;
};

/* Transport callbacks supplied by kernel driver (core/nami_bus.h) or host mock */
struct cs40l26_io_ops {
	int  (*i2c_xfer)(void *ctx, const uint8_t *tx, unsigned tx_len,
	         uint8_t *rx, unsigned rx_len);
	void (*delay_us)(void *ctx, uint32_t us);
};

/* ==========================================================================
 * Pure 32-bit Big-Endian I2C Register Framing & Validation
 * ========================================================================== */

static inline bool
cs40l26_reg_addr_valid(uint32_t reg)
{
	return (reg & 3u) == 0u;
}

static inline void
cs40l26_encode_reg_addr(uint32_t reg, uint8_t out[4])
{
	out[0] = (uint8_t)((reg >> 24) & 0xFFu);
	out[1] = (uint8_t)((reg >> 16) & 0xFFu);
	out[2] = (uint8_t)((reg >> 8) & 0xFFu);
	out[3] = (uint8_t)(reg & 0xFFu);
}

static inline void
cs40l26_encode_reg_write(uint32_t reg, uint32_t val, uint8_t out[8])
{
	cs40l26_encode_reg_addr(reg, out);
	out[4] = (uint8_t)((val >> 24) & 0xFFu);
	out[5] = (uint8_t)((val >> 16) & 0xFFu);
	out[6] = (uint8_t)((val >> 8) & 0xFFu);
	out[7] = (uint8_t)(val & 0xFFu);
}

static inline uint32_t
cs40l26_decode_be32(const uint8_t in[4])
{
	return ((uint32_t)in[0] << 24) |
	       ((uint32_t)in[1] << 16) |
	       ((uint32_t)in[2] << 8) |
	       (uint32_t)in[3];
}

/* ==========================================================================
 * Chip ID Validation & Revision Helpers
 * ========================================================================== */

static inline uint32_t
cs40l26_devid_normalize(uint32_t raw_devid)
{
	return raw_devid & CS40L26_DEVID_MASK;
}

static inline bool
cs40l26_devid_valid(uint32_t raw_devid)
{
	uint32_t id = cs40l26_devid_normalize(raw_devid);
	return id == CS40L26_DEVID_A ||
	       id == CS40L26_DEVID_B ||
	       id == CS40L26_DEVID_M;
}

static inline const char *
cs40l26_devid_name(uint32_t raw_devid)
{
	switch (cs40l26_devid_normalize(raw_devid)) {
	case CS40L26_DEVID_A:
		return "CS40L26A";
	case CS40L26_DEVID_B:
		return "CS40L26B";
	case CS40L26_DEVID_M:
		return "CS40L26M";
	default:
		return "unknown";
	}
}

/* ==========================================================================
 * Pure Clamping & Parameter Conversion Helpers (F0, ReDC, Boost, Gain)
 * ========================================================================== */

static inline uint32_t
cs40l26_f0_hz_to_q14(uint32_t hz)
{
	if (hz < CS40L26_F0_MIN_HZ) {
		hz = CS40L26_F0_MIN_HZ;
	} else if (hz > CS40L26_F0_MAX_HZ) {
		hz = CS40L26_F0_MAX_HZ;
	}
	return hz << CS40L26_F0_Q14_SHIFT;
}

static inline uint32_t
cs40l26_f0_q14_to_hz(uint32_t q14)
{
	return (q14 + (1u << (CS40L26_F0_Q14_SHIFT - 1u))) >> CS40L26_F0_Q14_SHIFT;
}

static inline uint32_t
cs40l26_clamp_f0_q14(uint32_t raw_q14)
{
	const uint32_t lo = CS40L26_F0_MIN_HZ << CS40L26_F0_Q14_SHIFT;
	const uint32_t hi = CS40L26_F0_MAX_HZ << CS40L26_F0_Q14_SHIFT;
	if (raw_q14 == 0u) {
		return CS40L26_F0_DEFAULT_Q14;
	}
	if (raw_q14 < lo) {
		return lo;
	}
	if (raw_q14 > hi) {
		return hi;
	}
	return raw_q14;
}

static inline uint32_t
cs40l26_clamp_redc(uint32_t raw_redc)
{
	if (raw_redc == 0u) {
		return CS40L26_REDC_DEFAULT;
	}
	if (raw_redc < CS40L26_REDC_MIN) {
		return CS40L26_REDC_MIN;
	}
	if (raw_redc > CS40L26_REDC_MAX) {
		return CS40L26_REDC_MAX;
	}
	return raw_redc;
}

static inline uint32_t
cs40l26_clamp_boost_mv(uint32_t mv)
{
	if (mv == 0u) {
		return CS40L26_BOOST_DEFAULT_MV;
	}
	if (mv < CS40L26_BOOST_MIN_MV) {
		return CS40L26_BOOST_MIN_MV;
	}
	if (mv > CS40L26_BOOST_MAX_MV) {
		return CS40L26_BOOST_MAX_MV;
	}
	return mv;
}

static inline uint32_t
cs40l26_boost_mv_to_reg(uint32_t mv)
{
	uint32_t clamped = cs40l26_clamp_boost_mv(mv);
	return (clamped - CS40L26_BOOST_MIN_MV) / CS40L26_BOOST_STEP_MV;
}

static inline uint32_t
cs40l26_clamp_bst_ipk_ma(uint32_t ma)
{
	if (ma == 0u) {
		return CS40L26_BST_IPK_DEFAULT_MA;
	}
	if (ma < CS40L26_BST_IPK_MIN_MA) {
		return CS40L26_BST_IPK_MIN_MA;
	}
	if (ma > CS40L26_BST_IPK_MAX_MA) {
		return CS40L26_BST_IPK_MAX_MA;
	}
	return ma;
}

static inline uint32_t
cs40l26_bst_ipk_ma_to_reg(uint32_t ma)
{
	uint32_t clamped = cs40l26_clamp_bst_ipk_ma(ma);
	return CS40L26_BST_IPK_BASE_CODE +
	    ((clamped - CS40L26_BST_IPK_MIN_MA) / CS40L26_BST_IPK_STEP_MA);
}

static inline uint32_t
cs40l26_vpbr_config_reg(uint32_t thld_mv, bool enable)
{
	if (thld_mv == 0u) {
		thld_mv = CS40L26_VPBR_DEFAULT_MV;
	}
	if (thld_mv < CS40L26_VPBR_MIN_MV) {
		thld_mv = CS40L26_VPBR_MIN_MV;
	} else if (thld_mv > CS40L26_VPBR_MAX_MV) {
		thld_mv = CS40L26_VPBR_MAX_MV;
	}
	uint32_t code = (thld_mv - CS40L26_VPBR_MIN_MV) / CS40L26_VPBR_STEP_MV;
	return (code & CS40L26_VPBR_THLD_MASK) | (enable ? CS40L26_VPBR_ENABLE_BIT : 0u);
}

static inline uint32_t
cs40l26_clamp_strength(uint32_t strength)
{
	if (strength < CS40L26_STRENGTH_MIN) {
		return CS40L26_STRENGTH_MIN;
	}
	if (strength > CS40L26_STRENGTH_MAX) {
		return CS40L26_STRENGTH_MAX;
	}
	return strength;
}

static inline uint32_t
cs40l26_strength_to_gain_pct(uint32_t strength)
{
	uint32_t s = cs40l26_clamp_strength(strength);
	uint32_t pct = (s * 100u + (CS40L26_STRENGTH_MAX / 2u)) / CS40L26_STRENGTH_MAX;
	if (pct < 1u) {
		pct = 1u;
	} else if (pct > 100u) {
		pct = 100u;
	}
	return pct;
}

static inline uint32_t
cs40l26_strength_to_gain_q15(uint32_t strength)
{
	uint32_t s = cs40l26_clamp_strength(strength);
	uint32_t q15 = (s * CS40L26_GAIN_Q15_MAX) / CS40L26_STRENGTH_MAX;
	if (q15 < CS40L26_GAIN_Q15_MIN) {
		q15 = CS40L26_GAIN_Q15_MIN;
	} else if (q15 > CS40L26_GAIN_Q15_MAX) {
		q15 = CS40L26_GAIN_Q15_MAX;
	}
	return q15;
}

/* ==========================================================================
 * DSP Mailbox Command Encoding & Waveform Planning
 * ========================================================================== */

static inline uint32_t
cs40l26_mbox_cmd_rom(uint32_t index)
{
	if (index > CS40L26_ROM_INDEX_MAX) {
		return 0u;
	}
	return CS40L26_MBOX_CMD_ROM_BASE | (index & CS40L26_MBOX_CMD_INDEX_MASK);
}

static inline uint32_t
cs40l26_mbox_cmd_ram(uint32_t index)
{
	if (index > CS40L26_RAM_INDEX_MAX) {
		return 0u;
	}
	return CS40L26_MBOX_CMD_RAM_BASE | (index & CS40L26_MBOX_CMD_INDEX_MASK);
}

static inline uint32_t
cs40l26_mbox_cmd_owt(uint32_t index)
{
	if (index > CS40L26_OWT_INDEX_MAX) {
		return 0u;
	}
	return CS40L26_MBOX_CMD_OWT_BASE | (index & CS40L26_MBOX_CMD_INDEX_MASK);
}

static inline uint32_t
cs40l26_mbox_cmd_pm(uint32_t op)
{
	switch (op) {
	case CS40L26_PM_HIBERNATE:
		return CS40L26_MBOX_CMD_HIBERNATE;
	case CS40L26_PM_WAKEUP:
		return CS40L26_MBOX_CMD_WAKEUP;
	case CS40L26_PM_PREVENT_HIBER:
		return CS40L26_MBOX_CMD_PREVENT_HIBER;
	case CS40L26_PM_ALLOW_HIBER:
		return CS40L26_MBOX_CMD_ALLOW_HIBER;
	default:
		return 0u;
	}
}

static inline uint32_t
cs40l26_mbox_cmd_stop(void)
{
	return CS40L26_MBOX_CMD_STOP_PLAYBACK;
}

static inline bool
cs40l26_select_waveform(uint32_t ms, uint32_t strength, bool use_ram,
    struct cs40l26_waveform_plan *out)
{
	if (out == NULL) {
		return false;
	}
	if (ms == 0u) {
		ms = 1u;
	} else if (ms > CS40L26_MAX_DURATION_MS) {
		ms = CS40L26_MAX_DURATION_MS;
	}

	uint32_t idx;
	if (ms <= 15u) {
		idx = CS40L26_ROM_WF_CLICK;
	} else if (ms <= 50u) {
		idx = CS40L26_ROM_WF_TICK;
	} else {
		idx = CS40L26_ROM_WF_BUZZ;
	}

	out->bank       = use_ram ? (uint32_t)CS40L26_BANK_RAM : (uint32_t)CS40L26_BANK_ROM;
	out->index      = idx;
	out->mbox_cmd   = use_ram ? cs40l26_mbox_cmd_ram(idx) : cs40l26_mbox_cmd_rom(idx);
	out->gain_pct   = cs40l26_strength_to_gain_pct(strength);
	out->gain_q15   = cs40l26_strength_to_gain_q15(strength);
	out->timeout_ms = ms;
	return out->mbox_cmd != 0u;
}

/* ==========================================================================
 * FDT Discovery (cirrus,cs40l26a / cirrus,cs40l26b / cirrus,cs40l26)
 * ========================================================================== */

static inline bool
cs40l26_discover_fdt(struct cs40l26_fdt_info *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (!nami_fdt_available()) {
		return false;
	}

	nami_fdt_node_t node = NAMI_FDT_NODE_INVALID;
	nami_fdt_node_t parent = NAMI_FDT_NODE_INVALID;
	bool variant_b = false;

	while ((node = nami_fdt_next_node(node, NULL)) != NAMI_FDT_NODE_INVALID) {
		if (!nami_fdt_node_enabled(node)) {
			continue;
		}
		bool match_a = nami_fdt_node_is_compatible(node, "cirrus,cs40l26a");
		bool match_b = nami_fdt_node_is_compatible(node, "cirrus,cs40l26b");
		bool match_g = nami_fdt_node_is_compatible(node, "cirrus,cs40l26");
		if (!match_a && !match_b && !match_g) {
			continue;
		}
		parent = nami_fdt_parent(node);
		if (parent == NAMI_FDT_NODE_INVALID || !nami_fdt_node_enabled(parent)) {
			continue;
		}
		variant_b = match_b && !match_a;
		break;
	}
	if (node == NAMI_FDT_NODE_INVALID || parent == NAMI_FDT_NODE_INVALID) {
		return false;
	}

	uint64_t bus_pa = 0u;
	uint32_t addr = 0u;
	if (!nami_fdt_get_reg(parent, 0u, &bus_pa, NULL) || bus_pa == 0u) {
		return false;
	}
	if (!nami_fdt_get_u32_index(node, "reg", 0u, &addr) || addr == 0u || addr > 0x7Fu) {
		return false;
	}

	out->bus_pa = bus_pa;
	out->i2c_addr = (uint8_t)addr;
	out->is_variant_b = variant_b;

	uint32_t ph = 0u;
	if (!nami_fdt_get_u32(parent, "phandle", &ph)) {
		(void)nami_fdt_get_u32(parent, "linux,phandle", &ph);
	}
	out->bus_phandle = ph;

	uint32_t freq_hz = 0u;
	if (nami_fdt_get_u32(parent, "clock-frequency", &freq_hz) && freq_hz >= 100000u) {
		out->bus_khz = (freq_hz >= 400000u) ? 400u : (freq_hz / 1000u);
	} else {
		out->bus_khz = CS40L26_DEFAULT_I2C_KHZ;
	}

	/* Optional reset GPIO (supports both direct controller & bank subnode under pinctrl) */
	nami_fdt_node_t gctrl = NAMI_FDT_NODE_INVALID;
	uint32_t gpin = 0u, gflags = 0u;
	if (nami_fdt_get_gpio(node, "reset-gpios", 0u, &gctrl, &gpin, &gflags) ||
	    nami_fdt_get_gpio(node, "cirrus,reset-gpios", 0u, &gctrl, &gpin, &gflags)) {
		out->has_rst_gpio = true;
		out->rst_pin = gpin;
		out->rst_active_low = (gflags & 1u) != 0u;
		if (gctrl != NAMI_FDT_NODE_INVALID) {
			uint32_t gph = 0u;
			uint64_t gpa = 0u;
			if (!nami_fdt_get_u32(gctrl, "phandle", &gph)) {
				(void)nami_fdt_get_u32(gctrl, "linux,phandle", &gph);
			}
			if (!nami_fdt_get_reg(gctrl, 0u, &gpa, NULL) || gpa == 0u) {
				nami_fdt_node_t gp = nami_fdt_parent(gctrl);
				if (gp != NAMI_FDT_NODE_INVALID) {
					(void)nami_fdt_get_reg(gp, 0u, &gpa, NULL);
				}
			}
			out->rst_phandle = gph;
			out->rst_ctrl_pa = gpa;
		}
	}

	/* Optional GIC IRQ */
	uint32_t intid = 0u;
	if (nami_fdt_get_irq(node, 0u, &intid) && intid >= 32u) {
		out->has_irq = true;
		out->irq_intid = intid;
	}

	/* Optional power supply regulator */
	uint32_t min_uv = 0u;
	if (nami_fdt_get_regulator(node, "vdd-supply", out->vdd_supply, sizeof(out->vdd_supply), &min_uv, NULL) ||
	    nami_fdt_get_regulator(node, "vp-supply", out->vdd_supply, sizeof(out->vdd_supply), &min_uv, NULL) ||
	    nami_fdt_get_regulator(node, "va-supply", out->vdd_supply, sizeof(out->vdd_supply), &min_uv, NULL)) {
		out->has_vdd_supply = true;
		out->vdd_min_mv = min_uv / 1000u;
	}

	/* Cirrus tuning parameters from DT, clamped to safe hardware bounds */
	uint32_t f0_raw = 0u, redc_raw = 0u, boost_uv = 0u, ipk_ua = 0u, vpbr_mv = 0u, dcm = 0u;
	(void)nami_fdt_get_u32(node, "cirrus,f0-default", &f0_raw);
	(void)nami_fdt_get_u32(node, "cirrus,redc-default", &redc_raw);
	(void)nami_fdt_get_u32(node, "cirrus,boost-ctl-microvolt", &boost_uv);
	(void)nami_fdt_get_u32(node, "cirrus,bst-ipk-microamp", &ipk_ua);
	(void)nami_fdt_get_u32(node, "cirrus,vpbr-thld-mv", &vpbr_mv);

	out->f0_q14 = cs40l26_clamp_f0_q14(f0_raw);
	out->redc_raw = cs40l26_clamp_redc(redc_raw);
	out->boost_mv = cs40l26_clamp_boost_mv(boost_uv / 1000u);
	out->bst_ipk_ma = cs40l26_clamp_bst_ipk_ma(ipk_ua / 1000u);
	out->vpbr_thld_mv = (vpbr_mv != 0u) ? vpbr_mv : CS40L26_VPBR_DEFAULT_MV;
	out->vpbr_enable = nami_fdt_get_prop(node, "cirrus,vpbr-enable", NULL) != NULL;
	out->bst_expl_mode_disable =
	    nami_fdt_get_prop(node, "cirrus,bst-expl-mode-disable", NULL) != NULL;
	if (nami_fdt_get_u32(node, "cirrus,bst-dcm-en", &dcm)) {
		out->bst_dcm_en = (dcm != 0u);
	} else {
		out->bst_dcm_en = false;
	}

	return true;
}

/* ==========================================================================
 * Hardware Transaction Helpers (Transport-Agnostic via cs40l26_io_ops)
 * ========================================================================== */

static inline int
cs40l26_hw_read32(const struct cs40l26_io_ops *io, void *ctx, uint32_t reg, uint32_t *out)
{
	if (io == NULL || io->i2c_xfer == NULL || out == NULL || !cs40l26_reg_addr_valid(reg)) {
		return -22; /* -EINVAL */
	}
	uint8_t tx[4];
	uint8_t rx[4] = { 0u, 0u, 0u, 0u };
	cs40l26_encode_reg_addr(reg, tx);
	int err = io->i2c_xfer(ctx, tx, 4u, rx, 4u);
	if (err != 0) {
		return err;
	}
	*out = cs40l26_decode_be32(rx);
	return 0;
}

static inline int
cs40l26_hw_write32(const struct cs40l26_io_ops *io, void *ctx, uint32_t reg, uint32_t val)
{
	if (io == NULL || io->i2c_xfer == NULL || !cs40l26_reg_addr_valid(reg)) {
		return -22; /* -EINVAL */
	}
	uint8_t tx[8];
	cs40l26_encode_reg_write(reg, val, tx);
	return io->i2c_xfer(ctx, tx, 8u, NULL, 0u);
}

static inline int
cs40l26_hw_update_bits(const struct cs40l26_io_ops *io, void *ctx,
    uint32_t reg, uint32_t mask, uint32_t val)
{
	uint32_t old = 0u;
	int err = cs40l26_hw_read32(io, ctx, reg, &old);
	if (err != 0) {
		return err;
	}
	uint32_t next = (old & ~mask) | (val & mask);
	if (next == old) {
		return 0;
	}
	return cs40l26_hw_write32(io, ctx, reg, next);
}

static inline int
cs40l26_hw_probe_id(const struct cs40l26_io_ops *io, void *ctx,
    uint32_t *out_devid, uint32_t *out_revid)
{
	uint32_t devid = 0u, revid = 0u;
	int err = cs40l26_hw_read32(io, ctx, CS40L26_REG_DEVID, &devid);
	if (err != 0) {
		return err;
	}
	if (!cs40l26_devid_valid(devid)) {
		return -19; /* -ENODEV */
	}
	err = cs40l26_hw_read32(io, ctx, CS40L26_REG_REVID, &revid);
	if (err != 0) {
		return err;
	}
	if (out_devid != NULL) {
		*out_devid = cs40l26_devid_normalize(devid);
	}
	if (out_revid != NULL) {
		*out_revid = revid & CS40L26_REVID_MASK;
	}
	return 0;
}

static inline int
cs40l26_hw_wait_boot_done(const struct cs40l26_io_ops *io, void *ctx, uint32_t max_polls)
{
	if (max_polls == 0u) {
		max_polls = 1u;
	}
	for (uint32_t i = 0u; i < max_polls; i++) {
		uint32_t sts = 0u;
		int err = cs40l26_hw_read32(io, ctx, CS40L26_REG_PWRMGT_STS, &sts);
		if (err == 0 && (sts & CS40L26_PWRMGT_BOOT_DONE_BIT) != 0u) {
			return 0;
		}
		uint32_t halo = 0u;
		err = cs40l26_hw_read32(io, ctx, CS40L26_REG_HALO_STATE, &halo);
		if (err == 0 && halo >= CS40L26_HALO_STATE_STANDBY) {
			return 0;
		}
		if (io != NULL && io->delay_us != NULL) {
			io->delay_us(ctx, 1000u);
		}
	}
	return -60; /* -ETIMEDOUT */
}

static inline int
cs40l26_hw_clear_irqs(const struct cs40l26_io_ops *io, void *ctx,
    struct cs40l26_irq_snapshot *out)
{
	struct cs40l26_irq_snapshot snap;
	memset(&snap, 0, sizeof(snap));

	for (uint32_t i = 0u; i < CS40L26_IRQ1_EINT_COUNT; i++) {
		uint32_t val = 0u;
		int err = cs40l26_hw_read32(io, ctx, CS40L26_REG_IRQ1_EINT(i), &val);
		if (err != 0) {
			return err;
		}
		snap.eint[i] = val;
		if (val != 0u) {
			snap.any_active = true;
			err = cs40l26_hw_write32(io, ctx, CS40L26_REG_IRQ1_EINT(i), val);
			if (err != 0) {
				return err;
			}
		}
	}

	snap.fault_mask = snap.eint[0] & CS40L26_IRQ1_FAULT_MASK;
	snap.mbox_event = (snap.eint[0] & CS40L26_IRQ1_VIRTUAL2_MBOX_WR) != 0u;
	if (out != NULL) {
		*out = snap;
	}
	return 0;
}

static inline int
cs40l26_hw_release_error(const struct cs40l26_io_ops *io, void *ctx)
{
	int err = cs40l26_hw_write32(io, ctx, CS40L26_REG_ERROR_RELEASE, CS40L26_ERROR_RELEASE_CLEAR);
	if (err == 0) {
		err = cs40l26_hw_write32(io, ctx, CS40L26_REG_ERROR_RELEASE, CS40L26_ERROR_RELEASE_PULSE);
	}
	if (err == 0) {
		err = cs40l26_hw_write32(io, ctx, CS40L26_REG_ERROR_RELEASE, CS40L26_ERROR_RELEASE_CLEAR);
	}
	return err;
}

static inline int
cs40l26_hw_mbox_write(const struct cs40l26_io_ops *io, void *ctx, uint32_t cmd)
{
	if (cmd == 0u) {
		return -22; /* -EINVAL */
	}
	return cs40l26_hw_write32(io, ctx, CS40L26_REG_DSP_VIRTUAL1_MBOX_1, cmd);
}

static inline int
cs40l26_hw_wake(const struct cs40l26_io_ops *io, void *ctx)
{
	int err = cs40l26_hw_mbox_write(io, ctx, CS40L26_MBOX_CMD_WAKEUP);
	if (err == 0 && io != NULL && io->delay_us != NULL) {
		io->delay_us(ctx, 1000u);
	}
	return err;
}

static inline int
cs40l26_hw_hibernate(const struct cs40l26_io_ops *io, void *ctx)
{
	return cs40l26_hw_mbox_write(io, ctx, CS40L26_MBOX_CMD_HIBERNATE);
}

static inline int
cs40l26_hw_prevent_hibernate(const struct cs40l26_io_ops *io, void *ctx)
{
	return cs40l26_hw_mbox_write(io, ctx, CS40L26_MBOX_CMD_PREVENT_HIBER);
}

static inline int
cs40l26_hw_allow_hibernate(const struct cs40l26_io_ops *io, void *ctx)
{
	return cs40l26_hw_mbox_write(io, ctx, CS40L26_MBOX_CMD_ALLOW_HIBER);
}

static inline int
cs40l26_hw_stop(const struct cs40l26_io_ops *io, void *ctx)
{
	return cs40l26_hw_mbox_write(io, ctx, CS40L26_MBOX_CMD_STOP_PLAYBACK);
}

static inline int
cs40l26_hw_configure(const struct cs40l26_io_ops *io, void *ctx,
    const struct cs40l26_fdt_info *cfg)
{
	if (cfg == NULL) {
		return -22; /* -EINVAL */
	}
	int err = cs40l26_hw_update_bits(io, ctx, CS40L26_REG_VBST_CTL_1,
	    CS40L26_VBST_CTL_1_MASK, cs40l26_boost_mv_to_reg(cfg->boost_mv));
	if (err != 0) {
		return err;
	}
	uint32_t vbst2_val = (cfg->bst_dcm_en ? CS40L26_BST_DCM_EN_BIT : 0u) |
	    (cfg->bst_expl_mode_disable ? CS40L26_BST_EXPL_MODE_DIS_BIT : 0u);
	err = cs40l26_hw_update_bits(io, ctx, CS40L26_REG_VBST_CTL_2,
	    CS40L26_BST_DCM_EN_BIT | CS40L26_BST_EXPL_MODE_DIS_BIT, vbst2_val);
	if (err != 0) {
		return err;
	}
	err = cs40l26_hw_update_bits(io, ctx, CS40L26_REG_BST_IPK_CTL,
	    CS40L26_BST_IPK_MASK, cs40l26_bst_ipk_ma_to_reg(cfg->bst_ipk_ma));
	if (err != 0) {
		return err;
	}
	err = cs40l26_hw_write32(io, ctx, CS40L26_REG_VPBR_CONFIG,
	    cs40l26_vpbr_config_reg(cfg->vpbr_thld_mv, cfg->vpbr_enable));
	if (err != 0) {
		return err;
	}
	err = cs40l26_hw_write32(io, ctx, CS40L26_REG_DSP_F0_STORED,
	    cs40l26_clamp_f0_q14(cfg->f0_q14));
	if (err != 0) {
		return err;
	}
	err = cs40l26_hw_write32(io, ctx, CS40L26_REG_DSP_REDC_STORED,
	    cs40l26_clamp_redc(cfg->redc_raw));
	if (err != 0) {
		return err;
	}
	/* Unmask primary hardware faults + DSP mailbox response on IRQ1_MASK_1 */
	uint32_t mask1 = ~(CS40L26_IRQ1_FAULT_MASK | CS40L26_IRQ1_VIRTUAL2_MBOX_WR);
	err = cs40l26_hw_write32(io, ctx, CS40L26_REG_IRQ1_MASK_1, mask1);
	if (err != 0) {
		return err;
	}
	for (uint32_t i = 1u; i < CS40L26_IRQ1_EINT_COUNT; i++) {
		err = cs40l26_hw_write32(io, ctx, CS40L26_REG_IRQ1_MASK(i), 0xFFFFFFFFu);
		if (err != 0) {
			return err;
		}
	}
	return 0;
}

static inline int
cs40l26_hw_play_waveform(const struct cs40l26_io_ops *io, void *ctx,
    const struct cs40l26_waveform_plan *plan, bool wake_first)
{
	if (plan == NULL || plan->mbox_cmd == 0u) {
		return -22; /* -EINVAL */
	}
	int err = 0;
	if (wake_first) {
		err = cs40l26_hw_wake(io, ctx);
		if (err != 0) {
			return err;
		}
		err = cs40l26_hw_prevent_hibernate(io, ctx);
		if (err != 0) {
			return err;
		}
	}
	err = cs40l26_hw_write32(io, ctx, CS40L26_REG_DSP_GAIN_CTL, plan->gain_q15);
	if (err != 0) {
		return err;
	}
	err = cs40l26_hw_write32(io, ctx, CS40L26_REG_DSP_TIMEOUT_MS, plan->timeout_ms);
	if (err != 0) {
		return err;
	}
	return cs40l26_hw_mbox_write(io, ctx, plan->mbox_cmd);
}

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_CS40L26_HW_H_ */
