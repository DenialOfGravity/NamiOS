/*
 * exynos_cpufreq_hw.h — Pure-C dual-compilable DVFS domain, OPP table, ACPM
 * FVMAP, ACPM IPC framing, FDT discovery, and governor math for Samsung Exynos
 * / Google Tensor G2 (GS201) CPU frequency scaling (SYS-78 Phase 4).
 *
 * Grounded in upstream Linux / Google GS101-GS201 `acpm_dvfs` / `exynos-acme`
 * and verified Pixel 7 Pro (`cheetah`) MP merged DTB:
 *   - /exynos-acme (`samsung,exynos-acme`):
 *       domain@0 (LITTLE): CPUs 0-3 (4x A55), cal-id 0x0b040002 (ACPM dom 2),
 *                          300..1803 MHz (11 OPPs, resume 1197 MHz)
 *       domain@1 (MID):    CPUs 4-5 (2x A78), cal-id 0x0b040003 (ACPM dom 3),
 *                          400..2348 MHz (15 OPPs, resume 1491 MHz)
 *       domain@2 (BIG):    CPUs 6-7 (2x X1),  cal-id 0x0b040004 (ACPM dom 4),
 *                          500..2850 MHz (18 OPPs, resume 1826 MHz)
 *   - /cal_if (`samsung,exynos_cal_if`): acpm-ipc-channel = 0
 *   - /exynos-dm@17000000 (`samsung,exynos-dvfs-manager`): acpm-ipc-channel = 1
 *   - /acpm_ipc (`google,gs-acpm-ipc`): mbox 0x18210000, sram 0x18500000+0x48000,
 *       initdata-base 0xa000, fvmap_addr 0x31000
 *
 * Dual-compiles in portable XNU kexts (C11), host ASan+UBSan unit tests (C11),
 * and C++20 header checks (zero kernel-private headers or heap allocations).
 */
#ifndef _EXYNOS_CPUFREQ_HW_H_
#define _EXYNOS_CPUFREQ_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nami_fdt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. GS201 CPU Cluster, CAL-ID, and ACPM DVFS Constants
 * ========================================================================== */

#define EXYNOS_CPUFREQ_MAX_DOMAINS        4u
#define EXYNOS_CPUFREQ_MAX_CPUS           16u
#define EXYNOS_CPUFREQ_MAX_OPPS           32u
#define EXYNOS_CPUFREQ_NAME_MAX           16u

/* Verified GS201 CAL-IF DVFS domain identifiers (from cheetah MP DTB). */
#define EXYNOS_GS201_CAL_MIF              0x0B040000u
#define EXYNOS_GS201_CAL_INT              0x0B040001u
#define EXYNOS_GS201_CAL_CPUCL0           0x0B040002u /* 4x Cortex-A55 (CPUs 0-3) */
#define EXYNOS_GS201_CAL_CPUCL1           0x0B040003u /* 2x Cortex-A78 (CPUs 4-5) */
#define EXYNOS_GS201_CAL_CPUCL2           0x0B040004u /* 2x Cortex-X1  (CPUs 6-7) */

#define EXYNOS_GS201_ACPM_DVFS_CH         0u /* /cal_if acpm-ipc-channel */
#define EXYNOS_GS201_ACPM_DM_CH           1u /* /exynos-dm acpm-ipc-channel */
#define EXYNOS_GS201_FVMAP_DEFAULT_OFF    0x31000u

/* ACPM DVFS IPC protocol commands (drivers/soc/google/cal-if/acpm_dvfs.h). */
#define EXYNOS_ACPM_DVFS_CMD_FREQ_REQ     0u
#define EXYNOS_ACPM_DVFS_CMD_FREQ_GET     1u
#define EXYNOS_ACPM_DVFS_CMD_MARGIN_REQ   2u
#define EXYNOS_ACPM_DVFS_CMD_COLD_TEMP    3u
#define EXYNOS_ACPM_DVFS_CMD_POLICY       4u

#define EXYNOS_ACPM_DVFS_FLAG_SYNC        (1u << 0)
#define EXYNOS_ACPM_DVFS_FLAG_FAST        (1u << 1)

/* ACPM mailbox & SRAM offsets (matching GS201 acpm_ipc hardware). */
#define EXYNOS_CF_ACPM_SRAM_DEFAULT_SIZE  0x48000u
#define EXYNOS_CF_ACPM_INIT_DEFAULT_OFF   0x0A000u
#define EXYNOS_CF_ACPM_MBOX_INTCR0        0x0024u
#define EXYNOS_CF_ACPM_MBOX_INTGR1        0x0040u
#define EXYNOS_CF_ACPM_INIT_CH_TAB_OFF    0x0008u
#define EXYNOS_CF_ACPM_INIT_AP_MAX_OFF    0x0018u
#define EXYNOS_CF_ACPM_DESC_STRIDE        0x0048u
#define EXYNOS_CF_ACPM_DESC_ID_OFF        0x0000u
#define EXYNOS_CF_ACPM_DESC_TYPE_OFF      0x000Cu
#define EXYNOS_CF_ACPM_DESC_RX_REAR_OFF   0x0010u
#define EXYNOS_CF_ACPM_DESC_RX_FRONT_OFF  0x0014u
#define EXYNOS_CF_ACPM_DESC_RX_BASE_OFF   0x0018u
#define EXYNOS_CF_ACPM_DESC_TX_REAR_OFF   0x0028u
#define EXYNOS_CF_ACPM_DESC_TX_FRONT_OFF  0x002Cu
#define EXYNOS_CF_ACPM_DESC_TX_BASE_OFF   0x0030u
#define EXYNOS_CF_ACPM_DESC_Q_LEN_OFF     0x0034u
#define EXYNOS_CF_ACPM_DESC_Q_ELEM_OFF    0x0038u
#define EXYNOS_CF_ACPM_SEQ_SHIFT          16u
#define EXYNOS_CF_ACPM_SEQ_MASK           0x3Fu

/* ==========================================================================
 * 2. ACPM DVFS IPC Request/Response Framing & Mailbox Ring Transport
 * ========================================================================== */

static inline uint8_t
exynos_acpm_dvfs_domain_id(uint32_t cal_id)
{
	return (uint8_t)(cal_id & 0xFFu);
}

/*
 * Encode a 4-word GS201 ACPM DVFS FREQ_REQ command:
 *   word0: [7:0] acpm_dom_id | [21:16] seq (stamped by transport)
 *   word1: target frequency in kHz
 *   word2: [7:0] EXYNOS_ACPM_DVFS_CMD_FREQ_REQ (0) | [15:8] flags
 *   word3: 0
 */
static inline void
exynos_acpm_dvfs_encode_freq_req(uint8_t acpm_dom_id, uint32_t freq_khz,
    uint32_t flags, uint32_t out_cmd[4])
{
	if (out_cmd == NULL) {
		return;
	}
	out_cmd[0] = (uint32_t)acpm_dom_id;
	out_cmd[1] = freq_khz;
	out_cmd[2] = EXYNOS_ACPM_DVFS_CMD_FREQ_REQ | ((flags & 0xFFu) << 8u);
	out_cmd[3] = 0u;
}

/*
 * Encode a 4-word GS201 ACPM DVFS FREQ_GET command:
 *   word0: [7:0] acpm_dom_id
 *   word1: 0
 *   word2: EXYNOS_ACPM_DVFS_CMD_FREQ_GET (1)
 *   word3: 0
 */
static inline void
exynos_acpm_dvfs_encode_freq_get(uint8_t acpm_dom_id, uint32_t out_cmd[4])
{
	if (out_cmd == NULL) {
		return;
	}
	out_cmd[0] = (uint32_t)acpm_dom_id;
	out_cmd[1] = 0u;
	out_cmd[2] = EXYNOS_ACPM_DVFS_CMD_FREQ_GET;
	out_cmd[3] = 0u;
}

/*
 * Decode a 4-word GS201 ACPM DVFS response.
 * APM returns status 0 in cmd[3] (and error code 0 in cmd[0][31:24]) with the
 * active/granted frequency in kHz in cmd[1].
 */
static inline bool
exynos_acpm_dvfs_decode_resp(const uint32_t cmd[4], uint32_t *freq_khz_out, uint32_t *status_out)
{
	if (cmd == NULL) {
		return false;
	}
	uint32_t err_hi = (cmd[0] >> 24u) & 0xFFu;
	uint32_t st = (cmd[3] != 0u) ? cmd[3] : err_hi;
	if (status_out != NULL) {
		*status_out = st;
	}
	if (freq_khz_out != NULL) {
		*freq_khz_out = cmd[1];
	}
	return st == 0u;
}

enum exynos_cpufreq_io_space {
	EXYNOS_CF_SPACE_MBOX = 0,
	EXYNOS_CF_SPACE_SRAM = 1,
};

struct exynos_cpufreq_io_ops {
	uint32_t (*rd32)(void *ctx, uint32_t space, uint32_t off);
	void     (*wr32)(void *ctx, uint32_t space, uint32_t off, uint32_t val);
	void     (*delay_us)(void *ctx, uint32_t us);
};

struct exynos_cpufreq_acpm_ctx {
	uint32_t sram_size;
	uint32_t initdata_off;
	uint32_t fvmap_off;
	uint32_t channel;
	uint32_t seq;
	uint32_t max_poll_us;
};

/*
 * Bounds-checked polled 4-word ACPM IPC transaction on `acpm->channel`
 * (channel 0 for GS201 cal-if DVFS, channel 1 for exynos-dm).
 */
static inline bool
exynos_cpufreq_acpm_xfer(const struct exynos_cpufreq_io_ops *ops, void *io_ctx,
    struct exynos_cpufreq_acpm_ctx *acpm, uint32_t cmd[4])
{
	if (ops == NULL || ops->rd32 == NULL || ops->wr32 == NULL ||
	    acpm == NULL || cmd == NULL) {
		return false;
	}
	if (acpm->channel >= 32u || acpm->sram_size < acpm->initdata_off + 0x20u) {
		return false;
	}

	uint32_t ch_tab = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM,
	    acpm->initdata_off + EXYNOS_CF_ACPM_INIT_CH_TAB_OFF);
	uint32_t ap_max = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM,
	    acpm->initdata_off + EXYNOS_CF_ACPM_INIT_AP_MAX_OFF);
	if (ap_max == 0u || ap_max > 32u || (ch_tab & 3u) != 0u ||
	    (uint64_t)ch_tab + (uint64_t)ap_max * EXYNOS_CF_ACPM_DESC_STRIDE > acpm->sram_size) {
		return false;
	}

	uint32_t desc = 0u;
	bool found = false;
	for (uint32_t i = 0u; i < ap_max; i++) {
		uint32_t cand = ch_tab + i * EXYNOS_CF_ACPM_DESC_STRIDE;
		if (ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, cand + EXYNOS_CF_ACPM_DESC_ID_OFF) ==
		    acpm->channel) {
			desc = cand;
			found = true;
			break;
		}
	}
	if (!found) {
		return false;
	}

	uint32_t dtype  = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, desc + EXYNOS_CF_ACPM_DESC_TYPE_OFF);
	uint32_t q_len  = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, desc + EXYNOS_CF_ACPM_DESC_Q_LEN_OFF);
	uint32_t q_elem = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, desc + EXYNOS_CF_ACPM_DESC_Q_ELEM_OFF);
	if (dtype != 1u || q_len < 3u || q_len > 256u || (q_elem != 4u && q_elem != 16u)) {
		return false;
	}

	uint32_t rx_rear_off  = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, desc + EXYNOS_CF_ACPM_DESC_RX_REAR_OFF);
	uint32_t rx_front_off = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, desc + EXYNOS_CF_ACPM_DESC_RX_FRONT_OFF);
	uint32_t rx_base      = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, desc + EXYNOS_CF_ACPM_DESC_RX_BASE_OFF);
	uint32_t tx_rear_off  = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, desc + EXYNOS_CF_ACPM_DESC_TX_REAR_OFF);
	uint32_t tx_front_off = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, desc + EXYNOS_CF_ACPM_DESC_TX_FRONT_OFF);
	uint32_t tx_base      = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, desc + EXYNOS_CF_ACPM_DESC_TX_BASE_OFF);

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

	uint32_t rx_rear  = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, rx_rear_off);
	uint32_t rx_front = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, rx_front_off);
	uint32_t tx_rear  = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, tx_rear_off);
	if (rx_rear >= q_len || rx_front >= q_len || tx_rear >= q_len) {
		return false;
	}
	uint32_t next_front = (rx_front + 1u) % q_len;
	if (next_front == rx_rear) {
		return false;
	}

	uint32_t seq = (acpm->seq++ & EXYNOS_CF_ACPM_SEQ_MASK);
	if (seq == 0u) {
		seq = 1u;
		acpm->seq = 2u;
	}
	cmd[0] = (cmd[0] & ~(EXYNOS_CF_ACPM_SEQ_MASK << EXYNOS_CF_ACPM_SEQ_SHIFT)) |
	    (seq << EXYNOS_CF_ACPM_SEQ_SHIFT);

	for (uint32_t i = 0u; i < 4u; i++) {
		ops->wr32(io_ctx, EXYNOS_CF_SPACE_SRAM, rx_base + rx_front * 16u + i * 4u, cmd[i]);
	}
	ops->wr32(io_ctx, EXYNOS_CF_SPACE_SRAM, rx_front_off, next_front);
	ops->wr32(io_ctx, EXYNOS_CF_SPACE_MBOX, EXYNOS_CF_ACPM_MBOX_INTGR1, 1u << acpm->channel);

	uint32_t limit = acpm->max_poll_us ? acpm->max_poll_us : 50000u;
	for (uint32_t tries = 0u; tries < limit; tries++) {
		uint32_t cur_front = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, tx_front_off);
		if (cur_front < q_len && cur_front != tx_rear) {
			uint32_t slot = tx_rear;
			for (uint32_t i = 0u; i < 4u; i++) {
				cmd[i] = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM,
				    tx_base + slot * 16u + i * 4u);
			}
			ops->wr32(io_ctx, EXYNOS_CF_SPACE_SRAM, tx_rear_off, (slot + 1u) % q_len);
			ops->wr32(io_ctx, EXYNOS_CF_SPACE_MBOX, EXYNOS_CF_ACPM_MBOX_INTCR0,
			    1u << acpm->channel);
			return true;
		}
		if (ops->delay_us != NULL) {
			ops->delay_us(io_ctx, 1u);
		}
	}
	return false;
}

static inline bool
exynos_cpufreq_hw_set_rate(const struct exynos_cpufreq_io_ops *ops, void *io_ctx,
    struct exynos_cpufreq_acpm_ctx *acpm, uint8_t acpm_dom_id, uint32_t target_khz,
    uint32_t *granted_khz_out)
{
	uint32_t cmd[4];
	exynos_acpm_dvfs_encode_freq_req(acpm_dom_id, target_khz, EXYNOS_ACPM_DVFS_FLAG_SYNC, cmd);
	if (!exynos_cpufreq_acpm_xfer(ops, io_ctx, acpm, cmd)) {
		return false;
	}
	uint32_t granted = 0u, status = 0u;
	if (!exynos_acpm_dvfs_decode_resp(cmd, &granted, &status)) {
		return false;
	}
	if (granted_khz_out != NULL) {
		*granted_khz_out = granted ? granted : target_khz;
	}
	return true;
}

static inline bool
exynos_cpufreq_hw_get_rate(const struct exynos_cpufreq_io_ops *ops, void *io_ctx,
    struct exynos_cpufreq_acpm_ctx *acpm, uint8_t acpm_dom_id, uint32_t *cur_khz_out)
{
	uint32_t cmd[4];
	exynos_acpm_dvfs_encode_freq_get(acpm_dom_id, cmd);
	if (!exynos_cpufreq_acpm_xfer(ops, io_ctx, acpm, cmd)) {
		return false;
	}
	uint32_t freq = 0u, status = 0u;
	if (!exynos_acpm_dvfs_decode_resp(cmd, &freq, &status) || freq == 0u) {
		return false;
	}
	if (cur_khz_out != NULL) {
		*cur_khz_out = freq;
	}
	return true;
}

/* ==========================================================================
 * 3. Domain Descriptor, OPP Normalization, Clamping, and FVMAP Reader
 * ========================================================================== */

struct exynos_cpufreq_opp {
	uint32_t khz;
	uint32_t uv;
};

struct exynos_cpufreq_dom_info {
	char                      name[EXYNOS_CPUFREQ_NAME_MAX];
	uint32_t                  dm_type;
	uint32_t                  cal_id;
	uint8_t                   acpm_dom_id;
	uint32_t                  cpu_mask;
	uint32_t                  first_cpu;
	uint32_t                  ncpu;
	uint32_t                  min_khz;
	uint32_t                  max_khz;
	uint32_t                  resume_khz;
	uint32_t                  opp_count;
	struct exynos_cpufreq_opp opps[EXYNOS_CPUFREQ_MAX_OPPS];
};

struct exynos_cpufreq_fdt_info {
	uint32_t                       dom_count;
	struct exynos_cpufreq_dom_info doms[EXYNOS_CPUFREQ_MAX_DOMAINS];
	int8_t                         cpu_to_dom[EXYNOS_CPUFREQ_MAX_CPUS];
	uint32_t                       ncpu;
	bool                           has_acpm;
	uint32_t                       acpm_channel;
	uint64_t                       acpm_mbox_pa;
	uint64_t                       acpm_sram_pa;
	uint32_t                       acpm_sram_size;
	uint32_t                       acpm_initdata_off;
	uint32_t                       acpm_fvmap_off;
};

/*
 * Normalize OPPs in-place: filter invalid/out-of-bounds rows, sort strictly
 * ascending by `khz`, deduplicate identical frequencies, and refresh min/max.
 */
static inline uint32_t
exynos_cpufreq_normalize_opps(struct exynos_cpufreq_opp *opps, uint32_t count,
    uint32_t min_khz, uint32_t max_khz)
{
	if (opps == NULL || count == 0u) {
		return 0u;
	}
	if (count > EXYNOS_CPUFREQ_MAX_OPPS) {
		count = EXYNOS_CPUFREQ_MAX_OPPS;
	}

	/* Filter invalid or out-of-range frequencies. */
	uint32_t kept = 0u;
	for (uint32_t i = 0u; i < count; i++) {
		uint32_t f = opps[i].khz;
		if (f == 0u) {
			continue;
		}
		if (min_khz != 0u && f < min_khz) {
			continue;
		}
		if (max_khz != 0u && f > max_khz) {
			continue;
		}
		opps[kept++] = opps[i];
	}

	/* Insertion sort ascending by khz. */
	for (uint32_t i = 1u; i < kept; i++) {
		struct exynos_cpufreq_opp key = opps[i];
		uint32_t j = i;
		while (j > 0u && opps[j - 1u].khz > key.khz) {
			opps[j] = opps[j - 1u];
			j--;
		}
		opps[j] = key;
	}

	/* Deduplicate identical frequencies (keep higher voltage if duplicate). */
	uint32_t out_n = 0u;
	for (uint32_t i = 0u; i < kept; i++) {
		if (out_n > 0u && opps[out_n - 1u].khz == opps[i].khz) {
			if (opps[i].uv > opps[out_n - 1u].uv) {
				opps[out_n - 1u].uv = opps[i].uv;
			}
		} else {
			opps[out_n++] = opps[i];
		}
	}
	return out_n;
}

/* Populate verified GS201 cheetah OPP tables for CAL IDs 0x0b040002..0x0b040004. */
static inline void
exynos_cpufreq_load_gs201_default_opps(struct exynos_cpufreq_dom_info *dom)
{
	static const uint32_t cl0_khz[] = {
		300000u, 574000u, 738000u, 930000u, 1098000u, 1197000u,
		1328000u, 1401000u, 1598000u, 1704000u, 1803000u,
	};
	static const uint32_t cl1_khz[] = {
		400000u, 553000u, 696000u, 799000u, 910000u, 1024000u,
		1197000u, 1328000u, 1491000u, 1663000u, 1836000u, 1999000u,
		2130000u, 2253000u, 2348000u,
	};
	static const uint32_t cl2_khz[] = {
		500000u, 851000u, 984000u, 1106000u, 1277000u, 1426000u,
		1582000u, 1745000u, 1826000u, 2048000u, 2188000u, 2252000u,
		2401000u, 2507000u, 2630000u, 2704000u, 2802000u, 2850000u,
	};

	const uint32_t *src = NULL;
	uint32_t n = 0u;
	if (dom->cal_id == EXYNOS_GS201_CAL_CPUCL0 || dom->acpm_dom_id == 2u) {
		src = cl0_khz;
		n = (uint32_t)(sizeof(cl0_khz) / sizeof(cl0_khz[0]));
	} else if (dom->cal_id == EXYNOS_GS201_CAL_CPUCL1 || dom->acpm_dom_id == 3u) {
		src = cl1_khz;
		n = (uint32_t)(sizeof(cl1_khz) / sizeof(cl1_khz[0]));
	} else if (dom->cal_id == EXYNOS_GS201_CAL_CPUCL2 || dom->acpm_dom_id == 4u) {
		src = cl2_khz;
		n = (uint32_t)(sizeof(cl2_khz) / sizeof(cl2_khz[0]));
	}
	if (src == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < n && i < EXYNOS_CPUFREQ_MAX_OPPS; i++) {
		dom->opps[i].khz = src[i];
		dom->opps[i].uv  = 0u;
	}
	dom->opp_count = exynos_cpufreq_normalize_opps(dom->opps, n, dom->min_khz, dom->max_khz);
}

/*
 * Parse GS101/GS201 ACPM SRAM FVMAP rate-voltage table for `acpm_dom_id`.
 * Layout per domain header (20 B aligned, starting at `fvmap_off`):
 *   +0x00: [7:0] domain_id | [15:8] num_of_lv | [23:16] num_of_members | [31:24] num_of_pll
 *   +0x0C: [15:0] o_members | [31:16] o_ratevolt (byte offset from `fvmap_off`)
 * Each rate-volt entry at `fvmap_off + o_ratevolt + 4 * lv`:
 *   [23:0] rate in kHz | [31:24] voltage index (or 6.25 mV step)
 * Strictly validates all offsets against `sram_size`. Returns number of OPPs read.
 */
static inline uint32_t
exynos_cpufreq_parse_fvmap(const struct exynos_cpufreq_io_ops *ops, void *io_ctx,
    uint32_t sram_size, uint32_t fvmap_off, uint8_t acpm_dom_id,
    uint32_t min_khz, uint32_t max_khz, struct exynos_cpufreq_opp *out_opps, uint32_t max_opps)
{
	if (ops == NULL || ops->rd32 == NULL || out_opps == NULL || max_opps == 0u) {
		return 0u;
	}
	if ((fvmap_off & 3u) != 0u || fvmap_off + 20u > sram_size) {
		return 0u;
	}

	/* Scan up to 32 FVMAP domain headers (20 bytes each). */
	for (uint32_t idx = 0u; idx < 32u; idx++) {
		uint32_t hdr_off = fvmap_off + idx * 20u;
		if (hdr_off + 20u > sram_size) {
			break;
		}
		uint32_t w0 = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, hdr_off);
		uint8_t dom_id = (uint8_t)(w0 & 0xFFu);
		uint8_t num_lv = (uint8_t)((w0 >> 8u) & 0xFFu);
		if (w0 == 0u || num_lv == 0u) {
			break;
		}
		if (dom_id != acpm_dom_id) {
			continue;
		}
		uint32_t w3 = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM, hdr_off + 12u);
		uint32_t o_ratevolt = (w3 >> 16u) & 0xFFFFu;
		if ((o_ratevolt & 3u) != 0u ||
		    (uint64_t)fvmap_off + o_ratevolt + (uint64_t)num_lv * 4u > sram_size) {
			return 0u;
		}

		struct exynos_cpufreq_opp tmp[EXYNOS_CPUFREQ_MAX_OPPS];
		uint32_t n = 0u;
		for (uint32_t lv = 0u; lv < num_lv && n < EXYNOS_CPUFREQ_MAX_OPPS; lv++) {
			uint32_t rv = ops->rd32(io_ctx, EXYNOS_CF_SPACE_SRAM,
			    fvmap_off + o_ratevolt + lv * 4u);
			uint32_t rate_khz = rv & 0x00FFFFFFu;
			uint32_t volt_step = (rv >> 24u) & 0xFFu;
			if (rate_khz == 0u) {
				continue;
			}
			tmp[n].khz = rate_khz;
			tmp[n].uv  = volt_step * 6250u;
			n++;
		}
		n = exynos_cpufreq_normalize_opps(tmp, n, min_khz, max_khz);
		if (n > max_opps) {
			n = max_opps;
		}
		for (uint32_t i = 0u; i < n; i++) {
			out_opps[i] = tmp[i];
		}
		return n;
	}
	return 0u;
}

/* Effective ceiling = min of domain max and any non-zero thermal / BCL caps. */
static inline uint32_t
exynos_cpufreq_effective_cap(const struct exynos_cpufreq_dom_info *dom,
    uint32_t thermal_cap_khz, uint32_t bcl_cap_khz)
{
	if (dom == NULL || dom->opp_count == 0u) {
		return 0u;
	}
	uint32_t ceil = dom->opps[dom->opp_count - 1u].khz;
	if (dom->max_khz != 0u && dom->max_khz < ceil) {
		ceil = dom->max_khz;
	}
	if (thermal_cap_khz != 0u && thermal_cap_khz < ceil) {
		ceil = thermal_cap_khz;
	}
	if (bcl_cap_khz != 0u && bcl_cap_khz < ceil) {
		ceil = bcl_cap_khz;
	}
	if (ceil < dom->opps[0].khz) {
		ceil = dom->opps[0].khz;
	}
	return ceil;
}

/*
 * Clamp `req_khz` against `[floor_khz, effective_cap]` and snap to the lowest
 * valid OPP >= target that does not exceed `effective_cap`.
 * Returns chosen OPP index in `idx_out` (if non-NULL) and chosen kHz.
 */
static inline uint32_t
exynos_cpufreq_clamp_khz(const struct exynos_cpufreq_dom_info *dom,
    uint32_t req_khz, uint32_t floor_khz, uint32_t thermal_cap_khz,
    uint32_t bcl_cap_khz, uint32_t *idx_out)
{
	if (dom == NULL || dom->opp_count == 0u) {
		if (idx_out != NULL) {
			*idx_out = 0u;
		}
		return 0u;
	}

	uint32_t ceil = exynos_cpufreq_effective_cap(dom, thermal_cap_khz, bcl_cap_khz);
	uint32_t target = req_khz;
	if (target < dom->opps[0].khz) {
		target = dom->opps[0].khz;
	}
	if (floor_khz > target) {
		target = floor_khz;
	}
	if (target > ceil) {
		target = ceil;
	}

	/* Find highest OPP <= ceil first (guaranteed >= index 0). */
	uint32_t max_idx = 0u;
	for (uint32_t i = 0u; i < dom->opp_count; i++) {
		if (dom->opps[i].khz <= ceil) {
			max_idx = i;
		} else {
			break;
		}
	}

	/* Pick lowest OPP >= target up to max_idx. */
	uint32_t chosen = max_idx;
	for (uint32_t i = 0u; i <= max_idx; i++) {
		if (dom->opps[i].khz >= target) {
			chosen = i;
			break;
		}
	}
	if (idx_out != NULL) {
		*idx_out = chosen;
	}
	return dom->opps[chosen].khz;
}

/* ==========================================================================
 * 4. DVFS Governor Policy Step (Utilization + CLPC + Boost + Hysteresis)
 * ========================================================================== */

#define EXYNOS_CPUFREQ_DOWN_HYST_TICKS    3u
#define EXYNOS_CPUFREQ_TARGET_UTIL_PCT    80u
#define EXYNOS_CPUFREQ_SATURATED_UTIL_PCT 95u

struct exynos_cpufreq_gov_state {
	uint32_t cur_idx;
	uint32_t down_ticks;
	uint32_t down_wish_idx;
};

/*
 * Compute next OPP index for `dom` from busiest CPU utilization (`util_pct`,
 * 0..100), optional CLPC frequency hint (`clpc_khz`), active boost floor
 * (`boost_khz`), and thermal/BCL caps. Ramps up immediately; steps down only
 * after `EXYNOS_CPUFREQ_DOWN_HYST_TICKS` consecutive lower ticks.
 */
static inline uint32_t
exynos_cpufreq_gov_step(const struct exynos_cpufreq_dom_info *dom,
    struct exynos_cpufreq_gov_state *st, uint32_t util_pct, uint32_t clpc_khz,
    uint32_t boost_khz, uint32_t thermal_cap_khz, uint32_t bcl_cap_khz)
{
	if (dom == NULL || st == NULL || dom->opp_count == 0u) {
		return 0u;
	}
	if (st->cur_idx >= dom->opp_count) {
		st->cur_idx = dom->opp_count - 1u;
	}
	if (util_pct > 100u) {
		util_pct = 100u;
	}

	uint32_t cur_khz = dom->opps[st->cur_idx].khz;
	uint32_t want_khz;
	if (util_pct >= EXYNOS_CPUFREQ_SATURATED_UTIL_PCT) {
		/* Saturated cluster: double target to reach top OPP quickly. */
		want_khz = (cur_khz <= (UINT32_MAX / 2u)) ? (cur_khz * 2u) : dom->opps[dom->opp_count - 1u].khz;
	} else {
		want_khz = (uint32_t)(((uint64_t)cur_khz * (uint64_t)util_pct) /
		    EXYNOS_CPUFREQ_TARGET_UTIL_PCT);
	}
	if (clpc_khz > want_khz) {
		want_khz = clpc_khz;
	}

	uint32_t want_idx = 0u;
	(void)exynos_cpufreq_clamp_khz(dom, want_khz, boost_khz,
	    thermal_cap_khz, bcl_cap_khz, &want_idx);

	/* Immediate cap enforcement if current index now exceeds effective ceiling. */
	uint32_t ceil = exynos_cpufreq_effective_cap(dom, thermal_cap_khz, bcl_cap_khz);
	if (dom->opps[st->cur_idx].khz > ceil) {
		st->cur_idx = want_idx;
		st->down_ticks = 0u;
		st->down_wish_idx = 0u;
		return dom->opps[st->cur_idx].khz;
	}

	if (want_idx >= st->cur_idx) {
		st->cur_idx = want_idx;
		st->down_ticks = 0u;
		st->down_wish_idx = 0u;
	} else {
		if (st->down_ticks == 0u || want_idx > st->down_wish_idx) {
			st->down_wish_idx = want_idx;
		}
		st->down_ticks++;
		if (st->down_ticks >= EXYNOS_CPUFREQ_DOWN_HYST_TICKS) {
			st->cur_idx = st->down_wish_idx;
			st->down_ticks = 0u;
			st->down_wish_idx = 0u;
		}
	}
	return dom->opps[st->cur_idx].khz;
}

/* ==========================================================================
 * 5. CPU List Parser & FDT Discovery (`samsung,exynos-acme` / `exynos-dm`)
 * ========================================================================== */

/*
 * Parse a Linux CPU range string such as `"0-3"`, `"4-5"`, `"6,7"`, `"0,2-3"`
 * into a bitmask of CPUs `< EXYNOS_CPUFREQ_MAX_CPUS`.
 */
static inline uint32_t
exynos_cpufreq_parse_cpu_list(const char *s, uint32_t *first_cpu_out, uint32_t *ncpu_out)
{
	uint32_t mask = 0u;
	if (s != NULL) {
		const char *p = s;
		while (*p != '\0') {
			while (*p == ' ' || *p == ',' || *p == '\t') {
				p++;
			}
			if (*p < '0' || *p > '9') {
				break;
			}
			uint32_t lo = 0u;
			while (*p >= '0' && *p <= '9') {
				lo = lo * 10u + (uint32_t)(*p - '0');
				p++;
			}
			uint32_t hi = lo;
			if (*p == '-') {
				p++;
				if (*p < '0' || *p > '9') {
					break;
				}
				hi = 0u;
				while (*p >= '0' && *p <= '9') {
					hi = hi * 10u + (uint32_t)(*p - '0');
					p++;
				}
			}
			if (hi < lo) {
				uint32_t tmp = lo;
				lo = hi;
				hi = tmp;
			}
			for (uint32_t c = lo; c <= hi && c < EXYNOS_CPUFREQ_MAX_CPUS; c++) {
				mask |= (1u << c);
			}
		}
	}

	uint32_t first = EXYNOS_CPUFREQ_MAX_CPUS;
	uint32_t cnt = 0u;
	for (uint32_t c = 0u; c < EXYNOS_CPUFREQ_MAX_CPUS; c++) {
		if (mask & (1u << c)) {
			if (first == EXYNOS_CPUFREQ_MAX_CPUS) {
				first = c;
			}
			cnt++;
		}
	}
	if (first_cpu_out != NULL) {
		*first_cpu_out = (cnt > 0u) ? first : 0u;
	}
	if (ncpu_out != NULL) {
		*ncpu_out = cnt;
	}
	return mask;
}

static inline void
exynos_cpufreq_copy_name(char *dst, size_t cap, const char *src)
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

/*
 * Discover Exynos / GS201 CPU DVFS domains (`samsung,exynos-acme` or
 * `samsung,exynos-dvfs-manager`) and ACPM IPC transport from live FDT.
 * Returns false on non-Exynos boards (Qualcomm / QEMU virt).
 */
static inline bool
exynos_cpufreq_discover_fdt(struct exynos_cpufreq_fdt_info *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	for (uint32_t c = 0u; c < EXYNOS_CPUFREQ_MAX_CPUS; c++) {
		out->cpu_to_dom[c] = -1;
	}
	if (!nami_fdt_available()) {
		return false;
	}

	/* 1. Primary GS101/GS201 binding: /exynos-acme (`samsung,exynos-acme`). */
	nami_fdt_node_t acme = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-acme");
	if (acme != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(acme)) {
		for (nami_fdt_node_t dn = nami_fdt_first_child(acme);
		    dn != NAMI_FDT_NODE_INVALID && out->dom_count < EXYNOS_CPUFREQ_MAX_DOMAINS;
		    dn = nami_fdt_next_sibling(dn)) {
			if (!nami_fdt_node_enabled(dn)) {
				continue;
			}
			const char *sib = nami_fdt_get_string(dn, "sibling-cpus");
			uint32_t cal_id = 0u;
			if (sib == NULL || !nami_fdt_get_u32(dn, "cal-id", &cal_id)) {
				continue;
			}
			uint32_t first_cpu = 0u, ncpu = 0u;
			uint32_t mask = exynos_cpufreq_parse_cpu_list(sib, &first_cpu, &ncpu);
			if (mask == 0u) {
				continue;
			}

			uint32_t didx = out->dom_count++;
			struct exynos_cpufreq_dom_info *dom = &out->doms[didx];
			const char *cool_name = nami_fdt_get_string(dn, "tz-cooling-name");
			exynos_cpufreq_copy_name(dom->name, sizeof(dom->name),
			    (cool_name != NULL && cool_name[0] != '\0') ? cool_name : nami_fdt_node_name(dn));

			dom->cal_id      = cal_id;
			dom->acpm_dom_id = exynos_acpm_dvfs_domain_id(cal_id);
			dom->dm_type     = didx;
			(void)nami_fdt_get_u32(dn, "dm-type", &dom->dm_type);
			(void)nami_fdt_get_u32(dn, "min-freq", &dom->min_khz);
			(void)nami_fdt_get_u32(dn, "max-freq", &dom->max_khz);
			(void)nami_fdt_get_u32(dn, "resume-freq", &dom->resume_khz);
			dom->cpu_mask  = mask;
			dom->first_cpu = first_cpu;
			dom->ncpu      = ncpu;

			/* Try standard operating-points-v2 first, else verified GS201 OPP table. */
			struct nami_fdt_opp fdt_opps[EXYNOS_CPUFREQ_MAX_OPPS];
			uint32_t nopp = nami_fdt_get_opps(dn, fdt_opps, EXYNOS_CPUFREQ_MAX_OPPS);
			if (nopp > 0u) {
				for (uint32_t i = 0u; i < nopp; i++) {
					dom->opps[i].khz = (uint32_t)(fdt_opps[i].hz / 1000ULL);
					dom->opps[i].uv  = fdt_opps[i].microvolt;
				}
				dom->opp_count = exynos_cpufreq_normalize_opps(dom->opps, nopp,
				    dom->min_khz, dom->max_khz);
			}
			if (dom->opp_count == 0u) {
				exynos_cpufreq_load_gs201_default_opps(dom);
			}
			if (dom->opp_count == 0u && dom->min_khz != 0u && dom->max_khz >= dom->min_khz) {
				dom->opps[0].khz = dom->min_khz;
				dom->opp_count = 1u;
				if (dom->max_khz > dom->min_khz) {
					dom->opps[1].khz = dom->max_khz;
					dom->opp_count = 2u;
				}
			}

			for (uint32_t c = 0u; c < EXYNOS_CPUFREQ_MAX_CPUS; c++) {
				if (mask & (1u << c)) {
					out->cpu_to_dom[c] = (int8_t)didx;
					if (c + 1u > out->ncpu) {
						out->ncpu = c + 1u;
					}
				}
			}
		}
	}

	/* 2. Fallback: `samsung,exynos-dvfs-manager` cpufreq_cl* child nodes. */
	if (out->dom_count == 0u) {
		nami_fdt_node_t dm = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID,
		    "samsung,exynos-dvfs-manager");
		if (dm != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(dm)) {
			static const char *const default_masks[3] = { "0-3", "4-5", "6-7" };
			for (nami_fdt_node_t ch = nami_fdt_first_child(dm);
			    ch != NAMI_FDT_NODE_INVALID;
			    ch = nami_fdt_next_sibling(ch)) {
				const char *cn = nami_fdt_node_name(ch);
				if (cn == NULL || strcmp(cn, "dm_domains") != 0) {
					continue;
				}
				for (nami_fdt_node_t dn = nami_fdt_first_child(ch);
				    dn != NAMI_FDT_NODE_INVALID && out->dom_count < EXYNOS_CPUFREQ_MAX_DOMAINS;
				    dn = nami_fdt_next_sibling(dn)) {
					const char *dname = nami_fdt_node_name(dn);
					if (dname == NULL || strncmp(dname, "cpufreq_cl", 10) != 0) {
						continue;
					}
					uint32_t cal_id = 0u;
					if (!nami_fdt_get_u32(dn, "cal_id", &cal_id)) {
						continue;
					}
					uint32_t didx = out->dom_count++;
					struct exynos_cpufreq_dom_info *dom = &out->doms[didx];
					exynos_cpufreq_copy_name(dom->name, sizeof(dom->name), dname);
					dom->cal_id      = cal_id;
					dom->acpm_dom_id = exynos_acpm_dvfs_domain_id(cal_id);
					dom->dm_type     = didx;
					(void)nami_fdt_get_u32(dn, "dm-index", &dom->dm_type);
					const char *cm = (didx < 3u) ? default_masks[didx] : "0";
					dom->cpu_mask = exynos_cpufreq_parse_cpu_list(cm,
					    &dom->first_cpu, &dom->ncpu);
					exynos_cpufreq_load_gs201_default_opps(dom);
					if (dom->opp_count > 0u) {
						dom->min_khz = dom->opps[0].khz;
						dom->max_khz = dom->opps[dom->opp_count - 1u].khz;
					}
					for (uint32_t c = 0u; c < EXYNOS_CPUFREQ_MAX_CPUS; c++) {
						if (dom->cpu_mask & (1u << c)) {
							out->cpu_to_dom[c] = (int8_t)didx;
							if (c + 1u > out->ncpu) {
								out->ncpu = c + 1u;
							}
						}
					}
				}
			}
		}
	}

	if (out->dom_count == 0u) {
		return false;
	}

	/* 3. Resolve ACPM DVFS channel (/cal_if preferred, else /exynos-dm) + /acpm_ipc. */
	uint32_t dvfs_ch = EXYNOS_GS201_ACPM_DVFS_CH;
	nami_fdt_node_t cal_if = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos_cal_if");
	if (cal_if != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(cal_if)) {
		(void)nami_fdt_get_u32(cal_if, "acpm-ipc-channel", &dvfs_ch);
	} else {
		nami_fdt_node_t dm = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID,
		    "samsung,exynos-dvfs-manager");
		if (dm != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(dm)) {
			(void)nami_fdt_get_u32(dm, "acpm-ipc-channel", &dvfs_ch);
		}
	}
	out->acpm_channel = dvfs_ch;

	nami_fdt_node_t acpm_ipc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,gs-acpm-ipc");
	if (acpm_ipc == NAMI_FDT_NODE_INVALID) {
		acpm_ipc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,acpm-ipc");
	}
	if (acpm_ipc == NAMI_FDT_NODE_INVALID) {
		acpm_ipc = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-acpm-ipc");
	}
	if (acpm_ipc != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(acpm_ipc)) {
		uint64_t mbox_pa = 0u, sram_pa = 0u, sram_sz = 0u;
		uint32_t init_off = EXYNOS_CF_ACPM_INIT_DEFAULT_OFF;
		uint32_t fvmap_off = EXYNOS_GS201_FVMAP_DEFAULT_OFF;
		(void)nami_fdt_get_reg(acpm_ipc, 0u, &mbox_pa, NULL);
		(void)nami_fdt_get_reg(acpm_ipc, 1u, &sram_pa, &sram_sz);
		(void)nami_fdt_get_u32(acpm_ipc, "initdata-base", &init_off);
		(void)nami_fdt_get_u32(acpm_ipc, "fvmap_addr", &fvmap_off);
		if (mbox_pa != 0u && sram_pa != 0u) {
			out->has_acpm          = true;
			out->acpm_mbox_pa      = mbox_pa;
			out->acpm_sram_pa      = sram_pa;
			out->acpm_sram_size    = (sram_sz >= init_off + 0x100u && sram_sz <= (1u << 20))
			    ? (uint32_t)sram_sz : EXYNOS_CF_ACPM_SRAM_DEFAULT_SIZE;
			out->acpm_initdata_off = init_off;
			out->acpm_fvmap_off    = fvmap_off;
		}
	}

	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* !_EXYNOS_CPUFREQ_HW_H_ */
