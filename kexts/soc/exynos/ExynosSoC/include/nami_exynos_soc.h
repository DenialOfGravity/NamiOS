/*
 * nami_exynos_soc.h — Versioned platform interface exported by ExynosSoC.kext (SYS-78).
 *
 * Mirrors qcom/nami_qcom_soc.h: peripheral kexts should prefer core/nami_bus.h
 * (nami_spi_*, nami_i2c_*, nami_gpio_*, nami_vreg_*) so they stay vendor-neutral;
 * Exynos/Tensor SoC block kexts that need direct ACPM or secure PMU SMC access
 * include this header and automatically stamp NAMI_KEXT_PLATFORM_REQUIRE.
 */
#ifndef _NAMI_EXYNOS_SOC_H_
#define _NAMI_EXYNOS_SOC_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_EXYNOS_SOC_ABI_VERSION 1u

#if defined(NAMI_KEXT_BUILD) && !defined(NAMI_EXYNOS_SOC_PROVIDER)
#include "nami_kext.h"
NAMI_KEXT_PLATFORM_REQUIRE("ExynosSoC", NAMI_EXYNOS_SOC_ABI_VERSION);
#endif

/* ACPM MFD PMIC slave/type IDs (S2MPG12 on GS201 channel 2). */
#define EXYNOS_ACPM_PMIC_TYPE_COMMON 0u
#define EXYNOS_ACPM_PMIC_TYPE_PM     1u
#define EXYNOS_ACPM_PMIC_TYPE_RTC    2u
#define EXYNOS_ACPM_PMIC_TYPE_METER  3u

/* Returns true once ACPM mailbox + SRAM have been mapped and validated. */
bool exynos_acpm_available(void);

/* Polled ACPM PMIC/MFD register access on S2MPG12 channel 2. */
bool exynos_acpm_pmic_read(uint8_t type, uint8_t reg, uint8_t *val_out);
bool exynos_acpm_pmic_write(uint8_t type, uint8_t reg, uint8_t val);
bool exynos_acpm_pmic_update(uint8_t type, uint8_t reg, uint8_t val, uint8_t mask);

/* Secure PMU register access via TENSOR_SMC_PMU_SEC_REG (0x82000504). */
uint64_t exynos_pmu_sec_read(uint64_t reg_pa);
void     exynos_pmu_sec_write(uint64_t reg_pa, uint64_t val);

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_EXYNOS_SOC_H_ */
