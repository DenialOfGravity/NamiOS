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

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_PMIC_H_ */
