/*
 * NamiOS PMIC / SPMI / PON registry & reboot policy knob (SYS-12 step 6, SYS-74).
 *
 * Dual-compiles in XNU (KERNEL) and standalone host unit tests (!KERNEL).
 * Supports both legacy singleton registration (`nami_pmic_register(ops)`) as the
 * default (`ctx = NULL, fdt_phandle = 0`) provider and multi-instance phandle-routed
 * providers (`nami_pmic_register_provider(ops, ctx, fdt_phandle)`).
 */
#if !defined(KERNEL) || defined(ARM64_BOARD_CONFIG_NAMI)

#ifdef KERNEL
#include <stddef.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include "nami_sysctl.h"
#else
#include <errno.h>
#include <stddef.h>
#include <string.h>
#endif

#include "nami_pmic.h"
#ifdef KERNEL
#include "nami_regmap.h"
#endif

#define NAMI_PMIC_MAX_PROVIDERS 32u

#ifdef KERNEL
int sweet_reboot_fastboot = 1;
SYSCTL_INT(_nami_power, OID_AUTO, reboot_fastboot, CTLFLAG_RW | CTLFLAG_LOCKED,
    &sweet_reboot_fastboot, 0,
    "1640 (PWR-06): 1 = UI Restart reboots to fastboot (default); 0 = normal reboot to boot_a");

static LCK_GRP_DECLARE(nami_pmic_lck_grp, "nami_pmic");
static LCK_MTX_DECLARE(nami_pmic_mtx, &nami_pmic_lck_grp);
#define PMIC_LOCK()   lck_mtx_lock(&nami_pmic_mtx)
#define PMIC_UNLOCK() lck_mtx_unlock(&nami_pmic_mtx)
#else
int sweet_reboot_fastboot = 1;
#define PMIC_LOCK()   ((void)0)
#define PMIC_UNLOCK() ((void)0)
#endif

struct nami_pmic_dev {
	const struct nami_pmic_ops          *legacy_ops;
	const struct nami_pmic_provider_ops *ops;
	void                                *ctx;
	uint32_t                             fdt_phandle;
};

static struct nami_pmic_dev  g_pmic_devs[NAMI_PMIC_MAX_PROVIDERS];
static uint32_t              g_pmic_dev_n;
static nami_pmic_dev_t      *g_pmic_default_dev;
static int                   g_pmic_legacy_slot = -1;

int
nami_pmic_register(const struct nami_pmic_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_pmic_ops", ops, NAMI_PMIC_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}

	PMIC_LOCK();
	int slot = g_pmic_legacy_slot;
	if (slot < 0) {
		if (g_pmic_dev_n >= NAMI_PMIC_MAX_PROVIDERS) {
			PMIC_UNLOCK();
			return ENOSPC;
		}
		slot = (int)g_pmic_dev_n;
		g_pmic_devs[slot].ops = NULL;
		g_pmic_devs[slot].ctx = NULL;
		g_pmic_devs[slot].fdt_phandle = 0u;
		__atomic_store_n(&g_pmic_devs[slot].legacy_ops, ops, __ATOMIC_RELEASE);
		g_pmic_legacy_slot = slot;
		__atomic_store_n(&g_pmic_dev_n, (uint32_t)slot + 1u, __ATOMIC_RELEASE);
	} else {
		__atomic_store_n(&g_pmic_devs[slot].legacy_ops, ops, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&g_pmic_default_dev, &g_pmic_devs[slot], __ATOMIC_RELEASE);
	PMIC_UNLOCK();
	return 0;
}

int
nami_pmic_register_provider(const struct nami_pmic_provider_ops *ops, void *ctx,
    uint32_t fdt_phandle)
{
	ops = NAMI_ABI_ADOPT("nami_pmic_provider_ops", ops, NAMI_PMIC_PROVIDER_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}

	PMIC_LOCK();
	uint32_t n = g_pmic_dev_n;
	for (uint32_t i = 0; i < n; i++) {
		if (g_pmic_devs[i].ops == ops &&
		    g_pmic_devs[i].ctx == ctx &&
		    g_pmic_devs[i].fdt_phandle == fdt_phandle) {
			PMIC_UNLOCK();
			return 0;
		}
	}
	if (n >= NAMI_PMIC_MAX_PROVIDERS) {
		PMIC_UNLOCK();
		return ENOSPC;
	}
	g_pmic_devs[n].legacy_ops = NULL;
	g_pmic_devs[n].ops = ops;
	g_pmic_devs[n].ctx = ctx;
	g_pmic_devs[n].fdt_phandle = fdt_phandle;
	__atomic_store_n(&g_pmic_dev_n, n + 1u, __ATOMIC_RELEASE);

	if (fdt_phandle == 0u ||
	    __atomic_load_n(&g_pmic_default_dev, __ATOMIC_ACQUIRE) == NULL) {
		__atomic_store_n(&g_pmic_default_dev, &g_pmic_devs[n], __ATOMIC_RELEASE);
	}
	PMIC_UNLOCK();
	return 0;
}

nami_pmic_dev_t *
nami_pmic_default(void)
{
	return __atomic_load_n(&g_pmic_default_dev, __ATOMIC_ACQUIRE);
}

nami_pmic_dev_t *
nami_pmic_find_by_phandle(uint32_t fdt_phandle)
{
	if (fdt_phandle == 0u) {
		return nami_pmic_default();
	}
	uint32_t n = __atomic_load_n(&g_pmic_dev_n, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (g_pmic_devs[i].fdt_phandle == fdt_phandle) {
			return &g_pmic_devs[i];
		}
	}
	return NULL;
}

int
nami_pmic_dev_init(nami_pmic_dev_t *dev)
{
	if (dev == NULL) {
		return -1;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		return ops->init != NULL ? ops->init(dev->ctx) : -1;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->init != NULL) ? lops->init() : -1;
}

int
nami_pmic_dev_register_range(nami_pmic_dev_t *dev, unsigned sid,
    unsigned start_addr, unsigned end_addr, unsigned perms)
{
	if (dev == NULL) {
		return -1;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		return ops->register_range != NULL
		    ? ops->register_range(dev->ctx, sid, start_addr, end_addr, perms)
		    : -1;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->register_range != NULL)
	    ? lops->register_range(sid, start_addr, end_addr, perms)
	    : -1;
}

int
nami_pmic_dev_read(nami_pmic_dev_t *dev, unsigned sid, unsigned addr, uint8_t *out)
{
	if (dev == NULL) {
		return -1;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		return ops->read != NULL ? ops->read(dev->ctx, sid, addr, out) : -1;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->read != NULL) ? lops->read(sid, addr, out) : -1;
}

int
nami_pmic_dev_write_quiet(nami_pmic_dev_t *dev, unsigned sid, unsigned addr, uint8_t val)
{
	if (dev == NULL) {
		return -1;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		return ops->write_quiet != NULL ? ops->write_quiet(dev->ctx, sid, addr, val) : -1;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->write_quiet != NULL) ? lops->write_quiet(sid, addr, val) : -1;
}

int
nami_pmic_dev_set_reboot_reason(nami_pmic_dev_t *dev, uint8_t reason)
{
	if (dev == NULL) {
		return -1;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		return ops->set_reboot_reason != NULL ? ops->set_reboot_reason(dev->ctx, reason) : -1;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->set_reboot_reason != NULL) ? lops->set_reboot_reason(reason) : -1;
}

int
nami_pmic_dev_set_ps_hold_shutdown(nami_pmic_dev_t *dev)
{
	if (dev == NULL) {
		return -1;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		return ops->set_ps_hold_shutdown != NULL ? ops->set_ps_hold_shutdown(dev->ctx) : -1;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->set_ps_hold_shutdown != NULL) ? lops->set_ps_hold_shutdown() : -1;
}

int
nami_pmic_dev_write(nami_pmic_dev_t *dev, unsigned sid, unsigned addr, uint8_t val)
{
	if (dev == NULL) {
		return -1;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		return ops->write != NULL ? ops->write(dev->ctx, sid, addr, val) : -1;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->write != NULL) ? lops->write(sid, addr, val) : -1;
}

int
nami_pmic_dev_write_enabled(nami_pmic_dev_t *dev)
{
	if (dev == NULL) {
		return 0;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		return ops->write_enabled != NULL ? ops->write_enabled(dev->ctx) : 0;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->write_enabled != NULL) ? lops->write_enabled() : 0;
}

void
nami_pmic_dev_write_runtime(nami_pmic_dev_t *dev, int on)
{
	if (dev == NULL) {
		return;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		if (ops->write_runtime != NULL) {
			ops->write_runtime(dev->ctx, on);
		}
		return;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	if (lops != NULL && lops->write_runtime != NULL) {
		lops->write_runtime(on);
	}
}

int
nami_pmic_dev_bus_lock(nami_pmic_dev_t *dev)
{
	if (dev == NULL) {
		return 0;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		return ops->bus_lock != NULL ? ops->bus_lock(dev->ctx) : 0;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	return (lops != NULL && lops->bus_lock != NULL) ? lops->bus_lock() : 0;
}

void
nami_pmic_dev_bus_unlock(nami_pmic_dev_t *dev, int held)
{
	if (dev == NULL) {
		return;
	}
	const struct nami_pmic_provider_ops *ops = dev->ops;
	if (ops != NULL) {
		if (ops->bus_unlock != NULL) {
			ops->bus_unlock(dev->ctx, held);
		}
		return;
	}
	const struct nami_pmic_ops *lops = __atomic_load_n(&dev->legacy_ops, __ATOMIC_ACQUIRE);
	if (lops != NULL && lops->bus_unlock != NULL) {
		lops->bus_unlock(held);
	}
}

#ifdef KERNEL
static nami_regmap_t *
pmic_compat_regmap_for_sid(unsigned sid)
{
	char name[24];
	snprintf(name, sizeof(name), "qcom-spmi-sid%u", sid);
	return nami_regmap_find_by_name(name);
}
#endif

int
nami_pmic_init(void)
{
	nami_pmic_dev_t *dev = nami_pmic_default();
	if (dev != NULL) {
		return nami_pmic_dev_init(dev);
	}
#ifdef KERNEL
	return nami_regmap_default() != NULL ? 0 : -1;
#else
	return -1;
#endif
}

int
nami_pmic_register_range(unsigned sid, unsigned start_addr, unsigned end_addr, unsigned perms)
{
	nami_pmic_dev_t *dev = nami_pmic_default();
	if (dev != NULL) {
		return nami_pmic_dev_register_range(dev, sid, start_addr, end_addr, perms);
	}
#ifdef KERNEL
	nami_regmap_t *rm = pmic_compat_regmap_for_sid(sid);
	if (rm == NULL) {
		return -1;
	}
	return nami_regmap_allow_range(rm, start_addr, end_addr, perms) == 0 ? 0 : -1;
#else
	return -1;
#endif
}

int
nami_pmic_read(unsigned sid, unsigned addr, uint8_t *out)
{
	nami_pmic_dev_t *dev = nami_pmic_default();
	if (dev != NULL) {
		return nami_pmic_dev_read(dev, sid, addr, out);
	}
#ifdef KERNEL
	if (out == NULL) {
		return -1;
	}
	nami_regmap_t *rm = pmic_compat_regmap_for_sid(sid);
	uint32_t v = 0;
	if (rm == NULL || nami_regmap_read(rm, addr, &v) != 0) {
		return -1;
	}
	*out = (uint8_t)v;
	return 0;
#else
	return -1;
#endif
}

int
nami_pmic_write_quiet(unsigned sid, unsigned addr, uint8_t val)
{
	nami_pmic_dev_t *dev = nami_pmic_default();
	if (dev != NULL) {
		return nami_pmic_dev_write_quiet(dev, sid, addr, val);
	}
#ifdef KERNEL
	nami_regmap_t *rm = pmic_compat_regmap_for_sid(sid);
	if (rm == NULL) {
		return -1;
	}
	return nami_regmap_write_flags(rm, addr, val, NAMI_REGMAP_F_QUIET) == 0 ? 0 : -1;
#else
	return -1;
#endif
}

int
nami_pmic_set_reboot_reason(uint8_t reason)
{
	return nami_pmic_dev_set_reboot_reason(nami_pmic_default(), reason);
}

int
nami_pmic_set_ps_hold_shutdown(void)
{
	return nami_pmic_dev_set_ps_hold_shutdown(nami_pmic_default());
}

int
nami_pmic_write(unsigned sid, unsigned addr, uint8_t val)
{
	nami_pmic_dev_t *dev = nami_pmic_default();
	if (dev != NULL) {
		return nami_pmic_dev_write(dev, sid, addr, val);
	}
#ifdef KERNEL
	nami_regmap_t *rm = pmic_compat_regmap_for_sid(sid);
	if (rm == NULL) {
		return -1;
	}
	return nami_regmap_write(rm, addr, val) == 0 ? 0 : -1;
#else
	return -1;
#endif
}

int
nami_pmic_write_enabled(void)
{
	nami_pmic_dev_t *dev = nami_pmic_default();
	if (dev != NULL) {
		return nami_pmic_dev_write_enabled(dev);
	}
#ifdef KERNEL
	return nami_regmap_write_allowed(nami_regmap_default()) ? 1 : 0;
#else
	return 0;
#endif
}

void
nami_pmic_write_runtime(int on)
{
	nami_pmic_dev_t *dev = nami_pmic_default();
	if (dev != NULL) {
		nami_pmic_dev_write_runtime(dev, on);
		return;
	}
#ifdef KERNEL
	(void)nami_regmap_set_write_allowed(nami_regmap_default(), on != 0);
#endif
}

int
nami_pmic_bus_lock(void)
{
	nami_pmic_dev_t *dev = nami_pmic_default();
	if (dev != NULL) {
		return nami_pmic_dev_bus_lock(dev);
	}
#ifdef KERNEL
	nami_regmap_t *rm = nami_regmap_default();
	if (rm == NULL) {
		return 0;
	}
	return nami_regmap_lock(rm) == 0 ? 1 : 0;
#else
	return 0;
#endif
}

void
nami_pmic_bus_unlock(int held)
{
	nami_pmic_dev_t *dev = nami_pmic_default();
	if (dev != NULL) {
		nami_pmic_dev_bus_unlock(dev, held);
		return;
	}
#ifdef KERNEL
	if (held) {
		nami_regmap_unlock(nami_regmap_default());
	}
#endif
}

#ifndef KERNEL
void
nami_pmic_reset_for_test(void)
{
	memset(g_pmic_devs, 0, sizeof(g_pmic_devs));
	g_pmic_dev_n = 0;
	g_pmic_default_dev = NULL;
	g_pmic_legacy_slot = -1;
}
#endif

#endif /* !KERNEL || ARM64_BOARD_CONFIG_NAMI */
