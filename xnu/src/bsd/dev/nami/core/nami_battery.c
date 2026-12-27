/*
 * NamiOS battery & charger registry (SYS-12 step 6).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_battery.h"

static const struct nami_charger_ops *_Atomic nami_charger_cur;

int
nami_charger_register(const struct nami_charger_ops *ops)
{
	if (!NAMI_ABI_CHECK("nami_charger_ops", ops, NAMI_CHARGER_OPS_ABI_VERSION)) {
		return EINVAL;
	}
	os_atomic_store(&nami_charger_cur, ops, release);
	return 0;
}

int
nami_charger_get_adapter(unsigned *ma, unsigned *vbus_mv, uint32_t *family, const char **desc)
{
	const struct nami_charger_ops *ops = os_atomic_load(&nami_charger_cur, acquire);
	if (ops == NULL || ops->get_adapter == NULL) {
		return 0;
	}
	return ops->get_adapter(ma, vbus_mv, family, desc);
}

int
nami_battery_temperature(int *c10)
{
	const struct nami_charger_ops *ops = os_atomic_load(&nami_charger_cur, acquire);
	if (ops == NULL || ops->temperature == NULL) {
		return -1;
	}
	return ops->temperature(c10);
}

void
nami_charger_set_soc(int centi_percent)
{
	const struct nami_charger_ops *ops = os_atomic_load(&nami_charger_cur, acquire);
	if (ops != NULL && ops->set_soc != NULL) {
		ops->set_soc(centi_percent);
	}
}

uint32_t
nami_charger_full_count(void)
{
	const struct nami_charger_ops *ops = os_atomic_load(&nami_charger_cur, acquire);
	return (ops != NULL && ops->full_count != NULL) ? ops->full_count() : 0;
}

void
nami_charger_external_start(void)
{
	const struct nami_charger_ops *ops = os_atomic_load(&nami_charger_cur, acquire);
	if (ops != NULL && ops->external_start != NULL) {
		ops->external_start();
	}
}

void
nami_charger_tick(void)
{
	const struct nami_charger_ops *ops = os_atomic_load(&nami_charger_cur, acquire);
	if (ops != NULL && ops->tick != NULL) {
		ops->tick();
	}
}

void
nami_bcl_tick(void)
{
	const struct nami_charger_ops *ops = os_atomic_load(&nami_charger_cur, acquire);
	if (ops != NULL && ops->bcl_tick != NULL) {
		ops->bcl_tick();
	}
}

void
nami_charger_dump(void)
{
	const struct nami_charger_ops *ops = os_atomic_load(&nami_charger_cur, acquire);
	if (ops != NULL && ops->dump != NULL) {
		ops->dump();
	}
}

void
nami_charger_apsd(void)
{
	const struct nami_charger_ops *ops = os_atomic_load(&nami_charger_cur, acquire);
	if (ops != NULL && ops->apsd != NULL) {
		ops->apsd();
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
