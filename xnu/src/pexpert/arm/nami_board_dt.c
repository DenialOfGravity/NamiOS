/*
 * nami_board_dt.c — Runtime board metadata & SoC physical-address table (SYS-11).
 *
 * Reads /chosen/nami-board once in PE_init_platform(FALSE, ...) right after
 * SecureDTInit() (before arm_vm_init()) and copies all strings and 64-bit
 * addresses into static kernel buffers. No pointers into the ADT are kept.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI) || defined(ARM64_BOARD_CONFIG_SWEET)

#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/nami_board.h>
#include <pexpert/arm64/nami_board_gen.h>

#define NAMI_BOARD_STR_MAX      128
#define NAMI_BOARD_DEFAULTS_MAX 1024

static char nami_dt_codename[64];
static char nami_dt_model[NAMI_BOARD_STR_MAX];
static char nami_dt_soc[64];
static char nami_dt_gpu_model[64];
static char nami_dt_defaults[NAMI_BOARD_DEFAULTS_MAX];
static char nami_dt_source[16] = "uninit";
static char nami_dt_missing[512];

static uint64_t nami_dt_pa[NAMI_PA_COUNT];
static bool nami_dt_pa_valid[NAMI_PA_COUNT];
static bool nami_dt_initialized = false;

static const char *const nami_pa_dt_names[NAMI_PA_COUNT] = {
	[NAMI_PA_SMEM]           = "smem",
	[NAMI_PA_SMEM_SIZE]      = "smem_size",
	[NAMI_PA_TCSR_MUTEX]     = "tcsr_mutex",
	[NAMI_PA_SMEM_LOCK]      = "smem_lock",
	[NAMI_PA_APPS_SMMU]      = "apps_smmu",
	[NAMI_PA_AOSS_QMP]       = "aoss_qmp",
	[NAMI_PA_IPCC]           = "ipcc",
	[NAMI_PA_TSENS0_TM]      = "tsens0_tm",
	[NAMI_PA_TSENS1_TM]      = "tsens1_tm",
	[NAMI_PA_GPU]            = "gpu",
	[NAMI_PA_GPU_RSCC]       = "gpu_rscc",
	[NAMI_PA_GPUCC]          = "gpucc",
	[NAMI_PA_GPU_SMMU]       = "gpu_smmu",
	[NAMI_PA_GPU_ZAP]        = "gpu_zap",
	[NAMI_PA_KREGISTRY]      = "kregistry",
	[NAMI_PA_ADSP_MEM]       = "adsp_mem",
	[NAMI_PA_ADSP_MEM_SIZE]  = "adsp_mem_size",
	[NAMI_PA_MPSS_MEM]       = "mpss_mem",
	[NAMI_PA_MPSS_MEM_SIZE]  = "mpss_mem_size",
	[NAMI_PA_WLAN_MSA]       = "wlan_msa",
	[NAMI_PA_WLAN_WCSS]      = "wlan_wcss",
	[NAMI_PA_QUP0_WRAPPER]   = "qup0_wrapper",
	[NAMI_PA_BT_UART_SE]     = "bt_uart_se",
	[NAMI_PA_HAPTICS_SE]     = "haptics_se",
	[NAMI_PA_GCC]            = "gcc",
	[NAMI_PA_CAMCC]          = "camcc",
	[NAMI_PA_SPMI_CORE]      = "spmi_core",
	[NAMI_PA_SPMI_CHNLS]     = "spmi_chnls",
	[NAMI_PA_SPMI_OBS]       = "spmi_obs",
	[NAMI_PA_SPMI_INTR]      = "spmi_intr",
	[NAMI_PA_SPMI_CNFG]      = "spmi_cnfg",
	[NAMI_PA_TLMM]           = "tlmm",
	[NAMI_PA_TLMM_SOUTH]     = "tlmm_south",
	[NAMI_PA_TLMM_WEST]      = "tlmm_west",
	[NAMI_PA_TLMM_EAST]      = "tlmm_east",
	[NAMI_PA_CMD_DB]         = "cmd_db",
	[NAMI_PA_RPMH_RSC]       = "rpmh_rsc",
	[NAMI_PA_RPMH_DICT]      = "rpmh_dict",
	[NAMI_PA_PDC]            = "pdc",
	[NAMI_PA_CPUFREQ_SILVER] = "cpufreq_silver",
	[NAMI_PA_CPUFREQ_GOLD]   = "cpufreq_gold",
	[NAMI_PA_CPUFREQ_PRIME]  = "cpufreq_prime",
	[NAMI_PA_LMH_SILVER]     = "lmh_silver",
	[NAMI_PA_LMH_GOLD]       = "lmh_gold",
	[NAMI_PA_UFS_PHY]        = "ufs_phy",
	[NAMI_PA_KLOG_MIRROR]    = "klog_mirror",
	[NAMI_PA_KLOG_LL]        = "klog_ll",
	[NAMI_PA_USB_DWC3]       = "usb_dwc3",
	[NAMI_PA_USB_QUSB2]      = "usb_qusb2",
	[NAMI_PA_USB_HSPHY]      = "usb_hsphy",
	[NAMI_PA_USB_QMP]        = "usb_qmp",
	[NAMI_PA_IPA_REG]        = "ipa_reg",
	[NAMI_PA_IPA_GSI]        = "ipa_gsi",
	[NAMI_PA_IPA_FW_MEM]     = "ipa_fw_mem",
	[NAMI_PA_RMTFS_MEM]      = "rmtfs_mem",
	[NAMI_PA_LLCC]           = "llcc",
	[NAMI_PA_LLCC_BCAST]     = "llcc_bcast",
	[NAMI_PA_LPI_TLMM]       = "lpi_tlmm",
	[NAMI_PA_MIC_SE]         = "mic_se",
	[NAMI_PA_TOUCH_SE]       = "touch_se",
	[NAMI_PA_APSS_WDT]       = "apss_wdt",
	[NAMI_PA_PS_HOLD]        = "ps_hold",
	[NAMI_PA_IMEM_REASON]    = "imem_reason",
	[NAMI_PA_BC_TIMER_CTL]   = "bc_timer_ctl",
	[NAMI_PA_SPLASH_FB]      = "splash_fb",
	[NAMI_PA_DSI0]           = "dsi0",
	[NAMI_PA_MDSS_CARVE]     = "mdss_carve",
	[NAMI_PA_DSI_PKT_MEM]    = "dsi_pkt_mem",
	[NAMI_PA_CAM_IFE_LITE]   = "cam_ife_lite",
	[NAMI_PA_CAM_CSID_LITE]  = "cam_csid_lite",
	[NAMI_PA_CAM_CSIPHY0]    = "cam_csiphy0",
	[NAMI_PA_CAM_REFGEN]     = "cam_refgen",
	[NAMI_PA_CAM_ICP_SIERRA] = "cam_icp_sierra",
	[NAMI_PA_CAM_ICP_CPAS]   = "cam_icp_cpas",
	[NAMI_PA_VENUS_CORE]     = "venus_core",
	[NAMI_PA_VENUS_VCC]      = "venus_vcc",
	[NAMI_PA_VENUS_TBU]      = "venus_tbu",
	[NAMI_PA_VENUS_FW_MEM]   = "venus_fw_mem",
	[NAMI_PA_VENUS_QBLK]     = "venus_qblk",
	[NAMI_PA_VENUS_SMMU_TBL] = "venus_smmu_tbl",
	[NAMI_PA_VENUS_NP_SLOT]  = "venus_np_slot",
	[NAMI_PA_EFUSE]          = "efuse",
	[NAMI_PA_GPU_TRAIL]      = "gpu_trail",
	[NAMI_PA_WLAN_POOL]      = "wlan_pool",
};

static void
nami_copy_cstr(char *dst, size_t dst_len, const char *src)
{
	size_t n;

	if (dst_len == 0) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	n = strlen(src);
	if (n >= dst_len) {
		n = dst_len - 1;
	}
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static void
nami_copy_dt_str(DTEntry entry, const char *prop_name, char *dst, size_t dst_len)
{
	void const *prop = NULL;
	unsigned int size = 0;

	if (dst_len == 0) {
		return;
	}
	dst[0] = '\0';
	if (SecureDTGetProperty(entry, prop_name, &prop, &size) != kSuccess ||
	    prop == NULL || size == 0) {
		return;
	}
	if (size >= dst_len) {
		size = (unsigned int)(dst_len - 1);
	}
	memcpy(dst, prop, size);
	dst[size] = '\0';
}

static void
nami_append_missing(const char *key)
{
	size_t cur = strlen(nami_dt_missing);
	size_t klen = strlen(key);
	size_t need = (cur ? 1 : 0) + klen;
	if (cur + need >= sizeof(nami_dt_missing)) {
		return;
	}
	if (cur) {
		nami_dt_missing[cur++] = ' ';
	}
	memcpy(nami_dt_missing + cur, key, klen);
	nami_dt_missing[cur + klen] = '\0';
}

#ifndef NAMI_BOARD_GENERIC
static const uint64_t nami_builtin_pa[NAMI_PA_COUNT] = {
	[NAMI_PA_SMEM]           = NAMI_SOC_SMEM,
	[NAMI_PA_SMEM_SIZE]      = NAMI_SOC_SMEM_SIZE,
	[NAMI_PA_TCSR_MUTEX]     = NAMI_SOC_TCSR_MUTEX,
	[NAMI_PA_SMEM_LOCK]      = NAMI_SOC_SMEM_LOCK,
	[NAMI_PA_APPS_SMMU]      = NAMI_SOC_APPS_SMMU,
	[NAMI_PA_AOSS_QMP]       = NAMI_SOC_AOSS_QMP,
	[NAMI_PA_IPCC]           = NAMI_SOC_IPCC,
	[NAMI_PA_TSENS0_TM]      = NAMI_SOC_TSENS0_TM,
	[NAMI_PA_TSENS1_TM]      = NAMI_SOC_TSENS1_TM,
	[NAMI_PA_GPU]            = NAMI_SOC_GPU,
	[NAMI_PA_GPU_RSCC]       = NAMI_SOC_GPU_RSCC,
	[NAMI_PA_GPUCC]          = NAMI_SOC_GPUCC,
	[NAMI_PA_GPU_SMMU]       = NAMI_SOC_GPU_SMMU,
	[NAMI_PA_GPU_ZAP]        = NAMI_SOC_GPU_ZAP,
	[NAMI_PA_KREGISTRY]      = NAMI_SOC_KREGISTRY,
	[NAMI_PA_ADSP_MEM]       = NAMI_SOC_ADSP_MEM,
	[NAMI_PA_ADSP_MEM_SIZE]  = NAMI_SOC_ADSP_MEM_SIZE,
	[NAMI_PA_MPSS_MEM]       = NAMI_SOC_MPSS_MEM,
	[NAMI_PA_MPSS_MEM_SIZE]  = NAMI_SOC_MPSS_MEM_SIZE,
	[NAMI_PA_WLAN_MSA]       = NAMI_SOC_WLAN_MSA,
	[NAMI_PA_WLAN_WCSS]      = NAMI_SOC_WLAN_WCSS,
	[NAMI_PA_QUP0_WRAPPER]   = NAMI_SOC_QUP0_WRAPPER,
	[NAMI_PA_BT_UART_SE]     = NAMI_SOC_BT_UART_SE,
	[NAMI_PA_HAPTICS_SE]     = NAMI_SOC_HAPTICS_SE,
	[NAMI_PA_GCC]            = NAMI_SOC_GCC,
	[NAMI_PA_CAMCC]          = NAMI_SOC_CAMCC,
	[NAMI_PA_SPMI_CORE]      = NAMI_SOC_SPMI_CORE,
	[NAMI_PA_SPMI_CHNLS]     = NAMI_SOC_SPMI_CHNLS,
	[NAMI_PA_SPMI_OBS]       = NAMI_SOC_SPMI_OBS,
	[NAMI_PA_SPMI_INTR]      = NAMI_SOC_SPMI_INTR,
	[NAMI_PA_SPMI_CNFG]      = NAMI_SOC_SPMI_CNFG,
	[NAMI_PA_TLMM]           = NAMI_SOC_TLMM,
	[NAMI_PA_TLMM_SOUTH]     = NAMI_SOC_TLMM_SOUTH,
	[NAMI_PA_TLMM_WEST]      = NAMI_SOC_TLMM_WEST,
	[NAMI_PA_TLMM_EAST]      = NAMI_SOC_TLMM_EAST,
	[NAMI_PA_CMD_DB]         = NAMI_SOC_CMD_DB,
	[NAMI_PA_RPMH_RSC]       = NAMI_SOC_RPMH_RSC,
	[NAMI_PA_RPMH_DICT]      = NAMI_SOC_RPMH_DICT,
	[NAMI_PA_PDC]            = NAMI_SOC_PDC,
	[NAMI_PA_CPUFREQ_SILVER] = NAMI_SOC_CPUFREQ_SILVER,
	[NAMI_PA_CPUFREQ_GOLD]   = NAMI_SOC_CPUFREQ_GOLD,
	[NAMI_PA_CPUFREQ_PRIME]  = NAMI_SOC_CPUFREQ_PRIME,
	[NAMI_PA_LMH_SILVER]     = NAMI_SOC_LMH_SILVER,
	[NAMI_PA_LMH_GOLD]       = NAMI_SOC_LMH_GOLD,
	[NAMI_PA_UFS_PHY]        = NAMI_SOC_UFS_PHY,
	[NAMI_PA_KLOG_MIRROR]    = NAMI_SOC_KLOG_MIRROR,
	[NAMI_PA_KLOG_LL]        = NAMI_SOC_KLOG_LL,
	[NAMI_PA_USB_DWC3]       = NAMI_SOC_USB_DWC3,
	[NAMI_PA_USB_QUSB2]      = NAMI_SOC_USB_QUSB2,
	[NAMI_PA_USB_HSPHY]      = NAMI_SOC_USB_HSPHY,
	[NAMI_PA_USB_QMP]        = NAMI_SOC_USB_QMP,
	[NAMI_PA_IPA_REG]        = NAMI_SOC_IPA_REG,
	[NAMI_PA_IPA_GSI]        = NAMI_SOC_IPA_GSI,
	[NAMI_PA_IPA_FW_MEM]     = NAMI_SOC_IPA_FW_MEM,
	[NAMI_PA_RMTFS_MEM]      = NAMI_SOC_RMTFS_MEM,
	[NAMI_PA_LLCC]           = NAMI_SOC_LLCC,
	[NAMI_PA_LLCC_BCAST]     = NAMI_SOC_LLCC_BCAST,
	[NAMI_PA_LPI_TLMM]       = NAMI_SOC_LPI_TLMM,
	[NAMI_PA_MIC_SE]         = NAMI_SOC_MIC_SE,
	[NAMI_PA_TOUCH_SE]       = NAMI_SOC_TOUCH_SE,
	[NAMI_PA_APSS_WDT]       = NAMI_SOC_APSS_WDT,
	[NAMI_PA_PS_HOLD]        = NAMI_SOC_PS_HOLD,
	[NAMI_PA_IMEM_REASON]    = NAMI_SOC_IMEM_REASON,
	[NAMI_PA_BC_TIMER_CTL]   = NAMI_SOC_BC_TIMER_CTL,
	[NAMI_PA_SPLASH_FB]      = NAMI_SOC_SPLASH_FB,
	[NAMI_PA_DSI0]           = NAMI_SOC_DSI0,
	[NAMI_PA_MDSS_CARVE]     = NAMI_SOC_MDSS_CARVE,
	[NAMI_PA_DSI_PKT_MEM]    = NAMI_SOC_DSI_PKT_MEM,
	[NAMI_PA_CAM_IFE_LITE]   = NAMI_SOC_CAM_IFE_LITE,
	[NAMI_PA_CAM_CSID_LITE]  = NAMI_SOC_CAM_CSID_LITE,
	[NAMI_PA_CAM_CSIPHY0]    = NAMI_SOC_CAM_CSIPHY0,
	[NAMI_PA_CAM_REFGEN]     = NAMI_SOC_CAM_REFGEN,
	[NAMI_PA_CAM_ICP_SIERRA] = NAMI_SOC_CAM_ICP_SIERRA,
	[NAMI_PA_CAM_ICP_CPAS]   = NAMI_SOC_CAM_ICP_CPAS,
	[NAMI_PA_VENUS_CORE]     = NAMI_SOC_VENUS_CORE,
	[NAMI_PA_VENUS_VCC]      = NAMI_SOC_VENUS_VCC,
	[NAMI_PA_VENUS_TBU]      = NAMI_SOC_VENUS_TBU,
	[NAMI_PA_VENUS_FW_MEM]   = NAMI_SOC_VENUS_FW_MEM,
	[NAMI_PA_VENUS_QBLK]     = NAMI_SOC_VENUS_QBLK,
	[NAMI_PA_VENUS_SMMU_TBL] = NAMI_SOC_VENUS_SMMU_TBL,
	[NAMI_PA_VENUS_NP_SLOT]  = NAMI_SOC_VENUS_NP_SLOT,
	[NAMI_PA_EFUSE]          = NAMI_SOC_EFUSE,
	[NAMI_PA_GPU_TRAIL]      = NAMI_SOC_GPU_TRAIL,
	[NAMI_PA_WLAN_POOL]      = NAMI_SOC_WLAN_POOL,
};

static void
nami_board_load_builtin(void)
{
	nami_copy_cstr(nami_dt_codename, sizeof(nami_dt_codename), NAMI_BOARD_CODENAME);
	nami_copy_cstr(nami_dt_model, sizeof(nami_dt_model), NAMI_BOARD_MODEL);
	nami_copy_cstr(nami_dt_soc, sizeof(nami_dt_soc), NAMI_SOC_NAME);
	nami_copy_cstr(nami_dt_gpu_model, sizeof(nami_dt_gpu_model), NAMI_GPU_MODEL);
	nami_copy_cstr(nami_dt_defaults, sizeof(nami_dt_defaults), NAMI_BOARD_DEFAULT_BOOTARGS);
	nami_copy_cstr(nami_dt_source, sizeof(nami_dt_source), "builtin");

	for (unsigned int i = 0; i < NAMI_PA_COUNT; i++) {
		nami_dt_pa[i] = nami_builtin_pa[i];
		nami_dt_pa_valid[i] = (nami_builtin_pa[i] != 0);
	}
}
#endif /* !NAMI_BOARD_GENERIC */

void
nami_board_init_dt(void)
{
	DTEntry entry = NULL;

	if (nami_dt_initialized) {
		return;
	}
	nami_dt_initialized = true;
	nami_dt_missing[0] = '\0';

	for (unsigned int i = 0; i < NAMI_PA_COUNT; i++) {
		nami_dt_pa[i] = 0;
		nami_dt_pa_valid[i] = false;
	}

	if (SecureDTLookupEntry(NULL, "/chosen/nami-board", &entry) == kSuccess &&
	    entry != NULL) {
		bool used_builtin = false;

		nami_copy_dt_str(entry, "codename", nami_dt_codename, sizeof(nami_dt_codename));
		nami_copy_dt_str(entry, "model", nami_dt_model, sizeof(nami_dt_model));
		nami_copy_dt_str(entry, "soc", nami_dt_soc, sizeof(nami_dt_soc));
		nami_copy_dt_str(entry, "gpu-model", nami_dt_gpu_model, sizeof(nami_dt_gpu_model));
		nami_copy_dt_str(entry, "default-boot-args", nami_dt_defaults, sizeof(nami_dt_defaults));

#ifndef NAMI_BOARD_GENERIC
		if (nami_dt_codename[0] == '\0') {
			nami_copy_cstr(nami_dt_codename, sizeof(nami_dt_codename), NAMI_BOARD_CODENAME);
			nami_append_missing("codename");
			used_builtin = true;
		}
		if (nami_dt_model[0] == '\0') {
			nami_copy_cstr(nami_dt_model, sizeof(nami_dt_model), NAMI_BOARD_MODEL);
			nami_append_missing("model");
			used_builtin = true;
		}
		if (nami_dt_soc[0] == '\0') {
			nami_copy_cstr(nami_dt_soc, sizeof(nami_dt_soc), NAMI_SOC_NAME);
			nami_append_missing("soc");
			used_builtin = true;
		}
		if (nami_dt_gpu_model[0] == '\0') {
			nami_copy_cstr(nami_dt_gpu_model, sizeof(nami_dt_gpu_model), NAMI_GPU_MODEL);
			nami_append_missing("gpu-model");
			used_builtin = true;
		}
		if (nami_dt_defaults[0] == '\0') {
			nami_copy_cstr(nami_dt_defaults, sizeof(nami_dt_defaults), NAMI_BOARD_DEFAULT_BOOTARGS);
			nami_append_missing("default-boot-args");
			used_builtin = true;
		}
#endif

		for (unsigned int i = 0; i < NAMI_PA_COUNT; i++) {
			void const *prop = NULL;
			unsigned int size = 0;
			const char *name = nami_pa_dt_names[i];
			if (name == NULL) {
				continue;
			}
			if (SecureDTGetProperty(entry, name, &prop, &size) == kSuccess &&
			    prop != NULL && size == sizeof(uint64_t)) {
				uint64_t val = 0;
				memcpy(&val, prop, sizeof(val));
				if (val != 0) {
					nami_dt_pa[i] = val;
					nami_dt_pa_valid[i] = true;
					continue;
				}
			}
#ifndef NAMI_BOARD_GENERIC
			if (nami_builtin_pa[i] != 0) {
				nami_dt_pa[i] = nami_builtin_pa[i];
				nami_dt_pa_valid[i] = true;
				nami_append_missing(name);
				used_builtin = true;
			}
#endif
		}
		nami_copy_cstr(nami_dt_source, sizeof(nami_dt_source), used_builtin ? "adt+builtin" : "adt");
		return;
	}

#ifndef NAMI_BOARD_GENERIC
	nami_board_load_builtin();
#else
	nami_copy_cstr(nami_dt_source, sizeof(nami_dt_source), "missing");
#endif
}

bool
nami_soc_pa(nami_pa_id_t id, uint64_t *out_pa)
{
	if ((unsigned int)id >= NAMI_PA_COUNT || !nami_dt_pa_valid[id] || nami_dt_pa[id] == 0) {
		return false;
	}
	if (out_pa != NULL) {
		*out_pa = nami_dt_pa[id];
	}
	return true;
}

const char *
nami_board_codename(void)
{
	return nami_dt_codename;
}

const char *
nami_board_model(void)
{
	return nami_dt_model;
}

const char *
nami_board_soc(void)
{
	return nami_dt_soc;
}

const char *
nami_board_gpu_model(void)
{
	return nami_dt_gpu_model;
}

const char *
nami_board_default_bootargs(void)
{
	if (!nami_dt_initialized) {
#ifndef NAMI_BOARD_GENERIC
		return NAMI_BOARD_DEFAULT_BOOTARGS;
#else
		return "";
#endif
	}
	return nami_dt_defaults;
}

const char *
nami_board_source(void)
{
	return nami_dt_source;
}

const char *
nami_board_missing(void)
{
	return nami_dt_missing;
}

#endif /* ARM64_BOARD_CONFIG_NAMI || ARM64_BOARD_CONFIG_SWEET */
