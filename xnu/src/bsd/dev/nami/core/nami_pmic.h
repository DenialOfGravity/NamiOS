/*
 * NamiOS PMIC / SPMI / PON interface (SYS-12 step 6).
 *
 * Used by general iokit/SweetPlatformExpert.cpp and SweetBattery.cpp;
 * registered early via STARTUP(TUNABLES, ...) by qcom/sweet_spmi.c so ops are
 * live before IOKit services call start() (power L32).
 */
#ifndef _NAMI_PMIC_H_
#define _NAMI_PMIC_H_

#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_PMIC_PERM_READ        0x01u
#define NAMI_PMIC_PERM_WRITE       0x02u
#define NAMI_PMIC_PERM_WRITE_QUIET 0x04u

extern int sweet_reboot_fastboot;

#define NAMI_PMIC_OPS_ABI_VERSION 1u

struct nami_pmic_ops {
	NAMI_ABI_HEADER;
	int  (*init)(void);
	int  (*register_range)(unsigned sid, unsigned start_addr, unsigned end_addr, unsigned perms);
	int  (*read)(unsigned sid, unsigned addr, uint8_t *out);
	int  (*write_quiet)(unsigned sid, unsigned addr, uint8_t val);
	int  (*set_reboot_reason)(uint8_t reason);
	int  (*set_ps_hold_shutdown)(void);
	/* Appended in SYS-69 (ABI v1 backwards-compatible: older providers zero-filled). */
	int  (*write)(unsigned sid, unsigned addr, uint8_t val);
	int  (*write_enabled)(void);
	void (*write_runtime)(int on);
	int  (*bus_lock)(void);
	void (*bus_unlock)(int held);
};

#define NAMI_PMIC_PROVIDER_OPS_ABI_VERSION 1u

typedef struct nami_pmic_dev nami_pmic_dev_t;

struct nami_pmic_provider_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int  (*init)(void *ctx);
	int  (*register_range)(void *ctx, unsigned sid, unsigned start_addr, unsigned end_addr, unsigned perms);
	int  (*read)(void *ctx, unsigned sid, unsigned addr, uint8_t *out);
	int  (*write_quiet)(void *ctx, unsigned sid, unsigned addr, uint8_t val);
	int  (*set_reboot_reason)(void *ctx, uint8_t reason);
	int  (*set_ps_hold_shutdown)(void *ctx);
	int  (*write)(void *ctx, unsigned sid, unsigned addr, uint8_t val);
	int  (*write_enabled)(void *ctx);
	void (*write_runtime)(void *ctx, int on);
	int  (*bus_lock)(void *ctx);
	void (*bus_unlock)(void *ctx, int held);
};

/* Legacy singleton registration & default-provider dispatch (KPI v2 compat). */
int  nami_pmic_register(const struct nami_pmic_ops *ops);
int  nami_pmic_init(void);
int  nami_pmic_register_range(unsigned sid, unsigned start_addr, unsigned end_addr, unsigned perms);
int  nami_pmic_read(unsigned sid, unsigned addr, uint8_t *out);
int  nami_pmic_write_quiet(unsigned sid, unsigned addr, uint8_t val);
int  nami_pmic_set_reboot_reason(uint8_t reason);
int  nami_pmic_set_ps_hold_shutdown(void);
int  nami_pmic_write(unsigned sid, unsigned addr, uint8_t val);
int  nami_pmic_write_enabled(void);
void nami_pmic_write_runtime(int on);
int  nami_pmic_bus_lock(void);
void nami_pmic_bus_unlock(int held);

/* Multi-instance phandle-routed PMIC provider API (SYS-74). */
int              nami_pmic_register_provider(const struct nami_pmic_provider_ops *ops,
                     void *ctx, uint32_t fdt_phandle);
nami_pmic_dev_t *nami_pmic_default(void);
nami_pmic_dev_t *nami_pmic_find_by_phandle(uint32_t fdt_phandle);
int              nami_pmic_dev_init(nami_pmic_dev_t *dev);
int              nami_pmic_dev_register_range(nami_pmic_dev_t *dev, unsigned sid,
                     unsigned start_addr, unsigned end_addr, unsigned perms);
int              nami_pmic_dev_read(nami_pmic_dev_t *dev, unsigned sid, unsigned addr, uint8_t *out);
int              nami_pmic_dev_write_quiet(nami_pmic_dev_t *dev, unsigned sid, unsigned addr, uint8_t val);
int              nami_pmic_dev_set_reboot_reason(nami_pmic_dev_t *dev, uint8_t reason);
int              nami_pmic_dev_set_ps_hold_shutdown(nami_pmic_dev_t *dev);
int              nami_pmic_dev_write(nami_pmic_dev_t *dev, unsigned sid, unsigned addr, uint8_t val);
int              nami_pmic_dev_write_enabled(nami_pmic_dev_t *dev);
void             nami_pmic_dev_write_runtime(nami_pmic_dev_t *dev, int on);
int              nami_pmic_dev_bus_lock(nami_pmic_dev_t *dev);
void             nami_pmic_dev_bus_unlock(nami_pmic_dev_t *dev, int held);

#ifndef KERNEL
void nami_pmic_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_PMIC_H_ */
