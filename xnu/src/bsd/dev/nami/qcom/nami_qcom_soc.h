/*
 * nami_qcom_soc.h — Versioned QcomSoC platform kext interface (SYS-64).
 *
 * Driver kexts that call into QcomSoC directly (SCM, RPMh, SPMI, TLMM, GENI,
 * SMMU/VMMU/MDPMMU, CPUFreq, Thermal, and the modem/ADSP link) MUST include
 * this header instead of declaring those functions `extern` themselves.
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
#ifdef KERNEL
#include <kern/locks.h>
#endif

#include "nami_kext.h"
#include "nami_qcom_scm.h"
#include "nami_spmi.h"
#include "nami_tlmm.h"
#include "nami_geni.h"
#include "nami_bb.h"
#include "nami_ssr.h"

#define NAMI_QCOM_SOC_ABI_VERSION 1u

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

/* ---- SMMU: Venus VMMU & Display MDPMMU (qcom/nami_vmmu.c) ---- */
int      sweet_vmmu_k_attach(uint32_t cb, uint64_t l1);
uint32_t sweet_vmmu_k_alloc(uint32_t size, uint32_t fixed_iova, void **kva_out, uint32_t *plen_out);
uint32_t sweet_vmmu_k_map_surface(uint32_t surf_id, uint32_t *plen_out, uint32_t info[4]);
uint32_t sweet_vmmu_k_map_phys(uint64_t pa, uint32_t len, uint32_t fixed_iova);
int      sweet_vmmu_k_unmap(uint32_t iova);
int      sweet_vmmu_k_sync(uint64_t iova, uint64_t len, uint32_t op);
void     sweet_vmmu_k_reset(const char *why);
void     sweet_vmmu_k_detach(void);
void     sweet_vmmu_k_status(uint32_t *maps, uint64_t *bytes, uint32_t *fsr, uint64_t *far, uint32_t *sid);

int      sweet_mdpmmu_enable(void);
int      sweet_mdpmmu_disable(void);
bool     sweet_mdpmmu_active(void);
void     sweet_mdpmmu_status(void);
int      sweet_mdpmmu_acquire(uint32_t surf_id, uint64_t mem_key, uint32_t *iova_out, int *slot_out);
int      sweet_mdpmmu_acquire_rw(uint32_t surf_id, uint64_t mem_key, uint32_t *iova_out, int *slot_out);
uint32_t sweet_mdpmmu_faults(void);
void     sweet_mdpmmu_release(int slot);
void     sweet_mdpmmu_reap(bool all_idle);

/* ---- CPUFreq & Thermal (qcom/nami_qcom_cpufreq.c, qcom/nami_thermal.c) ---- */
int      sweet_cpufreq_bcl_cap(unsigned dom, uint32_t max_khz);
void     sweet_cpufreq_boost(int why);
void     sweet_cpufreq_frame(void);
void     sweet_cpufreq_display_changed(void);
int      sweet_thermal_torch_dc(void);

/* ---- IPCC, QMP & shared-memory locks (qcom/nami_bb.c, qcom/nami_mpss.c) ---- */
void     sweet_ipcc_register_adsp(void (*wake_fn)(void));
void     sweet_ipcc_drain(void);
bool     sweet_ipcc_irq_live(void);
void     sweet_ipcc_take_adsp(uint32_t *glink_cnt, uint32_t *smp2p_cnt);
int      sweet_qmp_send(const char *msg);
#ifdef KERNEL
extern lck_mtx_t redwood_aop_mailbox_lock;
extern lck_mtx_t redwood_smem_alloc_lock;
#endif

#ifdef __cplusplus
}
#endif

#if defined(NAMI_KEXT_BUILD) && !defined(NAMI_QCOM_SOC_PROVIDER)
NAMI_KEXT_PLATFORM_REQUIRE("QcomSoC", NAMI_QCOM_SOC_ABI_VERSION);
#endif

#endif /* !_NAMI_QCOM_SOC_H_ */
