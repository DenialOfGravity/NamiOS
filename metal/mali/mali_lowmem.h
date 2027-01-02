/*
 * mali_lowmem.h — Shared low-memory (HM_LOW_MEM=1) policy, Darwin malloc page
 * reclamation, and shared disk shader cache path helpers for NamiMetalMali.bundle.
 *
 * Dual C11 / C++17 header shared by compile_mali.c, c_api_mali.cpp, and
 * mali_compat.cpp so tight-jetsam background daemons (iconservicesagent: 15 MB
 * inactive hard limit, routined: 40 MB, chronod: 98 MB) match Pixel 5 GPU-54 G1.3
 * behavior without duplicating env-parsing logic.
 */
#ifndef HAKIOS_METAL_MALI_LOWMEM_H
#define HAKIOS_METAL_MALI_LOWMEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <malloc/malloc.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

static inline bool
mali_env_bool(const char *name, bool fallback)
{
	const char *e = getenv(name);
	if (e == NULL || e[0] == '\0') {
		return fallback;
	}
	return atoi(e) != 0;
}

/* True when HM_LOW_MEM=1 is active (auto-enabled by hm_env_parse.h for
 * routined, chronod, and iconservicesagent unless overridden). */
static inline bool
mali_low_mem_active(void)
{
	return mali_env_bool("HM_LOW_MEM", false);
}

/* Mirrors Pixel 5 feMemoOn() (metal/core/compiler.cpp): disable kept_nir[]
 * under HM_LOW_MEM=1 by default so multi-MB NIR uber-shader ASTs are never
 * pinned in ralloc heap. Explicit HM_FE_MEMO=0|1 overrides. */
static inline bool
mali_fe_memo_enabled(void)
{
	return mali_env_bool("HM_FE_MEMO", !mali_low_mem_active());
}

/* True when idle GPU BO pools (pool, buffer_pool) may retain freed buffers.
 * Disabled when HM_LOW_MEM=1 or HM_POOL_KEEP_MB=0. */
static inline bool
mali_pool_keep_enabled(void)
{
	if (mali_low_mem_active()) {
		return false;
	}
	const char *pk = getenv("HM_POOL_KEEP_MB");
	if (pk != NULL && pk[0] != '\0' && atoi(pk) == 0) {
		return false;
	}
	return true;
}

/* Maximum command-stream BOs kept between submits (1 during active burst under
 * HM_LOW_MEM=1, drained to 0 on trimAllPools(); 16 otherwise). */
static inline size_t
mali_stream_pool_max(void)
{
	return mali_pool_keep_enabled() ? 16u : 1u;
}

/* Maximum retained buffer_pool bytes (0 under HM_LOW_MEM=1 / HM_POOL_KEEP_MB=0,
 * 24 MiB otherwise). */
static inline uint64_t
mali_buffer_pool_max_bytes(void)
{
	return mali_pool_keep_enabled() ? (24ULL << 20) : 0ULL;
}

/* Reclaim freed dirty pages across all Darwin libmalloc zones via
 * MADV_FREE_REUSABLE so post-compile Mesa/ralloc/C++ heap drops out of
 * phys_footprint internal pages immediately instead of tripping Jetsam's
 * 15 MB inactive hard limit. */
static inline void
mali_release_heap_pages(void)
{
#ifdef __APPLE__
	malloc_zone_pressure_relief(NULL, 0);
#endif
}

static inline bool
mali_ensure_shared_dir(const char *path)
{
	if (path == NULL || path[0] == '\0') {
		return false;
	}
	if (mkdir(path, 01777) == 0) {
		(void)chmod(path, 01777);
	}
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode) && access(path, R_OK | W_OK | X_OK) == 0;
}

static inline bool
mali_dir_is_readable(const char *path)
{
	if (path == NULL || path[0] == '\0') {
		return false;
	}
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode) && access(path, R_OK | X_OK) == 0;
}

/* Resolve writable Mali disk shader cache directory.
 * Honors HAKIOS_METAL_CACHE (set by HMPluginEnv to /var/local/hmetal/cache or
 * per-user fallback) using a sticky 01777 "<dir>/mali" subdir so root daemons
 * (backboardd) and non-root daemons (iconservicesagent) share compiled .prog
 * files instead of recompiling RenderBox uber shaders on every launch. */
static inline bool
mali_resolve_cache_dir(char *out, size_t cap)
{
	if (out == NULL || cap == 0) {
		return false;
	}
	out[0] = '\0';

	const char *env_cache = getenv("HAKIOS_METAL_CACHE");
	if (env_cache != NULL && env_cache[0] != '\0') {
		char cand[512];
		int n = snprintf(cand, sizeof(cand), "%s/mali", env_cache);
		if (n > 0 && (size_t)n < sizeof(cand) && mali_ensure_shared_dir(cand)) {
			snprintf(out, cap, "%s", cand);
			return true;
		}
		if (mali_ensure_shared_dir(env_cache)) {
			snprintf(out, cap, "%s", env_cache);
			return true;
		}
	}

	static const char *const fallbacks[] = {
		"/var/local/hmetal/cache/mali",
		"/private/var/mobile/Library/Caches/com.hakios.metal-mali",
		"/private/var/tmp/com.hakios.metal-mali",
	};
	for (size_t i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); i++) {
		if (mali_ensure_shared_dir(fallbacks[i])) {
			snprintf(out, cap, "%s", fallbacks[i]);
			return true;
		}
	}
	return false;
}

/* Resolve read-only seed directories in lookup priority order.
 * Parses colon-separated HAKIOS_METAL_CACHE_SEED (checking "<entry>/mali" then
 * "<entry>"), plus /var/local/hmetal/cache/mali (so sandboxed processes that
 * cannot write the shared cache still get 100% read hits!) and legacy paths.
 * Strings are stored inside `buf`; pointers are written into `out_dirs`. */
static inline size_t
mali_resolve_seed_dirs(const char **out_dirs, size_t max_dirs, char *buf, size_t buf_cap)
{
	if (out_dirs == NULL || max_dirs == 0 || buf == NULL || buf_cap == 0) {
		return 0;
	}
	size_t count = 0;
	size_t used = 0;

#define MALI_ADD_SEED_DIR(dir_str) do { \
	const char *_cand = (dir_str); \
	if (count < max_dirs && mali_dir_is_readable(_cand)) { \
		bool _dup = false; \
		for (size_t _k = 0; _k < count; _k++) { \
			if (strcmp(out_dirs[_k], _cand) == 0) { _dup = true; break; } \
		} \
		if (!_dup) { \
			size_t _len = strlen(_cand) + 1; \
			if (used + _len <= buf_cap) { \
				memcpy(buf + used, _cand, _len); \
				out_dirs[count++] = buf + used; \
				used += _len; \
			} \
		} \
	} \
} while (0)

	const char *env_seed = getenv("HAKIOS_METAL_CACHE_SEED");
	if (env_seed != NULL && env_seed[0] != '\0') {
		const char *p = env_seed;
		while (*p != '\0' && count < max_dirs) {
			const char *colon = strchr(p, ':');
			size_t seg_len = colon != NULL ? (size_t)(colon - p) : strlen(p);
			if (seg_len > 0 && seg_len < 480) {
				char base[512], sub[512];
				memcpy(base, p, seg_len);
				base[seg_len] = '\0';
				int sn = snprintf(sub, sizeof(sub), "%s/mali", base);
				if (sn > 0 && (size_t)sn < sizeof(sub)) {
					MALI_ADD_SEED_DIR(sub);
				}
				MALI_ADD_SEED_DIR(base);
			}
			if (colon == NULL) {
				break;
			}
			p = colon + 1;
		}
	}

	MALI_ADD_SEED_DIR("/var/local/hmetal/cache/mali");
	MALI_ADD_SEED_DIR("/var/local/hmetal/cache-seed/mali");
	MALI_ADD_SEED_DIR("/akita/share/hakios-metal-cache-mali");

#undef MALI_ADD_SEED_DIR
	return count;
}

/* Optional compiler-cache trim hook registered by compile_mali.c (no weak
 * symbols required; safe no-op if unregistered). Returns entries freed. */
typedef size_t (*mali_compiler_trim_fn)(void);
void mali_lowmem_register_compiler_trim(mali_compiler_trim_fn fn);
size_t mali_lowmem_trim_compiler(void);

#ifdef __cplusplus
}
#endif

#endif /* HAKIOS_METAL_MALI_LOWMEM_H */
