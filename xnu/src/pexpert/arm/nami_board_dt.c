/*
 * nami_board_dt.c — Runtime board metadata & SoC address/IRQ/stream table (SYS-11).
 *
 * Reads /chosen/nami-board once in PE_init_platform(FALSE, ...) right after
 * SecureDTInit() (before arm_vm_init()) and copies all strings, 64-bit PAs,
 * 32-bit GIC INTIDs, and (sid, mask) SMMU stream tuples into static kernel
 * buffers. No pointers into the ADT are kept, and there is no compiled-in
 * board fallback: a missing /chosen/nami-board panics clearly on the early
 * framebuffer console.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI) || defined(ARM64_BOARD_CONFIG_SWEET)

#include <kern/debug.h>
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
static char nami_dt_missing[1024];
static bool nami_dt_missing_trunc = false;

static uint64_t nami_dt_pa[NAMI_PA_COUNT];
static bool nami_dt_pa_valid[NAMI_PA_COUNT];

static uint32_t nami_dt_irq[NAMI_IRQ_COUNT];
static bool nami_dt_irq_valid[NAMI_IRQ_COUNT];

static uint32_t nami_dt_stream_sid[NAMI_STREAM_COUNT];
static uint32_t nami_dt_stream_mask[NAMI_STREAM_COUNT];
static bool nami_dt_stream_valid[NAMI_STREAM_COUNT];

static bool nami_dt_initialized = false;

static const char *const nami_pa_dt_names[NAMI_PA_COUNT] = {
#define NAMI_PA_NAME(name, prop, val) [NAMI_PA_##name] = prop,
	NAMI_PA_LIST(NAMI_PA_NAME)
#undef NAMI_PA_NAME
};

static const char *const nami_irq_dt_names[NAMI_IRQ_COUNT] = {
#define NAMI_IRQ_NAME(name, prop, val) [NAMI_IRQ_##name] = prop,
	NAMI_IRQ_LIST(NAMI_IRQ_NAME)
#undef NAMI_IRQ_NAME
};

static const char *const nami_stream_dt_names[NAMI_STREAM_COUNT] = {
#define NAMI_STREAM_NAME(name, prop, sid, mask) [NAMI_STREAM_##name] = prop,
	NAMI_STREAM_LIST(NAMI_STREAM_NAME)
#undef NAMI_STREAM_NAME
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
	if (nami_dt_missing_trunc) {
		return;
	}
	size_t cur = strlen(nami_dt_missing);
	size_t klen = strlen(key);
	size_t need = (cur ? 1 : 0) + klen;
	/* Reserve 5 bytes for " ...\0" if we have to truncate. */
	if (cur + need + 5 >= sizeof(nami_dt_missing)) {
		if (cur + 5 <= sizeof(nami_dt_missing)) {
			memcpy(nami_dt_missing + cur, " ...", 5);
		}
		nami_dt_missing_trunc = true;
		return;
	}
	if (cur) {
		nami_dt_missing[cur++] = ' ';
	}
	memcpy(nami_dt_missing + cur, key, klen);
	nami_dt_missing[cur + klen] = '\0';
}

void
nami_board_init_dt(void)
{
	DTEntry entry = NULL;

	if (nami_dt_initialized) {
		return;
	}
	nami_dt_initialized = true;
	nami_dt_missing[0] = '\0';
	nami_dt_missing_trunc = false;

	for (unsigned int i = 0; i < NAMI_PA_COUNT; i++) {
		nami_dt_pa[i] = 0;
		nami_dt_pa_valid[i] = false;
	}
	for (unsigned int i = 0; i < NAMI_IRQ_COUNT; i++) {
		nami_dt_irq[i] = 0;
		nami_dt_irq_valid[i] = false;
	}
	for (unsigned int i = 0; i < NAMI_STREAM_COUNT; i++) {
		nami_dt_stream_sid[i] = 0;
		nami_dt_stream_mask[i] = 0;
		nami_dt_stream_valid[i] = false;
	}

	if (SecureDTLookupEntry(NULL, "/chosen/nami-board", &entry) != kSuccess ||
	    entry == NULL) {
		nami_copy_cstr(nami_dt_source, sizeof(nami_dt_source), "missing");
		panic("NAMI BOARD: /chosen/nami-board missing from device tree (repack boot image with device.toml)");
	}

	bool had_missing = false;

	nami_copy_dt_str(entry, "codename", nami_dt_codename, sizeof(nami_dt_codename));
	nami_copy_dt_str(entry, "model", nami_dt_model, sizeof(nami_dt_model));
	nami_copy_dt_str(entry, "soc", nami_dt_soc, sizeof(nami_dt_soc));
	nami_copy_dt_str(entry, "gpu-model", nami_dt_gpu_model, sizeof(nami_dt_gpu_model));
	nami_copy_dt_str(entry, "default-boot-args", nami_dt_defaults, sizeof(nami_dt_defaults));

	if (nami_dt_codename[0] == '\0') {
		nami_append_missing("codename");
		had_missing = true;
	}
	if (nami_dt_model[0] == '\0') {
		nami_append_missing("model");
		had_missing = true;
	}
	if (nami_dt_soc[0] == '\0') {
		nami_append_missing("soc");
		had_missing = true;
	}
	if (nami_dt_defaults[0] == '\0') {
		nami_append_missing("default-boot-args");
		had_missing = true;
	}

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
		nami_append_missing(name);
		had_missing = true;
	}

	for (unsigned int i = 0; i < NAMI_IRQ_COUNT; i++) {
		void const *prop = NULL;
		unsigned int size = 0;
		const char *name = nami_irq_dt_names[i];
		if (name == NULL) {
			continue;
		}
		if (SecureDTGetProperty(entry, name, &prop, &size) == kSuccess &&
		    prop != NULL && size == sizeof(uint32_t)) {
			uint32_t val = 0;
			memcpy(&val, prop, sizeof(val));
			if (val != 0) {
				nami_dt_irq[i] = val;
				nami_dt_irq_valid[i] = true;
				continue;
			}
		}
		nami_append_missing(name);
		had_missing = true;
	}

	for (unsigned int i = 0; i < NAMI_STREAM_COUNT; i++) {
		void const *prop = NULL;
		unsigned int size = 0;
		const char *name = nami_stream_dt_names[i];
		if (name == NULL) {
			continue;
		}
		/*
		 * 0 is a valid stream ID (e.g. GPU gfx3d_user = 0):
		 * presence is determined solely by the ADT property existing
		 * with the exact 8-byte (u32 sid, u32 mask) layout.
		 */
		if (SecureDTGetProperty(entry, name, &prop, &size) == kSuccess &&
		    prop != NULL && size == 2 * sizeof(uint32_t)) {
			uint32_t pair[2] = { 0, 0 };
			memcpy(pair, prop, sizeof(pair));
			nami_dt_stream_sid[i] = pair[0];
			nami_dt_stream_mask[i] = pair[1];
			nami_dt_stream_valid[i] = true;
			continue;
		}
		nami_append_missing(name);
		had_missing = true;
	}

	nami_copy_cstr(nami_dt_source, sizeof(nami_dt_source), had_missing ? "adt-partial" : "adt");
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

bool
nami_soc_irq(nami_irq_id_t id, uint32_t *out_intid)
{
	if ((unsigned int)id >= NAMI_IRQ_COUNT || !nami_dt_irq_valid[id] || nami_dt_irq[id] == 0) {
		return false;
	}
	if (out_intid != NULL) {
		*out_intid = nami_dt_irq[id];
	}
	return true;
}

bool
nami_soc_stream(nami_stream_id_t id, uint32_t *out_sid, uint32_t *out_mask)
{
	if ((unsigned int)id >= NAMI_STREAM_COUNT || !nami_dt_stream_valid[id]) {
		return false;
	}
	if (out_sid != NULL) {
		*out_sid = nami_dt_stream_sid[id];
	}
	if (out_mask != NULL) {
		*out_mask = nami_dt_stream_mask[id];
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
		return "";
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
