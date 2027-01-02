/*
 * exynos_platform.c — Samsung Exynos / Google Tensor (GS201) reboot, shutdown,
 * and S3C watchdog drivers (SYS-78).
 *
 * Adapted from hackios-cheetah-27.2/drivers/board/lynx_power.c (APSL-2.0).
 * Registers core/nami_reboot.h (`nami_reboot_ops`) and core/nami_wdt.h
 * (`nami_wdt_ops`) during early boot so NamiPlatformExpert stays vendor-neutral.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef KERNEL
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/arm64/nami_board.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "nami_abi.h"
#include "nami_exynos_soc.h"
#include "nami_fdt.h"
#include "nami_kext.h"
#include "nami_kpi.h"
#include "nami_reboot.h"
#include "nami_startup.h"
#include "nami_wdt.h"

NAMI_KEXT_PLATFORM_PROVIDE("ExynosSoC", NAMI_EXYNOS_SOC_ABI_VERSION);
#else
#include <stdio.h>
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#endif

/* Secure PMU SMC & register offsets (GS101/GS201). */
#define TENSOR_SMC_PMU_SEC_REG  0x82000504ULL
#define PSCI_SYSTEM_RESET2      0xc4000012ULL
#define PMU_REBOOT_CMD_OFF      0x0810ULL
#define PMU_PS_HOLD_CTL_OFF     0x3e9cULL
#define PS_HOLD_OUTPUT_HIGH     (1ULL << 8)
#define REBOOT_COOKIE_FASTBOOT  0xfcULL

/* S2MPG12 RTC registers cleared before PSCI_SYSTEM_OFF to prevent auto-restart. */
#define RTC_SMPL_REG            0x02u
#define RTC_WTSR_REG            0x03u
#define RTC_SMPL_EN             0x01u
#define RTC_WTSR_EN             0x01u
#define RTC_COLDRST_EN          0x10u

/* Samsung S3C/Exynos WDT register offsets and bits. */
#define EXYNOS_WTCON                 0x00u
#define EXYNOS_WTDAT                 0x04u
#define EXYNOS_WTCNT                 0x08u
#define EXYNOS_WTCLRINT              0x0cu
#define EXYNOS_WTCON_RSTEN           (1u << 0)
#define EXYNOS_WTCON_INTEN           (1u << 2)
#define EXYNOS_WTCON_CLKSEL_SHIFT    3u
#define EXYNOS_WTCON_CLKSEL_MASK     (3u << 3)
#define EXYNOS_WTCON_ENABLE          (1u << 5)
#define EXYNOS_WTCON_PRESCALER_SHIFT 8u
#define EXYNOS_WTCON_PRESCALER_MASK  (0xffu << 8)
#define EXYNOS_WDT_COUNT_MASK        0xffffu
#define EXYNOS_WDT_DEFAULT_RELOAD    22500u /* 30 s @ 24.576 MHz / (256 * 128) = 750 Hz */
#define EXYNOS_WDT_PET_S             5u
#define EXYNOS_WDT_PET_MS            (EXYNOS_WDT_PET_S * 1000u)

static volatile uint32_t *exynos_wdt_va[2];
static uint32_t exynos_wdt_reload[2];

static inline void
exynos_wdt_mb(void)
{
#ifdef __aarch64__
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	__sync_synchronize();
#endif
}

/*
 * Decide whether the kernel should adopt and pet a shim-armed Exynos WDT.
 *
 * Mirrors QcomSoC's qcom_wdt_start(): adopt any shim-armed hardware WDT by
 * default (even when XNU's Apple MACHINE_TIMEOUT switch `wdt=-1` is set in
 * device.toml), while honoring explicit disable overrides:
 *   - `namiwdt=0` / `namiwdt=-1`
 *   - `exynoswdt=0` / `exynoswdt=-1`
 *   - `flamewdt=0` / `flamewdt=-1`
 *   - `wdt=0`
 */
static bool
exynos_wdt_should_keep_armed(bool has_namiwdt, int namiwdt,
    bool has_exynoswdt, int exynoswdt,
    bool has_flamewdt, int flamewdt,
    bool has_wdt, int wdt_arg)
{
	if (has_namiwdt && namiwdt <= 0) {
		return false;
	}
	if (has_exynoswdt && exynoswdt <= 0) {
		return false;
	}
	if (has_flamewdt && flamewdt <= 0) {
		return false;
	}
	if (has_wdt && wdt_arg == 0) {
		return false;
	}
	return true;
}

static uint32_t
exynos_wdt_clksel_div(uint32_t wtcon)
{
	return 16u << ((wtcon & EXYNOS_WTCON_CLKSEL_MASK) >> EXYNOS_WTCON_CLKSEL_SHIFT);
}

static uint32_t
exynos_wdt_prescaler_div(uint32_t wtcon)
{
	return ((wtcon & EXYNOS_WTCON_PRESCALER_MASK) >> EXYNOS_WTCON_PRESCALER_SHIFT) + 1u;
}

/*
 * Adopt or disable one Exynos WDT MMIO block.
 * Returns true if the watchdog is armed and was adopted (with an immediate pet).
 */
static bool
exynos_wdt_adopt_regs(volatile uint32_t *w, bool keep_armed, uint32_t *out_reload,
    uint32_t *out_con_before, uint32_t *out_con_after)
{
	if (w == NULL) {
		return false;
	}
	uint32_t con = w[EXYNOS_WTCON / 4u];
	uint32_t dat = w[EXYNOS_WTDAT / 4u] & EXYNOS_WDT_COUNT_MASK;
	uint32_t reload = dat ? dat : EXYNOS_WDT_DEFAULT_RELOAD;
	if (out_reload != NULL) {
		*out_reload = reload;
	}
	if (out_con_before != NULL) {
		*out_con_before = con;
	}
	if (!(con & EXYNOS_WTCON_ENABLE)) {
		if (out_con_after != NULL) {
			*out_con_after = con;
		}
		return false;
	}
	if (!keep_armed) {
		w[EXYNOS_WTCON / 4u] = con & ~(EXYNOS_WTCON_ENABLE | EXYNOS_WTCON_INTEN | EXYNOS_WTCON_RSTEN);
		exynos_wdt_mb();
		if (out_con_after != NULL) {
			*out_con_after = w[EXYNOS_WTCON / 4u];
		}
		return false;
	}
	/* Immediate pet on takeover before the periodic petting thread runs. */
	w[EXYNOS_WTCNT / 4u] = reload;
	w[EXYNOS_WTCLRINT / 4u] = 1u;
	exynos_wdt_mb();
	if (out_con_after != NULL) {
		*out_con_after = w[EXYNOS_WTCON / 4u];
	}
	return true;
}

static bool
exynos_wdt_pet_regs(volatile uint32_t *w, uint32_t reload)
{
	if (w == NULL) {
		return false;
	}
	if (!(w[EXYNOS_WTCON / 4u] & EXYNOS_WTCON_ENABLE)) {
		return false;
	}
	uint32_t cnt = (reload & EXYNOS_WDT_COUNT_MASK) ? (reload & EXYNOS_WDT_COUNT_MASK) : EXYNOS_WDT_DEFAULT_RELOAD;
	w[EXYNOS_WTCNT / 4u] = cnt;
	w[EXYNOS_WTCLRINT / 4u] = 1u;
	return true;
}

static bool
exynos_wdt_pet_nosleep(void)
{
	bool any = false;
	for (unsigned i = 0; i < 2u; i++) {
		if (exynos_wdt_pet_regs(exynos_wdt_va[i], exynos_wdt_reload[i])) {
			any = true;
		}
	}
	exynos_wdt_mb();
	return any;
}

#ifdef KERNEL
static uint64_t exynos_pmu_pa;

uint64_t
exynos_pmu_sec_read(uint64_t reg_pa)
{
	struct nami_smccc_res res = { 0 };
	nami_kpi_smccc_call(TENSOR_SMC_PMU_SEC_REG, reg_pa, 0u, 0u,
	    0u, 0u, 0u, 0u, NAMI_SMCCC_CONDUIT_SMC, &res);
	return res.a0;
}

void
exynos_pmu_sec_write(uint64_t reg_pa, uint64_t val)
{
	struct nami_smccc_res res = { 0 };
	nami_kpi_smccc_call(TENSOR_SMC_PMU_SEC_REG, reg_pa, 1u, val,
	    0u, 0u, 0u, 0u, NAMI_SMCCC_CONDUIT_SMC, &res);
}

static void
exynos_disable_pmic_auto_restart(void)
{
	if (!exynos_acpm_available()) {
		return;
	}
	uint8_t smpl = 0, wtsr = 0, smpl_after = 0, wtsr_after = 0;
	bool ok = exynos_acpm_pmic_read(EXYNOS_ACPM_PMIC_TYPE_RTC, RTC_SMPL_REG, &smpl) &&
	    exynos_acpm_pmic_read(EXYNOS_ACPM_PMIC_TYPE_RTC, RTC_WTSR_REG, &wtsr) &&
	    exynos_acpm_pmic_update(EXYNOS_ACPM_PMIC_TYPE_RTC, RTC_SMPL_REG, 0u, RTC_SMPL_EN) &&
	    exynos_acpm_pmic_update(EXYNOS_ACPM_PMIC_TYPE_RTC, RTC_WTSR_REG, 0u, RTC_WTSR_EN | RTC_COLDRST_EN);
	(void)exynos_acpm_pmic_read(EXYNOS_ACPM_PMIC_TYPE_RTC, RTC_SMPL_REG, &smpl_after);
	(void)exynos_acpm_pmic_read(EXYNOS_ACPM_PMIC_TYPE_RTC, RTC_WTSR_REG, &wtsr_after);
	printf("NAMI EXYNOS REBOOT: S2MPG12 SMPL %#x->%#x WTSR %#x->%#x (%s)\n",
	    smpl, smpl_after, wtsr, wtsr_after, ok ? "ok" : "acpm err");
}

static void
exynos_reboot_prepare(uint32_t reason)
{
	if (exynos_pmu_pa == 0) {
		return;
	}
	if (reason == NAMI_REBOOT_REASON_BOOTLOADER) {
		exynos_pmu_sec_write(exynos_pmu_pa + PMU_REBOOT_CMD_OFF, REBOOT_COOKIE_FASTBOOT);
		uint64_t rb = exynos_pmu_sec_read(exynos_pmu_pa + PMU_REBOOT_CMD_OFF);
		printf("NAMI EXYNOS REBOOT: programmed fastboot cookie (0xfc, readback=%#llx) -> PSCI_SYSTEM_RESET2\n",
		    (unsigned long long)rb);
		__asm__ volatile ("dsb sy" ::: "memory");
		/*
		 * GS101/GS201 ABL only honors PMU_REBOOT_CMD (0xfc -> fastboot) across
		 * a warm reset (PSCI_SYSTEM_RESET2, 0xc4000012); PSCI_SYSTEM_RESET
		 * (0x84000009) cold-resets straight back into Android.
		 */
		struct nami_smccc_res res = { 0 };
		nami_kpi_smccc_call(PSCI_SYSTEM_RESET2, 0ULL, 0ULL, 0ULL,
		    0ULL, 0ULL, 0ULL, 0ULL, NAMI_SMCCC_CONDUIT_SMC, &res);
	} else if (reason == NAMI_REBOOT_REASON_SHUTDOWN) {
		exynos_disable_pmic_auto_restart();
		exynos_pmu_sec_write(exynos_pmu_pa + PMU_REBOOT_CMD_OFF, 0ULL);
	} else {
		exynos_pmu_sec_write(exynos_pmu_pa + PMU_REBOOT_CMD_OFF, 0ULL);
	}
}

static void
exynos_reboot_fallback_hw(bool halt)
{
	if (!halt || exynos_pmu_pa == 0) {
		return;
	}
	uint64_t hold = exynos_pmu_sec_read(exynos_pmu_pa + PMU_PS_HOLD_CTL_OFF);
	printf("NAMI EXYNOS REBOOT: PSCI SYSTEM_OFF returned, dropping PS_HOLD (%#llx)\n",
	    (unsigned long long)hold);
	exynos_pmu_sec_write(exynos_pmu_pa + PMU_PS_HOLD_CTL_OFF, hold & ~PS_HOLD_OUTPUT_HIGH);
	nami_kpi_delay_us(500000u);
}

static const struct nami_reboot_ops exynos_pmu_reboot_ops = {
	NAMI_OPS_INIT(NAMI_REBOOT_OPS_ABI_VERSION, struct nami_reboot_ops),
	.name        = "exynos-pmu-reboot",
	.prepare     = exynos_reboot_prepare,
	.fallback_hw = exynos_reboot_fallback_hw,
};

/* --- Exynos S3C Watchdogs (CL0 / CL1) --- */

static void
exynos_wdt_thread(__unused void *arg, __unused wait_result_t wr)
{
	int reboot_s = 0;
	if (!PE_parse_boot_argn("namireboot", &reboot_s, sizeof(reboot_s))) {
		(void)PE_parse_boot_argn("flamereboot", &reboot_s, sizeof(reboot_s));
	}
	for (int t = 0; reboot_s <= 0 || t < reboot_s; t += (int)EXYNOS_WDT_PET_S) {
		if (!exynos_wdt_pet_nosleep()) {
			return;
		}
		nami_kpi_sleep_ms(EXYNOS_WDT_PET_MS);
	}
	printf("NAMI EXYNOS WDT: namireboot=%d reached, no more pets: reset follows\n", reboot_s);
	for (;;) {
		nami_kpi_sleep_ms(1000000u);
	}
}

static bool
exynos_wdt_start(void)
{
	uint64_t pa[2] = { 0, 0 };
	if (nami_fdt_available()) {
		nami_fdt_node_t n0 = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,gs201-cl0-wdt");
		if (n0 == NAMI_FDT_NODE_INVALID) {
			n0 = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,s3c2410-wdt");
		}
		if (n0 != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(n0)) {
			(void)nami_fdt_get_reg(n0, 0, &pa[0], NULL);
		}
		nami_fdt_node_t n1 = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "google,gs201-cl1-wdt");
		if (n1 != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(n1)) {
			(void)nami_fdt_get_reg(n1, 0, &pa[1], NULL);
		}
	}
	if (pa[0] == 0) {
		(void)nami_board_prop_u64("wdt_cl0", &pa[0]);
	}
	if (pa[1] == 0) {
		(void)nami_board_prop_u64("wdt_cl1", &pa[1]);
	}
	if (pa[0] == 0 && pa[1] == 0) {
		printf("NAMI EXYNOS WDT: absent in FDT/board, skipping\n");
		return false;
	}

	int namiwdt = 1, exynoswdt = 1, flamewdt = 1, wdt_arg = -1;
	bool has_namiwdt = PE_parse_boot_argn("namiwdt", &namiwdt, sizeof(namiwdt));
	bool has_exynoswdt = PE_parse_boot_argn("exynoswdt", &exynoswdt, sizeof(exynoswdt));
	bool has_flamewdt = PE_parse_boot_argn("flamewdt", &flamewdt, sizeof(flamewdt));
	bool has_wdt = PE_parse_boot_argn("wdt", &wdt_arg, sizeof(wdt_arg));
	bool keep_armed = exynos_wdt_should_keep_armed(
	    has_namiwdt, namiwdt, has_exynoswdt, exynoswdt,
	    has_flamewdt, flamewdt, has_wdt, wdt_arg);
	bool any_armed = false;
	bool any_disabled = false;

	for (unsigned i = 0; i < 2u; i++) {
		if (pa[i] == 0) {
			continue;
		}
		volatile uint32_t *w = (volatile uint32_t *)nami_kpi_io_map(
		    pa[i], 0x1000u, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		if (w == NULL) {
			continue;
		}
		exynos_wdt_va[i] = w;
		uint32_t reload = 0, con_before = 0, con_after = 0;
		bool adopted = exynos_wdt_adopt_regs(w, keep_armed, &reload, &con_before, &con_after);
		exynos_wdt_reload[i] = reload;
		if (adopted) {
			any_armed = true;
			printf("NAMI EXYNOS WDT%u: adopted shim-armed watchdog (con %#x presc=/%u div=/%u reload %u)\n",
			    i, con_before, exynos_wdt_prescaler_div(con_before),
			    exynos_wdt_clksel_div(con_before), reload);
		} else if ((con_before & EXYNOS_WTCON_ENABLE) != 0 && !keep_armed) {
			any_disabled = true;
			printf("NAMI EXYNOS WDT%u: disabled by boot-arg (con %#x -> %#x)\n",
			    i, con_before, con_after);
		}
	}

	if (!any_armed) {
		if (!any_disabled) {
			printf("NAMI EXYNOS WDT: not armed by shim\n");
		}
		return false;
	}

	thread_t thr = THREAD_NULL;
	if (kernel_thread_start(exynos_wdt_thread, NULL, &thr) == KERN_SUCCESS && thr != THREAD_NULL) {
		thread_deallocate(thr);
	}
	printf("NAMI EXYNOS WDT: petting armed watchdogs every %u ms\n", EXYNOS_WDT_PET_MS);
	return true;
}

static const struct nami_wdt_ops exynos_s3c_wdt_ops = {
	NAMI_OPS_INIT(NAMI_WDT_OPS_ABI_VERSION, struct nami_wdt_ops),
	.name        = "exynos-s3c-wdt",
	.start       = exynos_wdt_start,
	.pet_nosleep = exynos_wdt_pet_nosleep,
};

static void
exynos_platform_init_early(void)
{
	if (nami_fdt_available()) {
		nami_fdt_node_t pmu = nami_fdt_find_compatible(NAMI_FDT_NODE_INVALID, "samsung,gs101-pmu");
		if (pmu != NAMI_FDT_NODE_INVALID && nami_fdt_node_enabled(pmu)) {
			(void)nami_fdt_get_reg(pmu, 0, &exynos_pmu_pa, NULL);
		}
	}
	if (exynos_pmu_pa == 0) {
		(void)nami_board_prop_u64("pmu", &exynos_pmu_pa);
	}
	if (exynos_pmu_pa != 0) {
		(void)nami_reboot_register(&exynos_pmu_reboot_ops);
		printf("NAMI EXYNOS PLATFORM: registered PMU reboot (%#llx)\n",
		    (unsigned long long)exynos_pmu_pa);
	}
	(void)nami_wdt_register(&exynos_s3c_wdt_ops);
}

NAMI_STARTUP_ENTRY(NAMI_STARTUP_RANK_PROFILE, "exynos-platform", exynos_platform_init_early);
#endif /* KERNEL */
