/*
 * nami_iface.h — Boot-time core/ driver interface registration tracker (SYS-61).
 *
 * Records for every NamiOS core/ interface whether a driver registered it,
 * which kext (or built-in kernel) it came from, whether a driver declined
 * because its chip is absent on this board, or whether an ops table was
 * rejected by NAMI_ABI_ADOPT and why.
 *
 * Exposed via read-only sysctl `nami.debug.ifaces` and a one-line klog summary
 * at the end of nami_startup_run(). Dual-compiles in XNU (KERNEL), portable
 * kexts, C++20 IOKit, and host unit tests (!KERNEL).
 */
#ifndef _NAMI_IFACE_H_
#define _NAMI_IFACE_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef KERNEL
/*
 * Public KPI for drivers: report that the driver probed this board, found its
 * chip/hardware absent, and intentionally did not register `iface`.
 * Shows as `state=declined` (not an error) in `nami.debug.ifaces`.
 * `owner_addr` anchors attribution in the caller kext's own section even when
 * the compiler tail-calls the decline at the end of a startup function.
 */
void nami_iface_decline_at(const char *iface, const char *reason, const void *owner_addr);
#define nami_iface_decline(iface, reason) \
	do { \
		static const char _nami_iface_dec_anchor = 0; \
		nami_iface_decline_at((iface), (reason), &_nami_iface_dec_anchor); \
	} while (0)

/* Internal core hooks invoked by NAMI_ABI_ADOPT() and core/nami_startup.c. */
void nami_iface_record_ok(const char *iface, const void *ops_ptr, const void *caller_pc);
void nami_iface_record_reject(const char *iface, const void *ops_ptr, const void *caller_pc,
    const char *reason, uint32_t got_ver, uint32_t want_ver, uint32_t got_sz, uint32_t want_sz);
void nami_iface_log_summary(void);
#else
static inline void
nami_iface_decline(const char *iface, const char *reason)
{
	(void)iface;
	(void)reason;
}

static inline void
nami_iface_record_ok(const char *iface, const void *ops_ptr, const void *caller_pc)
{
	(void)iface;
	(void)ops_ptr;
	(void)caller_pc;
}

static inline void
nami_iface_record_reject(const char *iface, const void *ops_ptr, const void *caller_pc,
    const char *reason, uint32_t got_ver, uint32_t want_ver, uint32_t got_sz, uint32_t want_sz)
{
	(void)iface;
	(void)ops_ptr;
	(void)caller_pc;
	(void)reason;
	(void)got_ver;
	(void)want_ver;
	(void)got_sz;
	(void)want_sz;
}

static inline void
nami_iface_log_summary(void)
{
}
#endif /* KERNEL */

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_IFACE_H_ */
