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
	/* SPMI PMIC arbiter */
	NAMI_PA_SPMI_CORE,
	NAMI_PA_SPMI_CHNLS,
	NAMI_PA_SPMI_OBS,
	NAMI_PA_SPMI_INTR,
	NAMI_PA_SPMI_CNFG,
	/* TLMM GPIO controller and tiles */
	NAMI_PA_TLMM,
	NAMI_PA_TLMM_SOUTH,
	NAMI_PA_TLMM_WEST,
	NAMI_PA_TLMM_EAST,
	/* RPMh, cmd-db, and PDC */
	NAMI_PA_CMD_DB,
	NAMI_PA_RPMH_RSC,
	NAMI_PA_RPMH_DICT,
	NAMI_PA_PDC,
	/* CPUfreq HW and LMh DCVSh */
	NAMI_PA_CPUFREQ_SILVER,
	NAMI_PA_CPUFREQ_GOLD,
	NAMI_PA_CPUFREQ_PRIME,
	NAMI_PA_LMH_SILVER,
	NAMI_PA_LMH_GOLD,
	/* UFS PHY and klog carve-outs */
	NAMI_PA_UFS_PHY,
	NAMI_PA_KLOG_MIRROR,
	NAMI_PA_KLOG_LL,
	/* USB DWC3 and PHYs */
	NAMI_PA_USB_DWC3,
	NAMI_PA_USB_QUSB2,
	NAMI_PA_USB_HSPHY,
	NAMI_PA_USB_QMP,
	/* IPA, GSI, and RMTFS */
	NAMI_PA_IPA_REG,
	NAMI_PA_IPA_GSI,
	NAMI_PA_IPA_FW_MEM,
	NAMI_PA_RMTFS_MEM,
	/* LLCC system cache */
	NAMI_PA_LLCC,
	NAMI_PA_LLCC_BCAST,
	/* Audio LPI/I2C and Touch SPI SEs */
	NAMI_PA_LPI_TLMM,
	NAMI_PA_MIC_SE,
	NAMI_PA_TOUCH_SE,
	/* Platform WDT, PS_HOLD, IMEM reboot reason, and broadcast timer */
	NAMI_PA_APSS_WDT,
	NAMI_PA_PS_HOLD,
	NAMI_PA_IMEM_REASON,
	NAMI_PA_BC_TIMER_CTL,
	/* Display splash, DSI0, and scanout/packet carve-outs */
	NAMI_PA_SPLASH_FB,
	NAMI_PA_DSI0,
	NAMI_PA_MDSS_CARVE,
	NAMI_PA_DSI_PKT_MEM,
	/* Camera and ICP */
	NAMI_PA_CAM_IFE_LITE,
	NAMI_PA_CAM_CSID_LITE,
	NAMI_PA_CAM_CSIPHY0,
	NAMI_PA_CAM_REFGEN,
	NAMI_PA_CAM_ICP_SIERRA,
	NAMI_PA_CAM_ICP_CPAS,
	/* Venus video and QFPROM efuse */
	NAMI_PA_VENUS_CORE,
	NAMI_PA_VENUS_VCC,
	NAMI_PA_VENUS_TBU,
	NAMI_PA_VENUS_FW_MEM,
	NAMI_PA_VENUS_QBLK,
	NAMI_PA_VENUS_SMMU_TBL,
	NAMI_PA_VENUS_NP_SLOT,
	NAMI_PA_EFUSE,
	/* GPU / WLAN low-RAM pools */
	NAMI_PA_GPU_TRAIL,
	NAMI_PA_WLAN_POOL,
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
const char *nami_board_missing(void);

#ifdef __cplusplus
}
#endif
#endif /* !ASSEMBLER */

#endif /* !_PEXPERT_ARM64_NAMI_BOARD_H */
