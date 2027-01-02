/*
 * nami_a7xx_hw.h — Adreno 7xx (A730 / A740 / A750) register definitions,
 * GMU v3 helpers, pwrup_reglist encoder, and BR-only PM4 ring builders
 * (SYS-77 Stage 3A).
 *
 * All register offsets (32-bit dword indices; MMIO byte offset = reg << 2)
 * and bitfields are grounded in upstream Linux v6.14+:
 *   - drivers/gpu/drm/msm/registers/adreno/a6xx.xml
 *   - drivers/gpu/drm/msm/registers/adreno/a6xx_gmu.xml
 *   - drivers/gpu/drm/msm/registers/adreno/adreno_pm4.xml
 *   - drivers/gpu/drm/msm/adreno/a6xx_{gpu,gmu,hfi,catalog}.c
 *
 * Dual-compiles in portable kernel kexts and host unit tests.
 */
#ifndef _NAMI_A7XX_HW_H_
#define _NAMI_A7XX_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include "nami_a7xx_profile.h"
#else
#include "nami_a7xx_profile.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- RBBM registers (32-bit dword offsets from kgsl_3d0_reg_memory) ---- */
#define A7_REG_RBBM_GBIF_CLIENT_QOS_CNTL      0x0011u
#define A7_REG_RBBM_INTERFACE_HANG_INT_CNTL   0x001fu
#define A7_REG_RBBM_INT_CLEAR_CMD             0x0037u
#define A7_REG_RBBM_INT_0_MASK                0x0038u
#define A7_REG_RBBM_SW_RESET_CMD              0x0043u
#define A7_REG_RBBM_CLOCK_CNTL_GLOBAL         0x00adu /* A7XX+ */
#define A7_REG_RBBM_CLOCK_CNTL                0x00aeu
#define A7_REG_RBBM_CGC_GLOBAL_LOAD_CMD       0x011eu /* A7XX+ */
#define A7_REG_RBBM_CGC_P2S_TRIG_CMD          0x011fu /* A7XX+ */
#define A7_REG_RBBM_CGC_P2S_STATUS            0x0122u /* A7XX+ */
#define A7_REG_RBBM_INT_0_STATUS              0x0201u
#define A7_REG_RBBM_STATUS                    0x0210u
#define A7_REG_RBBM_PERFCTR_CNTL              0x0500u
#define A7_REG_RBBM_PERFCTR_GPU_BUSY_MASKED   0x050bu
#define A7_REG_RBBM_NC_MODE_CNTL              0x0534u
#define A7_REG_RBBM_SECVID_TRUST_CNTL         0xf400u
#define A7_REG_RBBM_SECVID_TSB_TRUSTED_BASE   0xf800u /* 64-bit */
#define A7_REG_RBBM_SECVID_TSB_TRUSTED_SIZE   0xf802u

/* A7XX RBBM_INT_0_MASK bits (Linux a6xx_gpu.c A7XX_INT_MASK) */
#define A7_RBBM_INT_CP_AHB_ERROR              (1u << 1)
#define A7_RBBM_INT_ATB_ASYNCFIFO_OVERFLOW    (1u << 6)
#define A7_RBBM_INT_GPC_ERROR                 (1u << 7)
#define A7_RBBM_INT_CP_SW                     (1u << 8)
#define A7_RBBM_INT_CP_HW_ERROR               (1u << 9)
#define A7_RBBM_INT_PM4CPINTERRUPT            (1u << 15)
#define A7_RBBM_INT_CP_RB_DONE_TS             (1u << 17)
#define A7_RBBM_INT_CP_CACHE_FLUSH_TS         (1u << 20)
#define A7_RBBM_INT_ATB_BUS_OVERFLOW          (1u << 22)
#define A7_RBBM_INT_HANG_DETECT               (1u << 23)
#define A7_RBBM_INT_UCHE_OOB_ACCESS           (1u << 24)
#define A7_RBBM_INT_UCHE_TRAP_INTR            (1u << 25)
#define A7_RBBM_INT_TSBWRITEERROR             (1u << 28)
#define A7_RBBM_INT_SWFUSEVIOLATION           (1u << 29)
#define A7_RBBM_INT_0_MASK_DEFAULT ( \
	A7_RBBM_INT_CP_AHB_ERROR | \
	A7_RBBM_INT_ATB_ASYNCFIFO_OVERFLOW | \
	A7_RBBM_INT_GPC_ERROR | \
	A7_RBBM_INT_CP_SW | \
	A7_RBBM_INT_CP_HW_ERROR | \
	A7_RBBM_INT_PM4CPINTERRUPT | \
	A7_RBBM_INT_CP_RB_DONE_TS | \
	A7_RBBM_INT_CP_CACHE_FLUSH_TS | \
	A7_RBBM_INT_ATB_BUS_OVERFLOW | \
	A7_RBBM_INT_HANG_DETECT | \
	A7_RBBM_INT_UCHE_OOB_ACCESS | \
	A7_RBBM_INT_UCHE_TRAP_INTR | \
	A7_RBBM_INT_TSBWRITEERROR | \
	A7_RBBM_INT_SWFUSEVIOLATION)

/* ---- CP (SQE / Ring / APRIV / Protect) registers ---- */
#define A7_REG_CP_RB_BASE                     0x0800u /* 64-bit */
#define A7_REG_CP_RB_CNTL                     0x0802u
#define A7_REG_CP_RB_RPTR_ADDR                0x0804u /* 64-bit */
#define A7_REG_CP_RB_RPTR                     0x0806u
#define A7_REG_CP_RB_WPTR                     0x0807u
#define A7_REG_CP_SQE_CNTL                    0x0808u
#define A7_REG_CP_HW_FAULT                    0x0821u
#define A7_REG_CP_INTERRUPT_STATUS            0x0823u
#define A7_REG_CP_PROTECT_STATUS              0x0824u
#define A7_REG_CP_SQE_INSTR_BASE              0x0830u /* 64-bit */
#define A7_REG_CP_APRIV_CNTL                  0x0844u
#define A7_REG_CP_PROTECT_CNTL                0x084fu
#define A7_REG_CP_PROTECT(n)                  (0x0850u + (n))
#define A7_REG_CP_PERFCTR_CP_SEL(n)           (0x08d0u + (n))
#define A7_REG_CP_ALWAYS_ON_COUNTER           0x0980u /* 64-bit */
#define A7_REG_CP_AHB_CNTL                    0x098du
#define A7_REG_CP_BV_RB_RPTR_ADDR             0x0a98u /* 64-bit, A7XX+ */
#define A7_REG_CP_BV_APRIV_CNTL               0x0ad0u /* A7XX+ */
#define A7_REG_CP_LPAC_APRIV_CNTL             0x0b31u /* A7XX+ */

/* CP_APRIV_CNTL bits (Linux a6xx.xml / a6xx_gpu.c) */
#define A7_CP_APRIV_ICACHE                    (1u << 0)
#define A7_CP_APRIV_RBFETCH                   (1u << 1)
#define A7_CP_APRIV_RBPRIVLEVEL               (1u << 2)
#define A7_CP_APRIV_RBRPWB                    (1u << 3)
#define A7_CP_APRIV_CDREAD                    (1u << 5)
#define A7_CP_APRIV_CDWRITE                   (1u << 6)
#define A7_CP_APRIV_MASK                      (A7_CP_APRIV_ICACHE | A7_CP_APRIV_RBFETCH | \
                                               A7_CP_APRIV_RBPRIVLEVEL | A7_CP_APRIV_RBRPWB)
#define A7_CP_BR_APRIV_MASK                   (A7_CP_APRIV_MASK | A7_CP_APRIV_CDREAD | \
                                               A7_CP_APRIV_CDWRITE)

/* CP_PROTECT_CNTL enable bits (ACCESS_PROT_EN | ACCESS_FAULT_ON_VIOL_EN | LAST_SPAN_INF_RANGE) */
#define A7_CP_PROTECT_CNTL_ENABLE             ((1u << 0) | (1u << 1) | (1u << 3))

/* ---- UCHE / GBIF / RB / GRAS / SP / TPL1 registers ---- */
#define A7_REG_UCHE_MODE_CNTL                 0x0e01u
#define A7_REG_UCHE_WRITE_THRU_BASE           0x0e07u /* 64-bit */
#define A7_REG_UCHE_TRAP_BASE                 0x0e09u /* 64-bit */
#define A7_REG_UCHE_GMEM_RANGE_MIN            0x0e0bu /* 64-bit */
#define A7_REG_UCHE_GMEM_RANGE_MAX            0x0e0du /* 64-bit */
#define A7_REG_UCHE_CACHE_WAYS                0x0e17u
#define A7_REG_UCHE_CLIENT_PF                 0x0e19u
#define A7_REG_UCHE_GBIF_GX_CONFIG            0x0e3au
#define A7_REG_UCHE_CMDQ_CONFIG               0x0e3cu
#define A7_REG_GBIF_SCACHE_CNTL1              0x3c02u
#define A7_REG_GBIF_QSB_SIDE0                 0x3c03u
#define A7_REG_GBIF_QSB_SIDE1                 0x3c04u
#define A7_REG_GBIF_QSB_SIDE2                 0x3c05u
#define A7_REG_GBIF_QSB_SIDE3                 0x3c06u
#define A7_REG_GRAS_NC_MODE_CNTL              0x8602u /* A7XX+ */
#define A7_REG_RB_NC_MODE_CNTL                0x8e08u
#define A7_REG_RB_CMP_DBG_ECO_CNTL            0x8e28u
#define A7_REG_RB_CTX_SW_GMEM_SR_EN           0x8e50u
#define A7_REG_SP_NC_MODE_CNTL                0xae02u
#define A7_REG_TPL1_DBG_ECO_CNTL1             0xb602u
#define A7_REG_TPL1_NC_MODE_CNTL              0xb604u

/* ---- GMU v3 registers (dword offsets relative to GMU base; subtract 0x1a800 for SM8450 gmu MMIO) ---- */
#define A7_GMU_REG_BASE_DW                    0x1a800u
#define A7_REG_GMU_ICACHE_CONFIG              0x1f400u
#define A7_REG_GMU_DCACHE_CONFIG              0x1f401u
#define A7_REG_GMU_SYS_BUS_CONFIG             0x1f40fu
#define A7_REG_GMU_CM3_BOOT_CONFIG            0x1f801u
#define A7_REG_GMU_CM3_FW_INIT_RESULT         0x1f81cu
#define A7_REG_GMU_CM3_CFG                    0x1f82du
#define A7_REG_GMU_CX_PWR_CTR_ENABLE          0x1f840u
#define A7_REG_GMU_CX_PWR_CTR_SEL_0           0x1f841u
#define A7_REG_GMU_CX_PWR_CTR_SEL_1           0x1f842u
#define A7_REG_GMU_SPTPRAC_PWR_CLK_STATUS     0x1f8d0u
#define A7_REG_GMU_RPMH_CTRL                  0x1f8e8u
#define A7_REG_GMU_CX_FAL_INTF                0x1f8f0u
#define A7_REG_GMU_CX_FALNEXT_INTF            0x1f8f1u
#define A7_REG_GMU_HFI_CTRL_STATUS            0x1f980u
#define A7_REG_GMU_HFI_QTBL_INFO              0x1f984u
#define A7_REG_GMU_HFI_QTBL_ADDR              0x1f985u
#define A7_REG_GMU_HFI_CTRL_INIT              0x1f986u
#define A7_REG_GMU_G2H_INTR_CLR               0x1f991u
#define A7_REG_GMU_G2H_INTR_INFO              0x1f992u
#define A7_REG_GMU_G2H_INTR_MASK              0x1f993u
#define A7_REG_GMU_H2G_INTR_SET               0x1f994u
#define A7_REG_GMU_GENERAL_8                  0x1f9cdu /* A7XX: log iova/size */
#define A7_REG_GMU_GENERAL_9                  0x1f9ceu /* A7XX: log wptr */
#define A7_REG_GMU_GENERAL_10                 0x1f9cfu /* A7XX: gmu chipid */
#define A7_REG_GMU_AO_HOST_INTR_CLR           0x23b04u
#define A7_REG_GMU_AO_HOST_INTR_STATUS        0x23b05u
#define A7_REG_GMU_AO_HOST_INTR_MASK          0x23b06u
#define A7_REG_GMU_AO_CGC_MODE_CNTL           0x23b09u
#define A7_REG_GMU_AO_CGC_DELAY_CNTL          0x23b0au
#define A7_REG_GMU_AO_CGC_HYST_CNTL           0x23b0bu
#define A7_REG_GMU_AO_GPU_CX_BUSY_MASK        0x23b0eu
#define A7_REG_GMU_AO_AHB_FENCE_CTRL          0x23b10u
#define A7_REG_GMU_AHB_FENCE_RANGE_0          0x23b11u

/* A7XX GX power status bits in GMU_SPTPRAC_PWR_CLK_STATUS (shifted vs A6xx!) */
#define A7_GMU_GX_HM_GDSC_POWER_OFF           (1u << 0)
#define A7_GMU_GX_HM_CLK_OFF                  (1u << 1)

/* CX_MISC register (dword offset in cx_mem / cx_misc region, Linux a6xx.xml:3920) */
#define A7_REG_CX_MISC_TCM_RET_CNTL           0x0039u

/* ---- PM4 Type-4 / Type-7 packet opcodes (Linux adreno_pm4.xml) ---- */
#define A7_PM4_CP_NOP                         0x10u
#define A7_PM4_CP_THREAD_CONTROL              0x17u
#define A7_PM4_CP_WAIT_FOR_IDLE               0x26u
#define A7_PM4_CP_MEM_WRITE                   0x3du
#define A7_PM4_CP_INDIRECT_BUFFER             0x3fu
#define A7_PM4_CP_EVENT_WRITE7                0x46u
#define A7_PM4_CP_ME_INIT                     0x48u
#define A7_PM4_CP_SET_AMBLE                   0x55u
#define A7_PM4_CP_SET_MODE                    0x63u
#define A7_PM4_CP_SET_MARKER                  0x65u
#define A7_PM4_CP_SET_SECURE_MODE             0x66u

/* CP_THREAD_CONTROL payload bits */
#define A7_CP_THREAD_BR                       1u
#define A7_CP_THREAD_BV                       2u
#define A7_CP_THREAD_BOTH                     3u
#define A7_CP_THREAD_CONCURRENT_BIN_DISABLE   (1u << 27)
#define A7_CP_THREAD_SYNC_THREADS             (1u << 31)

/* CP_EVENT_WRITE7 event types & flags (Linux adreno_pm4.xml / a6xx_gpu.c) */
#define A7_EVENT_CACHE_FLUSH_TS               4u
#define A7_EV7_WRITE_SRC_EV                   (0u << 8)
#define A7_EV7_WRITE_DST_MEM                  (0u << 11)
#define A7_EV7_WRITE_ENABLED                  (1u << 12)
#define A7_EV7_WRITE_SAMPLE_COUNT             (0u << 13)

/* ---- HFI v2 message protocol (Linux v6.14 drivers/gpu/drm/msm/adreno/a6xx_hfi.{h,c}) ---- */
#define A7_HFI_MSG_CMD                        0u
#define A7_HFI_MSG_ACK                        1u
#define A7_HFI_H2F_MSG_INIT                   0u
#define A7_HFI_H2F_MSG_FW_VERSION             1u
#define A7_HFI_H2F_MSG_BW_TABLE               3u
#define A7_HFI_H2F_MSG_PERF_TABLE             4u
#define A7_HFI_H2F_MSG_TEST                   5u
#define A7_HFI_H2F_MSG_START                  10u
#define A7_HFI_H2F_MSG_CORE_FW_START          14u
#define A7_HFI_H2F_MSG_GX_BW_PERF_VOTE        30u
#define A7_HFI_H2F_MSG_PREPARE_SLUMBER        33u

#define A7_HFI_FW_VERSION_1_10                ((1u << 28) | (1u << 19) | (1u << 17))
#define A7_HFI_BOOT_COLD                      1u
#define A7_HFI_BOOT_WARM                      2u

#define A7_HFI_BW_MAX_LEVELS                  16u
#define A7_HFI_DDR_MAX_CMDS                   8u
#define A7_HFI_CNOC_MAX_CMDS                  6u

#define A7_BCM_TCS_COMMIT_BIT                 (1u << 30)
#define A7_BCM_TCS_VALID_BIT                  (1u << 29)
#define A7_BCM_TCS_VOTE_MASK                  0x3fffu

struct nami_a7xx_hfi_gmu_init_cmd {
	uint32_t header;
	uint32_t seg_id;
	uint32_t dbg_buffer_addr;
	uint32_t dbg_buffer_size;
	uint32_t boot_state;
};

struct nami_a7xx_hfi_fw_version_cmd {
	uint32_t header;
	uint32_t supported_version;
};

/* Binary wire format of HFI_H2F_MSG_BW_TABLE (160 dwords = 640 bytes). */
struct nami_a7xx_hfi_bw_table_msg {
	uint32_t header;
	uint32_t bw_level_num;
	uint32_t cnoc_cmds_num;
	uint32_t ddr_cmds_num;
	uint32_t cnoc_wait_bitmask;
	uint32_t ddr_wait_bitmask;
	uint32_t cnoc_cmds_addrs[A7_HFI_CNOC_MAX_CMDS];
	uint32_t cnoc_cmds_data[2][A7_HFI_CNOC_MAX_CMDS];
	uint32_t ddr_cmds_addrs[A7_HFI_DDR_MAX_CMDS];
	uint32_t ddr_cmds_data[A7_HFI_BW_MAX_LEVELS][A7_HFI_DDR_MAX_CMDS];
};

struct nami_a7xx_hfi_gx_bw_perf_vote_cmd {
	uint32_t header;
	uint32_t ack_type;
	uint32_t freq;
	uint32_t bw;
};

struct nami_a7xx_bcm_addrs {
	uint32_t sh0;
	uint32_t mc0;
	uint32_t acv;
	uint32_t cn0;
};

struct nami_a7xx_bcm_aux {
	uint32_t unit;  /* cmd-db BCM unit (bytes/s per vote unit) */
	uint16_t width; /* cmd-db BCM bus width */
	uint8_t  vcd;   /* cmd-db VCD clock domain index */
	uint8_t  reserved;
};

/* ---- Shared CPU/GMU pwrup_reglist binary layout (Linux a6xx_gpu.h cpu_gpu_lock) ---- */
#define A7_PWRUP_MAX_PAIRS                    62u
#define A7_PWRUP_F_INCLUDE_PROTECT            (1u << 0) /* prepend CP_PROTECT_CNTL + slots to ifpc_list */
#define A7_PWRUP_F_INCLUDE_UBWC_NC            (1u << 1) /* append missing UBWC NC_MODE regs to preemption_list */

struct nami_a7xx_pwrup_hdr {
	uint32_t gpu_req;
	uint32_t cpu_req;
	uint32_t turn;
	uint8_t  ifpc_list_len;
	uint8_t  preemption_list_len;
	uint16_t dynamic_list_len;
};

struct nami_a7xx_cpu_gpu_lock {
	uint32_t gpu_req;
	uint32_t cpu_req;
	uint32_t turn;
	uint8_t  ifpc_list_len;
	uint8_t  preemption_list_len;
	uint16_t dynamic_list_len;
	uint64_t regs[A7_PWRUP_MAX_PAIRS]; /* pairs of (reg_off_lo32 | reg_val_hi32) */
};

/* Circular BR-only PM4 ringbuffer builder (power-of-two size_dwords). */
#define A7_RING_MAX_IBS                       64u

struct nami_a7xx_ring {
	uint32_t *buf;
	uint32_t  size_dwords;
	uint32_t  mask;
	uint32_t  wptr;
};

/* Computed UBWC NC_MODE register bundle */
struct nami_a7xx_ubwc_regs {
	uint32_t rb_nc_mode_cntl;
	uint32_t tpl1_nc_mode_cntl;
	uint32_t sp_nc_mode_cntl;
	uint32_t gras_nc_mode_cntl;
	uint32_t uche_mode_cntl;
	uint32_t rbbm_nc_mode_cntl;
};

/* MMIO abstraction so hw init sequences are 100% testable on host without hardware. */
struct nami_a7xx_io_ops {
	uint32_t (*gpu_rd32)(void *ctx, uint32_t reg_dw);
	void     (*gpu_wr32)(void *ctx, uint32_t reg_dw, uint32_t val);
	uint32_t (*gmu_rd32)(void *ctx, uint32_t reg_dw);
	void     (*gmu_wr32)(void *ctx, uint32_t reg_dw, uint32_t val);
	uint32_t (*cx_rd32)(void *ctx, uint32_t reg_dw);
	void     (*cx_wr32)(void *ctx, uint32_t reg_dw, uint32_t val);
	void     (*delay_us)(void *ctx, uint32_t us);
};

/* Chip ID gating: distinguishes true Adreno 7xx (A730/A740/A750) from A6xx and A702. */
bool     nami_a7xx_chip_id_supported(uint32_t chip_id);

/* Derive GMU_GENERAL_10 chipid (honors profile->gmu_chipid when non-zero). */
uint32_t nami_a7xx_derive_gmu_chipid(const struct nami_a7xx_profile *prof);

/* Compute A7xx UBWC NC_MODE register values from profile geometry (Linux a6xx_set_ubwc_config). */
bool     nami_a7xx_calc_ubwc_regs(const struct nami_a7xx_profile *prof,
             struct nami_a7xx_ubwc_regs *out);

/* Build GMU_AHB_FENCE_RANGE_0 value (BIT(31) | upper[30:18] | lower[17:0]). */
uint32_t nami_a7xx_encode_ahb_fence_range(uint32_t upper, uint32_t lower);

/* Build GMU_GENERAL_8 log buffer descriptor ((iova & ~0xfff) | ((size/4K - 1) & 0xff)). */
uint32_t nami_a7xx_encode_gmu_log_desc(uint32_t log_iova, uint32_t log_size_bytes);

/* Odd-parity PM4 Type-4 and Type-7 header encoders (identical framing to A6xx). */
uint32_t nami_a7xx_pm4_type4(uint32_t reg_dw, uint32_t count);
uint32_t nami_a7xx_pm4_type7(uint32_t opcode, uint32_t count);

/*
 * Emit the A7xx BR-only CP_ME_INIT sequence (CP_THREAD_CONTROL CONCURRENT_BIN_DISABLE
 * + 7-dword CP_ME_INIT carrying pwrup_reglist_iova with BIT(31) set) into `dst`.
 * Returns number of dwords written (10), or 0 if `max_dwords < 10`.
 */
uint32_t nami_a7xx_emit_cp_init(uint32_t *dst, uint32_t max_dwords, uint64_t pwrup_reglist_iova);

/*
 * Emit a BR-only indirect-buffer + fence-write submission sequence into `dst`:
 *   CP_THREAD_CONTROL (SYNC_THREADS | BR)
 *   CP_INDIRECT_BUFFER (ib_iova, ib_dwords) [when ib_dwords > 0]
 *   CP_WAIT_FOR_IDLE
 *   CP_MEM_WRITE (fence_iova, fence_seq)
 * Returns number of dwords written, or 0 on buffer overflow.
 */
uint32_t nami_a7xx_emit_br_submit(uint32_t *dst, uint32_t max_dwords,
             uint64_t ib_iova, uint32_t ib_dwords,
             uint64_t fence_iova, uint32_t fence_seq);

/* Build HFI v2 message header dword ((seq << 20) | (CMD << 16) | (dwords << 8) | id). */
uint32_t nami_a7xx_hfi_header(uint32_t msg_id, uint32_t dwords, uint32_t seqnum);

/* Encode an RPMh BCM TCS command word (A7xx votes on both x and y for DDR BCMs). */
uint32_t nami_a7xx_bcm_tcs_cmd(bool commit, bool valid, uint32_t vote_x, uint32_t vote_y);

/*
 * Build HFI_H2F_MSG_INIT packet and return the GMU chip ID for GMU_GENERAL_10
 * (honoring profile->gmu_chipid on A740/A750). Returns true on success.
 */
bool     nami_a7xx_hfi_build_gmu_init(const struct nami_a7xx_profile *prof,
             uint32_t dbg_iova, uint32_t dbg_size, uint32_t boot_state, uint32_t seqnum,
             struct nami_a7xx_hfi_gmu_init_cmd *out_msg, uint32_t *out_gmu_chipid);

/*
 * Build HFI_H2F_MSG_BW_TABLE (A7XX_HFI_BW_TABLE) packet for A730/A740/A750.
 * When `bw_kbps != NULL && bw_count > 0 && sh_aux != NULL && mc_aux != NULL`,
 * dynamically computes A7xx x+y BCM TCS votes for SH0/MC0 + ACV perfmode.
 * Otherwise emits the Linux static A730 12-level table (GEN1) or single-off
 * fallback table (GEN2/GEN3). Returns true on success.
 */
bool     nami_a7xx_hfi_build_bw_table(const struct nami_a7xx_profile *prof,
             const struct nami_a7xx_bcm_addrs *addrs,
             const uint32_t *bw_kbps, uint32_t bw_count,
             const struct nami_a7xx_bcm_aux *sh_aux,
             const struct nami_a7xx_bcm_aux *mc_aux,
             uint32_t seqnum, struct nami_a7xx_hfi_bw_table_msg *out_msg);

/* Build HFI_H2F_MSG_GX_BW_PERF_VOTE packet. */
bool     nami_a7xx_hfi_build_gx_bw_perf_vote(uint32_t freq_idx, uint32_t bw_idx,
             uint32_t ab_vote, uint32_t seqnum,
             struct nami_a7xx_hfi_gx_bw_perf_vote_cmd *out_msg);

/*
 * Populate the shared GMU/IFPC pwrup_reglist buffer (`struct nami_a7xx_cpu_gpu_lock`)
 * by reading current register values via `io->gpu_rd32`.
 * Returns total register pairs written (ifpc + preemption), or 0 on error.
 */
uint32_t nami_a7xx_build_pwrup_reglist(const struct nami_a7xx_profile *prof,
             const struct nami_a7xx_io_ops *io, void *io_ctx,
             struct nami_a7xx_cpu_gpu_lock *out);

/*
 * Dynamic pwrup_reglist memory-image builder supporting arbitrary page-sized buffers,
 * optional CP_PROTECT_CNTL + CP_PROTECT slots in ifpc_list (`A7_PWRUP_F_INCLUDE_PROTECT`),
 * and deduplicated non-cached UBWC registers in preemption_list (`A7_PWRUP_F_INCLUDE_UBWC_NC`).
 * Works both with live MMIO (`io != NULL`) and offline/computed UBWC values (`io == NULL`).
 * Returns total (reg, val) pairs written, or 0 on invalid arguments / insufficient buffer.
 */
uint32_t nami_a7xx_build_pwrup_image(const struct nami_a7xx_profile *prof,
             const struct nami_a7xx_io_ops *io, void *io_ctx,
             uint32_t flags, void *out_buf, size_t out_bytes);

/* Circular BR-only PM4 ringbuffer helpers (wrap-safe, power-of-two ring). */
bool     nami_a7xx_ring_init(struct nami_a7xx_ring *r, uint32_t *buf, uint32_t size_dwords);
uint32_t nami_a7xx_ring_free_dwords(const struct nami_a7xx_ring *r, uint32_t rptr);
uint32_t nami_a7xx_ring_emit_cp_init(struct nami_a7xx_ring *r, uint32_t rptr,
             uint64_t pwrup_reglist_iova);
uint32_t nami_a7xx_ring_emit_br_submit(struct nami_a7xx_ring *r, uint32_t rptr,
             const uint64_t *ib_iovas, const uint32_t *ib_dwords, uint32_t ib_count,
             uint64_t fence_iova, uint32_t fence_seq, bool emit_cache_flush_ts);

/*
 * Program A7xx core registers (HWCG / global CGC on A750, GBIF QoS, UCHE trap/ways/CMDQ,
 * UBWC NC_MODE, CP_PROTECT 48-slot table, BR/BV/LPAC APRIV, TPL1 ECO on A750,
 * RBBM_INT_0_MASK, SQE/RB/BV RPTR, and GMU v3 TCM retention + log/chipid + AHB fence)
 * via `io`. Returns 0 on success, -1 on invalid arguments.
 */
int      nami_a7xx_hw_program_init(const struct nami_a7xx_profile *prof,
             const struct nami_a7xx_io_ops *io, void *io_ctx,
             uint64_t sqe_iova, uint64_t rb_iova,
             uint64_t rptr_iova, uint64_t bv_rptr_iova,
             uint32_t gmu_log_size_bytes);

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_A7XX_HW_H_ */
