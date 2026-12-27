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

static uint64_t nami_dt_pa[NAMI_PA_COUNT];
static bool nami_dt_pa_valid[NAMI_PA_COUNT];
static bool nami_dt_initialized = false;

static const char *const nami_pa_dt_names[NAMI_PA_COUNT] = {
	[NAMI_PA_SMEM]          = "smem",
	[NAMI_PA_SMEM_SIZE]     = "smem_size",
	[NAMI_PA_TCSR_MUTEX]    = "tcsr_mutex",
	[NAMI_PA_SMEM_LOCK]     = "smem_lock",
	[NAMI_PA_APPS_SMMU]     = "apps_smmu",
	[NAMI_PA_AOSS_QMP]      = "aoss_qmp",
	[NAMI_PA_IPCC]          = "ipcc",
	[NAMI_PA_TSENS0_TM]     = "tsens0_tm",
	[NAMI_PA_TSENS1_TM]     = "tsens1_tm",
	[NAMI_PA_GPU]           = "gpu",
	[NAMI_PA_GPU_RSCC]      = "gpu_rscc",
	[NAMI_PA_GPUCC]         = "gpucc",
	[NAMI_PA_GPU_SMMU]      = "gpu_smmu",
	[NAMI_PA_GPU_ZAP]       = "gpu_zap",
	[NAMI_PA_KREGISTRY]     = "kregistry",
	[NAMI_PA_ADSP_MEM]      = "adsp_mem",
	[NAMI_PA_ADSP_MEM_SIZE] = "adsp_mem_size",
	[NAMI_PA_MPSS_MEM]      = "mpss_mem",
	[NAMI_PA_MPSS_MEM_SIZE] = "mpss_mem_size",
	[NAMI_PA_WLAN_MSA]      = "wlan_msa",
	[NAMI_PA_WLAN_WCSS]     = "wlan_wcss",
	[NAMI_PA_QUP0_WRAPPER]  = "qup0_wrapper",
	[NAMI_PA_BT_UART_SE]    = "bt_uart_se",
	[NAMI_PA_HAPTICS_SE]    = "haptics_se",
	[NAMI_PA_GCC]           = "gcc",
	[NAMI_PA_CAMCC]         = "camcc",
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

#ifndef NAMI_BOARD_GENERIC
static void
nami_board_load_builtin(void)
{
	static const uint64_t builtin_pa[NAMI_PA_COUNT] = {
		[NAMI_PA_SMEM]          = NAMI_SOC_SMEM,
		[NAMI_PA_SMEM_SIZE]     = NAMI_SOC_SMEM_SIZE,
		[NAMI_PA_TCSR_MUTEX]    = NAMI_SOC_TCSR_MUTEX,
		[NAMI_PA_SMEM_LOCK]     = NAMI_SOC_SMEM_LOCK,
		[NAMI_PA_APPS_SMMU]     = NAMI_SOC_APPS_SMMU,
		[NAMI_PA_AOSS_QMP]      = NAMI_SOC_AOSS_QMP,
		[NAMI_PA_IPCC]          = NAMI_SOC_IPCC,
		[NAMI_PA_TSENS0_TM]     = NAMI_SOC_TSENS0_TM,
		[NAMI_PA_TSENS1_TM]     = NAMI_SOC_TSENS1_TM,
		[NAMI_PA_GPU]           = NAMI_SOC_GPU,
		[NAMI_PA_GPU_RSCC]      = NAMI_SOC_GPU_RSCC,
		[NAMI_PA_GPUCC]         = NAMI_SOC_GPUCC,
		[NAMI_PA_GPU_SMMU]      = NAMI_SOC_GPU_SMMU,
		[NAMI_PA_GPU_ZAP]       = NAMI_SOC_GPU_ZAP,
		[NAMI_PA_KREGISTRY]     = NAMI_SOC_KREGISTRY,
		[NAMI_PA_ADSP_MEM]      = NAMI_SOC_ADSP_MEM,
		[NAMI_PA_ADSP_MEM_SIZE] = NAMI_SOC_ADSP_MEM_SIZE,
		[NAMI_PA_MPSS_MEM]      = NAMI_SOC_MPSS_MEM,
		[NAMI_PA_MPSS_MEM_SIZE] = NAMI_SOC_MPSS_MEM_SIZE,
		[NAMI_PA_WLAN_MSA]      = NAMI_SOC_WLAN_MSA,
		[NAMI_PA_WLAN_WCSS]     = NAMI_SOC_WLAN_WCSS,
		[NAMI_PA_QUP0_WRAPPER]  = NAMI_SOC_QUP0_WRAPPER,
		[NAMI_PA_BT_UART_SE]    = NAMI_SOC_BT_UART_SE,
		[NAMI_PA_HAPTICS_SE]    = NAMI_SOC_HAPTICS_SE,
		[NAMI_PA_GCC]           = NAMI_SOC_GCC,
		[NAMI_PA_CAMCC]         = NAMI_SOC_CAMCC,
	};

	nami_copy_cstr(nami_dt_codename, sizeof(nami_dt_codename), NAMI_BOARD_CODENAME);
	nami_copy_cstr(nami_dt_model, sizeof(nami_dt_model), NAMI_BOARD_MODEL);
	nami_copy_cstr(nami_dt_soc, sizeof(nami_dt_soc), NAMI_SOC_NAME);
	nami_copy_cstr(nami_dt_gpu_model, sizeof(nami_dt_gpu_model), NAMI_GPU_MODEL);
	nami_copy_cstr(nami_dt_defaults, sizeof(nami_dt_defaults), NAMI_BOARD_DEFAULT_BOOTARGS);
	nami_copy_cstr(nami_dt_source, sizeof(nami_dt_source), "builtin");

	for (unsigned int i = 0; i < NAMI_PA_COUNT; i++) {
		nami_dt_pa[i] = builtin_pa[i];
		nami_dt_pa_valid[i] = (builtin_pa[i] != 0);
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

	for (unsigned int i = 0; i < NAMI_PA_COUNT; i++) {
		nami_dt_pa[i] = 0;
		nami_dt_pa_valid[i] = false;
	}

	if (SecureDTLookupEntry(NULL, "/chosen/nami-board", &entry) == kSuccess &&
	    entry != NULL) {
		nami_copy_dt_str(entry, "codename", nami_dt_codename, sizeof(nami_dt_codename));
		nami_copy_dt_str(entry, "model", nami_dt_model, sizeof(nami_dt_model));
		nami_copy_dt_str(entry, "soc", nami_dt_soc, sizeof(nami_dt_soc));
		nami_copy_dt_str(entry, "gpu-model", nami_dt_gpu_model, sizeof(nami_dt_gpu_model));
		nami_copy_dt_str(entry, "default-boot-args", nami_dt_defaults, sizeof(nami_dt_defaults));
		nami_copy_cstr(nami_dt_source, sizeof(nami_dt_source), "adt");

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
				}
			}
		}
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

#endif /* ARM64_BOARD_CONFIG_NAMI || ARM64_BOARD_CONFIG_SWEET */
