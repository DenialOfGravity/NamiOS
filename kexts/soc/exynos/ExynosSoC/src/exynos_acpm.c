/*
 * exynos_acpm.c — Samsung Exynos / Google Tensor (GS201) ACPM IPC client and
 * S2MPG12 voltage regulator provider (core/nami_bus.h nami_vreg_ops) (SYS-78).
 *
 * Adapted from hackios-cheetah-27.2 (MIT / APSL-2.0: lynxld/acpm & lynx_power.c).
 * Maps ACPM mailbox + shared SRAM strictly from live FDT or /chosen/nami-board,
 * validates queue descriptors in SRAM before issuing any writes, and exposes
 * named LDO voltage rails (e.g. ldo25m / vdd_ts, ldo26m / avdd_ts) through
 * core/nami_bus.h so peripheral kexts stay 100% vendor-neutral.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <kern/locks.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_bus.h"
#include "nami_exynos_soc.h"
#include "nami_fdt.h"
#include "nami_kpi.h"
#include "nami_startup.h"

#define ACPM_SRAM_DEFAULT_SIZE  0x48000u
#define ACPM_INITDATA_OFF       0xA000u
#define ACPM_PMIC_CH            2u
#define ACPM_INTGR1             0x40u
#define ACPM_INTCR0             0x24u
#define ACPM_DESC_STRIDE        0x48u

#define ACPM_INIT_CH_TAB_OFF    0x08u
#define ACPM_INIT_AP_MAX_OFF    0x18u
#define ACPM_DESC_ID_OFF        0x00u
#define ACPM_DESC_TYPE_OFF      0x0cu
#define ACPM_DESC_RX_REAR_OFF   0x10u
#define ACPM_DESC_RX_FRONT_OFF  0x14u
#define ACPM_DESC_RX_BASE_OFF   0x18u
#define ACPM_DESC_TX_REAR_OFF   0x28u
#define ACPM_DESC_TX_FRONT_OFF  0x2cu
#define ACPM_DESC_TX_BASE_OFF   0x30u
#define ACPM_DESC_Q_LEN_OFF     0x34u
#define ACPM_DESC_Q_ELEM_OFF    0x38u

#define ACPM_FUNC_READ          0u
#define ACPM_FUNC_WRITE         1u
#define ACPM_FUNC_UPDATE        2u

static vm_offset_t acpm_mbox_va;
static vm_offset_t acpm_sram_va;
static uint32_t    acpm_sram_sz;
static uint32_t    acpm_seq = 1u;
static lck_grp_t  *acpm_lck_grp;
static lck_mtx_t  *acpm_lck;

static inline uint32_t
acpm_r32(vm_offset_t addr)
{
	return *(volatile uint32_t *)addr;
}

static inline void
acpm_w32(vm_offset_t addr, uint32_t v)
{
	*(volatile uint32_t *)addr = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

bool
exynos_acpm_available(void)
{
	return acpm_mbox_va != 0 && acpm_sram_va != 0;
}

/*
 * Single polled 4-word ACPM IPC transaction on GS201 channel 2 (S2MPG12 PMIC/RTC).
 * Validates descriptor table bounds, queue lengths, and element size before any write.
 */
static bool
acpm_pmic_xfer_locked(uint32_t cmd[4])
{
	if (!acpm_mbox_va || !acpm_sram_va || acpm_sram_sz < ACPM_INITDATA_OFF + 0x20u) {
		return false;
	}

	uint32_t ch_tab = acpm_r32(acpm_sram_va + ACPM_INITDATA_OFF + ACPM_INIT_CH_TAB_OFF);
	uint32_t ap_max = acpm_r32(acpm_sram_va + ACPM_INITDATA_OFF + ACPM_INIT_AP_MAX_OFF);
	if (ap_max == 0 || ap_max > 32u || (ch_tab & 3u) ||
	    (uint64_t)ch_tab + (uint64_t)ap_max * ACPM_DESC_STRIDE > acpm_sram_sz) {
		return false;
	}

	uint32_t desc = 0;
	bool found = false;
	for (uint32_t i = 0; i < ap_max; i++) {
		uint32_t cand = ch_tab + i * ACPM_DESC_STRIDE;
		if (acpm_r32(acpm_sram_va + cand + ACPM_DESC_ID_OFF) == ACPM_PMIC_CH) {
			desc = cand;
			found = true;
			break;
		}
	}
	if (!found) {
		return false;
	}

	uint32_t dtype  = acpm_r32(acpm_sram_va + desc + ACPM_DESC_TYPE_OFF);
	uint32_t q_len  = acpm_r32(acpm_sram_va + desc + ACPM_DESC_Q_LEN_OFF);
	uint32_t q_elem = acpm_r32(acpm_sram_va + desc + ACPM_DESC_Q_ELEM_OFF);
	if (dtype != 1u || q_len < 3u || q_len > 256u || (q_elem != 4u && q_elem != 16u)) {
		return false;
	}

	uint32_t rx_rear_off  = acpm_r32(acpm_sram_va + desc + ACPM_DESC_RX_REAR_OFF);
	uint32_t rx_front_off = acpm_r32(acpm_sram_va + desc + ACPM_DESC_RX_FRONT_OFF);
	uint32_t rx_base      = acpm_r32(acpm_sram_va + desc + ACPM_DESC_RX_BASE_OFF);
	uint32_t tx_rear_off  = acpm_r32(acpm_sram_va + desc + ACPM_DESC_TX_REAR_OFF);
	uint32_t tx_front_off = acpm_r32(acpm_sram_va + desc + ACPM_DESC_TX_FRONT_OFF);
	uint32_t tx_base      = acpm_r32(acpm_sram_va + desc + ACPM_DESC_TX_BASE_OFF);

	uint64_t q_bytes = (uint64_t)q_len * 16u;
	if ((rx_rear_off & 3u) || (rx_front_off & 3u) || (tx_rear_off & 3u) || (tx_front_off & 3u) ||
	    (rx_base & 3u) || (tx_base & 3u) ||
	    rx_rear_off + 4u > acpm_sram_sz || rx_front_off + 4u > acpm_sram_sz ||
	    tx_rear_off + 4u > acpm_sram_sz || tx_front_off + 4u > acpm_sram_sz ||
	    (uint64_t)rx_base + q_bytes > acpm_sram_sz ||
	    (uint64_t)tx_base + q_bytes > acpm_sram_sz) {
		return false;
	}

	uint32_t rx_rear  = acpm_r32(acpm_sram_va + rx_rear_off);
	uint32_t rx_front = acpm_r32(acpm_sram_va + rx_front_off);
	uint32_t tx_rear  = acpm_r32(acpm_sram_va + tx_rear_off);
	if (rx_rear >= q_len || rx_front >= q_len || tx_rear >= q_len) {
		return false;
	}
	uint32_t next_front = (rx_front + 1u) % q_len;
	if (next_front == rx_rear) {
		return false;
	}

	uint32_t seq = (acpm_seq++ & 0x3fu);
	if (seq == 0u) {
		seq = 1u;
		acpm_seq = 2u;
	}
	cmd[0] = (cmd[0] & ~(0x3fu << 16)) | (seq << 16);

	for (uint32_t i = 0; i < 4u; i++) {
		acpm_w32(acpm_sram_va + rx_base + rx_front * 16u + i * 4u, cmd[i]);
	}
	acpm_w32(acpm_sram_va + rx_front_off, next_front);
	acpm_w32(acpm_mbox_va + ACPM_INTGR1, 1u << ACPM_PMIC_CH);

	for (uint32_t tries = 0; tries < 50000u; tries++) {
		uint32_t cur_front = acpm_r32(acpm_sram_va + tx_front_off);
		if (cur_front < q_len && cur_front != tx_rear) {
			uint32_t slot = tx_rear;
			for (uint32_t i = 0; i < 4u; i++) {
				cmd[i] = acpm_r32(acpm_sram_va + tx_base + slot * 16u + i * 4u);
			}
			acpm_w32(acpm_sram_va + tx_rear_off, (slot + 1u) % q_len);
			acpm_w32(acpm_mbox_va + ACPM_INTCR0, 1u << ACPM_PMIC_CH);
			return true;
		}
		nami_kpi_delay_us(1u);
	}
	return false;
}

static bool
exynos_acpm_pmic_op(uint8_t func, uint8_t type, uint8_t reg, uint8_t val, uint8_t mask, uint8_t *val_out)
{
	if (!exynos_acpm_available()) {
		return false;
	}
	uint32_t cmd[4] = {
		((uint32_t)type << 8) | (uint32_t)reg,
		(uint32_t)func | ((uint32_t)val << 8) | ((uint32_t)mask << 16),
		0u,
		0u,
	};
	if (acpm_lck != NULL) {
		lck_mtx_lock(acpm_lck);
	}
	bool ok = acpm_pmic_xfer_locked(cmd);
	if (acpm_lck != NULL) {
		lck_mtx_unlock(acpm_lck);
	}
	if (!ok || (cmd[1] >> 24) != 0u) {
		return false;
	}
	if (val_out != NULL) {
		*val_out = (uint8_t)(cmd[1] >> 8);
	}
	return true;
}

bool
exynos_acpm_pmic_read(uint8_t type, uint8_t reg, uint8_t *val_out)
{
	return exynos_acpm_pmic_op(ACPM_FUNC_READ, type, reg, 0u, 0u, val_out);
}

bool
exynos_acpm_pmic_write(uint8_t type, uint8_t reg, uint8_t val)
{
	return exynos_acpm_pmic_op(ACPM_FUNC_WRITE, type, reg, val, 0xffu, NULL);
}

bool
exynos_acpm_pmic_update(uint8_t type, uint8_t reg, uint8_t val, uint8_t mask)
{
	return exynos_acpm_pmic_op(ACPM_FUNC_UPDATE, type, reg, val, mask, NULL);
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
	uint64_t mbox_pa = 0, sram_pa = 0, sram_sz = 0;

	if (nami_fdt_available()) {
		nami_fdt_node_t n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,gs-acpm-ipc");
		if (n == NAMI_FDT_NODE_INVALID) {
			n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,acpm-ipc");
		}
		if (n == NAMI_FDT_NODE_INVALID) {
			n = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,exynos-acpm-ipc");
		}
		if (n != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(n)) {
			(void)nami_fdt_get_reg(n, 0, &mbox_pa, NULL);
			(void)nami_fdt_get_reg(n, 1, &sram_pa, &sram_sz);
		}
	}
	if (mbox_pa == 0) {
		(void)nami_board_prop_u64("acpm_mbox", &mbox_pa);
	}
	if (sram_pa == 0) {
		(void)nami_board_prop_u64("acpm_sram", &sram_pa);
	}
	if (mbox_pa == 0 || sram_pa == 0) {
		printf("NAMI EXYNOS ACPM: absent in FDT/board, skipping\n");
		return;
	}
	if (sram_sz < ACPM_INITDATA_OFF + 0x100u || sram_sz > (1u << 20)) {
		sram_sz = ACPM_SRAM_DEFAULT_SIZE;
	}

	acpm_lck_grp = lck_grp_alloc_init("exynos_acpm", LCK_GRP_ATTR_NULL);
	if (acpm_lck_grp != NULL) {
		acpm_lck = lck_mtx_alloc_init(acpm_lck_grp, LCK_ATTR_NULL);
	}

	acpm_mbox_va = nami_kpi_io_map(mbox_pa, 0x1000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	acpm_sram_va = nami_kpi_io_map(sram_pa, (vm_size_t)sram_sz, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (acpm_mbox_va == 0 || acpm_sram_va == 0) {
		printf("NAMI EXYNOS ACPM: map failed (mbox=%#llx sram=%#llx)\n",
		    (unsigned long long)mbox_pa, (unsigned long long)sram_pa);
		acpm_mbox_va = 0;
		acpm_sram_va = 0;
		return;
	}
	acpm_sram_sz = (uint32_t)sram_sz;
	(void)nami_vreg_register(&exynos_acpm_vreg_ops);
	printf("NAMI EXYNOS ACPM: ready (mbox=%#llx sram=%#llx+%#x)\n",
	    (unsigned long long)mbox_pa, (unsigned long long)sram_pa, acpm_sram_sz);
}

NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "exynos-acpm", exynos_acpm_init_early);
