/*
 * NamiOS PMIC / SPMI / PON registry & reboot policy knob (SYS-12 step 6).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_sysctl.h"
#include "nami_pmic.h"

int sweet_reboot_fastboot = 1;
SYSCTL_INT(_nami_power, OID_AUTO, reboot_fastboot, CTLFLAG_RW | CTLFLAG_LOCKED,
    &sweet_reboot_fastboot, 0,
    "1640 (PWR-06): 1 = UI Restart reboots to fastboot (default); 0 = normal reboot to boot_a");

static const struct nami_pmic_ops *_Atomic nami_pmic_cur;

int
nami_pmic_register(const struct nami_pmic_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_pmic_ops", ops, NAMI_PMIC_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_pmic_cur, ops, release);
	return 0;
}

int
nami_pmic_init(void)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	return (ops != NULL && ops->init != NULL) ? ops->init() : -1;
}

int
nami_pmic_register_range(unsigned sid, unsigned start_addr, unsigned end_addr, unsigned perms)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	return (ops != NULL && ops->register_range != NULL) ? ops->register_range(sid, start_addr, end_addr, perms) : -1;
}

int
nami_pmic_read(unsigned sid, unsigned addr, uint8_t *out)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	return (ops != NULL && ops->read != NULL) ? ops->read(sid, addr, out) : -1;
}

int
nami_pmic_write_quiet(unsigned sid, unsigned addr, uint8_t val)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	return (ops != NULL && ops->write_quiet != NULL) ? ops->write_quiet(sid, addr, val) : -1;
}

int
nami_pmic_set_reboot_reason(uint8_t reason)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	return (ops != NULL && ops->set_reboot_reason != NULL) ? ops->set_reboot_reason(reason) : -1;
}

int
nami_pmic_set_ps_hold_shutdown(void)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	return (ops != NULL && ops->set_ps_hold_shutdown != NULL) ? ops->set_ps_hold_shutdown() : -1;
}

int
nami_pmic_write(unsigned sid, unsigned addr, uint8_t val)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	return (ops != NULL && ops->write != NULL) ? ops->write(sid, addr, val) : -1;
}

int
nami_pmic_write_enabled(void)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	return (ops != NULL && ops->write_enabled != NULL) ? ops->write_enabled() : 0;
}

void
nami_pmic_write_runtime(int on)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	if (ops != NULL && ops->write_runtime != NULL) {
		ops->write_runtime(on);
	}
}

int
nami_pmic_bus_lock(void)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	return (ops != NULL && ops->bus_lock != NULL) ? ops->bus_lock() : 0;
}

void
nami_pmic_bus_unlock(int held)
{
	const struct nami_pmic_ops *ops = os_atomic_load(&nami_pmic_cur, acquire);
	if (ops != NULL && ops->bus_unlock != NULL) {
		ops->bus_unlock(held);
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
