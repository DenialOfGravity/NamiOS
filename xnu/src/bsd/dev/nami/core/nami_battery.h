/*
 * NamiOS battery & charger interface (SYS-12 step 6).
 *
 * Used by general iokit/SweetBattery.cpp; registered early via STARTUP(TUNABLES, ...)
 * by periph/sweet_charger.c so ops are live before NamiBattery::start().
 */
#ifndef _NAMI_BATTERY_H_
#define _NAMI_BATTERY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_CHARGER_OPS_ABI_VERSION   1u
#define NAMI_FUELGAUGE_OPS_ABI_VERSION 1u

/*
 * Apple IOPS adapter family codes (IOPM.h kIOPSFamilyCode*, sub_iokit_pmu = 0x24000):
 *   0xe0024003 = kIOPSFamilyCodeExternal3 (Qi / inductive wireless; checked by
 *                24C69 SpringBoard isConnectedToQiPower and _isConnectedToWirelessCharging)
 *   0xe0024006..0xe0024008 = internal / accessory wireless chargers
 */
#define NAMI_ADAPTER_FAMILY_QI_WIRELESS    0xe0024003u
#define NAMI_ADAPTER_FAMILY_WIRELESS_INT   0xe0024006u
#define NAMI_ADAPTER_FAMILY_WIRELESS_ACC   0xe0024007u
#define NAMI_ADAPTER_FAMILY_WIRELESS_INT2  0xe0024008u

static inline bool
nami_adapter_family_is_wireless(uint32_t family)
{
	return family == NAMI_ADAPTER_FAMILY_QI_WIRELESS ||
	    family == NAMI_ADAPTER_FAMILY_WIRELESS_INT ||
	    family == NAMI_ADAPTER_FAMILY_WIRELESS_ACC ||
	    family == NAMI_ADAPTER_FAMILY_WIRELESS_INT2;
}

/* Flags in struct nami_fuelgauge_sample.flags */
#define NAMI_FG_F_ZERO_CAL             (1u << 0) /* Gauge has an idle zero-current offset to track */

struct nami_fuelgauge_sample {
	int32_t  mv;                /* Instant terminal voltage, mV */
	int32_t  instant_ua;        /* Instant current, uA (+ = charging, raw before zero offset) */
	int32_t  mean_ua;           /* Interval mean current, uA (+ = charging, raw) when has_mean_ua */
	int32_t  mean_mv;           /* Interval mean voltage, mV when has_mean_mv */
	int32_t  fallback_temp_c10; /* Centi-degC fallback (e.g. JEITA zone) when thermistor unavailable */
	uint32_t hw_state;          /* Vendor charger/gauge state for diagnostic logs */
	uint32_t flags;             /* NAMI_FG_F_* */
	bool     has_mean_ua;
	bool     has_mean_mv;
	bool     external;          /* External power connected */
	bool     suspended;         /* Input path suspended */
	bool     capable;           /* External source can charge the battery */
	bool     terminated;        /* Hardware charge termination reached */
};

struct nami_fuelgauge_health {
	uint32_t learned_cap_mah;   /* Hardware/Android learned capacity in mAh (0 = unknown) */
	uint32_t android_cycles;    /* Charge cycles in 1/100th cycle units (0 if unknown) */
	uint32_t vendor_rtc;        /* RTC seconds of vendor_soc_pct (0 if unknown) */
	uint8_t  vendor_sig;        /* Signature/CRC of vendor gauge live state */
	uint8_t  vendor_soc_pct;    /* Vendor/Android last SOC (0..100) when has_vendor_soc */
	bool     health_known;
	bool     has_vendor_soc;
};

/*
 * Vendor-neutral hardware fuel-gauge backend interface (SYS-55).
 * Registered early via STARTUP(TUNABLES, ...) by peripheral fuel-gauge kexts
 * (e.g. NamiPMICQcom/nami_qcom_qg.c, MAX17201, S2MU106, MT635x) so ops are live
 * before NamiBattery::start().
 */
struct nami_fuelgauge_ops {
	NAMI_ABI_HEADER;
	const char *name;
	int (*probe)(void);
	int (*sample)(uint64_t interval_ms, struct nami_fuelgauge_sample *out);
	int (*read_health)(struct nami_fuelgauge_health *out);
	int (*read_record)(uint32_t slot, uint8_t *buf, size_t len);
	int (*write_record)(uint32_t slot, const uint8_t *buf, size_t len);
};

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

int         nami_fuelgauge_register(const struct nami_fuelgauge_ops *ops);
bool        nami_fuelgauge_available(void);
const char *nami_fuelgauge_name(void);
int         nami_fuelgauge_probe(void);
int         nami_fuelgauge_sample(uint64_t interval_ms, struct nami_fuelgauge_sample *out);
int         nami_fuelgauge_read_health(struct nami_fuelgauge_health *out);
int         nami_fuelgauge_read_record(uint32_t slot, uint8_t *buf, size_t len);
int         nami_fuelgauge_write_record(uint32_t slot, const uint8_t *buf, size_t len);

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
