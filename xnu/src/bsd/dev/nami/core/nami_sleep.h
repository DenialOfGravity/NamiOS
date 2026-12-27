/*
 * NamiOS power supply, wake keys, and system-sleep driver interfaces
 * (SYS-12 step 5).
 *
 * All sleep/idle helpers are lock-free and allocation-free, reading pointers
 * published once during boot with acquire semantics, and returning safe
 * defaults when no driver is registered.
 */
#ifndef _NAMI_SLEEP_H_
#define _NAMI_SLEEP_H_

#include <stdbool.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Return codes for nami_sleep_check_modem_wake() */
#define NAMI_MODEM_WAKE_NONE 0
#define NAMI_MODEM_WAKE_IPCC 1
#define NAMI_MODEM_WAKE_DATA 2

#define NAMI_POWER_SUPPLY_OPS_ABI_VERSION 1u
#define NAMI_WAKE_KEYS_OPS_ABI_VERSION    1u
#define NAMI_SYSSLEEP_OPS_ABI_VERSION     1u

struct nami_power_supply_ops {
	NAMI_ABI_HEADER;
	int (*external)(void);                  /* 1 AC/USB, 0 battery, -1 unknown */
	int (*external_refresh)(void);
};

struct nami_wake_keys_ops {
	NAMI_ABI_HEADER;
	bool     (*consume_rd_wake)(void);
	bool     (*power_pressed_nosleep)(void);
	void     (*mark_wake_pending)(bool tap);
	bool     (*syssleep_arm)(void);
	unsigned (*syssleep_check)(void);
	bool     (*syssleep_late_press)(void);
	uint64_t (*test_due)(void);
};

struct nami_syssleep_ops {
	NAMI_ABI_HEADER;
	void (*before_sleep)(void);             /* IOPMrootDomain before sleepKernel() */
	void (*after_wake)(void);               /* IOPMrootDomain after sleepKernel() */
	void (*enter_locked)(void);             /* sweet_boot_cpu_sleep() DAIF masked */
	void (*exit_locked)(void);              /* sweet_boot_cpu_sleep() before arm_init_cpu() */
	int  (*check_modem_wake)(void);         /* NAMI_MODEM_WAKE_* if pending before sleep */
	void (*pre_collapse)(void);             /* idle AOSS collapse hook */
	int  (*syssleep_flush)(void);           /* flush sleep/wake TCS; 0 if flushed */
};

/* Registration (called once per driver during startup) */
int  nami_power_supply_register(const struct nami_power_supply_ops *ops);
int  nami_wake_keys_register(const struct nami_wake_keys_ops *ops);
int  nami_sleep_register_driver(const struct nami_syssleep_ops *ops);

/* Power supply helpers (default -1 = unknown when unregistered) */
int  nami_power_external(void);
int  nami_power_external_refresh(void);

/* Wake keys helpers (safe defaults when unregistered) */
bool     nami_wake_keys_consume_rd_wake(void);
bool     nami_wake_keys_power_pressed_nosleep(void);
void     nami_wake_keys_mark_wake_pending(bool tap);
bool     nami_wake_keys_syssleep_arm(void);
unsigned nami_wake_keys_syssleep_check(void);
bool     nami_wake_keys_syssleep_late_press(void);
uint64_t nami_wake_keys_test_due(void);

/* System sleep fan-out helpers */
void nami_sleep_before_sleep(void);
void nami_sleep_after_wake(void);
void nami_sleep_enter_locked(void);
void nami_sleep_exit_locked(void);
int  nami_sleep_check_modem_wake(void);
void nami_sleep_pre_collapse(void);
int  nami_sleep_syssleep_flush(void);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_SLEEP_H_ */
