/*
 * nami_qcom_platform.c — Qualcomm APSS watchdog, PM8150 SPMI RTC, and
 * IMEM/PON/PS_HOLD reboot driver (moved out of NamiPlatformExpert.cpp in SYS-44).
 *
 * Packaged in QcomSoC.kext; uses only consolidated v2-standard nami_kpi_*
 * and versioned NAMI_ABI_HEADER ops tables (nami_wdt_ops, nami_rtc_ops,
 * nami_reboot_ops).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stdint.h>
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/nami_board.h>
#include <sys/systm.h>

#include "nami_kpi.h"
#include "nami_qcom_pmic_profile.h"
#include "nami_qcom_soc.h"
#include "nami_reboot.h"
#include "nami_regmap.h"
#include "nami_rtc.h"
#include "nami_spmi.h"
#include "nami_stall.h"
#include "nami_wdt.h"

#ifdef NAMI_KEXT_BUILD
NAMI_KEXT_PLATFORM_PROVIDE("QcomSoC", NAMI_QCOM_SOC_ABI_VERSION);
#endif

/* --- Qualcomm APSS Watchdog (qcom,wdt) --- */
#define QCOM_WDT_RST            0x04u
#define QCOM_WDT_EN             0x08u
#define QCOM_WDT_STS            0x0cu
#define QCOM_WDT_BARK_TIME      0x10u
#define QCOM_WDT_BITE_TIME      0x14u
#define QCOM_WDT_HZ             32765u
#define QCOM_WDT_PET_S          5

static volatile uint32_t *qcom_wdt_va;
static uint32_t qcom_wdt_bark_intid;
static bool qcom_wdt_bark_inited;

static void
qcom_wdt_bark_isr(__unused void *arg)
{
	nami_kpi_irq_set_mask(qcom_wdt_bark_intid, true);
	volatile uint32_t *wdt = qcom_wdt_va;
	uint32_t bark_s = wdt ? (wdt[QCOM_WDT_BARK_TIME / 4] / QCOM_WDT_HZ) : 0;
	uint32_t bite_s = wdt ? (wdt[QCOM_WDT_BITE_TIME / 4] / QCOM_WDT_HZ) : 0;
	uint32_t sts    = wdt ? wdt[QCOM_WDT_STS / 4] : 0;
	nami_stall_wdt_bark_irq(qcom_wdt_bark_intid, bark_s, bite_s, sts);
}

static void
qcom_wdt_bark_setup(volatile uint32_t *wdt)
{
	if (wdt == NULL || qcom_wdt_bark_inited || !nami_stall_wdt_bark_enabled()) {
		return;
	}
	uint32_t en = wdt[QCOM_WDT_EN / 4];
	uint32_t bark = wdt[QCOM_WDT_BARK_TIME / 4];
	uint32_t bite = wdt[QCOM_WDT_BITE_TIME / 4];
	uint32_t nb = 20u * QCOM_WDT_HZ;
	if (!(en & 1u) || bite <= nb + 2u * QCOM_WDT_HZ) {
		printf("SWEET STALL: WDT bark not set up (en %#x bark %#x bite %#x)\n", en, bark, bite);
		return;
	}
	if (!nami_soc_irq(NAMI_IRQ_APSS_WDT, &qcom_wdt_bark_intid)) {
		printf("SWEET STALL: missing apss_wdt board IRQ, WDT bark off\n");
		return;
	}
	if (nami_kpi_irq_attach(qcom_wdt_bark_intid, NAMI_IRQ_LEVEL_HIGH, qcom_wdt_bark_isr, NULL) != 0) {
		printf("SWEET STALL: WDT bark: SPI %u not attached\n", qcom_wdt_bark_intid);
		return;
	}
	qcom_wdt_bark_inited = true;
	bool any = (nami_kpi_irq_set_affinity(qcom_wdt_bark_intid, NAMI_IRQ_AFFINITY_ANY) == 0);
	wdt[QCOM_WDT_BARK_TIME / 4] = nb;   /* BARK_TIME; BITE_TIME untouched */
	wdt[QCOM_WDT_EN / 4] = en | 2u;     /* bark interrupt on; enable bit kept */
	__asm__ volatile ("dsb sy" ::: "memory");
	printf("SWEET STALL: WDT bark at %u s (was %u s, interrupt off), bite %u s unchanged; en %#x -> %#x; SPI %u %s\n",
	    nb / QCOM_WDT_HZ, bark / QCOM_WDT_HZ, bite / QCOM_WDT_HZ, en, wdt[QCOM_WDT_EN / 4],
	    qcom_wdt_bark_intid, any ? "routed 1-of-N" : "routed to the pet thread's CPU (no 1-of-N)");
}

static void
qcom_wdt_thread(void *arg, wait_result_t wr __unused)
{
	volatile uint32_t *wdt = (volatile uint32_t *)arg;
	int reboot_s = 0;
	PE_parse_boot_argn("flamereboot", &reboot_s, sizeof(reboot_s));
	for (int t = 0; reboot_s <= 0 || t < reboot_s; t += QCOM_WDT_PET_S) {
		wdt[QCOM_WDT_RST / 4] = 1;
		if (t == 0) {
			qcom_wdt_bark_setup(wdt); /* bark at 20 s -> SWEET STALL dump (bite unchanged) */
		}
		delay_for_interval((uint32_t)QCOM_WDT_PET_S * 1000u, NSEC_PER_MSEC);
	}
	printf("FLAME WDT: flamereboot=%d reached, no more pets: reset follows\n", reboot_s);
	for (;;) {
		delay_for_interval(1000000u, NSEC_PER_MSEC);
	}
}

static bool
qcom_wdt_start(void)
{
	int enabled = 1;
	uint64_t wdt_pa = 0;
	PE_parse_boot_argn("flamewdt", &enabled, sizeof(enabled));
	if (!nami_soc_pa(NAMI_PA_APSS_WDT, &wdt_pa)) {
		printf("FLAME WDT: missing apss_wdt board address, skipping\n");
		return false;
	}
	volatile uint32_t *wdt = (volatile uint32_t *)nami_kpi_io_map(
	    wdt_pa, 0x1000, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	if (wdt == NULL) {
		printf("FLAME WDT: mapping failed\n");
		return false;
	}
	if (!(wdt[QCOM_WDT_EN / 4] & 1u)) {
		printf("FLAME WDT: not armed by the shim\n");
		return false;
	}
	wdt[QCOM_WDT_RST / 4] = 1;
	if (!enabled) {
		wdt[QCOM_WDT_EN / 4] = 0;
		printf("FLAME WDT: disabled (flamewdt=0)\n");
		return false;
	}
	qcom_wdt_va = wdt;
	thread_t thr = THREAD_NULL;
	if (kernel_thread_start(qcom_wdt_thread, (void *)wdt, &thr) == KERN_SUCCESS && thr != THREAD_NULL) {
		thread_deallocate(thr);
	}
	printf("FLAME WDT: petting every %d s\n", QCOM_WDT_PET_S);
	return true;
}

static bool
qcom_wdt_pet_nosleep(void)
{
	volatile uint32_t *wdt = qcom_wdt_va;
	if (wdt == NULL) {
		return false;
	}
	wdt[QCOM_WDT_RST / 4] = 1;
	__asm__ volatile ("dsb sy" ::: "memory");
	return (wdt[QCOM_WDT_EN / 4] & 1u) != 0;
}

static const struct nami_wdt_ops qcom_apss_wdt_ops = {
	NAMI_OPS_INIT(NAMI_WDT_OPS_ABI_VERSION, struct nami_wdt_ops),
	.name        = "qcom-apss-wdt",
	.start       = qcom_wdt_start,
	.pet_nosleep = qcom_wdt_pet_nosleep,
};

/* --- Qualcomm SPMI Read-Only RTC (driven by pmic.qcom data profile) --- */
static bool qcom_rtc_missing_logged;

static int
qcom_pm8150_rtc_read_seconds(uint64_t *secs_out)
{
	uint8_t b[4], again;
	if (secs_out == NULL) {
		return -1;
	}
	const struct nami_qcom_pmic_profile *prof =
	    nami_qcom_pmic_profile_lookup(nami_board_codename(), nami_board_soc(), NULL);
	if (prof == NULL || prof->rtc_sid == NAMI_QCOM_PMIC_SID_NONE || prof->rtc_rw_base == 0) {
		if (!qcom_rtc_missing_logged) {
			qcom_rtc_missing_logged = true;
			printf("NAMI RTC: no pmic.qcom profile loaded for %s; RTC unavailable\n",
			    nami_board_soc());
		}
		return -1;
	}
	unsigned rtc_sid = prof->rtc_sid;
	unsigned rtc_base = prof->rtc_rw_base;
	unsigned rdata0 = rtc_base + prof->rtc_rdata0_off;
	char rm_name[24];
	snprintf(rm_name, sizeof(rm_name), "qcom-spmi-sid%u", rtc_sid);
	nami_regmap_t *rm = nami_regmap_find_by_name(rm_name);
	if (rm == NULL) {
		return -1;
	}
	(void)nami_regmap_allow_range(rm, rtc_base, rtc_base | 0xffu, NAMI_REGMAP_PERM_READ);
	for (int tries = 0; tries < 3; tries++) {
		for (unsigned i = 0; i < 4; i++) {
			uint32_t v = 0;
			if (nami_regmap_read(rm, rdata0 + i, &v) != 0) {
				return -1;
			}
			b[i] = (uint8_t)v;
		}
		/* Low byte rolled over between reads: retry (matches Linux rtc-pm8xxx). */
		uint32_t v_again = 0;
		if (nami_regmap_read(rm, rdata0, &v_again) != 0) {
			return -1;
		}
		again = (uint8_t)v_again;
		if (again >= b[0]) {
			uint32_t secs = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
			    ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
			*secs_out = (uint64_t)secs;
			return 0;
		}
	}
	return -1;
}

static const struct nami_rtc_ops qcom_pm8150_rtc_ops = {
	NAMI_OPS_INIT(NAMI_RTC_OPS_ABI_VERSION, struct nami_rtc_ops),
	.name          = "qcom-pm8150-rtc",
	.flags         = NAMI_RTC_FLAG_READONLY,
	.read_seconds  = qcom_pm8150_rtc_read_seconds,
	.write_seconds = NULL,
};

/* --- Qualcomm IMEM Restart Cookie + PMIC PON + PS_HOLD Reboot/Shutdown --- */
#define QCOM_RESTART_BOOTLDR    0x77665500u

static volatile uint32_t *qcom_ps_hold_va;
static volatile uint32_t *qcom_imem_reason_va;

static void
qcom_reboot_map_regs(void)
{
	uint64_t ps_hold_pa = 0, imem_reason_pa = 0;
	if (nami_soc_pa(NAMI_PA_PS_HOLD, &ps_hold_pa)) {
		qcom_ps_hold_va = (volatile uint32_t *)nami_kpi_io_map(
		    ps_hold_pa, 0x1000, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
	}
	if (nami_soc_pa(NAMI_PA_IMEM_REASON, &imem_reason_pa)) {
		vm_offset_t page = nami_kpi_io_map(
		    imem_reason_pa & ~0xfffULL, 0x1000, NAMI_IO_MAP_DEVICE | NAMI_IO_MAP_PERMANENT);
		if (page != 0) {
			qcom_imem_reason_va = (volatile uint32_t *)((uintptr_t)page + (imem_reason_pa & 0xfffULL));
		}
	}
}

static void
qcom_reboot_prepare(uint32_t reason)
{
	if (reason == NAMI_REBOOT_REASON_SHUTDOWN) {
		/* Program PM8150 PS_HOLD = SHUTDOWN (0x4) and clear bootloader cookie before PSCI_SYSTEM_OFF. */
		(void)sweet_pon_set_reboot_reason(0x00u);
		if (qcom_imem_reason_va != NULL) {
			*qcom_imem_reason_va = 0;
		}
		(void)sweet_pon_set_ps_hold_shutdown();
	} else if (reason == NAMI_REBOOT_REASON_BOOTLOADER) {
		(void)sweet_pon_set_reboot_reason(0x02u); /* PON_REASON_BOOTLOADER */
		if (qcom_imem_reason_va != NULL) {
			*qcom_imem_reason_va = QCOM_RESTART_BOOTLDR;
		}
	} else {
		(void)sweet_pon_set_reboot_reason(0x00u); /* normal reboot into boot slot */
		if (qcom_imem_reason_va != NULL) {
			*qcom_imem_reason_va = 0;
		}
	}
}

static void
qcom_reboot_fallback_hw(bool halt __unused)
{
	if (qcom_ps_hold_va != NULL) {
		*qcom_ps_hold_va = 0;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static const struct nami_reboot_ops qcom_platform_reboot_ops = {
	NAMI_OPS_INIT(NAMI_REBOOT_OPS_ABI_VERSION, struct nami_reboot_ops),
	.name        = "qcom-pon-imem",
	.prepare     = qcom_reboot_prepare,
	.fallback_hw = qcom_reboot_fallback_hw,
};

static void
qcom_platform_register(void)
{
	(void)nami_wdt_register(&qcom_apss_wdt_ops);
	(void)nami_rtc_register(&qcom_pm8150_rtc_ops);
	(void)nami_reboot_register(&qcom_platform_reboot_ops);
}
STARTUP(TUNABLES, STARTUP_RANK_MIDDLE, qcom_platform_register);
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, qcom_reboot_map_regs);

#endif /* ARM64_BOARD_CONFIG_NAMI */
