/*
 * nami_fdt.h — Self-contained read-only Linux Flattened Device Tree (FDT) parser
 * and NamiOS hardware discovery primitives (SYS-13).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (no heap
 * allocation; safe to call during early boot in PE_init_platform(FALSE) before
 * arm_vm_init() as well as from post-VM drivers in qcom/ and periph/).
 *
 * Layering: lives in bsd/dev/nami/core/ and never names any qcom/ or periph/
 * driver symbols.
 */
#ifndef _NAMI_FDT_H_
#define _NAMI_FDT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Shim -> XNU FDT hand-off trailer placed immediately below shimlog
 * (at topOfKernelData - SHIMLOG_SIZE - sizeof(struct nami_fdt_handoff)).
 * Keeps boot_args ABI and SWEETSHL shimlog location completely unchanged.
 */
#define NAMI_FDT_HANDOFF_MAGIC   "NAMIFDT"
#define NAMI_FDT_HANDOFF_VERSION 1U
#define NAMI_FDT_MAX_SIZE        (2U * 1024U * 1024U)
#define NAMI_FDT_SHIMLOG_SIZE    0x10000ULL

struct nami_fdt_handoff {
	char     magic[8];      /* "NAMIFDT\0" */
	uint32_t version;       /* NAMI_FDT_HANDOFF_VERSION (1) */
	uint32_t fdt_size;      /* totalsize from FDT header */
	uint64_t fdt_pa;        /* physical address of copied FDT blob */
	uint64_t orig_fdt_pa;   /* original ABL x0 DTB physical address */
};

typedef int32_t nami_fdt_node_t;
#define NAMI_FDT_NODE_INVALID ((nami_fdt_node_t)-1)

struct nami_fdt_opp {
	uint64_t hz;
	uint32_t microvolt;
	uint32_t level;
};

/* --- Lifecycle & metadata --- */

/* Parse and index an FDT blob in memory (zero dynamic allocation). */
bool nami_fdt_init_blob(const void *blob, size_t max_len);

/* Clear all state (useful for host unit tests). */
void nami_fdt_reset(void);

#ifdef KERNEL
/*
 * Locate and validate the shim's NAMIFDT trailer below topOfKernelData.
 * When vm_ready is false (PE_init_platform(FALSE)), translates PAs via
 * (pa - boot_args->physBase + boot_args->virtBase); otherwise uses phystokv().
 */
bool nami_fdt_init_from_boot_args(const void *boot_args_ptr, bool vm_ready);

/* Update cached FDT pointer to permanent physmap VA via phystokv() after VM init. */
void nami_fdt_rebase_post_vm(void);
#endif

bool        nami_fdt_available(void);
uint32_t    nami_fdt_size(void);
uint64_t    nami_fdt_pa(void);
uint64_t    nami_fdt_orig_pa(void);
const char *nami_fdt_model(void);
const char *nami_fdt_compatible(void);

/* --- Tree traversal & lookup --- */

nami_fdt_node_t nami_fdt_root(void);
nami_fdt_node_t nami_fdt_parent(nami_fdt_node_t node);
nami_fdt_node_t nami_fdt_next_node(nami_fdt_node_t node, int *depth);
nami_fdt_node_t nami_fdt_first_child(nami_fdt_node_t parent);
nami_fdt_node_t nami_fdt_next_sibling(nami_fdt_node_t node);

const char *nami_fdt_node_name(nami_fdt_node_t node);
bool        nami_fdt_node_enabled(nami_fdt_node_t node);
bool        nami_fdt_node_is_compatible(nami_fdt_node_t node, const char *compat);
bool        nami_fdt_node_compatible_has_prefix(nami_fdt_node_t node, const char *prefix);
bool        nami_fdt_node_compatible_contains(nami_fdt_node_t node, const char *substr);
bool        nami_fdt_node_name_has_prefix(nami_fdt_node_t node, const char *prefix);

nami_fdt_node_t nami_fdt_find_path(const char *path);
nami_fdt_node_t nami_fdt_find_phandle(uint32_t phandle);
nami_fdt_node_t nami_fdt_find_alias(const char *alias);
nami_fdt_node_t nami_fdt_find_compatible(nami_fdt_node_t start, const char *compat);
nami_fdt_node_t nami_fdt_find_by_name_prefix(nami_fdt_node_t start, const char *prefix);

/* --- Generic property readers --- */

const void *nami_fdt_get_prop(nami_fdt_node_t node, const char *name, uint32_t *out_len);
bool        nami_fdt_get_u32(nami_fdt_node_t node, const char *name, uint32_t *out);
bool        nami_fdt_get_u64(nami_fdt_node_t node, const char *name, uint64_t *out);
const char *nami_fdt_get_string(nami_fdt_node_t node, const char *name);
int         nami_fdt_stringlist_index(nami_fdt_node_t node, const char *prop_name, const char *want);
uint32_t    nami_fdt_u32_count(nami_fdt_node_t node, const char *name);
bool        nami_fdt_get_u32_index(nami_fdt_node_t node, const char *name, uint32_t index, uint32_t *out);

/* --- Hardware resource resolvers --- */

/* Read reg[index] translated through all ancestor `ranges` up to CPU PA. */
bool nami_fdt_get_reg(nami_fdt_node_t node, uint32_t index, uint64_t *out_pa, uint64_t *out_size);
/* Read reg[index] without parent `ranges` translation (I2C/SPI/SPMI child addr, or APR nodes). */
bool nami_fdt_get_reg_raw(nami_fdt_node_t node, uint32_t index, uint64_t *out_addr, uint64_t *out_size);
/* Read reg entry matching reg-names[i] == reg_name (translated). */
bool nami_fdt_get_reg_by_name(nami_fdt_node_t node, const char *reg_name, uint64_t *out_pa, uint64_t *out_size);
/* Read raw child bus address (I2C slave, SPI CS, SPMI SID, nvmem offset). */
bool nami_fdt_get_child_addr(nami_fdt_node_t node, uint32_t index, uint64_t *out_addr);

/*
 * Read IRQ[index] as a GIC INTID (SPI + 32).
 * Handles both `interrupts` (3-cell GIC SPI or 2-cell PDC via interrupt-parent)
 * and `interrupts-extended` (GIC SPI or Qualcomm PDC qcom,pdc-ranges).
 */
bool nami_fdt_get_irq(nami_fdt_node_t node, uint32_t index, uint32_t *out_intid);
bool nami_fdt_get_irq_by_name(nami_fdt_node_t node, const char *irq_name, uint32_t *out_intid);

/* Read iommus[index] as (sid, mask) + optional SMMU controller node, respecting #iommu-cells. */
bool nami_fdt_get_iommu(nami_fdt_node_t node, uint32_t index, uint32_t *out_sid, uint32_t *out_mask,
    nami_fdt_node_t *out_smmu);
uint32_t nami_fdt_get_iommu_count(nami_fdt_node_t node);

/* Resolve phandle at prop_name[index] (e.g. "memory-region") to its reg[0] (pa, size). */
bool nami_fdt_get_memory_region(nami_fdt_node_t node, const char *prop_name, uint32_t index,
    uint64_t *out_pa, uint64_t *out_size);

/* Resolve hwlocks[index] -> qcom,tcsr-mutex -> syscon to (base_pa, lock_pa). */
bool nami_fdt_get_hwlock(nami_fdt_node_t node, uint32_t index, uint64_t *out_base_pa, uint64_t *out_lock_pa);

/* Parse gpios / *-gpios[index] respecting controller #gpio-cells. */
bool nami_fdt_get_gpio(nami_fdt_node_t node, const char *prop_name, uint32_t index,
    nami_fdt_node_t *out_ctrl, uint32_t *out_pin, uint32_t *out_flags);

/* Resolve operating-points-v2 table referenced by node; returns number of OPPs written. */
uint32_t nami_fdt_get_opps(nami_fdt_node_t node, struct nami_fdt_opp *out_opps, uint32_t max_opps);

/*
 * Resolve a regulator supply phandle (e.g. "vdd-supply") on `node` to its RPMh/cmd-db
 * resource name (e.g. "ldoa5", "smpa4") and optional min/max microvolt bounds.
 * Supports both downstream Android DT (`qcom,resource-name` on node or parent) and
 * upstream Linux DT (`qcom,pmic-id` on parent + `ldo<N>`/`smps<N>`/`bob` child name).
 */
bool nami_fdt_get_regulator(nami_fdt_node_t node, const char *supply_prop,
    char *res_out, size_t res_cap, uint32_t *min_uv_out, uint32_t *max_uv_out);

/* Look up a regulator node in FDT by RPMh resource name and return its min/max microvolt bounds. */
bool nami_fdt_find_regulator(const char *res_name, uint32_t *min_uv_out, uint32_t *max_uv_out);

/* --- SYS-11 board schema resolvers (available when nami_board.h is included) --- */
#if defined(KERNEL) || defined(NAMI_FDT_WITH_BOARD_SCHEMA)
#ifdef KERNEL
#include <pexpert/arm64/nami_board.h>
#else
#include "nami_board.h"
#endif

bool nami_fdt_resolve_pa(nami_pa_id_t id, uint64_t *out_pa);
bool nami_fdt_resolve_irq(nami_irq_id_t id, uint32_t *out_intid);
bool nami_fdt_resolve_stream(nami_stream_id_t id, uint32_t *out_sid, uint32_t *out_mask);
#endif /* KERNEL || NAMI_FDT_WITH_BOARD_SCHEMA */

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_FDT_H_ */
