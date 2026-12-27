/*
 * NamiOS battery & charger interface (SYS-12 step 6).
 *
 * Used by general iokit/SweetBattery.cpp; registered early via STARTUP(TUNABLES, ...)
 * by periph/sweet_charger.c so ops are live before NamiBattery::start().
 */
#ifndef _NAMI_BATTERY_H_
#define _NAMI_BATTERY_H_

#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_CHARGER_OPS_ABI_VERSION 1u

struct nami_charger_ops {
	NAMI_ABI_HEADER;
	int      (*get_adapter)(unsigned *ma, unsigned *vbus_mv, uint32_t *family, const char **desc);
	int      (*temperature)(int *c10);
	void     (*set_soc)(int centi_percent);
	uint32_t (*full_count)(void);
	void     (*external_start)(void);
	void     (*tick)(void);
	void     (*bcl_tick)(void);
	void     (*dump)(void);
	void     (*apsd)(void);
};

int      nami_charger_register(const struct nami_charger_ops *ops);
int      nami_charger_get_adapter(unsigned *ma, unsigned *vbus_mv, uint32_t *family, const char **desc);
int      nami_battery_temperature(int *c10);
void     nami_charger_set_soc(int centi_percent);
uint32_t nami_charger_full_count(void);
void     nami_charger_external_start(void);
void     nami_charger_tick(void);
void     nami_bcl_tick(void);
void     nami_charger_dump(void);
void     nami_charger_apsd(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_BATTERY_H_ */
