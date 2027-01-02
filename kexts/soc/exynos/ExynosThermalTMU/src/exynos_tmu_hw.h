/*
 * exynos_tmu_hw.h — Pure-C dual-compilable hardware math, register layout,
 * ACPM TMU IPC framing, FDT discovery, and thermal policy engine for
 * Samsung Exynos / Google Tensor G2 (GS201) TMU (SYS-78 Phase 4).
 *
 * Grounded in upstream Linux `drivers/thermal/samsung/exynos_tmu.c`,
 * Google Tensor GS101/GS201 `exynos_tmu_v2` / `exynos_acpm_tmu`, and
 * verified Pixel 7 Pro (`cheetah`) MP merged DTB:
 *   - TMU_TOP @ 0x100a0000 (size 0x800, GIC SPI 0x321 -> INTID 833):
 *       id 0 = BIG, id 1 = MID, id 2 = LITTLE, id 4 = ISP
 *   - TMU_SUB @ 0x100b0000 (size 0x800, GIC SPI 0x322 -> INTID 834):
 *       id 3 = G3D, id 5 = TPU, id 6 = AUR
 *   - /acpm_tmu: acpm-ipc-channel = 9 (4-word mailbox over /acpm_ipc)
 *
 * Dual-compiles in portable XNU kexts (C11), host ASan+UBSan unit tests (C11),
 * and C++20 header checks (zero kernel-private headers or heap allocations).
 */
#ifndef _EXYNOS_TMU_HW_H_
#define _EXYNOS_TMU_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nami_fdt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. GS201 / Exynos TMU Hardware Constants & Register Layouts
 * ========================================================================== */

#define EXYNOS_TMU_MAX_BANKS             4u
#define EXYNOS_TMU_MAX_ZONES             8u
#define EXYNOS_TMU_MAX_PROBES            16u
#define EXYNOS_TMU_MAX_TRIPS             8u
#define EXYNOS_TMU_NAME_MAX              24u

/* Verified GS201 cheetah MP defaults (also discovered dynamically from FDT). */
#define EXYNOS_GS201_TMU_TOP_PA          0x100A0000ULL
#define EXYNOS_GS201_TMU_SUB_PA          0x100B0000ULL
#define EXYNOS_GS201_TMU_REG_SIZE        0x0800u
#define EXYNOS_GS201_TMU_TOP_INTID       833u /* GIC SPI 0x321 (801) + 32 */
#define EXYNOS_GS201_TMU_SUB_INTID       834u /* GIC SPI 0x322 (802) + 32 */
#define EXYNOS_GS201_ACPM_TMU_CH         9u

/* GS201 logical thermal zone IDs (matching cheetah MP DT `id` properties). */
enum exynos_tmu_zone_kind {
	EXYNOS_TMU_ZONE_BIG    = 0,
	EXYNOS_TMU_ZONE_MID    = 1,
	EXYNOS_TMU_ZONE_LITTLE = 2,
	EXYNOS_TMU_ZONE_G3D    = 3,
	EXYNOS_TMU_ZONE_ISP    = 4,
	EXYNOS_TMU_ZONE_TPU    = 5,
	EXYNOS_TMU_ZONE_AUR    = 6,
	EXYNOS_TMU_ZONE_OTHER  = 7,
};

enum exynos_tmu_hw_ver {
	EXYNOS_TMU_VER_UNKNOWN  = 0,
	EXYNOS_TMU_VER_V1_8BIT  = 1, /* Exynos4412 / Exynos5420 (8-bit ADC) */
	EXYNOS_TMU_VER_V1_9BIT  = 2, /* Exynos7 / Exynos5433 (9-bit ADC) */
	EXYNOS_TMU_VER_V2_GS201 = 3, /* Google Tensor GS101 / GS201 TMU v2 (9-bit multi-probe) */
};

/* --- Exynos TMU v1 (Exynos4/5/7) register offsets --- */
#define EXYNOS_TMUV1_REG_TRIMINFO        0x0000u
#define EXYNOS_TMUV1_REG_CONTROL         0x0020u
#define EXYNOS_TMUV1_REG_STATUS          0x0028u
#define EXYNOS_TMUV1_REG_CURRENT_TEMP    0x0040u
#define EXYNOS_TMUV1_REG_THD_RISE        0x0050u /* 8 x 32-bit regs (Exynos7: 1 per reg) */
#define EXYNOS_TMUV1_REG_THD_FALL        0x0060u
#define EXYNOS_TMUV1_REG_INTEN           0x0110u
#define EXYNOS_TMUV1_REG_INTSTAT         0x0118u
#define EXYNOS_TMUV1_REG_INTCLEAR        0x011Cu
#define EXYNOS_TMUV1_REG_EMUL_CON        0x0160u

/* --- Google Tensor GS101 / GS201 TMU v2 register offsets --- */
#define EXYNOS_TMUV2_REG_TRIMINFO(p)     (0x0000u + 4u * (uint32_t)(p))
#define EXYNOS_TMUV2_REG_TRIMINFO_CTRL   0x0040u
#define EXYNOS_TMUV2_REG_CONTROL         0x0050u
#define EXYNOS_TMUV2_REG_CONTROL1        0x0054u
#define EXYNOS_TMUV2_REG_SAMPLING_INT    0x0070u
#define EXYNOS_TMUV2_REG_COUNTER_VAL0    0x0074u
#define EXYNOS_TMUV2_REG_COUNTER_VAL1    0x0078u
#define EXYNOS_TMUV2_REG_AVG_CONTROL     0x007Cu
#define EXYNOS_TMUV2_REG_STATUS          0x0080u
#define EXYNOS_TMUV2_REG_CURRENT_TEMP(k) (0x0084u + 4u * (uint32_t)(k)) /* 2 probes/word */
#define EXYNOS_TMUV2_REG_THD_RISE(k)     (0x00C0u + 4u * (uint32_t)(k)) /* 2 trips/word */
#define EXYNOS_TMUV2_REG_THD_FALL(k)     (0x00D0u + 4u * (uint32_t)(k)) /* 2 trips/word */
#define EXYNOS_TMUV2_REG_INTEN           0x0110u
#define EXYNOS_TMUV2_REG_INTSTAT         0x0114u
#define EXYNOS_TMUV2_REG_INTCLEAR        0x0118u
#define EXYNOS_TMUV2_REG_EMUL_CON        0x0160u

/* Control / Status / Interrupt bits */
#define EXYNOS_TMU_CTRL_CORE_EN          (1u << 0)
#define EXYNOS_TMU_CTRL_TRIP_EN          (1u << 12)
#define EXYNOS_TMU_CTRL1_NUM_PROBE_SHIFT 16u
#define EXYNOS_TMU_CTRL1_NUM_PROBE_MASK  0x1Fu
#define EXYNOS_TMU_STATUS_IDLE           (1u << 0)

#define EXYNOS_TMU_INT_RISE_SHIFT        0u
#define EXYNOS_TMU_INT_RISE_MASK         0xFFu
#define EXYNOS_TMU_INT_FALL_SHIFT        16u
#define EXYNOS_TMU_INT_FALL_MASK         0xFFu

/* Calibration fuse constants (upstream Linux exynos_tmu.c) */
#define EXYNOS_TMU_TEMP_MASK_8BIT        0x0FFu
#define EXYNOS_TMU_TEMP_MASK_9BIT        0x1FFu
#define EXYNOS_TMU_TRIM25_SHIFT_8BIT     0u
#define EXYNOS_TMU_TRIM85_SHIFT_8BIT     8u
#define EXYNOS_TMU_CALTYPE_SHIFT_8BIT    28u
#define EXYNOS_TMU_TRIM25_SHIFT_9BIT     0u
#define EXYNOS_TMU_TRIM85_SHIFT_9BIT     9u
#define EXYNOS_TMU_CALTYPE_SHIFT_9BIT    18u
#define EXYNOS_TMU_CALTYPE_MASK          0x0Fu

#define EXYNOS_TMU_CAL_NONE              0u
#define EXYNOS_TMU_CAL_1POINT            1u
#define EXYNOS_TMU_CAL_2POINT            2u

#define EXYNOS_TMU_REF_25_MC             25000
#define EXYNOS_TMU_REF_85_MC             85000
#define EXYNOS_TMU_DEF_TRIM25_8BIT       50u
#define EXYNOS_TMU_DEF_TRIM25_9BIT       50u
#define EXYNOS_TMU_MIN_VALID_MC          (-40000)
#define EXYNOS_TMU_MAX_VALID_MC          150000
#define EXYNOS_TMU_TEMP_INVALID_MC       (-999900)
#define EXYNOS_TMU_TEMP_INVALID_DC       (-9999)

/* ==========================================================================
 * 2. Calibration Fuse Parsing & Code <-> Millidegree Math
 * ========================================================================== */

struct exynos_tmu_cal {
	uint16_t trim_25;     /* ADC code at 25 C */
	uint16_t trim_85;     /* ADC code at 85 C (used for 2-point) */
	uint16_t code_mask;   /* 0xFF (8-bit) or 0x1FF (9-bit) */
	uint8_t  cal_type;    /* EXYNOS_TMU_CAL_1POINT or EXYNOS_TMU_CAL_2POINT */
	bool     is_9bit;
	bool     fuse_valid;  /* false if fuse read 0 or all-ones and fell back to default */
};

static inline void
exynos_tmu_parse_triminfo(uint32_t raw, bool is_9bit, struct exynos_tmu_cal *out)
{
	if (out == NULL) {
		return;
	}
	uint32_t mask = is_9bit ? EXYNOS_TMU_TEMP_MASK_9BIT : EXYNOS_TMU_TEMP_MASK_8BIT;
	uint32_t t25, t85, cal_raw;

	if (is_9bit) {
		t25 = (raw >> EXYNOS_TMU_TRIM25_SHIFT_9BIT) & mask;
		t85 = (raw >> EXYNOS_TMU_TRIM85_SHIFT_9BIT) & mask;
		cal_raw = (raw >> EXYNOS_TMU_CALTYPE_SHIFT_9BIT) & EXYNOS_TMU_CALTYPE_MASK;
	} else {
		t25 = (raw >> EXYNOS_TMU_TRIM25_SHIFT_8BIT) & mask;
		t85 = (raw >> EXYNOS_TMU_TRIM85_SHIFT_8BIT) & mask;
		cal_raw = (raw >> EXYNOS_TMU_CALTYPE_SHIFT_8BIT) & EXYNOS_TMU_CALTYPE_MASK;
	}

	bool valid = (t25 != 0u && t25 != mask);
	if (!valid) {
		t25 = is_9bit ? EXYNOS_TMU_DEF_TRIM25_9BIT : EXYNOS_TMU_DEF_TRIM25_8BIT;
		t85 = 0u;
	}

	/*
	 * Select 2-point calibration only when explicitly fused as 2-point
	 * (cal_raw == 2, or Exynos4/5 encoding cal_raw == 0x8) AND trim_85 > trim_25
	 * so division by zero or inverted slopes are impossible.
	 */
	uint8_t cal_type = EXYNOS_TMU_CAL_1POINT;
	if (valid && (cal_raw == EXYNOS_TMU_CAL_2POINT || (!is_9bit && cal_raw == 0x8u)) &&
	    t85 > t25 && t85 != mask) {
		cal_type = EXYNOS_TMU_CAL_2POINT;
	}

	out->trim_25    = (uint16_t)t25;
	out->trim_85    = (uint16_t)t85;
	out->code_mask  = (uint16_t)mask;
	out->cal_type   = cal_type;
	out->is_9bit    = is_9bit;
	out->fuse_valid = valid;
}

/* Convert raw TMU ADC code to millidegrees Celsius. Returns false if cal is NULL or out of range. */
static inline bool
exynos_tmu_code_to_mc(const struct exynos_tmu_cal *cal, uint32_t raw_code, int32_t *temp_mc_out)
{
	if (cal == NULL || temp_mc_out == NULL || cal->code_mask == 0u) {
		return false;
	}
	uint32_t code = raw_code & (uint32_t)cal->code_mask;
	int64_t diff = (int64_t)code - (int64_t)cal->trim_25;
	int64_t mc;

	if (cal->cal_type == EXYNOS_TMU_CAL_2POINT && cal->trim_85 > cal->trim_25) {
		int64_t span = (int64_t)cal->trim_85 - (int64_t)cal->trim_25;
		int64_t num = diff * (int64_t)(EXYNOS_TMU_REF_85_MC - EXYNOS_TMU_REF_25_MC);
		if (num >= 0) {
			mc = (num + span / 2) / span + EXYNOS_TMU_REF_25_MC;
		} else {
			mc = (num - span / 2) / span + EXYNOS_TMU_REF_25_MC;
		}
	} else {
		mc = diff * 1000 + EXYNOS_TMU_REF_25_MC;
	}

	if (mc < EXYNOS_TMU_MIN_VALID_MC) {
		mc = EXYNOS_TMU_MIN_VALID_MC;
	} else if (mc > EXYNOS_TMU_MAX_VALID_MC) {
		mc = EXYNOS_TMU_MAX_VALID_MC;
	}
	*temp_mc_out = (int32_t)mc;
	return true;
}

/* Convert millidegrees Celsius to hardware TMU ADC code (clamped to [0, code_mask]). */
static inline bool
exynos_tmu_mc_to_code(const struct exynos_tmu_cal *cal, int32_t temp_mc, uint32_t *code_out)
{
	if (cal == NULL || code_out == NULL || cal->code_mask == 0u) {
		return false;
	}
	int64_t delta_mc = (int64_t)temp_mc - (int64_t)EXYNOS_TMU_REF_25_MC;
	int64_t code;

	if (cal->cal_type == EXYNOS_TMU_CAL_2POINT && cal->trim_85 > cal->trim_25) {
		int64_t span = (int64_t)cal->trim_85 - (int64_t)cal->trim_25;
		int64_t denom = (int64_t)(EXYNOS_TMU_REF_85_MC - EXYNOS_TMU_REF_25_MC);
		int64_t num = delta_mc * span;
		if (num >= 0) {
			code = (num + denom / 2) / denom + (int64_t)cal->trim_25;
		} else {
			code = (num - denom / 2) / denom + (int64_t)cal->trim_25;
		}
	} else {
		if (delta_mc >= 0) {
			code = (delta_mc + 500) / 1000 + (int64_t)cal->trim_25;
		} else {
			code = (delta_mc - 500) / 1000 + (int64_t)cal->trim_25;
		}
	}

	if (code < 0) {
		code = 0;
	} else if (code > (int64_t)cal->code_mask) {
		code = (int64_t)cal->code_mask;
	}
	*code_out = (uint32_t)code;
	return true;
}

/* Convert millidegrees Celsius to deci-degrees Celsius (for core/nami_thermal.h & sysctls). */
static inline int
exynos_tmu_mc_to_dc(int32_t temp_mc)
{
	if (temp_mc == EXYNOS_TMU_TEMP_INVALID_MC ||
	    temp_mc < EXYNOS_TMU_MIN_VALID_MC || temp_mc > EXYNOS_TMU_MAX_VALID_MC) {
		return EXYNOS_TMU_TEMP_INVALID_DC;
	}
	if (temp_mc >= 0) {
		return (int)((temp_mc + 50) / 100);
	}
	return (int)((temp_mc - 50) / 100);
}

/* ==========================================================================
 * 3. TMU v2 Packed Probe & Threshold Helpers + Interrupt Status Decode
 * ========================================================================== */

/* Extract probe `probe_idx` (0..15) 9-bit ADC code from TMU v2 CURRENT_TEMP word pair. */
static inline uint32_t
exynos_tmu_v2_extract_probe_code(uint32_t reg_val, uint32_t probe_idx)
{
	uint32_t shift = (probe_idx & 1u) ? 16u : 0u;
	return (reg_val >> shift) & EXYNOS_TMU_TEMP_MASK_9BIT;
}

/* Pack two 9-bit threshold codes (even trip in [8:0], odd trip in [24:16]) into one TMU v2 word. */
static inline uint32_t
exynos_tmu_v2_pack_trip_pair(uint32_t even_code, uint32_t odd_code)
{
	return (even_code & EXYNOS_TMU_TEMP_MASK_9BIT) |
	    ((odd_code & EXYNOS_TMU_TEMP_MASK_9BIT) << 16u);
}

static inline uint32_t
exynos_tmu_v2_unpack_trip(uint32_t reg_val, uint32_t trip_idx)
{
	uint32_t shift = (trip_idx & 1u) ? 16u : 0u;
	return (reg_val >> shift) & EXYNOS_TMU_TEMP_MASK_9BIT;
}

static inline void
exynos_tmu_decode_intstat(uint32_t intstat, uint8_t *rise_mask_out, uint8_t *fall_mask_out)
{
	if (rise_mask_out != NULL) {
		*rise_mask_out = (uint8_t)((intstat >> EXYNOS_TMU_INT_RISE_SHIFT) & EXYNOS_TMU_INT_RISE_MASK);
	}
	if (fall_mask_out != NULL) {
		*fall_mask_out = (uint8_t)((intstat >> EXYNOS_TMU_INT_FALL_SHIFT) & EXYNOS_TMU_INT_FALL_MASK);
	}
}

/* ==========================================================================
 * 4. ACPM TMU IPC Packet Framing & Bounds-Checked Mailbox Ring Transport
 * ========================================================================== */

/* GS101 / GS201 ACPM TMU IPC protocol message types (channel 9). */
#define EXYNOS_ACPM_TMU_IPC_INIT               0x01u
#define EXYNOS_ACPM_TMU_IPC_READ_TEMP          0x02u
#define EXYNOS_ACPM_TMU_IPC_AP_START           0x03u
#define EXYNOS_ACPM_TMU_IPC_AP_STOP            0x04u
#define EXYNOS_ACPM_TMU_IPC_THRESHOLD          0x05u
#define EXYNOS_ACPM_TMU_IPC_INTEN              0x06u
#define EXYNOS_ACPM_TMU_IPC_TMU_CONTROL        0x07u
#define EXYNOS_ACPM_TMU_IPC_IRQ_CLEAR          0x08u
#define EXYNOS_ACPM_TMU_IPC_EMUL_TEMP          0x09u
#define EXYNOS_ACPM_TMU_IPC_CHANGE_THRESHOLD   0x0Au
#define EXYNOS_ACPM_TMU_IPC_BOOT_COMPLETE      0x0Bu
#define EXYNOS_ACPM_TMU_IPC_CP_CALL            0x0Cu
#define EXYNOS_ACPM_TMU_IPC_CHANGE_HYSTERESIS  0x0Du
#define EXYNOS_ACPM_TMU_IPC_THRESHOLD_TRIP     0x10u

/* ACPM mailbox & shared SRAM descriptor offsets (verified on GS201). */
#define EXYNOS_ACPM_SRAM_DEFAULT_SIZE          0x48000u
#define EXYNOS_ACPM_INITDATA_DEFAULT_OFF       0x0A000u
#define EXYNOS_ACPM_MBOX_INTCR0                0x0024u
#define EXYNOS_ACPM_MBOX_INTGR1                0x0040u
#define EXYNOS_ACPM_INIT_CH_TAB_OFF            0x0008u
#define EXYNOS_ACPM_INIT_AP_MAX_OFF            0x0018u
#define EXYNOS_ACPM_DESC_STRIDE                0x0048u
#define EXYNOS_ACPM_DESC_ID_OFF                0x0000u
#define EXYNOS_ACPM_DESC_TYPE_OFF              0x000Cu
#define EXYNOS_ACPM_DESC_RX_REAR_OFF           0x0010u
#define EXYNOS_ACPM_DESC_RX_FRONT_OFF          0x0014u
#define EXYNOS_ACPM_DESC_RX_BASE_OFF           0x0018u
#define EXYNOS_ACPM_DESC_TX_REAR_OFF           0x0028u
#define EXYNOS_ACPM_DESC_TX_FRONT_OFF          0x002Cu
#define EXYNOS_ACPM_DESC_TX_BASE_OFF           0x0030u
#define EXYNOS_ACPM_DESC_Q_LEN_OFF             0x0034u
#define EXYNOS_ACPM_DESC_Q_ELEM_OFF            0x0038u
#define EXYNOS_ACPM_SEQ_SHIFT                  16u
#define EXYNOS_ACPM_SEQ_MASK                   0x3Fu

struct exynos_acpm_tmu_resp {
	uint8_t  type;
	uint8_t  tzid;
	uint8_t  ret;       /* 0 = success, non-zero = APM firmware error */
	uint8_t  stat;      /* trip/interrupt status bits */
	int32_t  temp_mc;   /* millidegrees C, or EXYNOS_TMU_TEMP_INVALID_MC */
	bool     valid;
};

/*
 * Encode a 4-word GS101/GS201 ACPM TMU IPC request (`struct acpm_tmu_tx`):
 *   word0: [15:0] ctx (0) | [31:16] fw_use (seq stamped at [21:16] by transport)
 *   word1: [7:0] type | [15:8] rsvd0/arg0 | [23:16] tzid | [31:24] rsvd1/arg1
 *   word2: data[0..3]
 *   word3: data[4..7]
 * Matches upstream Linux `drivers/firmware/samsung/exynos-acpm-tmu.c`.
 */
static inline void
exynos_acpm_tmu_encode_req(uint8_t type, uint8_t tzid, uint8_t arg0, uint8_t arg1,
    uint32_t data1, uint32_t data2, uint32_t out_cmd[4])
{
	if (out_cmd == NULL) {
		return;
	}
	out_cmd[0] = 0u;
	out_cmd[1] = (uint32_t)type | ((uint32_t)arg0 << 8u) |
	    ((uint32_t)tzid << 16u) | ((uint32_t)arg1 << 24u);
	out_cmd[2] = data1;
	out_cmd[3] = data2;
}

/*
 * Decode a 4-word GS101/GS201 ACPM TMU IPC response (`struct acpm_tmu_rx`):
 *   word0: [15:0] ctx | [31:16] fw_use (includes seq in [21:16])
 *   word1: [7:0] type | [15:8] ret (s8, 0 = OK) | [23:16] tzid | [31:24] temp (s8 degC)
 *   word2: [7:0] stat/rsvd | [31:8] data[0..2]
 *   word3: data[3..6]
 */
static inline bool
exynos_acpm_tmu_decode_resp(const uint32_t cmd[4], struct exynos_acpm_tmu_resp *out)
{
	if (cmd == NULL || out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->type    = (uint8_t)(cmd[1] & 0xFFu);
	out->ret     = (uint8_t)((cmd[1] >> 8u) & 0xFFu);
	out->tzid    = (uint8_t)((cmd[1] >> 16u) & 0xFFu);
	out->stat    = (uint8_t)(cmd[2] & 0xFFu);
	out->temp_mc = EXYNOS_TMU_TEMP_INVALID_MC;

	if (out->type == 0u || out->ret != 0u) {
		return false;
	}

	int8_t temp_c = (int8_t)(uint8_t)((cmd[1] >> 24u) & 0xFFu);
	int32_t mc = (int32_t)temp_c * 1000;

	if (mc < EXYNOS_TMU_MIN_VALID_MC || mc > EXYNOS_TMU_MAX_VALID_MC) {
		return false;
	}
	out->temp_mc = mc;
	out->valid = true;
	return true;
}

/* Mockable MMIO/SRAM accessors shared between host ASan+UBSan tests and kernel kext. */
enum exynos_tmu_io_space {
	EXYNOS_TMU_SPACE_BANK = 0,
	EXYNOS_TMU_SPACE_MBOX = 1,
	EXYNOS_TMU_SPACE_SRAM = 2,
};

struct exynos_tmu_io_ops {
	uint32_t (*rd32)(void *ctx, uint32_t space, uint32_t bank_idx, uint32_t off);
	void     (*wr32)(void *ctx, uint32_t space, uint32_t bank_idx, uint32_t off, uint32_t val);
	void     (*delay_us)(void *ctx, uint32_t us);
};

struct exynos_tmu_acpm_ctx {
	uint32_t sram_size;
	uint32_t initdata_off;
	uint32_t channel;
	uint32_t seq;
	uint32_t max_poll_us;
};

/*
 * Single polled 4-word ACPM IPC transaction on `acpm->channel` (default 9 for TMU).
 * Strictly validates SRAM descriptor table bounds, alignment, queue lengths, and
 * ring indices before writing a single word. Safe to run in parallel with ExynosSoC's
 * channel 2 because INTGR1/INTCR0 are W1S/W1C per-channel bits and each channel
 * owns disjoint RX/TX ring buffers in ACPM SRAM.
 */
static inline bool
exynos_tmu_acpm_xfer(const struct exynos_tmu_io_ops *ops, void *io_ctx,
    struct exynos_tmu_acpm_ctx *acpm, uint32_t cmd[4])
{
	if (ops == NULL || ops->rd32 == NULL || ops->wr32 == NULL ||
	    acpm == NULL || cmd == NULL) {
		return false;
	}
	if (acpm->channel >= 32u || acpm->sram_size < acpm->initdata_off + 0x20u) {
		return false;
	}

	uint32_t ch_tab = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u,
	    acpm->initdata_off + EXYNOS_ACPM_INIT_CH_TAB_OFF);
	uint32_t ap_max = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u,
	    acpm->initdata_off + EXYNOS_ACPM_INIT_AP_MAX_OFF);
	if (ap_max == 0u || ap_max > 32u || (ch_tab & 3u) != 0u ||
	    (uint64_t)ch_tab + (uint64_t)ap_max * EXYNOS_ACPM_DESC_STRIDE > acpm->sram_size) {
		return false;
	}

	uint32_t desc = 0u;
	bool found = false;
	for (uint32_t i = 0u; i < ap_max; i++) {
		uint32_t cand = ch_tab + i * EXYNOS_ACPM_DESC_STRIDE;
		if (ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, cand + EXYNOS_ACPM_DESC_ID_OFF) ==
		    acpm->channel) {
			desc = cand;
			found = true;
			break;
		}
	}
	if (!found) {
		return false;
	}

	uint32_t dtype  = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, desc + EXYNOS_ACPM_DESC_TYPE_OFF);
	uint32_t q_len  = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, desc + EXYNOS_ACPM_DESC_Q_LEN_OFF);
	uint32_t q_elem = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, desc + EXYNOS_ACPM_DESC_Q_ELEM_OFF);
	if (dtype != 1u || q_len < 3u || q_len > 256u || (q_elem != 4u && q_elem != 16u)) {
		return false;
	}

	uint32_t rx_rear_off  = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, desc + EXYNOS_ACPM_DESC_RX_REAR_OFF);
	uint32_t rx_front_off = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, desc + EXYNOS_ACPM_DESC_RX_FRONT_OFF);
	uint32_t rx_base      = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, desc + EXYNOS_ACPM_DESC_RX_BASE_OFF);
	uint32_t tx_rear_off  = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, desc + EXYNOS_ACPM_DESC_TX_REAR_OFF);
	uint32_t tx_front_off = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, desc + EXYNOS_ACPM_DESC_TX_FRONT_OFF);
	uint32_t tx_base      = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, desc + EXYNOS_ACPM_DESC_TX_BASE_OFF);

	uint64_t q_bytes = (uint64_t)q_len * 16u;
	if ((rx_rear_off & 3u) != 0u || (rx_front_off & 3u) != 0u ||
	    (tx_rear_off & 3u) != 0u || (tx_front_off & 3u) != 0u ||
	    (rx_base & 3u) != 0u || (tx_base & 3u) != 0u ||
	    (uint64_t)rx_rear_off + 4u > acpm->sram_size ||
	    (uint64_t)rx_front_off + 4u > acpm->sram_size ||
	    (uint64_t)tx_rear_off + 4u > acpm->sram_size ||
	    (uint64_t)tx_front_off + 4u > acpm->sram_size ||
	    (uint64_t)rx_base + q_bytes > acpm->sram_size ||
	    (uint64_t)tx_base + q_bytes > acpm->sram_size) {
		return false;
	}

	uint32_t rx_rear  = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, rx_rear_off);
	uint32_t rx_front = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, rx_front_off);
	uint32_t tx_rear  = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, tx_rear_off);
	uint32_t tx_front = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, tx_front_off);
	if (rx_rear >= q_len || rx_front >= q_len || tx_rear >= q_len || tx_front >= q_len) {
		return false;
	}
	/* Drain any stale unread bootloader replies in the TX ring before issuing a new request. */
	if (tx_front != tx_rear) {
		tx_rear = tx_front;
		ops->wr32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, tx_rear_off, tx_rear);
		ops->wr32(io_ctx, EXYNOS_TMU_SPACE_MBOX, 0u, EXYNOS_ACPM_MBOX_INTCR0,
		    1u << acpm->channel);
	}
	uint32_t next_front = (rx_front + 1u) % q_len;
	if (next_front == rx_rear) {
		return false;
	}

	uint32_t seq = (acpm->seq++ & EXYNOS_ACPM_SEQ_MASK);
	if (seq == 0u) {
		seq = 1u;
		acpm->seq = 2u;
	}
	cmd[0] = (cmd[0] & ~(EXYNOS_ACPM_SEQ_MASK << EXYNOS_ACPM_SEQ_SHIFT)) |
	    (seq << EXYNOS_ACPM_SEQ_SHIFT);

	for (uint32_t i = 0u; i < 4u; i++) {
		ops->wr32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, rx_base + rx_front * 16u + i * 4u, cmd[i]);
	}
	ops->wr32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, rx_front_off, next_front);
	ops->wr32(io_ctx, EXYNOS_TMU_SPACE_MBOX, 0u, EXYNOS_ACPM_MBOX_INTGR1, 1u << acpm->channel);

	uint32_t limit = acpm->max_poll_us ? acpm->max_poll_us : 50000u;
	for (uint32_t tries = 0u; tries < limit; tries++) {
		uint32_t cur_front = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, tx_front_off);
		while (cur_front < q_len && cur_front != tx_rear) {
			uint32_t slot = tx_rear;
			uint32_t rep[4];
			for (uint32_t i = 0u; i < 4u; i++) {
				rep[i] = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u,
				    tx_base + slot * 16u + i * 4u);
			}
			tx_rear = (slot + 1u) % q_len;
			ops->wr32(io_ctx, EXYNOS_TMU_SPACE_SRAM, 0u, tx_rear_off, tx_rear);
			ops->wr32(io_ctx, EXYNOS_TMU_SPACE_MBOX, 0u, EXYNOS_ACPM_MBOX_INTCR0,
			    1u << acpm->channel);
			uint32_t rseq = (rep[0] >> EXYNOS_ACPM_SEQ_SHIFT) & EXYNOS_ACPM_SEQ_MASK;
			if (rseq == seq || rseq == 0u) {
				for (uint32_t i = 0u; i < 4u; i++) {
					cmd[i] = rep[i];
				}
				return true;
			}
		}
		if (ops->delay_us != NULL) {
			ops->delay_us(io_ctx, 1u);
		}
	}
	return false;
}

/* ==========================================================================
 * 5. Direct MMIO TMU Bank Probe, Read, Thresholds, and IRQ Ack
 * ========================================================================== */

struct exynos_tmu_bank_info {
	uint64_t               pa;
	uint32_t               size;
	uint32_t               irq_intid;
	enum exynos_tmu_hw_ver ver;
	uint32_t               num_probes;
	struct exynos_tmu_cal  cal[EXYNOS_TMU_MAX_PROBES];
};

struct exynos_tmu_trip_desc {
	int32_t  temp_mc;
	int32_t  hyst_mc;
	bool     critical;
};

struct exynos_tmu_zone_info {
	char                        name[EXYNOS_TMU_NAME_MAX];
	uint32_t                    tzid;       /* DT `id` / ACPM tzid */
	uint32_t                    bank_idx;   /* index into banks[] */
	uint32_t                    probe_idx;  /* local probe inside bank (0..15) */
	enum exynos_tmu_zone_kind   kind;
	uint32_t                    fdt_phandle;
	bool                        has_dfs;
	uint32_t                    trip_count;
	struct exynos_tmu_trip_desc trips[EXYNOS_TMU_MAX_TRIPS];
};

struct exynos_tmu_fdt_info {
	uint32_t                    bank_count;
	struct exynos_tmu_bank_info banks[EXYNOS_TMU_MAX_BANKS];
	uint32_t                    zone_count;
	struct exynos_tmu_zone_info zones[EXYNOS_TMU_MAX_ZONES];
	bool                        has_acpm;
	uint32_t                    acpm_channel;
	uint64_t                    acpm_mbox_pa;
	uint64_t                    acpm_sram_pa;
	uint32_t                    acpm_sram_size;
	uint32_t                    acpm_initdata_off;
};

static inline void
exynos_tmu_hw_load_bank_cal(const struct exynos_tmu_io_ops *ops, void *io_ctx,
    uint32_t bank_idx, struct exynos_tmu_bank_info *bank)
{
	if (ops == NULL || ops->rd32 == NULL || bank == NULL) {
		return;
	}
	bool is_9bit = (bank->ver != EXYNOS_TMU_VER_V1_8BIT);
	if (bank->ver == EXYNOS_TMU_VER_V2_GS201) {
		uint32_t ctrl1 = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_BANK, bank_idx,
		    EXYNOS_TMUV2_REG_CONTROL1);
		uint32_t np = (ctrl1 >> EXYNOS_TMU_CTRL1_NUM_PROBE_SHIFT) &
		    EXYNOS_TMU_CTRL1_NUM_PROBE_MASK;
		if (np == 0u || np > EXYNOS_TMU_MAX_PROBES) {
			np = 8u;
		}
		bank->num_probes = np;
		for (uint32_t p = 0u; p < np; p++) {
			uint32_t raw = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_BANK, bank_idx,
			    EXYNOS_TMUV2_REG_TRIMINFO(p));
			exynos_tmu_parse_triminfo(raw, true, &bank->cal[p]);
		}
	} else {
		bank->num_probes = 1u;
		uint32_t raw = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_BANK, bank_idx,
		    EXYNOS_TMUV1_REG_TRIMINFO);
		exynos_tmu_parse_triminfo(raw, is_9bit, &bank->cal[0]);
	}
}

static inline bool
exynos_tmu_hw_read_probe_mc(const struct exynos_tmu_io_ops *ops, void *io_ctx,
    uint32_t bank_idx, const struct exynos_tmu_bank_info *bank, uint32_t probe_idx,
    int32_t *temp_mc_out)
{
	if (ops == NULL || ops->rd32 == NULL || bank == NULL || temp_mc_out == NULL) {
		return false;
	}
	uint32_t code;
	const struct exynos_tmu_cal *cal;
	if (bank->ver == EXYNOS_TMU_VER_V2_GS201) {
		if (probe_idx >= EXYNOS_TMU_MAX_PROBES) {
			return false;
		}
		uint32_t reg_val = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_BANK, bank_idx,
		    EXYNOS_TMUV2_REG_CURRENT_TEMP(probe_idx / 2u));
		code = exynos_tmu_v2_extract_probe_code(reg_val, probe_idx);
		cal = &bank->cal[probe_idx];
	} else {
		uint32_t reg_val = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_BANK, bank_idx,
		    EXYNOS_TMUV1_REG_CURRENT_TEMP);
		code = reg_val & (uint32_t)bank->cal[0].code_mask;
		cal = &bank->cal[0];
	}
	if (code == 0u || code == (uint32_t)cal->code_mask) {
		return false;
	}
	return exynos_tmu_code_to_mc(cal, code, temp_mc_out);
}

static inline uint32_t
exynos_tmu_hw_ack_irq(const struct exynos_tmu_io_ops *ops, void *io_ctx,
    uint32_t bank_idx, enum exynos_tmu_hw_ver ver,
    uint8_t *rise_mask_out, uint8_t *fall_mask_out)
{
	if (ops == NULL || ops->rd32 == NULL || ops->wr32 == NULL) {
		return 0u;
	}
	uint32_t stat_off = (ver == EXYNOS_TMU_VER_V2_GS201)
	    ? EXYNOS_TMUV2_REG_INTSTAT : EXYNOS_TMUV1_REG_INTSTAT;
	uint32_t clr_off = (ver == EXYNOS_TMU_VER_V2_GS201)
	    ? EXYNOS_TMUV2_REG_INTCLEAR : EXYNOS_TMUV1_REG_INTCLEAR;
	uint32_t stat = ops->rd32(io_ctx, EXYNOS_TMU_SPACE_BANK, bank_idx, stat_off);
	exynos_tmu_decode_intstat(stat, rise_mask_out, fall_mask_out);
	if (stat != 0u) {
		ops->wr32(io_ctx, EXYNOS_TMU_SPACE_BANK, bank_idx, clr_off, stat);
	}
	return stat;
}

static inline bool
exynos_tmu_hw_program_v2_trips(const struct exynos_tmu_io_ops *ops, void *io_ctx,
    uint32_t bank_idx, const struct exynos_tmu_cal *cal,
    const struct exynos_tmu_trip_desc *trips, uint32_t count)
{
	if (ops == NULL || ops->wr32 == NULL || cal == NULL || trips == NULL) {
		return false;
	}
	if (count > EXYNOS_TMU_MAX_TRIPS) {
		count = EXYNOS_TMU_MAX_TRIPS;
	}
	uint32_t rise_codes[EXYNOS_TMU_MAX_TRIPS];
	uint32_t fall_codes[EXYNOS_TMU_MAX_TRIPS];
	memset(rise_codes, 0, sizeof(rise_codes));
	memset(fall_codes, 0, sizeof(fall_codes));

	for (uint32_t i = 0u; i < count; i++) {
		int32_t fall_mc = trips[i].temp_mc - (trips[i].hyst_mc > 0 ? trips[i].hyst_mc : 2000);
		if (!exynos_tmu_mc_to_code(cal, trips[i].temp_mc, &rise_codes[i]) ||
		    !exynos_tmu_mc_to_code(cal, fall_mc, &fall_codes[i])) {
			return false;
		}
	}
	for (uint32_t k = 0u; k < (EXYNOS_TMU_MAX_TRIPS / 2u); k++) {
		ops->wr32(io_ctx, EXYNOS_TMU_SPACE_BANK, bank_idx, EXYNOS_TMUV2_REG_THD_RISE(k),
		    exynos_tmu_v2_pack_trip_pair(rise_codes[2u * k], rise_codes[2u * k + 1u]));
		ops->wr32(io_ctx, EXYNOS_TMU_SPACE_BANK, bank_idx, EXYNOS_TMUV2_REG_THD_FALL(k),
		    exynos_tmu_v2_pack_trip_pair(fall_codes[2u * k], fall_codes[2u * k + 1u]));
	}
	return true;
}

/* ==========================================================================
 * 6. GS201 4-Level Thermal Cooling Policy with Hysteresis
 * ========================================================================== */

#define EXYNOS_TMU_TCAP_CPU              (1u << 0)
#define EXYNOS_TMU_TCAP_GPU              (1u << 1)
#define EXYNOS_TMU_TCAP_GPU_HOT          (1u << 2)
#define EXYNOS_TMU_TCAP_ALL              (EXYNOS_TMU_TCAP_CPU | EXYNOS_TMU_TCAP_GPU | EXYNOS_TMU_TCAP_GPU_HOT)
#define EXYNOS_TMU_POLICY_MAX_LEVEL      4

/*
 * Advance thermal throttling level (0..4) with hysteresis based on `hot_dc`
 * (deci-degC; e.g. 750 = 75.0 C).
 */
static inline int
exynos_tmu_policy_step(int cur_level, int hot_dc)
{
	static const int enter_dc[4] = { 750, 800, 850, 950 };
	static const int leave_dc[4] = { 700, 740, 780, 880 };

	if (cur_level < 0) {
		cur_level = 0;
	} else if (cur_level > EXYNOS_TMU_POLICY_MAX_LEVEL) {
		cur_level = EXYNOS_TMU_POLICY_MAX_LEVEL;
	}
	if (hot_dc == EXYNOS_TMU_TEMP_INVALID_DC) {
		return 0;
	}

	int lvl = cur_level;
	while (lvl < EXYNOS_TMU_POLICY_MAX_LEVEL && hot_dc > enter_dc[lvl]) {
		lvl++;
	}
	while (lvl > 0 && hot_dc < leave_dc[lvl - 1]) {
		lvl--;
	}
	return lvl;
}

/*
 * Compute per-cluster CPU frequency caps (kHz: [0]=LITTLE, [1]=MID, [2]=BIG;
 * 0 = uncapped) and GPU cooling level cap (0 = uncapped) for thermal `level`.
 * Caps align directly with verified GS201 cheetah OPP rows.
 */
static inline void
exynos_tmu_policy_caps(int level, uint32_t cpu_cap_khz[3], uint32_t *gpu_cap_out)
{
	static const uint32_t caps[5][3] = {
		{       0u,       0u,       0u }, /* L0: normal */
		{       0u, 1999000u, 2188000u }, /* L1: > 75 C */
		{       0u, 1663000u, 1745000u }, /* L2: > 80 C */
		{ 1401000u, 1197000u, 1277000u }, /* L3: > 85 C */
		{  930000u,  696000u,  851000u }, /* L4: > 95 C */
	};
	static const uint32_t gpu_caps[5] = { 0u, 0u, 0u, 2u, 1u };

	if (level < 0) {
		level = 0;
	} else if (level > EXYNOS_TMU_POLICY_MAX_LEVEL) {
		level = EXYNOS_TMU_POLICY_MAX_LEVEL;
	}
	if (cpu_cap_khz != NULL) {
		cpu_cap_khz[0] = caps[level][0];
		cpu_cap_khz[1] = caps[level][1];
		cpu_cap_khz[2] = caps[level][2];
	}
	if (gpu_cap_out != NULL) {
		*gpu_cap_out = gpu_caps[level];
	}
}

/* ==========================================================================
 * 7. FDT Discovery (GS201 TMU v2, Mainline Exynos TMU, ACPM TMU, Thermal Zones)
 * ========================================================================== */

static inline enum exynos_tmu_zone_kind
exynos_tmu_classify_zone(const char *name, uint32_t tzid)
{
	if (name != NULL) {
		if (strncmp(name, "BIG", 3) == 0 || strncmp(name, "big", 3) == 0) {
			return EXYNOS_TMU_ZONE_BIG;
		}
		if (strncmp(name, "MID", 3) == 0 || strncmp(name, "mid", 3) == 0) {
			return EXYNOS_TMU_ZONE_MID;
		}
		if (strncmp(name, "LITTLE", 6) == 0 || strncmp(name, "little", 6) == 0) {
			return EXYNOS_TMU_ZONE_LITTLE;
		}
		if (strncmp(name, "G3D", 3) == 0 || strncmp(name, "gpu", 3) == 0 ||
		    strncmp(name, "GPU", 3) == 0) {
			return EXYNOS_TMU_ZONE_G3D;
		}
		if (strncmp(name, "ISP", 3) == 0 || strncmp(name, "isp", 3) == 0 ||
		    strncmp(name, "CAM", 3) == 0) {
			return EXYNOS_TMU_ZONE_ISP;
		}
		if (strncmp(name, "TPU", 3) == 0 || strncmp(name, "tpu", 3) == 0) {
			return EXYNOS_TMU_ZONE_TPU;
		}
		if (strncmp(name, "AUR", 3) == 0 || strncmp(name, "aur", 3) == 0) {
			return EXYNOS_TMU_ZONE_AUR;
		}
	}
	if (tzid <= (uint32_t)EXYNOS_TMU_ZONE_AUR) {
		return (enum exynos_tmu_zone_kind)tzid;
	}
	return EXYNOS_TMU_ZONE_OTHER;
}

static inline enum exynos_tmu_hw_ver
exynos_tmu_match_compatible(nami_fdt_node_t node)
{
	if (nami_fdt_node_is_compatible(node, "samsung,gs201-tmu-v2") ||
	    nami_fdt_node_is_compatible(node, "samsung,gs201-tmu") ||
	    nami_fdt_node_is_compatible(node, "samsung,gs101-tmu") ||
	    nami_fdt_node_is_compatible(node, "google,gs201-tmu") ||
	    nami_fdt_node_is_compatible(node, "google,gs101-tmu")) {
		return EXYNOS_TMU_VER_V2_GS201;
	}
	if (nami_fdt_node_is_compatible(node, "samsung,exynos7-tmu") ||
	    nami_fdt_node_is_compatible(node, "samsung,exynos850-tmu") ||
	    nami_fdt_node_is_compatible(node, "samsung,exynos5433-tmu")) {
		return EXYNOS_TMU_VER_V1_9BIT;
	}
	if (nami_fdt_node_is_compatible(node, "samsung,exynos5420-tmu") ||
	    nami_fdt_node_is_compatible(node, "samsung,exynos4412-tmu")) {
		return EXYNOS_TMU_VER_V1_8BIT;
	}
	return EXYNOS_TMU_VER_UNKNOWN;
}

static inline void
exynos_tmu_copy_name(char *dst, size_t cap, const char *src)
{
	if (dst == NULL || cap == 0u) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t i = 0u;
	while (i + 1u < cap && src[i] != '\0' && src[i] != '@') {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static inline void
exynos_tmu_parse_zone_trips(struct exynos_tmu_fdt_info *out)
{
	nami_fdt_node_t tz_root = nami_fdt_find_path("/thermal-zones");
	if (tz_root == NAMI_FDT_NODE_INVALID) {
		return;
	}
	for (nami_fdt_node_t zn = nami_fdt_first_child(tz_root);
	    zn != NAMI_FDT_NODE_INVALID;
	    zn = nami_fdt_next_sibling(zn)) {
		uint32_t sensor_ph = 0u;
		if (!nami_fdt_get_u32_index(zn, "thermal-sensors", 0u, &sensor_ph) ||
		    sensor_ph == 0u) {
			continue;
		}
		int match = -1;
		for (uint32_t z = 0u; z < out->zone_count; z++) {
			if (out->zones[z].fdt_phandle == sensor_ph) {
				match = (int)z;
				break;
			}
		}
		if (match < 0) {
			continue;
		}
		struct exynos_tmu_zone_info *zi = &out->zones[match];
		for (nami_fdt_node_t ch = nami_fdt_first_child(zn);
		    ch != NAMI_FDT_NODE_INVALID;
		    ch = nami_fdt_next_sibling(ch)) {
			const char *cname = nami_fdt_node_name(ch);
			if (cname == NULL || strcmp(cname, "trips") != 0) {
				continue;
			}
			for (nami_fdt_node_t tr = nami_fdt_first_child(ch);
			    tr != NAMI_FDT_NODE_INVALID && zi->trip_count < EXYNOS_TMU_MAX_TRIPS;
			    tr = nami_fdt_next_sibling(tr)) {
				uint32_t temp_u32 = 0u, hyst_u32 = 0u;
				if (!nami_fdt_get_u32(tr, "temperature", &temp_u32)) {
					continue;
				}
				(void)nami_fdt_get_u32(tr, "hysteresis", &hyst_u32);
				const char *ttype = nami_fdt_get_string(tr, "type");
				struct exynos_tmu_trip_desc *td = &zi->trips[zi->trip_count++];
				td->temp_mc = (int32_t)temp_u32;
				td->hyst_mc = (int32_t)hyst_u32;
				td->critical = (ttype != NULL &&
				    (strcmp(ttype, "critical") == 0 || strcmp(ttype, "hot") == 0));
			}
		}
	}
}

/*
 * Discover Exynos / GS201 TMU banks, thermal zones, trip points, and optional
 * ACPM TMU IPC channel from live FDT. Returns false on non-Exynos boards.
 */
static inline bool
exynos_tmu_discover_fdt(struct exynos_tmu_fdt_info *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (!nami_fdt_available()) {
		return false;
	}

	uint32_t bank_probe_next[EXYNOS_TMU_MAX_BANKS];
	memset(bank_probe_next, 0, sizeof(bank_probe_next));

	for (nami_fdt_node_t n = nami_fdt_root();
	    n != NAMI_FDT_NODE_INVALID;
	    n = nami_fdt_next_node(n, NULL)) {
		if (!nami_fdt_node_enabled(n)) {
			continue;
		}
		enum exynos_tmu_hw_ver ver = exynos_tmu_match_compatible(n);
		if (ver == EXYNOS_TMU_VER_UNKNOWN) {
			continue;
		}
		uint64_t pa = 0u, sz = 0u;
		if (!nami_fdt_get_reg(n, 0u, &pa, &sz) || pa == 0u) {
			continue;
		}
		if (sz == 0u || sz > 0x10000u) {
			sz = EXYNOS_GS201_TMU_REG_SIZE;
		}
		uint32_t intid = 0u;
		(void)nami_fdt_get_irq(n, 0u, &intid);

		/* Deduplicate physical TMU banks (e.g. TMU_TOP 0x100a0000, TMU_SUB 0x100b0000). */
		uint32_t bidx = EXYNOS_TMU_MAX_BANKS;
		for (uint32_t b = 0u; b < out->bank_count; b++) {
			if (out->banks[b].pa == pa) {
				bidx = b;
				break;
			}
		}
		if (bidx == EXYNOS_TMU_MAX_BANKS) {
			if (out->bank_count >= EXYNOS_TMU_MAX_BANKS) {
				continue;
			}
			bidx = out->bank_count++;
			out->banks[bidx].pa        = pa;
			out->banks[bidx].size      = (uint32_t)sz;
			out->banks[bidx].irq_intid = intid;
			out->banks[bidx].ver       = ver;
		} else if (out->banks[bidx].irq_intid == 0u && intid != 0u) {
			out->banks[bidx].irq_intid = intid;
		}

		if (out->zone_count >= EXYNOS_TMU_MAX_ZONES) {
			continue;
		}
		struct exynos_tmu_zone_info *zi = &out->zones[out->zone_count++];
		uint32_t tzid = out->zone_count - 1u;
		(void)nami_fdt_get_u32(n, "id", &tzid);

		const char *tname = nami_fdt_get_string(n, "tmu_name");
		if (tname == NULL || tname[0] == '\0') {
			tname = nami_fdt_node_name(n);
		}
		exynos_tmu_copy_name(zi->name, sizeof(zi->name), tname);
		zi->tzid      = tzid;
		zi->bank_idx  = bidx;
		zi->probe_idx = bank_probe_next[bidx]++;
		if (zi->probe_idx >= EXYNOS_TMU_MAX_PROBES) {
			zi->probe_idx = EXYNOS_TMU_MAX_PROBES - 1u;
		}
		zi->kind      = exynos_tmu_classify_zone(zi->name, tzid);
		zi->has_dfs   = (nami_fdt_get_prop(n, "has-dfs-support", NULL) != NULL);
		(void)nami_fdt_get_u32(n, "phandle", &zi->fdt_phandle);
	}

	if (out->zone_count == 0u || out->bank_count == 0u) {
		return false;
	}

	/* Optional ACPM TMU IPC discovery (/acpm_tmu + /acpm_ipc). */
	nami_fdt_node_t acpm_tmu = nami_fdt_find_path("/acpm_tmu");
	uint32_t acpm_ch = EXYNOS_GS201_ACPM_TMU_CH;
	bool found_acpm_tmu = false;
	if (acpm_tmu != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(acpm_tmu)) {
		if (nami_fdt_get_u32(acpm_tmu, "acpm-ipc-channel", &acpm_ch)) {
			found_acpm_tmu = true;
		}
	}

	nami_fdt_node_t acpm_ipc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,gs-acpm-ipc");
	if (acpm_ipc == NAMI_FDT_NODE_INVALID) {
		acpm_ipc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,acpm-ipc");
	}
	if (acpm_ipc == NAMI_FDT_NODE_INVALID) {
		acpm_ipc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-acpm-ipc");
	}
	if (acpm_ipc != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(acpm_ipc)) {
		uint64_t mbox_pa = 0u, sram_pa = 0u, sram_sz = 0u;
		uint32_t init_off = EXYNOS_ACPM_INITDATA_DEFAULT_OFF;
		(void)nami_fdt_get_reg(acpm_ipc, 0u, &mbox_pa, NULL);
		(void)nami_fdt_get_reg(acpm_ipc, 1u, &sram_pa, &sram_sz);
		(void)nami_fdt_get_u32(acpm_ipc, "initdata-base", &init_off);
		if (mbox_pa != 0u && sram_pa != 0u &&
		    (found_acpm_tmu || out->banks[0].ver == EXYNOS_TMU_VER_V2_GS201)) {
			out->has_acpm          = true;
			out->acpm_channel      = acpm_ch;
			out->acpm_mbox_pa      = mbox_pa;
			out->acpm_sram_pa      = sram_pa;
			out->acpm_sram_size    = (sram_sz >= init_off + 0x100u && sram_sz <= (1u << 20))
			    ? (uint32_t)sram_sz : EXYNOS_ACPM_SRAM_DEFAULT_SIZE;
			out->acpm_initdata_off = init_off;
		}
	}

	exynos_tmu_parse_zone_trips(out);
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* !_EXYNOS_TMU_HW_H_ */
