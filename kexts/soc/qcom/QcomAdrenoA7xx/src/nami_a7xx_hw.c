/*
 * nami_a7xx_hw.c — Dual-compilable Adreno 7xx hardware programming helpers
 * (SYS-77 Stage 3A).
 *
 * Pure C with zero XNU private dependencies; compiled into QcomAdrenoA7xx.kext
 * and directly linked into host unit tests.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nami_a7xx_hw.h"

static uint32_t
odd_parity_bit(uint32_t v)
{
	v ^= v >> 16;
	v ^= v >> 8;
	v ^= v >> 4;
	v ^= v >> 2;
	v ^= v >> 1;
	return (~v) & 1u;
}

static inline void
a7_gpu_wr64(const struct nami_a7xx_io_ops *io, void *ctx, uint32_t reg_dw, uint64_t val)
{
	io->gpu_wr32(ctx, reg_dw, (uint32_t)(val & 0xffffffffull));
	io->gpu_wr32(ctx, reg_dw + 1u, (uint32_t)(val >> 32));
}

bool
nami_a7xx_chip_id_supported(uint32_t chip_id)
{
	/*
	 * Linux a6xx_catalog.c:
	 *   - 0x07000200 (Adreno 702) is ADRENO_6XX_GEN1, NOT A7xx!
	 *   - 0x0703xxxx (Adreno 730) is ADRENO_7XX_GEN1.
	 *   - 0x4305xxxx (Adreno 740 = 0x43050a01, Adreno 750 = 0x43051401) are GEN2/GEN3.
	 */
	if (chip_id == 0u || chip_id == 0x07000200u) {
		return false;
	}
	uint32_t major = (chip_id >> 24) & 0xffu;
	if (major == 0x07u) {
		uint32_t minor = (chip_id >> 16) & 0xffu;
		return minor >= 0x03u;
	}
	if ((chip_id & 0xffff0000u) == 0x43050000u) {
		return true;
	}
	return false;
}

uint32_t
nami_a7xx_derive_gmu_chipid(const struct nami_a7xx_profile *prof)
{
	if (prof == NULL) {
		return 0u;
	}
	if (prof->gmu_chipid != 0u) {
		return prof->gmu_chipid;
	}
	/* Linux a6xx_gmu.c:906-914: upper 16b unchanged, minor -> [15:12], patchid -> [11:8]. */
	uint32_t cid = prof->chip_id;
	uint32_t gmu_cid = cid & 0xffff0000u;
	gmu_cid |= (cid << 4) & 0xf000u;
	gmu_cid |= (cid << 8) & 0x0f00u;
	return gmu_cid;
}

bool
nami_a7xx_calc_ubwc_regs(const struct nami_a7xx_profile *prof,
    struct nami_a7xx_ubwc_regs *out)
{
	if (prof == NULL || out == NULL || prof->highest_bank_bit < 13u) {
		return false;
	}
	/* Linux drivers/gpu/drm/msm/adreno/a6xx_gpu.c:a6xx_set_ubwc_config() */
	uint32_t hbb = prof->highest_bank_bit - 13u;
	uint32_t hbb_hi = (hbb >> 2) & 1u;
	uint32_t hbb_lo = hbb & 3u;
	uint32_t enc_major = (prof->ubwc_enc_version >= 40u) ? (prof->ubwc_enc_version / 10u) : prof->ubwc_enc_version;
	uint32_t rgb565_pred = (enc_major >= 4u) ? 1u : 0u;
	uint32_t lvl2_swz_dis = ((prof->ubwc_swizzle & (1u << 1)) == 0u) ? 1u : 0u;
	uint32_t amsbc = (enc_major >= 3u) ? 1u : 0u;
	uint32_t ubwc_mode = prof->ubwc_swizzle & 1u; /* UBWC 3.0/4.0/4.3 (swizzle=6) => mode 0 */
	uint32_t min_acc_len_64b = 0u;
	uint32_t uavflagprd_inv = 2u; /* A650+ and A7xx */

	out->rb_nc_mode_cntl =
	    (lvl2_swz_dis << 12) | (rgb565_pred << 11) | (hbb_hi << 10) |
	    (amsbc << 4) | (min_acc_len_64b << 3) | (hbb_lo << 1) | ubwc_mode;

	out->tpl1_nc_mode_cntl =
	    (lvl2_swz_dis << 6) | (hbb_hi << 4) |
	    (min_acc_len_64b << 3) | (hbb_lo << 1) | ubwc_mode;

	out->sp_nc_mode_cntl =
	    (lvl2_swz_dis << 12) | (hbb_hi << 10) | (uavflagprd_inv << 4) |
	    (min_acc_len_64b << 3) | (hbb_lo << 1) | ubwc_mode;

	out->gras_nc_mode_cntl = (hbb_lo & 0xfu) << 5;
	out->uche_mode_cntl = (min_acc_len_64b << 23) | (hbb_lo << 21);
	out->rbbm_nc_mode_cntl = prof->macrotile_mode;
	return true;
}

uint32_t
nami_a7xx_encode_ahb_fence_range(uint32_t upper, uint32_t lower)
{
	return (1u << 31) | ((upper & 0x1fffu) << 18) | (lower & 0x3ffffu);
}

uint32_t
nami_a7xx_encode_gmu_log_desc(uint32_t log_iova, uint32_t log_size_bytes)
{
	if (log_size_bytes < 4096u) {
		return 0u;
	}
	uint32_t pages_m1 = ((log_size_bytes / 4096u) - 1u) & 0xffu;
	return (log_iova & 0xfffff000u) | pages_m1;
}

uint32_t
nami_a7xx_pm4_type4(uint32_t reg_dw, uint32_t count)
{
	uint32_t c = count & 0x7fu;
	uint32_t r = reg_dw & 0x3ffffu;
	return (4u << 28) |
	    (odd_parity_bit(r) << 27) |
	    (r << 8) |
	    (odd_parity_bit(c) << 7) |
	    c;
}

uint32_t
nami_a7xx_pm4_type7(uint32_t opcode, uint32_t count)
{
	uint32_t op = opcode & 0x7fu;
	uint32_t c = count & 0x7fffu;
	return (7u << 28) |
	    (odd_parity_bit(op) << 23) |
	    (op << 16) |
	    (odd_parity_bit(c) << 15) |
	    c;
}

uint32_t
nami_a7xx_emit_cp_init(uint32_t *dst, uint32_t max_dwords, uint64_t pwrup_reglist_iova)
{
	if (dst == NULL || max_dwords < 10u) {
		return 0u;
	}
	uint32_t n = 0u;

	/* Disable concurrent binning before CP_ME_INIT (Linux a7xx_cp_init). */
	dst[n++] = nami_a7xx_pm4_type7(A7_PM4_CP_THREAD_CONTROL, 1u);
	dst[n++] = A7_CP_THREAD_CONCURRENT_BIN_DISABLE;

	/* 7-dword A7xx CP_ME_INIT carrying pwrup_reglist_iova. */
	uint32_t mask = (1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8);
	dst[n++] = nami_a7xx_pm4_type7(A7_PM4_CP_ME_INIT, 7u);
	dst[n++] = mask;
	dst[n++] = 0x00000003u; /* enable multiple HW contexts */
	dst[n++] = 0x20000000u; /* enable error detection */
	dst[n++] = 0x00000002u; /* operation mode mask */
	dst[n++] = (uint32_t)(pwrup_reglist_iova & 0xffffffffull);
	dst[n++] = (uint32_t)(pwrup_reglist_iova >> 32);
	dst[n++] = (1u << 31);  /* BIT(31): read registers from pwrup_reglist */
	return n;
}

uint32_t
nami_a7xx_emit_br_submit(uint32_t *dst, uint32_t max_dwords,
    uint64_t ib_iova, uint32_t ib_dwords,
    uint64_t fence_iova, uint32_t fence_seq)
{
	uint32_t need = 2u + (ib_dwords > 0u ? 4u : 0u) + 1u + 4u;
	if (dst == NULL || max_dwords < need) {
		return 0u;
	}
	uint32_t n = 0u;

	/* BR-only bring-up mode: sync and select BR pipe. */
	dst[n++] = nami_a7xx_pm4_type7(A7_PM4_CP_THREAD_CONTROL, 1u);
	dst[n++] = A7_CP_THREAD_SYNC_THREADS | A7_CP_THREAD_BR;

	if (ib_dwords > 0u) {
		dst[n++] = nami_a7xx_pm4_type7(A7_PM4_CP_INDIRECT_BUFFER, 3u);
		dst[n++] = (uint32_t)(ib_iova & 0xffffffffull);
		dst[n++] = (uint32_t)(ib_iova >> 32);
		dst[n++] = ib_dwords;
	}

	dst[n++] = nami_a7xx_pm4_type7(A7_PM4_CP_WAIT_FOR_IDLE, 0u);

	dst[n++] = nami_a7xx_pm4_type7(A7_PM4_CP_MEM_WRITE, 3u);
	dst[n++] = (uint32_t)(fence_iova & 0xffffffffull);
	dst[n++] = (uint32_t)(fence_iova >> 32);
	dst[n++] = fence_seq;

	return n;
}

/* ---- HFI v2 packet builders (SYS-77 Stage 3B) ---- */

uint32_t
nami_a7xx_hfi_header(uint32_t msg_id, uint32_t dwords, uint32_t seqnum)
{
	return ((seqnum & 0xfffu) << 20) |
	    (A7_HFI_MSG_CMD << 16) |
	    ((dwords & 0xffu) << 8) |
	    (msg_id & 0xffu);
}

uint32_t
nami_a7xx_bcm_tcs_cmd(bool commit, bool valid, uint32_t vote_x, uint32_t vote_y)
{
	uint32_t cmd = 0u;
	if (commit) {
		cmd |= A7_BCM_TCS_COMMIT_BIT;
	}
	if (valid) {
		cmd |= A7_BCM_TCS_VALID_BIT;
	}
	cmd |= (vote_x & A7_BCM_TCS_VOTE_MASK) << 14;
	cmd |= (vote_y & A7_BCM_TCS_VOTE_MASK);
	return cmd;
}

bool
nami_a7xx_hfi_build_gmu_init(const struct nami_a7xx_profile *prof,
    uint32_t dbg_iova, uint32_t dbg_size, uint32_t boot_state, uint32_t seqnum,
    struct nami_a7xx_hfi_gmu_init_cmd *out_msg, uint32_t *out_gmu_chipid)
{
	if (!nami_a7xx_profile_valid(prof) || out_msg == NULL) {
		return false;
	}
	if (boot_state != A7_HFI_BOOT_COLD && boot_state != A7_HFI_BOOT_WARM) {
		return false;
	}
	memset(out_msg, 0, sizeof(*out_msg));
	out_msg->header = nami_a7xx_hfi_header(A7_HFI_H2F_MSG_INIT,
	    (uint32_t)(sizeof(*out_msg) / sizeof(uint32_t)), seqnum);
	out_msg->seg_id = 0u;
	out_msg->dbg_buffer_addr = dbg_iova;
	out_msg->dbg_buffer_size = dbg_size;
	out_msg->boot_state = boot_state;
	if (out_gmu_chipid != NULL) {
		*out_gmu_chipid = nami_a7xx_derive_gmu_chipid(prof);
	}
	return true;
}

static uint32_t
a7_calc_bcm_vote(uint32_t bw_kbps, uint32_t buswidth, const struct nami_a7xx_bcm_aux *aux)
{
	if (bw_kbps == 0u || buswidth == 0u || aux == NULL || aux->unit == 0u) {
		return 0u;
	}
	uint64_t peak = ((uint64_t)bw_kbps * (uint64_t)aux->width) / (uint64_t)buswidth;
	peak = (peak * 1000ull) / (uint64_t)aux->unit;
	if (peak < 1ull) {
		return 1u;
	}
	if (peak > (uint64_t)A7_BCM_TCS_VOTE_MASK) {
		return A7_BCM_TCS_VOTE_MASK;
	}
	return (uint32_t)peak;
}

/* Linux v6.14 drivers/gpu/drm/msm/adreno/a6xx_hfi.c:a730_build_bw_table() */
static const uint32_t k_a730_bw_table[12][3] = {
	{ 0x40000000u, 0x40000000u, 0x40000000u },
	{ 0x600002e8u, 0x600003d0u, 0x60000008u },
	{ 0x6000068du, 0x6000089au, 0x60000008u },
	{ 0x600007f2u, 0x60000a6eu, 0x60000008u },
	{ 0x600009e5u, 0x60000cfdu, 0x60000008u },
	{ 0x60000b29u, 0x60000ea6u, 0x60000008u },
	{ 0x60001698u, 0x60001da8u, 0x60000008u },
	{ 0x600018d2u, 0x60002093u, 0x60000008u },
	{ 0x60001e66u, 0x600027e6u, 0x60000008u },
	{ 0x600027c2u, 0x6000342fu, 0x60000008u },
	{ 0x60002e71u, 0x60003cf5u, 0x60000008u },
	{ 0x600030aeu, 0x60003fe5u, 0x60000008u },
};

bool
nami_a7xx_hfi_build_bw_table(const struct nami_a7xx_profile *prof,
    const struct nami_a7xx_bcm_addrs *addrs,
    const uint32_t *bw_kbps, uint32_t bw_count,
    const struct nami_a7xx_bcm_aux *sh_aux,
    const struct nami_a7xx_bcm_aux *mc_aux,
    uint32_t seqnum, struct nami_a7xx_hfi_bw_table_msg *out_msg)
{
	if (!nami_a7xx_profile_valid(prof) || addrs == NULL || out_msg == NULL) {
		return false;
	}
	if (bw_count > A7_HFI_BW_MAX_LEVELS) {
		return false;
	}
	memset(out_msg, 0, sizeof(*out_msg));
	out_msg->header = nami_a7xx_hfi_header(A7_HFI_H2F_MSG_BW_TABLE,
	    (uint32_t)(sizeof(*out_msg) / sizeof(uint32_t)), seqnum);

	out_msg->ddr_cmds_num = 3u;
	out_msg->ddr_cmds_addrs[0] = addrs->sh0;
	out_msg->ddr_cmds_addrs[1] = addrs->mc0;
	out_msg->ddr_cmds_addrs[2] = addrs->acv;

	out_msg->cnoc_cmds_num = 1u;
	out_msg->cnoc_wait_bitmask = 0x1u;
	out_msg->cnoc_cmds_addrs[0] = addrs->cn0;
	out_msg->cnoc_cmds_data[0][0] = nami_a7xx_bcm_tcs_cmd(true, false, 0u, 0u);
	out_msg->cnoc_cmds_data[1][0] = nami_a7xx_bcm_tcs_cmd(true, true, 0u, 1u);

	if (bw_kbps != NULL && bw_count > 0u && sh_aux != NULL && mc_aux != NULL &&
	    sh_aux->unit > 0u && mc_aux->unit > 0u) {
		bool has_ext = nami_a7xx_profile_has_ext(prof);
		uint32_t sh_bw = (has_ext && prof->bcm_sh_buswidth > 0u) ? prof->bcm_sh_buswidth : 16u;
		uint32_t mc_bw = (has_ext && prof->bcm_mc_buswidth > 0u) ? prof->bcm_mc_buswidth : 4u;
		uint32_t acv_bit = (has_ext && prof->acv_perfmode_bit != 0u) ? prof->acv_perfmode_bit :
		    ((prof->gen7_family == NAMI_A7XX_GEN3) ? (1u << 2) : (1u << 3));
		uint32_t acv_thr = has_ext ? prof->acv_perfmode_bw_kbps : 0u;

		/* Linux a6xx_gmu.c:1388-1391: commit on VCD boundary & final BCM. */
		bool sh_commit = (sh_aux->vcd != mc_aux->vcd);
		bool mc_commit = true; /* MC0 and ACV sit in distinct VCDs */
		bool acv_commit = true;

		out_msg->bw_level_num = bw_count;
		for (uint32_t i = 0u; i < bw_count; ++i) {
			uint32_t bw = bw_kbps[i];
			if (bw == 0u) {
				out_msg->ddr_cmds_data[i][0] = nami_a7xx_bcm_tcs_cmd(sh_commit, false, 0u, 0u);
				out_msg->ddr_cmds_data[i][1] = nami_a7xx_bcm_tcs_cmd(mc_commit, false, 0u, 0u);
				out_msg->ddr_cmds_data[i][2] = nami_a7xx_bcm_tcs_cmd(acv_commit, false, 0u, 0u);
			} else {
				uint32_t v_sh = a7_calc_bcm_vote(bw, sh_bw, sh_aux);
				uint32_t v_mc = a7_calc_bcm_vote(bw, mc_bw, mc_aux);
				uint32_t perfmode = (acv_thr != 0u && bw >= acv_thr) ? acv_bit : 0u;
				/* A7xx GMU votes on both x and y for SH0 and MC0. */
				out_msg->ddr_cmds_data[i][0] = nami_a7xx_bcm_tcs_cmd(sh_commit, true, v_sh, v_sh);
				out_msg->ddr_cmds_data[i][1] = nami_a7xx_bcm_tcs_cmd(mc_commit, true, v_mc, v_mc);
				out_msg->ddr_cmds_data[i][2] = nami_a7xx_bcm_tcs_cmd(acv_commit, true, 0u, perfmode);
			}
		}
		out_msg->ddr_wait_bitmask = 0u;
		for (uint32_t j = 0u; j < out_msg->ddr_cmds_num; ++j) {
			if ((out_msg->ddr_cmds_data[0][j] & A7_BCM_TCS_COMMIT_BIT) != 0u) {
				out_msg->ddr_wait_bitmask |= (1u << j);
			}
		}
	} else if (prof->gen7_family == NAMI_A7XX_GEN1) {
		out_msg->bw_level_num = 12u;
		out_msg->ddr_wait_bitmask = 0x7u;
		for (uint32_t i = 0u; i < 12u; ++i) {
			out_msg->ddr_cmds_data[i][0] = k_a730_bw_table[i][0];
			out_msg->ddr_cmds_data[i][1] = k_a730_bw_table[i][1];
			out_msg->ddr_cmds_data[i][2] = k_a730_bw_table[i][2];
		}
	} else {
		/* GEN2/GEN3 static fallback when cmd-db aux / OPP BW levels are absent (Linux a740_build_bw_table). */
		out_msg->bw_level_num = 1u;
		out_msg->ddr_wait_bitmask = 0x7u;
		out_msg->ddr_cmds_data[0][0] = nami_a7xx_bcm_tcs_cmd(true, false, 0u, 0u);
		out_msg->ddr_cmds_data[0][1] = nami_a7xx_bcm_tcs_cmd(true, false, 0u, 0u);
		out_msg->ddr_cmds_data[0][2] = nami_a7xx_bcm_tcs_cmd(true, false, 0u, 0u);
	}
	return true;
}

bool
nami_a7xx_hfi_build_gx_bw_perf_vote(uint32_t freq_idx, uint32_t bw_idx,
    uint32_t ab_vote, uint32_t seqnum,
    struct nami_a7xx_hfi_gx_bw_perf_vote_cmd *out_msg)
{
	if (out_msg == NULL) {
		return false;
	}
	memset(out_msg, 0, sizeof(*out_msg));
	out_msg->header = nami_a7xx_hfi_header(A7_HFI_H2F_MSG_GX_BW_PERF_VOTE,
	    (uint32_t)(sizeof(*out_msg) / sizeof(uint32_t)), seqnum);
	out_msg->ack_type = A7_HFI_MSG_ACK;
	out_msg->freq = freq_idx;
	out_msg->bw = (bw_idx & 0xffu);
	if (ab_vote > 0u) {
		uint32_t clamped = (ab_vote > 0xfffeu) ? 0xfffeu : ab_vote;
		out_msg->bw |= (1u << 8) | (clamped << 16);
	}
	return true;
}

/* ---- Dynamic pwrup_reglist memory-image builder ---- */

static bool
a7_reglist_contains(const uint32_t *pairs_u32, uint32_t pair_count, uint32_t reg_dw)
{
	for (uint32_t i = 0u; i < pair_count; ++i) {
		if (pairs_u32[i * 2u] == reg_dw) {
			return true;
		}
	}
	return false;
}

uint32_t
nami_a7xx_build_pwrup_image(const struct nami_a7xx_profile *prof,
    const struct nami_a7xx_io_ops *io, void *io_ctx,
    uint32_t flags, void *out_buf, size_t out_bytes)
{
	if (!nami_a7xx_profile_valid(prof) || out_buf == NULL ||
	    out_bytes < sizeof(struct nami_a7xx_pwrup_hdr)) {
		return 0u;
	}
	size_t max_pairs = (out_bytes - sizeof(struct nami_a7xx_pwrup_hdr)) / (2u * sizeof(uint32_t));
	if (max_pairs == 0u) {
		return 0u;
	}

	struct nami_a7xx_ubwc_regs ubwc;
	bool ubwc_ok = nami_a7xx_calc_ubwc_regs(prof, &ubwc);
	if ((flags & A7_PWRUP_F_INCLUDE_UBWC_NC) != 0u && !ubwc_ok) {
		return 0u;
	}

	uint8_t *raw = (uint8_t *)out_buf;
	memset(raw, 0, sizeof(struct nami_a7xx_pwrup_hdr));
	uint32_t *pairs = (uint32_t *)(raw + sizeof(struct nami_a7xx_pwrup_hdr));
	uint32_t ifpc_n = 0u;
	uint32_t preempt_n = 0u;
	uint32_t total = 0u;

	/* 1. Static IFPC-only list: optional CP_PROTECT table + profile ifpc_reglist_regs. */
	if ((flags & A7_PWRUP_F_INCLUDE_PROTECT) != 0u &&
	    prof->protect_regs != NULL && prof->protect_count > 0u && prof->protect_slots > 0u) {
		if (total >= max_pairs || ifpc_n >= 255u) {
			return 0u;
		}
		pairs[total * 2u] = A7_REG_CP_PROTECT_CNTL;
		pairs[total * 2u + 1u] = (io != NULL && io->gpu_rd32 != NULL) ?
		    io->gpu_rd32(io_ctx, A7_REG_CP_PROTECT_CNTL) : A7_CP_PROTECT_CNTL_ENABLE;
		total++;
		ifpc_n++;

		uint32_t last = prof->protect_count - 1u;
		for (uint32_t i = 0u; i < last; ++i) {
			if (prof->protect_regs[i] == 0u) {
				continue;
			}
			if (total >= max_pairs || ifpc_n >= 255u) {
				return 0u;
			}
			uint32_t reg = A7_REG_CP_PROTECT(i);
			pairs[total * 2u] = reg;
			pairs[total * 2u + 1u] = (io != NULL && io->gpu_rd32 != NULL) ?
			    io->gpu_rd32(io_ctx, reg) : prof->protect_regs[i];
			total++;
			ifpc_n++;
		}
		if (total >= max_pairs || ifpc_n >= 255u) {
			return 0u;
		}
		uint32_t last_reg = A7_REG_CP_PROTECT(prof->protect_slots - 1u);
		pairs[total * 2u] = last_reg;
		pairs[total * 2u + 1u] = (io != NULL && io->gpu_rd32 != NULL) ?
		    io->gpu_rd32(io_ctx, last_reg) : prof->protect_regs[last];
		total++;
		ifpc_n++;
	}

	for (uint32_t i = 0u; i < prof->ifpc_reglist_count; ++i) {
		if (prof->ifpc_reglist_regs == NULL || total >= max_pairs || ifpc_n >= 255u) {
			return 0u;
		}
		uint32_t reg = prof->ifpc_reglist_regs[i];
		pairs[total * 2u] = reg;
		pairs[total * 2u + 1u] = (io != NULL && io->gpu_rd32 != NULL) ?
		    io->gpu_rd32(io_ctx, reg) : 0u;
		total++;
		ifpc_n++;
	}

	/* 2. Static IFPC + preemption list: profile pwrup_reglist_regs. */
	uint32_t *preempt_base = &pairs[total * 2u];
	for (uint32_t i = 0u; i < prof->pwrup_reglist_count; ++i) {
		if (prof->pwrup_reglist_regs == NULL || total >= max_pairs || preempt_n >= 255u) {
			return 0u;
		}
		uint32_t reg = prof->pwrup_reglist_regs[i];
		uint32_t val = 0u;
		if (io != NULL && io->gpu_rd32 != NULL) {
			val = io->gpu_rd32(io_ctx, reg);
		} else if (ubwc_ok) {
			if (reg == A7_REG_RB_NC_MODE_CNTL)        { val = ubwc.rb_nc_mode_cntl; }
			else if (reg == A7_REG_GRAS_NC_MODE_CNTL) { val = ubwc.gras_nc_mode_cntl; }
			else if (reg == A7_REG_UCHE_MODE_CNTL)    { val = ubwc.uche_mode_cntl; }
			else if (reg == A7_REG_UCHE_GBIF_GX_CONFIG) { val = prof->uche_gbif_gx_config; }
			else if (reg == A7_REG_TPL1_DBG_ECO_CNTL1 && nami_a7xx_profile_has_ext(prof)) {
				val = prof->tpl1_dbg_eco_cntl1;
			}
		}
		pairs[total * 2u] = reg;
		pairs[total * 2u + 1u] = val;
		total++;
		preempt_n++;
	}

	/* 3. Optional deduplicated non-cached UBWC registers (TPL1, SP, RBBM, etc.). */
	if ((flags & A7_PWRUP_F_INCLUDE_UBWC_NC) != 0u && ubwc_ok) {
		const struct nami_a7xx_reg_val nc_regs[6] = {
			{ A7_REG_RB_NC_MODE_CNTL,   ubwc.rb_nc_mode_cntl },
			{ A7_REG_TPL1_NC_MODE_CNTL, ubwc.tpl1_nc_mode_cntl },
			{ A7_REG_SP_NC_MODE_CNTL,   ubwc.sp_nc_mode_cntl },
			{ A7_REG_GRAS_NC_MODE_CNTL, ubwc.gras_nc_mode_cntl },
			{ A7_REG_UCHE_MODE_CNTL,    ubwc.uche_mode_cntl },
			{ A7_REG_RBBM_NC_MODE_CNTL, ubwc.rbbm_nc_mode_cntl },
		};
		for (uint32_t i = 0u; i < 6u; ++i) {
			if (a7_reglist_contains(preempt_base, preempt_n, nc_regs[i].reg)) {
				continue;
			}
			if (total >= max_pairs || preempt_n >= 255u) {
				return 0u;
			}
			pairs[total * 2u] = nc_regs[i].reg;
			pairs[total * 2u + 1u] = (io != NULL && io->gpu_rd32 != NULL) ?
			    io->gpu_rd32(io_ctx, nc_regs[i].reg) : nc_regs[i].val;
			total++;
			preempt_n++;
		}
	}

	if (total == 0u) {
		return 0u;
	}
	struct nami_a7xx_pwrup_hdr hdr;
	hdr.gpu_req = 0u;
	hdr.cpu_req = 0u;
	hdr.turn = 0u;
	hdr.ifpc_list_len = (uint8_t)ifpc_n;
	hdr.preemption_list_len = (uint8_t)preempt_n;
	hdr.dynamic_list_len = 0u;
	memcpy(raw, &hdr, sizeof(hdr));
	return total;
}

/* ---- Circular BR-only PM4 ringbuilder (SYS-77 Stage 3B) ---- */

bool
nami_a7xx_ring_init(struct nami_a7xx_ring *r, uint32_t *buf, uint32_t size_dwords)
{
	if (r == NULL || buf == NULL || size_dwords < 64u ||
	    (size_dwords & (size_dwords - 1u)) != 0u) {
		return false;
	}
	r->buf = buf;
	r->size_dwords = size_dwords;
	r->mask = size_dwords - 1u;
	r->wptr = 0u;
	return true;
}

uint32_t
nami_a7xx_ring_free_dwords(const struct nami_a7xx_ring *r, uint32_t rptr)
{
	if (r == NULL || r->size_dwords == 0u) {
		return 0u;
	}
	uint32_t used = (r->wptr - (rptr & r->mask)) & r->mask;
	/* Reserve 1 dword sentinel so wptr == rptr unambiguously means empty. */
	return (r->size_dwords - 1u) - used;
}

static inline void
a7_ring_push(struct nami_a7xx_ring *r, uint32_t word)
{
	r->buf[r->wptr & r->mask] = word;
	r->wptr = (r->wptr + 1u) & r->mask;
}

uint32_t
nami_a7xx_ring_emit_cp_init(struct nami_a7xx_ring *r, uint32_t rptr,
    uint64_t pwrup_reglist_iova)
{
	if (r == NULL || r->buf == NULL || nami_a7xx_ring_free_dwords(r, rptr) < 10u) {
		return 0u;
	}
	uint32_t tmp[10];
	uint32_t n = nami_a7xx_emit_cp_init(tmp, 10u, pwrup_reglist_iova);
	for (uint32_t i = 0u; i < n; ++i) {
		a7_ring_push(r, tmp[i]);
	}
	return n;
}

uint32_t
nami_a7xx_ring_emit_br_submit(struct nami_a7xx_ring *r, uint32_t rptr,
    const uint64_t *ib_iovas, const uint32_t *ib_dwords, uint32_t ib_count,
    uint64_t fence_iova, uint32_t fence_seq, bool emit_cache_flush_ts)
{
	if (r == NULL || r->buf == NULL || ib_count > A7_RING_MAX_IBS) {
		return 0u;
	}
	if (ib_count > 0u && (ib_iovas == NULL || ib_dwords == NULL)) {
		return 0u;
	}
	uint32_t active_ibs = 0u;
	for (uint32_t i = 0u; i < ib_count; ++i) {
		if (ib_dwords[i] > 0u) {
			active_ibs++;
		}
	}
	/* 2 (CP_THREAD_CONTROL) + 4*active_ibs (IBs) + 1 (WFI) + (5 EV7 or 4 MEM_WRITE) */
	uint32_t need = 2u + (active_ibs * 4u) + 1u + (emit_cache_flush_ts ? 5u : 4u);
	if (nami_a7xx_ring_free_dwords(r, rptr) < need) {
		return 0u;
	}

	a7_ring_push(r, nami_a7xx_pm4_type7(A7_PM4_CP_THREAD_CONTROL, 1u));
	a7_ring_push(r, A7_CP_THREAD_SYNC_THREADS | A7_CP_THREAD_BR);

	for (uint32_t i = 0u; i < ib_count; ++i) {
		if (ib_dwords[i] == 0u) {
			continue;
		}
		a7_ring_push(r, nami_a7xx_pm4_type7(A7_PM4_CP_INDIRECT_BUFFER, 3u));
		a7_ring_push(r, (uint32_t)(ib_iovas[i] & 0xffffffffull));
		a7_ring_push(r, (uint32_t)(ib_iovas[i] >> 32));
		a7_ring_push(r, ib_dwords[i]);
	}

	a7_ring_push(r, nami_a7xx_pm4_type7(A7_PM4_CP_WAIT_FOR_IDLE, 0u));

	if (emit_cache_flush_ts) {
		/* A7xx 4-dword CP_EVENT_WRITE7 carrying CACHE_FLUSH_TS + fence write. */
		uint32_t ev7_info = A7_EVENT_CACHE_FLUSH_TS |
		    A7_EV7_WRITE_SRC_EV | A7_EV7_WRITE_DST_MEM | A7_EV7_WRITE_ENABLED;
		a7_ring_push(r, nami_a7xx_pm4_type7(A7_PM4_CP_EVENT_WRITE7, 4u));
		a7_ring_push(r, ev7_info);
		a7_ring_push(r, (uint32_t)(fence_iova & 0xffffffffull));
		a7_ring_push(r, (uint32_t)(fence_iova >> 32));
		a7_ring_push(r, fence_seq);
	} else {
		a7_ring_push(r, nami_a7xx_pm4_type7(A7_PM4_CP_MEM_WRITE, 3u));
		a7_ring_push(r, (uint32_t)(fence_iova & 0xffffffffull));
		a7_ring_push(r, (uint32_t)(fence_iova >> 32));
		a7_ring_push(r, fence_seq);
	}
	return need;
}

uint32_t
nami_a7xx_build_pwrup_reglist(const struct nami_a7xx_profile *prof,
    const struct nami_a7xx_io_ops *io, void *io_ctx,
    struct nami_a7xx_cpu_gpu_lock *out)
{
	if (prof == NULL || io == NULL || io->gpu_rd32 == NULL || out == NULL) {
		return 0u;
	}
	uint32_t total = prof->ifpc_reglist_count + prof->pwrup_reglist_count;
	if (total == 0u || total > A7_PWRUP_MAX_PAIRS) {
		return 0u;
	}
	memset(out, 0, sizeof(*out));
	out->gpu_req = 0u;
	out->cpu_req = 0u;
	out->turn = 0u;
	out->ifpc_list_len = (uint8_t)prof->ifpc_reglist_count;
	out->preemption_list_len = (uint8_t)prof->pwrup_reglist_count;
	out->dynamic_list_len = 0u;

	uint32_t *dest = (uint32_t *)&out->regs[0];
	for (uint32_t i = 0u; i < prof->ifpc_reglist_count; ++i) {
		uint32_t reg = prof->ifpc_reglist_regs[i];
		*dest++ = reg;
		*dest++ = io->gpu_rd32(io_ctx, reg);
	}
	for (uint32_t i = 0u; i < prof->pwrup_reglist_count; ++i) {
		uint32_t reg = prof->pwrup_reglist_regs[i];
		*dest++ = reg;
		*dest++ = io->gpu_rd32(io_ctx, reg);
	}
	return total;
}

int
nami_a7xx_hw_program_init(const struct nami_a7xx_profile *prof,
    const struct nami_a7xx_io_ops *io, void *io_ctx,
    uint64_t sqe_iova, uint64_t rb_iova,
    uint64_t rptr_iova, uint64_t bv_rptr_iova,
    uint32_t gmu_log_size_bytes)
{
	if (!nami_a7xx_profile_valid(prof) || io == NULL ||
	    io->gpu_wr32 == NULL || io->gpu_rd32 == NULL) {
		return -1;
	}
	struct nami_a7xx_ubwc_regs ubwc;
	if (!nami_a7xx_calc_ubwc_regs(prof, &ubwc)) {
		return -1;
	}

	/* 1. GMU v3 AO CGC, TCM retention, FAL10 veto, chipid, log desc, and AHB fence. */
	if (io->gmu_wr32 != NULL) {
		io->gmu_wr32(io_ctx, A7_REG_GMU_CX_FALNEXT_INTF, 1u);
		io->gmu_wr32(io_ctx, A7_REG_GMU_CX_FAL_INTF, 1u);
		io->gmu_wr32(io_ctx, A7_REG_GMU_AO_CGC_MODE_CNTL, prof->gmu_cgc_mode);
		io->gmu_wr32(io_ctx, A7_REG_GMU_AO_CGC_DELAY_CNTL, prof->gmu_cgc_delay);
		io->gmu_wr32(io_ctx, A7_REG_GMU_AO_CGC_HYST_CNTL, prof->gmu_cgc_hyst);
		io->gmu_wr32(io_ctx, A7_REG_GMU_AHB_FENCE_RANGE_0,
		    nami_a7xx_encode_ahb_fence_range(prof->ahb_fence_upper, prof->ahb_fence_lower));
		io->gmu_wr32(io_ctx, A7_REG_GMU_CM3_CFG, 0x4052u);
		io->gmu_wr32(io_ctx, A7_REG_GMU_GENERAL_10, nami_a7xx_derive_gmu_chipid(prof));
		io->gmu_wr32(io_ctx, A7_REG_GMU_GENERAL_9, 0u);
		if (gmu_log_size_bytes >= 4096u) {
			io->gmu_wr32(io_ctx, A7_REG_GMU_GENERAL_8,
			    nami_a7xx_encode_gmu_log_desc(prof->gmu_log_va, gmu_log_size_bytes));
		}
		io->gmu_wr32(io_ctx, A7_REG_GMU_CX_PWR_CTR_SEL_1, 0x4u);
		io->gmu_wr32(io_ctx, A7_REG_GMU_AO_GPU_CX_BUSY_MASK, 0xff000000u);
		io->gmu_wr32(io_ctx, A7_REG_GMU_CX_PWR_CTR_ENABLE, 1u);
	}
	if (io->cx_wr32 != NULL) {
		/* A7xx uses CX_MISC_TCM_RET_CNTL (0x39) instead of GMU_GENERAL_7. */
		io->cx_wr32(io_ctx, A7_REG_CX_MISC_TCM_RET_CNTL, 1u);
	}

	/* 2. Disable TSB trusted range. */
	a7_gpu_wr64(io, io_ctx, A7_REG_RBBM_SECVID_TSB_TRUSTED_BASE, 0ull);
	io->gpu_wr32(io_ctx, A7_REG_RBBM_SECVID_TSB_TRUSTED_SIZE, 0u);

	/* 3. Hardware clock gating (explicit hwcg table on A730/A740, or global CGC on A750). */
	if (prof->hwcg_regs != NULL && prof->hwcg_count > 0u) {
		for (uint32_t i = 0u; i < prof->hwcg_count; ++i) {
			io->gpu_wr32(io_ctx, prof->hwcg_regs[i].reg, prof->hwcg_regs[i].val);
		}
		io->gpu_wr32(io_ctx, A7_REG_RBBM_CLOCK_CNTL, prof->rbbm_clock_cntl_on);
	} else {
		io->gpu_wr32(io_ctx, A7_REG_RBBM_CLOCK_CNTL_GLOBAL, 1u);
		io->gpu_wr32(io_ctx, A7_REG_RBBM_CGC_GLOBAL_LOAD_CMD, 1u);
		io->gpu_wr32(io_ctx, A7_REG_RBBM_CGC_P2S_TRIG_CMD, 1u);
		io->gpu_wr32(io_ctx, A7_REG_RBBM_CLOCK_CNTL_GLOBAL, 0u);
	}

	/* 4. GBIF QSB & QoS + UCHE trap/cache ways/CMDQ (Linux a6xx_gpu.c:1236-1391). */
	io->gpu_wr32(io_ctx, A7_REG_GBIF_QSB_SIDE0, 0x00071620u);
	io->gpu_wr32(io_ctx, A7_REG_GBIF_QSB_SIDE1, 0x00071620u);
	io->gpu_wr32(io_ctx, A7_REG_GBIF_QSB_SIDE2, 0x00071620u);
	io->gpu_wr32(io_ctx, A7_REG_GBIF_QSB_SIDE3, 0x00071620u);
	io->gpu_wr32(io_ctx, A7_REG_RBBM_GBIF_CLIENT_QOS_CNTL, prof->rbbm_gbif_qos_cntl);
	io->gpu_wr32(io_ctx, A7_REG_UCHE_GBIF_GX_CONFIG, prof->uche_gbif_gx_config);
	io->gpu_wr32(io_ctx, A7_REG_RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffffu);

	a7_gpu_wr64(io, io_ctx, A7_REG_UCHE_TRAP_BASE, prof->uche_trap_base);
	a7_gpu_wr64(io, io_ctx, A7_REG_UCHE_WRITE_THRU_BASE, prof->uche_trap_base);
	if (prof->gen7_family >= NAMI_A7XX_GEN2 && prof->gmem_size > 0u) {
		a7_gpu_wr64(io, io_ctx, A7_REG_UCHE_GMEM_RANGE_MIN, prof->gmem_base);
		a7_gpu_wr64(io, io_ctx, A7_REG_UCHE_GMEM_RANGE_MAX,
		    prof->gmem_base + (uint64_t)prof->gmem_size - 1ull);
	}
	io->gpu_wr32(io_ctx, A7_REG_UCHE_CACHE_WAYS, (1u << 23));
	io->gpu_wr32(io_ctx, A7_REG_CP_AHB_CNTL, 1u);
	io->gpu_wr32(io_ctx, A7_REG_RBBM_PERFCTR_CNTL, 1u);
	io->gpu_wr32(io_ctx, A7_REG_CP_PERFCTR_CP_SEL(0u), 0u); /* PERF_CP_ALWAYS_COUNT */

	/* 5. UBWC NC_MODE registers (including A7XX GRAS_NC_MODE_CNTL). */
	io->gpu_wr32(io_ctx, A7_REG_RB_NC_MODE_CNTL, ubwc.rb_nc_mode_cntl);
	io->gpu_wr32(io_ctx, A7_REG_TPL1_NC_MODE_CNTL, ubwc.tpl1_nc_mode_cntl);
	io->gpu_wr32(io_ctx, A7_REG_SP_NC_MODE_CNTL, ubwc.sp_nc_mode_cntl);
	io->gpu_wr32(io_ctx, A7_REG_GRAS_NC_MODE_CNTL, ubwc.gras_nc_mode_cntl);
	io->gpu_wr32(io_ctx, A7_REG_UCHE_MODE_CNTL, ubwc.uche_mode_cntl);
	io->gpu_wr32(io_ctx, A7_REG_RBBM_NC_MODE_CNTL, ubwc.rbbm_nc_mode_cntl);

	/* 6. Hang detect, UCHE client PF, CP_PROTECT (48 slots), CMDQ, APRIV, ECO. */
	io->gpu_wr32(io_ctx, A7_REG_RBBM_INTERFACE_HANG_INT_CNTL,
	    (1u << 30) | (prof->hang_detect_cycles & 0x3fffffffu));
	io->gpu_wr32(io_ctx, A7_REG_UCHE_CLIENT_PF, (1u << 7) | 1u);

	if (prof->protect_regs != NULL && prof->protect_count > 0u && prof->protect_slots > 0u) {
		io->gpu_wr32(io_ctx, A7_REG_CP_PROTECT_CNTL, A7_CP_PROTECT_CNTL_ENABLE);
		uint32_t last = prof->protect_count - 1u;
		for (uint32_t i = 0u; i < last; ++i) {
			if (prof->protect_regs[i] != 0u) {
				io->gpu_wr32(io_ctx, A7_REG_CP_PROTECT(i), prof->protect_regs[i]);
			}
		}
		io->gpu_wr32(io_ctx, A7_REG_CP_PROTECT(prof->protect_slots - 1u),
		    prof->protect_regs[last]);
	}

	io->gpu_wr32(io_ctx, A7_REG_UCHE_CMDQ_CONFIG, prof->uche_cmdq_config);

	if (prof->has_hw_apriv) {
		io->gpu_wr32(io_ctx, A7_REG_CP_APRIV_CNTL, A7_CP_BR_APRIV_MASK);
		io->gpu_wr32(io_ctx, A7_REG_CP_BV_APRIV_CNTL, A7_CP_APRIV_MASK);
		io->gpu_wr32(io_ctx, A7_REG_CP_LPAC_APRIV_CNTL, A7_CP_APRIV_MASK);
	}
	if (prof->rb_cmp_dbg_eco_set != 0u) {
		uint32_t cur = io->gpu_rd32(io_ctx, A7_REG_RB_CMP_DBG_ECO_CNTL);
		io->gpu_wr32(io_ctx, A7_REG_RB_CMP_DBG_ECO_CNTL, cur | prof->rb_cmp_dbg_eco_set);
	}
	if (nami_a7xx_profile_has_ext(prof) && prof->tpl1_dbg_eco_cntl1 != 0u) {
		/* Linux a6xx_gpu.c:1281: A750 enables TP flaghint in TPL1_DBG_ECO_CNTL1. */
		io->gpu_wr32(io_ctx, A7_REG_TPL1_DBG_ECO_CNTL1, prof->tpl1_dbg_eco_cntl1);
	}

	/* 7. Interrupt mask, SQE base, ringbuffer base/RPTR/BV RPTR, start SQE. */
	io->gpu_wr32(io_ctx, A7_REG_RBBM_INT_0_MASK, A7_RBBM_INT_0_MASK_DEFAULT);
	if (sqe_iova != 0ull) {
		a7_gpu_wr64(io, io_ctx, A7_REG_CP_SQE_INSTR_BASE, sqe_iova);
	}
	if (rb_iova != 0ull) {
		a7_gpu_wr64(io, io_ctx, A7_REG_CP_RB_BASE, rb_iova);
		io->gpu_wr32(io_ctx, A7_REG_CP_RB_CNTL, 0x0000000bu); /* 32 KiB ring (log2=12-1), RPTR update on */
	}
	if (rptr_iova != 0ull) {
		a7_gpu_wr64(io, io_ctx, A7_REG_CP_RB_RPTR_ADDR, rptr_iova);
	}
	if (bv_rptr_iova != 0ull) {
		a7_gpu_wr64(io, io_ctx, A7_REG_CP_BV_RB_RPTR_ADDR, bv_rptr_iova);
	}
	if (sqe_iova != 0ull) {
		io->gpu_wr32(io_ctx, A7_REG_CP_SQE_CNTL, 1u);
	}
	return 0;
}
