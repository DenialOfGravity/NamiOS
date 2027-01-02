/*
 * mali_g710_hw.h — Pure-C dual-compilable register definitions, bitfield
 * decoders, CSF firmware parser, LPAE PTE helpers, CSF instruction encoders,
 * FDT discovery, and PMU-guarded hardware probe logic for ARM Mali-G710
 * (Valhall v10 / CSF) GPUs on Google Tensor G2 (GS201) / Exynos SoCs (SYS-78).
 *
 * Hardware register layout, Valhall v10 CSF ABI & GS201 PMU power-domain facts
 * verified against:
 *   - ARM Mali Valhall / CSF v10 architecture & upstream Linux `panthor`
 *     (`drivers/gpu/drm/panthor/panthor_{regs,fw}.h`, dual MIT/GPL-2.0)
 *   - Pixel 7 Pro (`cheetah`) live Android 17 DTB (`/mali@28000000`,
 *     `pd-g3d@18061E00`, `pd-embedded_g3d@18062000`, GIC SPIs 0x149/0x14a/0x148)
 *   - GS201 Mali-G710 CSF bring-up sequences cross-checked against
 *     `hackios-cheetah-27.2/drivers/board/lynx_mali.c` (MIT / APSL-2.0).
 *
 * Dual-compiles in portable XNU kexts (C11), host ASan+UBSan unit tests (C11),
 * and C++20 header checks (zero kernel-private headers, zero heap allocations,
 * zero hardcoded board physical addresses).
 */
#ifndef _MALI_G710_HW_H_
#define _MALI_G710_HW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nami_fdt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 1. ARM Mali Valhall / CSF v10 Register Map
 * ========================================================================== */

#define MALI_GPU_CTRL_PAGE_SIZE              0x1000u
#define MALI_GPU_MMIO_SIZE                   0x10000u /* Control + JOB + MMU + AS0..AS7 */
#define MALI_GPU_DOORBELL_OFF                0x80000u /* Doorbell n at GPU_PA + 0x80000 + n * 0x10000 */
#define MALI_GPU_DOORBELL_STRIDE             0x10000u
#define MALI_GPU_DOORBELL_MAP_SIZE           0x20000u /* Doorbell 0 (GLB/kernel) + Doorbell 1 (CSG0 user) */

/* GPU identification & architecture feature registers */
#define MALI_REG_GPU_ID                      0x000u
#define MALI_REG_L2_FEATURES                 0x004u
#define MALI_REG_CORE_FEATURES               0x008u
#define MALI_REG_TILER_FEATURES              0x00Cu
#define MALI_REG_MEM_FEATURES                0x010u
#define MALI_REG_MMU_FEATURES                0x014u
#define MALI_REG_AS_PRESENT                  0x018u
#define MALI_REG_JS_PRESENT                  0x01Cu /* Pre-CSF JM alias */
#define MALI_REG_CSF_ID                      0x01Cu /* Valhall v10+ CSF ID */

/* GPU interrupt, command, status & fault registers */
#define MALI_REG_GPU_IRQ_RAWSTAT             0x020u
#define MALI_REG_GPU_IRQ_CLEAR               0x024u
#define MALI_REG_GPU_IRQ_MASK                0x028u
#define MALI_REG_GPU_IRQ_STATUS              0x02Cu
#define MALI_REG_GPU_COMMAND                 0x030u
#define MALI_REG_GPU_STATUS                  0x034u
#define MALI_REG_GPU_FAULTSTATUS             0x03Cu
#define MALI_REG_GPU_FAULTADDRESS_LO         0x040u
#define MALI_REG_GPU_FAULTADDRESS_HI         0x044u
#define MALI_REG_L2_CONFIG                   0x048u

/* Counters & thread/workgroup feature registers */
#define MALI_REG_CYCLE_COUNT_LO              0x090u
#define MALI_REG_CYCLE_COUNT_HI              0x094u
#define MALI_REG_TIMESTAMP_LO                0x098u
#define MALI_REG_TIMESTAMP_HI                0x09Cu
#define MALI_REG_THREAD_MAX_THREADS          0x0A0u
#define MALI_REG_THREAD_MAX_WORKGROUP_SIZE   0x0A4u
#define MALI_REG_THREAD_MAX_BARRIER_SIZE     0x0A8u
#define MALI_REG_THREAD_FEATURES             0x0ACu

/* Core present, power-ready, power-on & transition 64-bit bitmasks (LO/HI pairs) */
#define MALI_REG_SHADER_PRESENT_LO           0x100u
#define MALI_REG_SHADER_PRESENT_HI           0x104u
#define MALI_REG_TILER_PRESENT_LO            0x110u
#define MALI_REG_TILER_PRESENT_HI            0x114u
#define MALI_REG_L2_PRESENT_LO               0x120u
#define MALI_REG_L2_PRESENT_HI               0x124u
#define MALI_REG_SHADER_READY_LO             0x140u
#define MALI_REG_SHADER_READY_HI             0x144u
#define MALI_REG_TILER_READY_LO              0x150u
#define MALI_REG_TILER_READY_HI              0x154u
#define MALI_REG_L2_READY_LO                 0x160u
#define MALI_REG_L2_READY_HI                 0x164u
#define MALI_REG_SHADER_PWRON_LO             0x180u
#define MALI_REG_SHADER_PWRON_HI             0x184u
#define MALI_REG_TILER_PWRON_LO              0x190u
#define MALI_REG_TILER_PWRON_HI              0x194u
#define MALI_REG_L2_PWRON_LO                 0x1A0u
#define MALI_REG_L2_PWRON_HI                 0x1A4u
#define MALI_REG_SHADER_PWRTRANS_LO          0x200u
#define MALI_REG_TILER_PWRTRANS_LO           0x210u
#define MALI_REG_L2_PWRTRANS_LO              0x220u

/* Optional L2 slice hash registers (programmed ONLY when DT `l2-hash-values` exists; untouched on GS201) */
#define MALI_REG_ASN_HASH(n)                 (0x2C0u + 4u * (uint32_t)(n))
#define MALI_L2_CONFIG_HASH_ENABLE           (1u << 24)

/* Coherency & CSF MCU control/status registers */
#define MALI_REG_COHERENCY_FEATURES          0x300u
#define MALI_REG_COHERENCY_ENABLE            0x304u
#define MALI_COHERENCY_NONE                  31u
#define MALI_REG_MCU_CONTROL                 0x700u
#define MALI_REG_MCU_STATUS                  0x704u

/* JOB & MMU interrupt registers */
#define MALI_REG_JOB_IRQ_RAWSTAT             0x1000u
#define MALI_REG_JOB_IRQ_CLEAR               0x1004u
#define MALI_REG_JOB_IRQ_MASK                0x1008u
#define MALI_REG_JOB_IRQ_STATUS              0x100Cu
#define MALI_REG_MMU_IRQ_RAWSTAT             0x2000u
#define MALI_REG_MMU_IRQ_CLEAR               0x2004u
#define MALI_REG_MMU_IRQ_MASK                0x2008u
#define MALI_REG_MMU_IRQ_STATUS              0x200Cu

/* MMU Address Space register blocks (AS0..AS7, 0x40 stride from 0x2400) */
#define MALI_REG_AS(n)                       (0x2400u + 0x40u * (uint32_t)(n))
#define MALI_AS_TRANSTAB_LO                  0x00u
#define MALI_AS_TRANSTAB_HI                  0x04u
#define MALI_AS_MEMATTR_LO                   0x08u
#define MALI_AS_MEMATTR_HI                   0x0Cu
#define MALI_AS_LOCKADDR_LO                  0x10u
#define MALI_AS_LOCKADDR_HI                  0x14u
#define MALI_AS_COMMAND                      0x18u
#define MALI_AS_FAULTSTATUS                  0x1Cu
#define MALI_AS_FAULTADDRESS_LO              0x20u
#define MALI_AS_FAULTADDRESS_HI              0x24u
#define MALI_AS_STATUS                       0x28u
#define MALI_AS_TRANSCFG_LO                  0x30u
#define MALI_AS_TRANSCFG_HI                  0x34u

#define MALI_AS_CMD_NOP                      0u
#define MALI_AS_CMD_UPDATE                   1u
#define MALI_AS_CMD_LOCK                     2u
#define MALI_AS_CMD_UNLOCK                   3u
#define MALI_AS_CMD_FLUSH_PT                 4u
#define MALI_AS_CMD_FLUSH_MEM                5u
#define MALI_AS_STATUS_ACTIVE                (1u << 0)

/* GPU_IRQ_* bits */
#define MALI_GPU_IRQ_FAULT                   (1u << 0)
#define MALI_GPU_IRQ_FAULT_MULTIPLE          (1u << 1)
#define MALI_GPU_IRQ_RESET_COMPLETED         (1u << 8)
#define MALI_GPU_IRQ_POWER_CHANGED_SINGLE    (1u << 9)
#define MALI_GPU_IRQ_POWER_CHANGED_ALL       (1u << 10)
#define MALI_GPU_IRQ_CLEAN_CACHES_COMPLETED  (1u << 17)
#define MALI_GPU_IRQ_DOORBELL_MIRROR         (1u << 18)
#define MALI_GPU_IRQ_MCU_STATUS_CHANGED      (1u << 19)

/* GPU_COMMAND encodings (CSF v10) */
#define MALI_GPU_CMD_NOP                     0x000u
#define MALI_GPU_CMD_SOFT_RESET              0x101u
#define MALI_GPU_CMD_HARD_RESET              0x201u
/* FLUSH_CACHES (code 4): L2 clean+inv (3), LSC clean+inv (3), OTHER inv (2) */
#define MALI_GPU_CMD_FLUSH_L2_LSC            0x23304u

/* GPU_STATUS bits */
#define MALI_GPU_STATUS_ACTIVE               (1u << 0)
#define MALI_GPU_STATUS_PWR_ACTIVE           (1u << 1)
#define MALI_GPU_STATUS_PAGE_FAULT           (1u << 2)
#define MALI_GPU_STATUS_PRFCNT_ACTIVE        (1u << 3)
#define MALI_GPU_STATUS_PROTECTED_ACTIVE     (1u << 4)
#define MALI_GPU_STATUS_PROTECTED_READY      (1u << 5)

/* MCU_CONTROL requests & MCU_STATUS values */
#define MALI_MCU_REQ_DISABLE                 0u
#define MALI_MCU_REQ_ENABLE                  1u
#define MALI_MCU_REQ_AUTO                    2u

#define MALI_MCU_STATUS_DISABLED             0u
#define MALI_MCU_STATUS_ENABLED              1u
#define MALI_MCU_STATUS_HALT                 2u
#define MALI_MCU_STATUS_FATAL                3u

/* Exynos PMU local power-domain register block layout (relative to pd-* reg base) */
#define MALI_EXYNOS_PD_CONFIG_OFF            0x00u
#define MALI_EXYNOS_PD_STATUS_OFF            0x04u
#define MALI_EXYNOS_PD_DEFAULT_PWR_MASK      0x01u

/* ==========================================================================
 * 1b. ARMv8 / LPAE 4-Level Page Table & GPU Virtual Address Layout
 * ========================================================================== */

#define MALI_GPU_PAGE_SIZE                   4096u
#define MALI_GPU_PAGE_SHIFT                  12u
#define MALI_GPU_PAGE_MASK                   0xFFFULL

/*
 * CSF MEMATTR table (8 x 1-byte entries, selected by PTE bits [4:2]):
 *   0: 0x88 WB GPU cache policy
 *   1: 0x8F WB allocating
 *   2: 0x8D write-allocate
 *   3: 0x88 outer WB
 *   4: 0x8D outer write-allocate
 *   5: 0x4C non-cacheable
 *   6: 0x08 shared with host
 */
#define MALI_MEMATTR_TABLE                   0x00084C8D888D8F88ULL
#define MALI_ATTR_CACHED                     0u
#define MALI_ATTR_NON_CACHEABLE              5u
#define MALI_ATTR_SHARED                     6u

/* AArch64 4 KiB granule (6), WB table walks (2 << 24), read-allocate (1 << 30) */
#define MALI_TRANSCFG_VALUE                  (6ULL | (2ULL << 24) | (1ULL << 30))
#define MALI_TRANSCFG_UNMAPPED               1ULL

#define MALI_PTE_VALID_TABLE                 3ULL
#define MALI_PTE_AF                          (1ULL << 10)
#define MALI_PTE_SH_OS                       (2ULL << 8)  /* Outer shareable: coherent between tiler & shaders */
#define MALI_PTE_RW                          (1ULL << 6)  /* AP = 01 */
#define MALI_PTE_RO                          (3ULL << 6)  /* AP = 11 */
#define MALI_PTE_NX                          (1ULL << 54) /* Execute-never */
#define MALI_PTE_ADDR_MASK                   0x0000FFFFFFFFF000ULL

/* GPU virtual address partitioning (software-chosen VAs, NOT board physical addresses) */
#define MALI_SHARED_IFACE_VA                 0x04000000u /* Fixed by Mali CSF firmware ABI */
#define MALI_MCU_ZONE_VA                     0x05400000u /* AS0 MCU-visible (<28-bit) suspend/user I/O zone */
#define MALI_MCU_ZONE_SIZE                   0x00040000u /* 256 KiB: suspend buffer + queue user I/O + fwlog */
#define MALI_AS1_KVM_VA                      0x800000000000ULL /* AS1 kernel-half VA for CSG0 ring & seqno */
#define MALI_USER_WIN_START_VA               0x000100000000ULL /* 4 GiB */
#define MALI_USER_WIN_SIZE                   0x000100000000ULL /* 4 GiB per client */
#define MALI_USER_WIN_COUNT                  64u               /* 64 x 4 GiB = 0x1_0000_0000..0x41_0000_0000 (<2^39) */

/*
 * Encode Mali AS_LOCKADDR for locking/flushing [va, va + len) in a 48-bit AS.
 * Hardware takes `aligned_base | (log2(aligned_size) - 1)` with region_width in [11..47]
 * (i.e. 4 KiB to full 256 TiB 48-bit space).
 */
static inline uint64_t
mali_g710_as_lockaddr(uint64_t va, uint64_t len)
{
	if (len == 0u || va + len < va) {
		return 47ULL; /* full 48-bit space */
	}
	uint64_t start = va & ~MALI_GPU_PAGE_MASK;
	uint64_t end   = (va + len + MALI_GPU_PAGE_MASK) & ~MALI_GPU_PAGE_MASK;
	if (end <= start) {
		return 47ULL;
	}
	uint64_t diff = start ^ (end - 1ULL);
	uint32_t width = 12u; /* minimum 4 KiB -> bits [11:0], field = 11 */
	while (width < 48u && (diff >> width) != 0ULL) {
		width++;
	}
	if (width >= 48u) {
		return 47ULL;
	}
	uint64_t mask = ~((1ULL << width) - 1ULL);
	return (start & mask) | (uint64_t)(width - 1u);
}

/* ==========================================================================
 * 1c. Mali CSF Shared Firmware Interface (GLB / CSG / CS) & Ring Instructions
 * ========================================================================== */

#define MALI_USER_DOORBELL                   1u

/* Global control block (word indices at SHARED_IFACE_VA) */
#define MALI_GLB_VERSION_W                   0u
#define MALI_GLB_FEATURES_W                  1u
#define MALI_GLB_INPUT_VA_W                  2u
#define MALI_GLB_OUTPUT_VA_W                 3u
#define MALI_GLB_GROUP_NUM_W                 4u
#define MALI_GLB_GROUP_STRIDE_W              5u
#define MALI_GROUP_CONTROL_0                 0x1000u

/* Global input / output byte offsets */
#define MALI_GLB_REQ                         0x00u
#define MALI_GLB_ACK                         0x00u
#define MALI_GLB_ACK_IRQ_MASK                0x04u
#define MALI_GLB_DB_REQ                      0x08u
#define MALI_GLB_DB_ACK                      0x08u
#define MALI_GLB_PROGRESS_TIMER              0x10u
#define MALI_GLB_FATAL_STATUS                0x10u
#define MALI_GLB_PWROFF_TIMER                0x14u
#define MALI_GLB_ALLOC_EN_LO                 0x18u
#define MALI_GLB_ALLOC_EN_HI                 0x1Cu

#define MALI_GLB_REQ_CFG_PROGRESS_TIMER      (1u << 1)
#define MALI_GLB_REQ_CFG_ALLOC_EN            (1u << 2)
#define MALI_GLB_REQ_CFG_PWROFF_TIMER        (1u << 3)
#define MALI_GLB_REQ_PING                    (1u << 8)

/* Group control, input, output byte offsets */
#define MALI_GROUP_FEATURES                  0x00u
#define MALI_GROUP_INPUT_VA                  0x04u
#define MALI_GROUP_OUTPUT_VA                 0x08u
#define MALI_GROUP_SUSPEND_SIZE              0x0Cu
#define MALI_GROUP_STREAM_NUM                0x14u
#define MALI_GROUP_STREAM_STRIDE             0x18u
#define MALI_STREAM_CONTROL_0                0x40u

#define MALI_CSG_REQ                         0x00u
#define MALI_CSG_ACK                         0x00u
#define MALI_CSG_ACK_IRQ_MASK                0x04u
#define MALI_CSG_DB_REQ                      0x08u
#define MALI_CSG_DB_ACK                      0x08u
#define MALI_CSG_IRQ_ACK                     0x0Cu /* input */
#define MALI_CSG_IRQ_REQ                     0x0Cu /* output */
#define MALI_CSG_ALLOW_COMPUTE_LO            0x20u
#define MALI_CSG_ALLOW_COMPUTE_HI            0x24u
#define MALI_CSG_ALLOW_FRAGMENT_LO           0x28u
#define MALI_CSG_ALLOW_FRAGMENT_HI           0x2Cu
#define MALI_CSG_ALLOW_OTHER                 0x30u
#define MALI_CSG_EP_REQ_LO                   0x34u
#define MALI_CSG_EP_REQ_HI                   0x38u
#define MALI_CSG_SUSPEND_BUF_LO              0x40u
#define MALI_CSG_SUSPEND_BUF_HI              0x44u
#define MALI_CSG_CONFIG                      0x50u

#define MALI_CSG_STATE_MASK                  0x7u
#define MALI_CSG_STATE_TERMINATE             0u
#define MALI_CSG_STATE_START                 1u
#define MALI_CSG_REQ_EP_CFG                  (1u << 4)
#define MALI_CSG_REQ_STATUS_UPDATE           (1u << 5)
#define MALI_CSG_SYNC_UPDATE                 (1u << 28)
#define MALI_CSG_REQ_IDLE                    (1u << 29)

/* Command stream control, input, output byte offsets */
#define MALI_STREAM_FEATURES                 0x00u
#define MALI_STREAM_INPUT_VA                 0x04u
#define MALI_STREAM_OUTPUT_VA                0x08u

#define MALI_CS_REQ                          0x00u
#define MALI_CS_ACK                          0x00u
#define MALI_CS_CONFIG                       0x04u
#define MALI_CS_ACK_IRQ_MASK                 0x0Cu
#define MALI_CS_BASE_LO                      0x10u
#define MALI_CS_BASE_HI                      0x14u
#define MALI_CS_SIZE                         0x18u
#define MALI_CS_USER_INPUT_LO                0x30u
#define MALI_CS_USER_INPUT_HI                0x34u
#define MALI_CS_USER_OUTPUT_LO               0x38u
#define MALI_CS_USER_OUTPUT_HI               0x3Cu

#define MALI_CS_STATUS_CMD_PTR_LO            0x40u
#define MALI_CS_STATUS_CMD_PTR_HI            0x44u
#define MALI_CS_STATUS_WAIT                  0x48u
#define MALI_CS_STATUS_BLOCKED               0x60u
#define MALI_CS_FAULT                        0x80u
#define MALI_CS_FATAL                        0x84u
#define MALI_CS_FAULT_INFO_LO                0x88u
#define MALI_CS_FAULT_INFO_HI                0x8Cu
#define MALI_CS_FATAL_INFO_LO                0x90u
#define MALI_CS_FATAL_INFO_HI                0x94u

#define MALI_CS_STATE_MASK                   0x7u
#define MALI_CS_STATE_START                  1u
#define MALI_CS_REQ_IDLE_BITS                ((1u << 8) | (1u << 10) | (1u << 12))
#define MALI_CS_TILER_OOM_BIT                (1u << 26)
#define MALI_CS_FAULT_BIT                    (1u << 30)
#define MALI_CS_FATAL_BIT                    (1u << 31)

/* Queue user input/output pages */
#define MALI_CS_USER_INSERT                  0x00u /* 64-bit byte offset */
#define MALI_CS_USER_EXTRACT                 0x00u /* 64-bit byte offset */
#define MALI_CS_USER_ACTIVE                  0x08u /* 32-bit active flag */

/* CSF ringbuffer 64-bit instruction encoders (Valhall v10 ISA) */
static inline uint64_t
mali_csf_nop(void)
{
	return 0ULL;
}

static inline uint64_t
mali_csf_move48(uint32_t reg, uint64_t imm48)
{
	return (1ULL << 56) | ((uint64_t)(reg & 0xFFu) << 48) | (imm48 & 0xFFFFFFFFFFFFULL);
}

static inline uint64_t
mali_csf_move32(uint32_t reg, uint32_t imm32)
{
	return (2ULL << 56) | ((uint64_t)(reg & 0xFFu) << 48) | (uint64_t)imm32;
}

static inline uint64_t
mali_csf_wait(uint32_t sb_mask)
{
	return (3ULL << 56) | ((uint64_t)(sb_mask & 0xFFu) << 16);
}

static inline uint64_t
mali_csf_call(uint32_t addr_reg, uint32_t len_reg)
{
	return (32ULL << 56) | ((uint64_t)(addr_reg & 0xFFu) << 40) | ((uint64_t)(len_reg & 0xFFu) << 32);
}

static inline uint64_t
mali_csf_req_resource(uint32_t res_mask)
{
	return (34ULL << 56) | (uint64_t)(res_mask & 0xFu);
}

/* SYNC_ADD64 [addr_reg] += val_reg, scope CSG (2 << 1 -> raises CSG SYNC_UPDATE + JOB IRQ) */
static inline uint64_t
mali_csf_sync_add64_csg(uint32_t addr_reg, uint32_t val_reg)
{
	return (51ULL << 56) | ((uint64_t)(addr_reg & 0xFFu) << 40) | ((uint64_t)(val_reg & 0xFFu) << 32) | (2ULL << 1);
}

/* 30-bit Ring-0 fence sequence wrap comparison matching NamiAccelerator.cpp */
#define MALI_FENCE_SEQ_MASK                  0x3FFFFFFFu
#define MALI_FENCE_SEQ_SHIFT                 2u

static inline bool
mali_g710_fence_seq_done(uint32_t completed_seq, uint32_t fence)
{
	uint32_t fseq = fence & MALI_FENCE_SEQ_MASK;
	if (fseq == 0u) {
		return true;
	}
	uint32_t cseq = completed_seq & MALI_FENCE_SEQ_MASK;
	return (int32_t)((cseq - fseq) << MALI_FENCE_SEQ_SHIFT) >= 0;
}

/* ==========================================================================
 * 1d. Mali CSF Firmware Binary Image Parser (Pure-C, Host-Testable)
 * ========================================================================== */

#define MALI_FW_MAGIC                        0xC3F13A6Eu
#define MALI_FW_HEADER_SIZE                  0x14u
#define MALI_FW_ENTRY_IFACE                  0u
#define MALI_FW_ENTRY_CONFIG                 1u
#define MALI_FW_ENTRY_FUTF_TEST              2u
#define MALI_FW_ENTRY_TRACE_BUFFER           3u
#define MALI_FW_ENTRY_TIMELINE_METADATA      4u
#define MALI_FW_ENTRY_BUILD_INFO             6u

#define MALI_FW_IF_READ                      (1u << 0)
#define MALI_FW_IF_WRITE                     (1u << 1)
#define MALI_FW_IF_EXECUTE                   (1u << 2)
#define MALI_FW_IF_CACHE(f)                  (((f) >> 3) & 3u)
#define MALI_FW_IF_PROTECTED                 (1u << 5)
#define MALI_FW_IF_SHARED                    (1u << 30)
#define MALI_FW_IF_ZERO                      (1u << 31)

struct mali_g710_fw_header {
	uint32_t magic;
	uint8_t  minor;
	uint8_t  major;
	uint32_t git_hash;
	uint32_t entries_end;
};

struct mali_g710_fw_entry {
	uint8_t  type;
	uint8_t  size;
	uint16_t flags;
	uint32_t offset;       /* byte offset of entry header inside firmware image */
	uint32_t payload_off;  /* offset + 4 */
	uint32_t payload_len;  /* size - 4 */
};

struct mali_g710_fw_iface {
	uint32_t flags;
	uint32_t va_start;
	uint32_t va_end;
	uint32_t data_start;
	uint32_t data_end;
	uint32_t va_size;
	uint32_t data_size;
	uint8_t  cache_mode;
	bool     is_protected;
};

static inline uint32_t
mali_g710_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline bool
mali_g710_fw_parse_header(const uint8_t *fw, size_t fw_size, struct mali_g710_fw_header *out)
{
	if (fw == NULL || out == NULL || fw_size < MALI_FW_HEADER_SIZE) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->magic       = mali_g710_le32(fw + 0x00u);
	out->minor       = fw[0x04u];
	out->major       = fw[0x05u];
	out->git_hash    = mali_g710_le32(fw + 0x08u);
	out->entries_end = mali_g710_le32(fw + 0x10u);

	if (out->magic != MALI_FW_MAGIC) {
		return false;
	}
	if (out->major != 0u || out->minor < 2u || out->minor > 4u) {
		return false;
	}
	if (out->entries_end < MALI_FW_HEADER_SIZE || out->entries_end > fw_size) {
		return false;
	}
	return true;
}

static inline bool
mali_g710_fw_next_entry(const uint8_t *fw, uint32_t entries_end, uint32_t *cursor,
    struct mali_g710_fw_entry *out)
{
	if (fw == NULL || cursor == NULL || out == NULL) {
		return false;
	}
	uint32_t off = *cursor;
	if (off < MALI_FW_HEADER_SIZE || off >= entries_end || entries_end - off < 4u) {
		return false;
	}
	uint32_t hdr = mali_g710_le32(fw + off);
	uint8_t  sz  = (uint8_t)((hdr >> 8) & 0xFFu);
	if (sz < 4u || (uint32_t)sz > entries_end - off) {
		return false;
	}
	out->type        = (uint8_t)(hdr & 0xFFu);
	out->size        = sz;
	out->flags       = (uint16_t)((hdr >> 16) & 0xFFFFu);
	out->offset      = off;
	out->payload_off = off + 4u;
	out->payload_len = (uint32_t)sz - 4u;
	*cursor          = off + (uint32_t)sz;
	return true;
}

static inline bool
mali_g710_fw_decode_iface(const uint8_t *fw, size_t fw_size,
    const struct mali_g710_fw_entry *ent, struct mali_g710_fw_iface *out)
{
	if (fw == NULL || ent == NULL || out == NULL || ent->type != MALI_FW_ENTRY_IFACE ||
	    ent->payload_len < 20u) {
		return false;
	}
	const uint8_t *p = fw + ent->payload_off;
	out->flags        = mali_g710_le32(p + 0u);
	out->va_start     = mali_g710_le32(p + 4u);
	out->va_end       = mali_g710_le32(p + 8u);
	out->data_start   = mali_g710_le32(p + 12u);
	out->data_end     = mali_g710_le32(p + 16u);
	out->cache_mode   = (uint8_t)MALI_FW_IF_CACHE(out->flags);
	out->is_protected = ((out->flags & MALI_FW_IF_PROTECTED) != 0u);

	if (out->va_end < out->va_start || out->data_end < out->data_start ||
	    out->data_end > fw_size || ((out->va_start | out->va_end) & (MALI_GPU_PAGE_SIZE - 1u)) != 0u) {
		return false;
	}
	out->va_size   = out->va_end - out->va_start;
	out->data_size = out->data_end - out->data_start;
	if (!out->is_protected && out->data_size > out->va_size) {
		return false;
	}
	return true;
}

/* ==========================================================================
 * 2. Bitfield & Hardware Feature Decoders
 * ========================================================================== */

static inline uint32_t
mali_g710_popcount32(uint32_t v)
{
	uint32_t c = 0u;
	while (v != 0u) {
		v &= (v - 1u);
		c++;
	}
	return c;
}

static inline uint32_t
mali_g710_popcount64(uint64_t v)
{
	return mali_g710_popcount32((uint32_t)v) + mali_g710_popcount32((uint32_t)(v >> 32));
}

struct mali_g710_gpu_id {
	uint32_t raw;
	uint8_t  arch_major;     /* bits [31:28] (10 = Valhall 3rd gen / G710) */
	uint8_t  arch_minor;     /* bits [27:24] (8 = Odin / G710) */
	uint8_t  arch_rev;       /* bits [23:20] */
	uint8_t  product_major;  /* bits [19:16] (2 = Mali-G710, 7 = Mali-G610) */
	uint16_t product_id;     /* bits [31:16] (e.g. 0xA862 on GS201 Mali-G710) */
	uint8_t  version_major;  /* bits [15:12] (rX) */
	uint8_t  version_minor;  /* bits [11:4]  (pY) */
	uint8_t  version_status; /* bits [3:0] */
	bool     is_csf;         /* arch_major >= 10 && arch_major < 15 */
};

static inline void
mali_g710_decode_gpu_id(uint32_t raw, struct mali_g710_gpu_id *out)
{
	if (out == NULL) {
		return;
	}
	out->raw            = raw;
	out->arch_major     = (uint8_t)((raw >> 28) & 0x0Fu);
	out->arch_minor     = (uint8_t)((raw >> 24) & 0x0Fu);
	out->arch_rev       = (uint8_t)((raw >> 20) & 0x0Fu);
	out->product_major  = (uint8_t)((raw >> 16) & 0x0Fu);
	out->product_id     = (uint16_t)((raw >> 16) & 0xFFFFu);
	out->version_major  = (uint8_t)((raw >> 12) & 0x0Fu);
	out->version_minor  = (uint8_t)((raw >> 4) & 0xFFu);
	out->version_status = (uint8_t)(raw & 0x0Fu);
	out->is_csf         = (out->arch_major >= 10u && out->arch_major < 15u);
}

static inline const char *
mali_g710_product_name(const struct mali_g710_gpu_id *id)
{
	if (id == NULL || id->raw == 0u || id->raw == 0xFFFFFFFFu) {
		return "Mali-Unknown";
	}
	if (id->arch_major == 10u) {
		if (id->arch_minor == 8u) {
			if (id->product_major == 2u) {
				return "Mali-G710";
			}
			if (id->product_major == 7u) {
				return "Mali-G610";
			}
		} else if (id->arch_minor == 10u) {
			if (id->product_major == 4u) {
				return "Mali-G510";
			}
			if (id->product_major == 3u) {
				return "Mali-G310";
			}
		}
		return "Mali-Valhall-v10";
	}
	if (id->arch_major == 11u && id->arch_minor == 8u) {
		if (id->product_major == 2u) {
			return "Mali-G715";
		}
		if (id->product_major == 7u) {
			return "Mali-G615";
		}
	}
	if (id->arch_major == 12u && id->arch_minor == 8u) {
		return "Mali-G720";
	}
	if (id->arch_major >= 10u) {
		return "Mali-Valhall";
	}
	return "Mali-Legacy";
}

struct mali_g710_csf_id {
	uint32_t raw;
	uint8_t  csh_major; /* bits [31:26] */
	uint8_t  csh_minor; /* bits [25:20] */
	uint8_t  csh_rev;   /* bits [19:16] */
	uint8_t  mcu_major; /* bits [15:10] */
	uint8_t  mcu_minor; /* bits [9:4] */
	uint8_t  mcu_rev;   /* bits [3:0] */
};

static inline void
mali_g710_decode_csf_id(uint32_t raw, struct mali_g710_csf_id *out)
{
	if (out == NULL) {
		return;
	}
	out->raw       = raw;
	out->csh_major = (uint8_t)((raw >> 26) & 0x3Fu);
	out->csh_minor = (uint8_t)((raw >> 20) & 0x3Fu);
	out->csh_rev   = (uint8_t)((raw >> 16) & 0x0Fu);
	out->mcu_major = (uint8_t)((raw >> 10) & 0x3Fu);
	out->mcu_minor = (uint8_t)((raw >> 4) & 0x3Fu);
	out->mcu_rev   = (uint8_t)(raw & 0x0Fu);
}

struct mali_g710_l2_info {
	uint32_t raw;
	uint32_t line_size_bytes;
	uint32_t associativity;
	uint32_t slice_size_bytes;
	uint32_t bus_width_bits;
	uint32_t slice_count;
	uint64_t total_size_bytes;
};

static inline void
mali_g710_decode_l2_features(uint32_t l2_features, uint64_t l2_present,
    uint32_t mem_features, struct mali_g710_l2_info *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->raw = l2_features;

	uint32_t line_log2  = l2_features & 0xFFu;
	uint32_t assoc_log2 = (l2_features >> 8) & 0xFFu;
	uint32_t size_log2  = (l2_features >> 16) & 0xFFu;
	uint32_t bus_log2   = (l2_features >> 24) & 0xFFu;

	if (line_log2 <= 16u) {
		out->line_size_bytes = 1u << line_log2;
	}
	if (assoc_log2 <= 16u) {
		out->associativity = 1u << assoc_log2;
	}
	if (size_log2 >= 10u && size_log2 <= 30u) {
		out->slice_size_bytes = 1u << size_log2;
	}
	if (bus_log2 <= 16u) {
		out->bus_width_bits = 1u << bus_log2;
	}

	uint32_t slices = mali_g710_popcount64(l2_present);
	if (slices == 0u && mem_features != 0u) {
		slices = ((mem_features >> 8) & 0x0Fu) + 1u;
	}
	out->slice_count      = slices;
	out->total_size_bytes = (uint64_t)out->slice_size_bytes * (uint64_t)slices;
}

struct mali_g710_mmu_info {
	uint32_t raw;
	uint8_t  va_bits;
	uint8_t  pa_bits;
	uint32_t as_present;
	uint32_t as_count;
};

static inline void
mali_g710_decode_mmu(uint32_t mmu_features, uint32_t as_present,
    struct mali_g710_mmu_info *out)
{
	if (out == NULL) {
		return;
	}
	out->raw        = mmu_features;
	out->va_bits    = (uint8_t)(mmu_features & 0xFFu);
	out->pa_bits    = (uint8_t)((mmu_features >> 8) & 0xFFu);
	out->as_present = as_present;
	out->as_count   = mali_g710_popcount32(as_present);
}

struct mali_g710_tiler_info {
	uint32_t raw;
	uint32_t max_bin_size_bytes;
	uint32_t max_active_levels;
};

static inline void
mali_g710_decode_tiler_features(uint32_t raw, struct mali_g710_tiler_info *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->raw = raw;
	uint32_t bin_log2 = raw & 0x3Fu;
	if (bin_log2 <= 30u) {
		out->max_bin_size_bytes = 1u << bin_log2;
	}
	out->max_active_levels = (raw >> 8) & 0x0Fu;
}

struct mali_g710_thread_info {
	uint32_t raw;
	uint16_t max_registers;
	uint8_t  max_task_queue;
	uint8_t  max_tg_split;
	uint8_t  impl_tech;
	uint32_t max_threads;
	uint32_t max_workgroup_size;
	uint32_t max_barrier_size;
};

static inline void
mali_g710_decode_thread_features(uint32_t raw, uint32_t max_threads,
    uint32_t max_wg, uint32_t max_barrier, struct mali_g710_thread_info *out)
{
	if (out == NULL) {
		return;
	}
	out->raw                = raw;
	out->max_registers      = (uint16_t)(raw & 0xFFFFu);
	out->max_task_queue     = (uint8_t)((raw >> 16) & 0xFFu);
	out->max_tg_split       = (uint8_t)((raw >> 24) & 0x3Fu);
	out->impl_tech          = (uint8_t)((raw >> 30) & 0x03u);
	out->max_threads        = max_threads;
	out->max_workgroup_size = max_wg;
	out->max_barrier_size   = max_barrier;
}

/* ==========================================================================
 * 3. Dynamic FDT Discovery (Zero Hardcoded Board Addresses)
 * ========================================================================== */

#define MALI_G710_COMPAT_MAX 48u

struct mali_g710_fdt_info {
	bool     found;
	uint64_t gpu_pa;
	uint64_t gpu_size;

	/* GIC INTIDs (SPI + 32); 0 if absent in FDT */
	uint32_t irq_job;
	uint32_t irq_mmu;
	uint32_t irq_gpu;

	/* Exynos PMU power-domain safety gate (discovered dynamically from FDT) */
	bool     pd_required;
	bool     has_pd_g3d;
	uint64_t pd_g3d_pa;
	uint64_t pd_g3d_size;
	bool     has_pd_emb_g3d;
	uint64_t pd_emb_g3d_pa;
	uint64_t pd_emb_g3d_size;
	uint32_t pmu_status_reg_off; /* optional DT `gpu_pmu_status_reg_offset` */
	uint32_t pmu_pwr_mask;       /* DT `gpu_pmu_status_local_pwr_mask` (default 1) */

	/* Optional DT `l2-hash-values` (zuma/GS301 only; absent on GS201 so left untouched) */
	bool     has_l2_hash;
	uint32_t l2_hash_values[3];

	/* Optional GS201 DVFS / clock metadata from DT */
	uint32_t gpu0_cmu_cal_id;
	uint32_t gpu1_cmu_cal_id;
	uint32_t dvfs_max_freq_khz;
	uint32_t dvfs_min_freq_khz;

	char     compat[MALI_G710_COMPAT_MAX];
};

static inline void
mali_g710_copy_str(char *dst, size_t cap, const char *src)
{
	if (dst == NULL || cap == 0u) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t i = 0u;
	while (i + 1u < cap && src[i] != '\0') {
		dst[i] = src[i];
		i++;
	}
	dst[i] = '\0';
}

static inline bool
mali_g710_name_has_prefix_ci(const char *s, const char *prefix)
{
	if (s == NULL || prefix == NULL) {
		return false;
	}
	while (*prefix != '\0') {
		char a = *s++;
		char b = *prefix++;
		if (a >= 'A' && a <= 'Z') {
			a = (char)(a - 'A' + 'a');
		}
		if (b >= 'A' && b <= 'Z') {
			b = (char)(b - 'A' + 'a');
		}
		if (a != b) {
			return false;
		}
	}
	return true;
}

static inline void
mali_g710_record_pd_node(nami_fdt_node_t pd_node, const char *pd_name,
    struct mali_g710_fdt_info *out)
{
	if (pd_node == NAMI_FDT_NODE_INVALID || out == NULL) {
		return;
	}
	uint64_t pa = 0u, sz = 0u;
	if (!nami_fdt_get_reg(pd_node, 0u, &pa, &sz) || pa == 0u) {
		return;
	}
	if (sz < 0x08u) {
		sz = 0x20u;
	}

	const char *node_name = nami_fdt_node_name(pd_node);
	bool is_emb = false;
	bool is_top = false;

	if (pd_name != NULL && strcmp(pd_name, "cores") == 0) {
		is_emb = true;
	} else if (pd_name != NULL && strcmp(pd_name, "top") == 0) {
		is_top = true;
	} else if (node_name != NULL && mali_g710_name_has_prefix_ci(node_name, "pd-embedded_g3d")) {
		is_emb = true;
	} else if (node_name != NULL && mali_g710_name_has_prefix_ci(node_name, "pd-g3d")) {
		is_top = true;
	} else if (!out->has_pd_g3d) {
		is_top = true;
	} else if (!out->has_pd_emb_g3d) {
		is_emb = true;
	}

	if (is_emb && !out->has_pd_emb_g3d) {
		out->has_pd_emb_g3d  = true;
		out->pd_emb_g3d_pa   = pa;
		out->pd_emb_g3d_size = sz;
	} else if (is_top && !out->has_pd_g3d) {
		out->has_pd_g3d  = true;
		out->pd_g3d_pa   = pa;
		out->pd_g3d_size = sz;
	}

	/* Follow parent power-domain link (e.g. pd-embedded_g3d -> pd-g3d) if top PD not yet set. */
	if (!out->has_pd_g3d) {
		uint32_t parent_ph = 0u;
		if (nami_fdt_get_u32_index(pd_node, "power-domains", 0u, &parent_ph) && parent_ph != 0u) {
			nami_fdt_node_t parent_pd = nami_fdt_find_phandle(parent_ph);
			if (parent_pd != NAMI_FDT_NODE_INVALID && parent_pd != pd_node) {
				uint64_t ppa = 0u, psz = 0u;
				if (nami_fdt_get_reg(parent_pd, 0u, &ppa, &psz) && ppa != 0u) {
					out->has_pd_g3d  = true;
					out->pd_g3d_pa   = ppa;
					out->pd_g3d_size = (psz >= 0x08u) ? psz : 0x20u;
				}
			}
		}
	}
}

static inline const char *
mali_g710_stringlist_at(nami_fdt_node_t node, const char *prop_name, uint32_t index)
{
	uint32_t len = 0u;
	const char *p = (const char *)nami_fdt_get_prop(node, prop_name, &len);
	if (p == NULL || len == 0u) {
		return NULL;
	}
	uint32_t cur = 0u;
	uint32_t pos = 0u;
	while (pos < len) {
		const char *s = p + pos;
		uint32_t slen = 0u;
		while (pos + slen < len && s[slen] != '\0') {
			slen++;
		}
		if (pos + slen >= len) {
			return NULL;
		}
		if (cur == index) {
			return s;
		}
		cur++;
		pos += slen + 1u;
	}
	return NULL;
}

static inline bool
mali_g710_get_irq_any(nami_fdt_node_t node, const char *n0, const char *n1,
    const char *n2, uint32_t fallback_idx, uint32_t *out_intid)
{
	if (out_intid == NULL) {
		return false;
	}
	if (n0 != NULL && nami_fdt_get_irq_by_name(node, n0, out_intid)) {
		return true;
	}
	if (n1 != NULL && nami_fdt_get_irq_by_name(node, n1, out_intid)) {
		return true;
	}
	if (n2 != NULL && nami_fdt_get_irq_by_name(node, n2, out_intid)) {
		return true;
	}
	return nami_fdt_get_irq(node, fallback_idx, out_intid);
}

/*
 * Discover a Mali Valhall / CSF GPU node from live FDT.
 * Matches `arm,mali-valhall-csf`, `arm,mali-g710`, or `arm,malit6xx`.
 * Returns true if a valid enabled Mali node with MMIO `reg` was found.
 */
static inline bool
mali_g710_discover_fdt(struct mali_g710_fdt_info *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (!nami_fdt_available()) {
		return false;
	}

	static const char *const k_compats[] = {
		"arm,mali-valhall-csf",
		"arm,mali-g710",
		"arm,malit6xx",
	};

	nami_fdt_node_t gpu_node = NAMI_FDT_NODE_INVALID;
	const char *matched_compat = NULL;

	for (size_t c = 0u; c < sizeof(k_compats) / sizeof(k_compats[0]); c++) {
		nami_fdt_node_t n = NAMI_FDT_NODE_INVALID;
		while ((n = nami_fdt_find_compatible(n, k_compats[c])) != NAMI_FDT_NODE_INVALID) {
			if (!nami_fdt_node_enabled(n)) {
				continue;
			}
			uint64_t pa = 0u, sz = 0u;
			if (nami_fdt_get_reg(n, 0u, &pa, &sz) && pa != 0u &&
			    sz >= MALI_GPU_CTRL_PAGE_SIZE) {
				gpu_node       = n;
				matched_compat = k_compats[c];
				out->gpu_pa    = pa;
				out->gpu_size  = sz;
				break;
			}
		}
		if (gpu_node != NAMI_FDT_NODE_INVALID) {
			break;
		}
	}

	if (gpu_node == NAMI_FDT_NODE_INVALID) {
		return false;
	}

	out->found = true;
	mali_g710_copy_str(out->compat, sizeof(out->compat), matched_compat);

	/* Discover the 3 GIC SPI INTIDs (JOB, MMU, GPU). */
	(void)mali_g710_get_irq_any(gpu_node, "JOB", "gpu_job", "job", 0u, &out->irq_job);
	(void)mali_g710_get_irq_any(gpu_node, "MMU", "gpu_mmu", "mmu", 1u, &out->irq_mmu);
	(void)mali_g710_get_irq_any(gpu_node, "GPU", "gpu_gpu", "gpu", 2u, &out->irq_gpu);

	/* Optional L2 slice hash override (present on zuma/GS301, absent on GS201). */
	if (nami_fdt_u32_count(gpu_node, "l2-hash-values") >= 3u) {
		uint32_t h0 = 0u, h1 = 0u, h2 = 0u;
		if (nami_fdt_get_u32_index(gpu_node, "l2-hash-values", 0u, &h0) &&
		    nami_fdt_get_u32_index(gpu_node, "l2-hash-values", 1u, &h1) &&
		    nami_fdt_get_u32_index(gpu_node, "l2-hash-values", 2u, &h2)) {
			out->has_l2_hash       = true;
			out->l2_hash_values[0] = h0;
			out->l2_hash_values[1] = h1;
			out->l2_hash_values[2] = h2;
		}
	}

	/* Optional Exynos PMU / DVFS metadata properties. */
	out->pmu_pwr_mask = MALI_EXYNOS_PD_DEFAULT_PWR_MASK;
	uint32_t mask_v = 0u;
	if (nami_fdt_get_u32(gpu_node, "gpu_pmu_status_local_pwr_mask", &mask_v) && mask_v != 0u) {
		out->pmu_pwr_mask = mask_v;
		out->pd_required  = true;
	}
	if (nami_fdt_get_u32(gpu_node, "gpu_pmu_status_reg_offset", &out->pmu_status_reg_off)) {
		out->pd_required = true;
	}
	const char *genpd_name = nami_fdt_get_string(gpu_node, "g3d_genpd_name");
	if (genpd_name != NULL && genpd_name[0] != '\0') {
		out->pd_required = true;
	}
	(void)nami_fdt_get_u32(gpu_node, "gpu0_cmu_cal_id", &out->gpu0_cmu_cal_id);
	(void)nami_fdt_get_u32(gpu_node, "gpu1_cmu_cal_id", &out->gpu1_cmu_cal_id);
	(void)nami_fdt_get_u32(gpu_node, "gpu_dvfs_max_freq", &out->dvfs_max_freq_khz);
	(void)nami_fdt_get_u32(gpu_node, "gpu_dvfs_min_freq", &out->dvfs_min_freq_khz);

	/* Resolve `power-domains` phandle list respecting each provider's `#power-domain-cells`. */
	uint32_t ncells = nami_fdt_u32_count(gpu_node, "power-domains");
	if (ncells > 0u) {
		out->pd_required = true;
		uint32_t idx = 0u;
		uint32_t pd_idx = 0u;
		while (idx < ncells && pd_idx < 8u) {
			uint32_t ph = 0u;
			if (!nami_fdt_get_u32_index(gpu_node, "power-domains", idx, &ph)) {
				break;
			}
			idx++;
			nami_fdt_node_t pd_node = (ph != 0u) ? nami_fdt_find_phandle(ph) : NAMI_FDT_NODE_INVALID;
			uint32_t arg_cells = 0u;
			if (pd_node != NAMI_FDT_NODE_INVALID) {
				(void)nami_fdt_get_u32(pd_node, "#power-domain-cells", &arg_cells);
				if (arg_cells > 4u) {
					arg_cells = 0u;
				}
				const char *pname = mali_g710_stringlist_at(gpu_node, "power-domain-names", pd_idx);
				if (nami_fdt_node_enabled(pd_node)) {
					mali_g710_record_pd_node(pd_node, pname, out);
				}
			}
			idx += arg_cells;
			pd_idx++;
		}
	}

	/* Fallback lookup by Exynos PD node names when DT marks G3D PD required. */
	if (out->pd_required && !out->has_pd_g3d) {
		nami_fdt_node_t pd_top = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, "pd-g3d");
		if (pd_top != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(pd_top)) {
			mali_g710_record_pd_node(pd_top, "top", out);
		}
	}
	if (out->pd_required && !out->has_pd_emb_g3d) {
		const char *want_emb = (genpd_name != NULL && genpd_name[0] != '\0')
		    ? genpd_name : "pd-embedded_g3d";
		nami_fdt_node_t pd_emb = nami_fdt_find_by_name_prefix(NAMI_FDT_NODE_INVALID, want_emb);
		if (pd_emb != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(pd_emb)) {
			mali_g710_record_pd_node(pd_emb, "cores", out);
		}
	}

	return true;
}

/* ==========================================================================
 * 4. PMU-Guarded Read-Only Hardware Probe (Mockable for Host Unit Tests)
 * ========================================================================== */

enum mali_g710_io_space {
	MALI_G710_SPACE_PD_G3D = 0u,
	MALI_G710_SPACE_PD_EMB = 1u,
	MALI_G710_SPACE_GPU    = 2u,
};

struct mali_g710_io_ops {
	uint32_t (*rd32)(void *ctx, uint32_t space, uint32_t off);
};

enum mali_g710_probe_state {
	MALI_G710_STATE_ABSENT     = 0u,
	MALI_G710_STATE_DISABLED   = 1u,
	MALI_G710_STATE_PD_OFF     = 2u,
	MALI_G710_STATE_PD_UNKNOWN = 3u,
	MALI_G710_STATE_MAP_FAILED = 4u,
	MALI_G710_STATE_PROBED     = 5u,
	MALI_G710_STATE_BAD_ID     = 6u,
};

static inline const char *
mali_g710_state_name(enum mali_g710_probe_state st)
{
	switch (st) {
	case MALI_G710_STATE_ABSENT:     return "absent";
	case MALI_G710_STATE_DISABLED:   return "disabled";
	case MALI_G710_STATE_PD_OFF:     return "pd_off";
	case MALI_G710_STATE_PD_UNKNOWN: return "pd_unknown";
	case MALI_G710_STATE_MAP_FAILED: return "map_failed";
	case MALI_G710_STATE_PROBED:     return "probed";
	case MALI_G710_STATE_BAD_ID:     return "bad_id";
	default:                         return "unknown";
	}
}

struct mali_g710_hw_probe {
	enum mali_g710_probe_state state;

	/* Power-domain status (read BEFORE any GPU MMIO access) */
	uint32_t pd_g3d_status;
	uint32_t pd_emb_status;
	bool     pd_g3d_on;
	bool     pd_emb_on;

	/* Raw 32-bit GPU control registers */
	uint32_t gpu_id;
	uint32_t csf_id;
	uint32_t l2_features;
	uint32_t core_features;
	uint32_t tiler_features;
	uint32_t mem_features;
	uint32_t mmu_features;
	uint32_t as_present;
	uint32_t thread_features;
	uint32_t thread_max_threads;
	uint32_t thread_max_workgroup;
	uint32_t thread_max_barrier;
	uint32_t gpu_status;
	uint32_t gpu_irq_rawstat;
	uint32_t gpu_irq_mask;
	uint32_t gpu_irq_status;
	uint32_t coherency_features;
	uint32_t coherency_enable;
	uint32_t mcu_status;

	/* Raw 64-bit core present/ready bitmasks */
	uint64_t shader_present;
	uint64_t tiler_present;
	uint64_t l2_present;
	uint64_t shader_ready;
	uint64_t tiler_ready;
	uint64_t l2_ready;

	/* Decoded feature structures */
	struct mali_g710_gpu_id      id;
	struct mali_g710_csf_id      csf;
	struct mali_g710_l2_info     l2;
	struct mali_g710_mmu_info    mmu;
	struct mali_g710_tiler_info  tiler;
	struct mali_g710_thread_info thread;

	uint32_t shader_core_count;
	uint32_t tiler_core_count;
	uint32_t l2_slice_count;
};

static inline uint64_t
mali_g710_rd64(const struct mali_g710_io_ops *io, void *ctx, uint32_t off_lo)
{
	uint32_t lo = io->rd32(ctx, MALI_G710_SPACE_GPU, off_lo);
	uint32_t hi = io->rd32(ctx, MALI_G710_SPACE_GPU, off_lo + 4u);
	return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/*
 * Step 1 (CRITICAL AXI SAFETY): Check Exynos G3D power domains (`pd-g3d` +0x04
 * and `pd-embedded_g3d` +0x04) BEFORE mapping or reading ANY GPU MMIO register.
 *
 * Returns true ONLY when it is safe to access GPU MMIO. If either PD is off or
 * required PDs are missing, sets `out->state` to PD_OFF / PD_UNKNOWN and
 * returns false without issuing a single read to MALI_G710_SPACE_GPU.
 */
static inline bool
mali_g710_check_power_domains(const struct mali_g710_io_ops *io, void *ctx,
    const struct mali_g710_fdt_info *fdt, struct mali_g710_hw_probe *out)
{
	if (io == NULL || io->rd32 == NULL || fdt == NULL || out == NULL || !fdt->found) {
		return false;
	}

	uint32_t pwr_mask = fdt->pmu_pwr_mask ? fdt->pmu_pwr_mask : MALI_EXYNOS_PD_DEFAULT_PWR_MASK;

	if (fdt->pd_required && !fdt->has_pd_g3d && !fdt->has_pd_emb_g3d) {
		out->pd_g3d_status = 0u;
		out->pd_emb_status = 0u;
		out->pd_g3d_on     = false;
		out->pd_emb_on     = false;
		out->state         = MALI_G710_STATE_PD_UNKNOWN;
		return false;
	}

	if (fdt->has_pd_g3d) {
		out->pd_g3d_status = io->rd32(ctx, MALI_G710_SPACE_PD_G3D, MALI_EXYNOS_PD_STATUS_OFF);
		out->pd_g3d_on     = ((out->pd_g3d_status & pwr_mask) == pwr_mask);
	} else {
		out->pd_g3d_status = 0u;
		out->pd_g3d_on     = !fdt->pd_required;
	}

	if (fdt->has_pd_emb_g3d) {
		out->pd_emb_status = io->rd32(ctx, MALI_G710_SPACE_PD_EMB, MALI_EXYNOS_PD_STATUS_OFF);
		out->pd_emb_on     = ((out->pd_emb_status & pwr_mask) == pwr_mask);
	} else {
		out->pd_emb_status = 0u;
		out->pd_emb_on     = !fdt->pd_required;
	}

	if ((fdt->has_pd_g3d && !out->pd_g3d_on) || (fdt->has_pd_emb_g3d && !out->pd_emb_on)) {
		out->state = MALI_G710_STATE_PD_OFF;
		return false;
	}
	if (fdt->pd_required && (!out->pd_g3d_on || !out->pd_emb_on)) {
		out->state = MALI_G710_STATE_PD_UNKNOWN;
		return false;
	}
	return true;
}

/*
 * Step 2: Read-only GPU identification & feature register probe.
 * Caller MUST have already verified `mali_g710_check_power_domains()` returned true
 * (or call `mali_g710_probe_hw()` which enforces the PD gate unconditionally).
 */
static inline bool
mali_g710_probe_gpu_regs(const struct mali_g710_io_ops *io, void *ctx,
    struct mali_g710_hw_probe *out)
{
	if (io == NULL || io->rd32 == NULL || out == NULL) {
		return false;
	}

	uint32_t gpu_id = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_ID);
	out->gpu_id = gpu_id;
	mali_g710_decode_gpu_id(gpu_id, &out->id);

	if (gpu_id == 0u || gpu_id == 0xFFFFFFFFu) {
		out->state = MALI_G710_STATE_BAD_ID;
		return false;
	}

	out->l2_features          = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_L2_FEATURES);
	out->core_features        = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_CORE_FEATURES);
	out->tiler_features       = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_TILER_FEATURES);
	out->mem_features         = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_MEM_FEATURES);
	out->mmu_features         = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_MMU_FEATURES);
	out->as_present           = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_AS_PRESENT);
	out->csf_id               = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_CSF_ID);

	out->gpu_irq_rawstat      = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_IRQ_RAWSTAT);
	out->gpu_irq_mask         = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_IRQ_MASK);
	out->gpu_irq_status       = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_IRQ_STATUS);
	out->gpu_status           = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_GPU_STATUS);

	out->thread_max_threads   = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_THREAD_MAX_THREADS);
	out->thread_max_workgroup = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_THREAD_MAX_WORKGROUP_SIZE);
	out->thread_max_barrier   = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_THREAD_MAX_BARRIER_SIZE);
	out->thread_features      = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_THREAD_FEATURES);

	out->shader_present       = mali_g710_rd64(io, ctx, MALI_REG_SHADER_PRESENT_LO);
	out->tiler_present        = mali_g710_rd64(io, ctx, MALI_REG_TILER_PRESENT_LO);
	out->l2_present           = mali_g710_rd64(io, ctx, MALI_REG_L2_PRESENT_LO);
	out->shader_ready         = mali_g710_rd64(io, ctx, MALI_REG_SHADER_READY_LO);
	out->tiler_ready          = mali_g710_rd64(io, ctx, MALI_REG_TILER_READY_LO);
	out->l2_ready             = mali_g710_rd64(io, ctx, MALI_REG_L2_READY_LO);

	out->coherency_features   = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_COHERENCY_FEATURES);
	out->coherency_enable     = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_COHERENCY_ENABLE);
	out->mcu_status           = io->rd32(ctx, MALI_G710_SPACE_GPU, MALI_REG_MCU_STATUS);

	mali_g710_decode_csf_id(out->csf_id, &out->csf);
	mali_g710_decode_l2_features(out->l2_features, out->l2_present, out->mem_features, &out->l2);
	mali_g710_decode_mmu(out->mmu_features, out->as_present, &out->mmu);
	mali_g710_decode_tiler_features(out->tiler_features, &out->tiler);
	mali_g710_decode_thread_features(out->thread_features, out->thread_max_threads,
	    out->thread_max_workgroup, out->thread_max_barrier, &out->thread);

	out->shader_core_count = mali_g710_popcount64(out->shader_present);
	out->tiler_core_count  = mali_g710_popcount64(out->tiler_present);
	out->l2_slice_count    = out->l2.slice_count;

	out->state = MALI_G710_STATE_PROBED;
	return true;
}

/* Full PMU-guarded probe: checks G3D PDs first and guarantees ZERO GPU MMIO reads if off. */
static inline bool
mali_g710_probe_hw(const struct mali_g710_io_ops *io, void *ctx,
    const struct mali_g710_fdt_info *fdt, struct mali_g710_hw_probe *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	if (fdt == NULL || !fdt->found) {
		out->state = MALI_G710_STATE_ABSENT;
		return false;
	}
	if (!mali_g710_check_power_domains(io, ctx, fdt, out)) {
		return false;
	}
	return mali_g710_probe_gpu_regs(io, ctx, out);
}

/* ==========================================================================
 * 7. Advertised Valhall v10 Capabilities & DMA Pool Policy Constants
 * ========================================================================== */

/*
 * ARM Mali Valhall v10 (Mali-G710) has 1x and 4x MSAA sample patterns only
 * (no 2x hardware sample pattern; NamiMetalMali refuses 2x draws).
 */
#define MALI_G710_SAMPLE_COUNT_MASK          ((1u << 1) | (1u << 4))

/*
 * GS201 (`cheetah`) DMA pool defaults:
 *   - 768 MiB total budget (out of 6.23 GiB usable RAM), 512 MiB pre-allocated
 *     at early boot in 64 MiB slabs before userland fragments physical pages so
 *     18-36 MiB 1440x3120 render targets fit contiguously without runtime
 *     vm_page_find_contiguous() stalls.
 *   - 512 MiB per-client cap (clamped to pool_mb - reserve_mb) and 64 MiB
 *     compositor reserve.
 *   - 512 slab slots & up to 64 SG growth chunks to prevent spurious 0xe00002bd
 *     (kIOReturnNoMemory) refusals under late-uptime fragmentation.
 */
#define MALI_G710_POOL_DEFAULT_MB            768u
#define MALI_G710_POOL_PREALLOC_MB           512u
#define MALI_G710_POOL_MIN_MB                64u
#define MALI_G710_POOL_MAX_MB                1024u
#define MALI_G710_POOL_CLIENT_CAP_MB         512u
#define MALI_G710_POOL_RESERVE_MB            64u
#define MALI_G710_POOL_PREALLOC_SLAB         (64ULL << 20)
#define MALI_G710_POOL_SLAB_DEFAULT          (16ULL << 20)
#define MALI_G710_POOL_GROW_FLOOR            (256ULL << 10)
#define MALI_G710_POOL_MAX_SLABS             512u
#define MALI_G710_POOL_SG_GROW_TRIES         64u

static inline void
mali_g710_pool_compute_limits(uint32_t pool_mb_req, uint32_t prealloc_mb_req,
    uint32_t *pool_mb_out, uint32_t *prealloc_mb_out,
    uint32_t *client_cap_mb_out, uint32_t *reserve_mb_out)
{
	uint32_t pool_mb = pool_mb_req;
	if (pool_mb < MALI_G710_POOL_MIN_MB) {
		pool_mb = MALI_G710_POOL_MIN_MB;
	} else if (pool_mb > MALI_G710_POOL_MAX_MB) {
		pool_mb = MALI_G710_POOL_MAX_MB;
	}

	uint32_t reserve_mb = (pool_mb / 8u < MALI_G710_POOL_RESERVE_MB)
	    ? (pool_mb / 8u) : MALI_G710_POOL_RESERVE_MB;
	uint32_t max_client = (pool_mb > reserve_mb) ? (pool_mb - reserve_mb) : (pool_mb / 2u);
	uint32_t client_cap_mb = (max_client < MALI_G710_POOL_CLIENT_CAP_MB)
	    ? max_client : MALI_G710_POOL_CLIENT_CAP_MB;
	uint32_t prealloc_mb = (prealloc_mb_req > pool_mb) ? pool_mb : prealloc_mb_req;

	if (pool_mb_out != NULL) {
		*pool_mb_out = pool_mb;
	}
	if (prealloc_mb_out != NULL) {
		*prealloc_mb_out = prealloc_mb;
	}
	if (client_cap_mb_out != NULL) {
		*client_cap_mb_out = client_cap_mb;
	}
	if (reserve_mb_out != NULL) {
		*reserve_mb_out = reserve_mb;
	}
}

#ifdef __cplusplus
}
#endif

#endif /* !_MALI_G710_HW_H_ */
