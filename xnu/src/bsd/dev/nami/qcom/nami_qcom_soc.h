/*
 * nami_qcom_soc.h — Versioned QcomSoC platform kext interface (SYS-64, SYS-72).
 *
 * Driver kexts that call into QcomSoC directly (SCM, RPMh, SPMI, TLMM, GENI,
 * and CPUFreq) MUST include this header instead of declaring those functions
 * `extern` themselves.  Modem/ADSP IPC (GLINK/QRTR/IPCC/QMP/SSR) moved to
 * QcomIPC (`nami_qcom_ipc.h`) and SMMU/VMMU/MDPMMU moved to QcomSMMU via
 * `core/nami_iommu.h` in SYS-72.
 *
 * Including this header in a non-provider kext build automatically stamps a
 * NAMI_PLAT_ABI_REQUIRES("QcomSoC", NAMI_QCOM_SOC_ABI_VERSION) record into
 * __DATA_CONST,__nami_plat_abi.  QcomSoC stamps NAMI_PLAT_ABI_PROVIDES with
 * the same version (and matches platform_abi_version in QcomSoC/kext.toml).
 * Both tools/build-device-kexts.py and tools/nami-kext-link.py refuse any
 * version mismatch or unversioned import.
 *
 * Bump NAMI_QCOM_SOC_ABI_VERSION (and platform_abi_version in QcomSoC/kext.toml)
 * whenever any signature, struct layout, or constant in this interface changes
 * incompatibly.
 */
#ifndef _NAMI_QCOM_SOC_H_
#define _NAMI_QCOM_SOC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nami_kext.h"
#include "nami_qcom_scm.h"
#include "nami_spmi.h"
#include "nami_tlmm.h"
#include "nami_geni.h"

#define NAMI_QCOM_SOC_ABI_VERSION 2u

#ifdef __cplusplus
extern "C" {
#endif

/* ---- RPMh (qcom/nami_rpmh.c) ---- */
int      sweet_rpmh_write(const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);
int      sweet_rpmh_vote(unsigned client, const char *res, unsigned n, const uint32_t *offsets, const uint32_t *values);
int      sweet_rpmh_vreg_enable(const char *res, unsigned mv);
int      sweet_rpmh_last_vote(uint32_t addr, uint32_t *val_out);
int      sweet_rpmh_tcs_peek(unsigned t, uint32_t *enable, uint32_t *addr, uint32_t *data, unsigned max, unsigned *ncmd);
int      sweet_rpmh_name(uint32_t address, char *out, unsigned len);
int      sweet_rpmh_find(const char *res, uint32_t *address);
int      sweet_rpmh_arc_top(const char *res, uint32_t *top_out);
uint32_t sweet_rpmh_agg_get(void);
unsigned sweet_rpmh_sw_flags(void);
void     sweet_rpmh_sw_tick(void);

/* ---- CPUFreq (qcom/nami_qcom_cpufreq.c) ---- */
int      sweet_cpufreq_bcl_cap(unsigned dom, uint32_t max_khz);
void     sweet_cpufreq_boost(int why);
void     sweet_cpufreq_boost_set(int on);
int      sweet_cpufreq_cap(unsigned dom, uint32_t max_khz);
void     sweet_cpufreq_frame(void);
int      sweet_cpufreq_gov(int on, unsigned period_ms);
void     sweet_cpufreq_log(void);
void     sweet_cpufreq_manual(unsigned dom);
int      sweet_cpufreq_set(unsigned dom, unsigned idx, const char *why);
void     sweet_cpufreq_table_log(unsigned dom);
void     sweet_cpufreq_display_changed(void);

#ifdef __cplusplus
}
#endif

#if defined(NAMI_KEXT_BUILD) && !defined(NAMI_QCOM_SOC_PROVIDER)
NAMI_KEXT_PLATFORM_REQUIRE("QcomSoC", NAMI_QCOM_SOC_ABI_VERSION);
#endif

#endif /* !_NAMI_QCOM_SOC_H_ */
