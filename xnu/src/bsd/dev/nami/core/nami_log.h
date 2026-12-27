/*
 * NamiOS console log ring, uncached crash-rescue mirrors, and disk-flush sink
 * interface (SYS-12 step 4).
 *
 * The 4 MiB ring lives in core/ because sweet_log_append() captures every
 * printf from earliest boot, long before storage drivers start. Storage
 * drivers register a flush sink (periodic kick + polled panic/WDT crash flush)
 * once ready.
 */
#ifndef _NAMI_LOG_H_
#define _NAMI_LOG_H_

#include <stdint.h>
#include <stddef.h>

#define SWEET_LOG_SIZE  (4u << 20)

struct nami_log_sink_ops {
	void (*kick)(void);                     /* wake periodic disk flusher (IRQ-safe) */
	void (*crash_flush)(const char *reason);/* polled synchronous crash flush (no locks/alloc) */
};

void     nami_log_register_sink(const struct nami_log_sink_ops *ops);
void     nami_log_crash_flush(const char *reason);
void     nami_log_read_ring(uint64_t from, void *dst, uint32_t len);
void     nami_log_set_lastlog(const char *summary);
uint64_t nami_log_abs_to_ms(uint64_t abs);

void     sweet_log_append(const char *c, int size);
void     sweet_log_kick(void);
void     sweet_log_mirror_start(void);
uint32_t sweet_log_copy(uint64_t *pos, char *out, uint32_t max);
uint64_t sweet_log_position(void);

#endif /* _NAMI_LOG_H_ */
