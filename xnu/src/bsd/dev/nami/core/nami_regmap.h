/*
 * nami_regmap.h — Bus-agnostic register map broker in core/ (SYS-79e).
 *
 * Replaces Qualcomm-SPMI-shaped `core/nami_pmic.h` with a vendor- and
 * bus-neutral register access abstraction backed by SPMI, I2C, SPI,
 * PMIC-Wrap, ACPM mailbox, or MMIO providers.
 *
 * Multi-instance providers register up to 32 regmaps keyed by FDT phandle
 * and/or canonical instance name (e.g. "qcom-spmi-sid0".."qcom-spmi-sid15"),
 * with a default fallback.
 *
 * Strictly additive in KPI ABI v2. Dual-compiles in XNU (KERNEL, C11 & C++20)
 * and standalone host unit tests (!KERNEL).
 */
#ifndef _NAMI_REGMAP_H_
#define _NAMI_REGMAP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_REGMAP_OPS_ABI_VERSION 1u

typedef struct nami_regmap nami_regmap_t;

/* Access flags for read/write/bulk/update_bits operations. */
#define NAMI_REGMAP_F_QUIET        (1u << 0) /* Suppress diagnostic write logging / quiet write */
#define NAMI_REGMAP_F_RAW_LOCK     (1u << 1) /* Caller already holds nami_regmap_lock() */

/* Range access permissions for nami_regmap_allow_range(). */
#define NAMI_REGMAP_PERM_READ        (1u << 0)
#define NAMI_REGMAP_PERM_WRITE       (1u << 1)
#define NAMI_REGMAP_PERM_WRITE_QUIET (1u << 2)

/*
 * Vendor-neutral register map provider operations table.
 *
 * `read` is required; `write`, `bulk_read`, `bulk_write`, `update_bits`,
 * `lock`, `unlock`, `allow_range`, `write_allowed`, and `set_write_allowed`
 * are optional (NULL falls back cleanly in core/nami_regmap.c).
 */
struct nami_regmap_ops {
	NAMI_ABI_HEADER;
	const char *name;
	uint32_t    reg_bits;  /* Address width: 8, 16, or 32 */
	uint32_t    val_bits;  /* Value width: 8, 16, or 32 */
	int  (*read)(void *ctx, uint32_t reg, uint32_t *val_out, uint32_t flags);
	int  (*write)(void *ctx, uint32_t reg, uint32_t val, uint32_t flags);
	int  (*bulk_read)(void *ctx, uint32_t reg, void *buf, size_t len, uint32_t flags);
	int  (*bulk_write)(void *ctx, uint32_t reg, const void *buf, size_t len, uint32_t flags);
	int  (*update_bits)(void *ctx, uint32_t reg, uint32_t mask, uint32_t val, uint32_t flags);
	int  (*lock)(void *ctx);
	void (*unlock)(void *ctx);
	int  (*allow_range)(void *ctx, uint32_t start_reg, uint32_t end_reg, uint32_t perms);
	bool (*write_allowed)(void *ctx);
	int  (*set_write_allowed)(void *ctx, bool allow);
};

int            nami_regmap_register(const struct nami_regmap_ops *ops, void *ctx,
                   uint32_t fdt_phandle);
int            nami_regmap_register_named(const struct nami_regmap_ops *ops, void *ctx,
                   uint32_t fdt_phandle, const char *instance_name);
nami_regmap_t *nami_regmap_find_by_phandle(uint32_t fdt_phandle);
nami_regmap_t *nami_regmap_find_by_name(const char *name);
nami_regmap_t *nami_regmap_default(void);
const char    *nami_regmap_name(const nami_regmap_t *rm);

int            nami_regmap_read(nami_regmap_t *rm, uint32_t reg, uint32_t *val_out);
int            nami_regmap_read_flags(nami_regmap_t *rm, uint32_t reg, uint32_t *val_out,
                   uint32_t flags);
int            nami_regmap_write(nami_regmap_t *rm, uint32_t reg, uint32_t val);
int            nami_regmap_write_flags(nami_regmap_t *rm, uint32_t reg, uint32_t val,
                   uint32_t flags);
int            nami_regmap_update_bits(nami_regmap_t *rm, uint32_t reg, uint32_t mask,
                   uint32_t val);
int            nami_regmap_update_bits_flags(nami_regmap_t *rm, uint32_t reg, uint32_t mask,
                   uint32_t val, uint32_t flags);
int            nami_regmap_bulk_read(nami_regmap_t *rm, uint32_t reg, void *buf, size_t len);
int            nami_regmap_bulk_write(nami_regmap_t *rm, uint32_t reg, const void *buf, size_t len);
int            nami_regmap_lock(nami_regmap_t *rm);
void           nami_regmap_unlock(nami_regmap_t *rm);
int            nami_regmap_allow_range(nami_regmap_t *rm, uint32_t start_reg, uint32_t end_reg,
                   uint32_t perms);
bool           nami_regmap_write_allowed(nami_regmap_t *rm);
int            nami_regmap_set_write_allowed(nami_regmap_t *rm, bool allow);

#ifndef KERNEL
void nami_regmap_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_REGMAP_H_ */
