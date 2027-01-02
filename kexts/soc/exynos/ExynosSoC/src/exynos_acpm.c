/*
 * exynos_acpm.c — Samsung Exynos / Google Tensor (GS201) S2MPG12 PMIC/MFD
 * client and voltage regulator provider (`core/nami_bus.h` `nami_vreg_ops`)
 * backed by the unified `core/nami_mbox.h` ACPM mailbox provider (SYS-85).
 *
 * Adapted from hackios-cheetah-27.2 (MIT / APSL-2.0: lynxld/acpm & lynx_power.c).
 * Opens ACPM channel 2 strictly via `core/nami_mbox` (zero direct mailbox MMIO
 * or shared-SRAM access), preserves `exynos_acpm_*` signatures used by
 * `exynos_platform.c`, and exposes named S2MPG12 LDO rails (`ldo25m`/`vdd_ts`,
 * `ldo26m`/`avdd_ts`) through `core/nami_bus.h`.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_exynos_soc.h"
#include "nami_iface.h"
#include "nami_mbox.h"
#include "nami_startup.h"

#include "exynos_acpm_pmic.h"

static nami_mbox_chan_t *g_pmic_mbox_chan;

static nami_mbox_chan_t *
exynos_acpm_pmic_chan(void)
{
	nami_mbox_chan_t *ch = __atomic_load_n(&g_pmic_mbox_chan, __ATOMIC_ACQUIRE);
	if (ch != NULL) {
		return ch;
	}
	ch = nami_mbox_open_by_name("acpm:2", NULL, NULL);
	if (ch == NULL) {
		return NULL;
	}
	nami_mbox_chan_t *expected = NULL;
	if (!__atomic_compare_exchange_n(&g_pmic_mbox_chan, &expected, ch,
	    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		nami_mbox_close(ch);
		return expected;
	}
	return ch;
}

bool
exynos_acpm_available(void)
{
	nami_mbox_chan_t *ch = exynos_acpm_pmic_chan();
	return ch != NULL && nami_mbox_ready(ch);
}

bool
exynos_acpm_pmic_read(uint8_t type, uint8_t reg, uint8_t *val_out)
{
	return exynos_acpm_pmic_mbox_op(exynos_acpm_pmic_chan(),
	    EXYNOS_ACPM_PMIC_FUNC_READ, type, reg, 0u, 0u, val_out);
}

bool
exynos_acpm_pmic_write(uint8_t type, uint8_t reg, uint8_t val)
{
	return exynos_acpm_pmic_mbox_op(exynos_acpm_pmic_chan(),
	    EXYNOS_ACPM_PMIC_FUNC_WRITE, type, reg, val, 0xffu, NULL);
}

bool
exynos_acpm_pmic_update(uint8_t type, uint8_t reg, uint8_t val, uint8_t mask)
{
	return exynos_acpm_pmic_mbox_op(exynos_acpm_pmic_chan(),
	    EXYNOS_ACPM_PMIC_FUNC_UPDATE, type, reg, val, mask, NULL);
}

/*
 * S2MPG12 LDO regulator mapping for core/nami_bus.h (`nami_vreg_enable`/`disable`).
 * Values verified against gs201-cheetah-touch.dtsi & hackios-cheetah-27.2/lynxld/touch_up.c:
 *   - LDO25M (reg 0x44): group 4 (min 700 mV, step 25 mV; 1800 mV -> vsel 44, enable bit 0x80)
 *   - LDO26M (reg 0x45): group 5 (min 1800 mV, step 25 mV; 3300 mV -> vsel 60, enable bits 0xc0)
 */
struct s2mpg12_ldo_desc {
	const char *name;
	const char *alias;
	uint8_t     reg;
	uint32_t    min_mv;
	uint32_t    step_mv;
	uint8_t     vsel_mask;
	uint8_t     en_mask;
	uint8_t     en_val;
	uint32_t    default_mv;
};

static const struct s2mpg12_ldo_desc s2mpg12_ldos[] = {
	{ "ldo25m", "vdd_ts",  0x44u,  700u, 25u, 0x3fu, 0x80u, 0x80u, 1800u },
	{ "ldo26m", "avdd_ts", 0x45u, 1800u, 25u, 0x3fu, 0xc0u, 0xc0u, 3300u },
};

static const struct s2mpg12_ldo_desc *
s2mpg12_find_ldo(const char *name)
{
	if (name == NULL || name[0] == '\0') {
		return NULL;
	}
	for (size_t i = 0; i < sizeof(s2mpg12_ldos) / sizeof(s2mpg12_ldos[0]); i++) {
		if (strcmp(name, s2mpg12_ldos[i].name) == 0 ||
		    (s2mpg12_ldos[i].alias != NULL && strcmp(name, s2mpg12_ldos[i].alias) == 0)) {
			return &s2mpg12_ldos[i];
		}
	}
	return NULL;
}

static int
exynos_acpm_vreg_enable(const char *resource_name, uint32_t mv)
{
	const struct s2mpg12_ldo_desc *d = s2mpg12_find_ldo(resource_name);
	if (d == NULL) {
		return ENOENT;
	}
	if (!exynos_acpm_available()) {
		return ENODEV;
	}
	uint32_t target_mv = mv ? mv : d->default_mv;
	if (target_mv < d->min_mv) {
		return EINVAL;
	}
	uint32_t vsel = (target_mv - d->min_mv) / d->step_mv;
	if (vsel > d->vsel_mask) {
		return EINVAL;
	}
	if (!exynos_acpm_pmic_update(EXYNOS_ACPM_PMIC_TYPE_PM, d->reg, (uint8_t)vsel, d->vsel_mask) ||
	    !exynos_acpm_pmic_update(EXYNOS_ACPM_PMIC_TYPE_PM, d->reg, d->en_val, d->en_mask)) {
		return EIO;
	}
	return 0;
}

static int
exynos_acpm_vreg_disable(const char *resource_name)
{
	const struct s2mpg12_ldo_desc *d = s2mpg12_find_ldo(resource_name);
	if (d == NULL) {
		return ENOENT;
	}
	if (!exynos_acpm_available()) {
		return ENODEV;
	}
	if (!exynos_acpm_pmic_update(EXYNOS_ACPM_PMIC_TYPE_PM, d->reg, 0u, d->en_mask)) {
		return EIO;
	}
	return 0;
}

static const struct nami_vreg_ops exynos_acpm_vreg_ops = {
	NAMI_OPS_INIT(NAMI_VREG_OPS_ABI_VERSION, struct nami_vreg_ops),
	.name    = "exynos-acpm-s2mpg12",
	.enable  = exynos_acpm_vreg_enable,
	.disable = exynos_acpm_vreg_disable,
};

static void
exynos_acpm_init_early(void)
{
	if (!exynos_acpm_available()) {
		printf("NAMI EXYNOS ACPM PMIC: mailbox channel %u unavailable, declining\n",
		    EXYNOS_ACPM_PMIC_CH);
		nami_iface_decline("nami_vreg_ops", "no-exynos-acpm");
		return;
	}
	(void)nami_vreg_register(&exynos_acpm_vreg_ops);
	printf("NAMI EXYNOS ACPM PMIC: ready (via nami_mbox acpm:%u)\n",
	    EXYNOS_ACPM_PMIC_CH);
}

NAMI_STARTUP_ENTRY(NAMI_PHASE_PROFILE, "exynos-acpm-pmic", exynos_acpm_init_early);
