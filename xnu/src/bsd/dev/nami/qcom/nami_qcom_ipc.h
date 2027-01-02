/*
 * nami_qcom_ipc.h — Versioned QcomIPC platform kext interface (SYS-72).
 *
 * Driver kexts that call into QcomIPC directly (MPSS/ADSP GLINK/QRTR link,
 * IPCC, SMEM allocation locks, AOSS QMP mailbox, and SSR subsystem notices)
 * MUST include this header instead of declaring those functions `extern`
 * themselves.
 *
 * Including this header in a non-provider kext build automatically stamps a
 * NAMI_PLAT_ABI_REQUIRES("QcomIPC", NAMI_QCOM_IPC_ABI_VERSION) record into
 * __DATA_CONST,__nami_plat_abi.  QcomIPC stamps NAMI_PLAT_ABI_PROVIDES with
 * the same version (and matches platform_abi_version in QcomIPC/kext.toml).
 * Both tools/build-device-kexts.py and tools/nami-kext-link.py refuse any
 * version mismatch or unversioned import.
 *
 * Bump NAMI_QCOM_IPC_ABI_VERSION (and platform_abi_version in QcomIPC/kext.toml)
 * whenever any signature, struct layout, or constant in this interface changes
 * incompatibly.
 */
#ifndef _NAMI_QCOM_IPC_H_
#define _NAMI_QCOM_IPC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nami_kext.h"
#include "nami_bb.h"
#include "nami_ssr.h"

#define NAMI_QCOM_IPC_ABI_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif

/* ---- IPCC, QMP & shared-memory locks (qcom/nami_bb.c, qcom/nami_mpss.c) ---- */
void     sweet_ipcc_register_adsp(void (*wake_fn)(void));
void     sweet_ipcc_drain(void);
bool     sweet_ipcc_irq_live(void);
void     sweet_ipcc_take_adsp(uint32_t *glink_cnt, uint32_t *smp2p_cnt);
int      sweet_qmp_send(const char *msg);
void     nami_qcom_ipc_aop_lock(void);
void     nami_qcom_ipc_aop_unlock(void);
void     nami_qcom_ipc_smem_lock(void);
void     nami_qcom_ipc_smem_unlock(void);

#ifdef __cplusplus
}
#endif

#if defined(NAMI_KEXT_BUILD) && !defined(NAMI_QCOM_IPC_PROVIDER)
NAMI_KEXT_PLATFORM_REQUIRE("QcomIPC", NAMI_QCOM_IPC_ABI_VERSION);
#endif

#endif /* !_NAMI_QCOM_IPC_H_ */
