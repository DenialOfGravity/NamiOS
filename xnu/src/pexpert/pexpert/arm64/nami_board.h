/*
 * nami_board.h — Boot-time board metadata and SoC physical address lookup (SYS-11).
 *
 * Populated once in PE_init_platform(FALSE, ...) directly after SecureDTInit()
 * from the Apple Device Tree node /chosen/nami-board (generated from
 * devices/<codename>/device.toml).
 */
#ifndef _PEXPERT_ARM64_NAMI_BOARD_H
#define _PEXPERT_ARM64_NAMI_BOARD_H

#ifndef ASSEMBLER
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum nami_pa_id {
	NAMI_PA_SMEM = 0,
	NAMI_PA_SMEM_SIZE,
	NAMI_PA_TCSR_MUTEX,
	NAMI_PA_SMEM_LOCK,
	NAMI_PA_APPS_SMMU,
	NAMI_PA_AOSS_QMP,
	NAMI_PA_IPCC,
	NAMI_PA_TSENS0_TM,
	NAMI_PA_TSENS1_TM,
	NAMI_PA_GPU,
	NAMI_PA_GPU_RSCC,
	NAMI_PA_GPUCC,
	NAMI_PA_GPU_SMMU,
	NAMI_PA_GPU_ZAP,
	NAMI_PA_KREGISTRY,
	NAMI_PA_ADSP_MEM,
	NAMI_PA_ADSP_MEM_SIZE,
	NAMI_PA_MPSS_MEM,
	NAMI_PA_MPSS_MEM_SIZE,
	NAMI_PA_WLAN_MSA,
	NAMI_PA_WLAN_WCSS,
	NAMI_PA_QUP0_WRAPPER,
	NAMI_PA_BT_UART_SE,
	NAMI_PA_HAPTICS_SE,
	NAMI_PA_GCC,
	NAMI_PA_CAMCC,
	NAMI_PA_COUNT
} nami_pa_id_t;

void nami_board_init_dt(void);
bool nami_soc_pa(nami_pa_id_t id, uint64_t *out_pa);

const char *nami_board_codename(void);
const char *nami_board_model(void);
const char *nami_board_soc(void);
const char *nami_board_gpu_model(void);
const char *nami_board_default_bootargs(void);
const char *nami_board_source(void);

#ifdef __cplusplus
}
#endif
#endif /* !ASSEMBLER */

#endif /* !_PEXPERT_ARM64_NAMI_BOARD_H */
