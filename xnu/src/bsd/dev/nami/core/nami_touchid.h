/*
 * NamiOS Touch ID / TEE trusted-app & secure-storage / RPMB / fingerprint
 * sensor driver interfaces (SYS-12 step 6, generalized in SYS-44, trusted-app
 * contract added in SYS-64).
 *
 * Used by general iokit/NamiMesa.cpp and peripheral fingerprint drivers
 * (periph/nami_fpcd.c); registered by fingerprint daemon bridges, TEE backends
 * (e.g. QcomSoC/nami_qsee.c, Trusty, TEEGRIS, OP-TEE), and storage/sensor
 * drivers.  No vendor-specific TEE or SMC details belong in this header.
 */
#ifndef _NAMI_TOUCHID_H_
#define _NAMI_TOUCHID_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_FPCD_OPS_ABI_VERSION       1u
#define NAMI_BIO_DAEMON_OPS_ABI_VERSION 1u
#define NAMI_QSEE_FS_OPS_ABI_VERSION    1u
#define NAMI_TEE_FS_OPS_ABI_VERSION     1u
#define NAMI_FPC_IRQ_OPS_ABI_VERSION    1u
#define NAMI_BIO_IRQ_OPS_ABI_VERSION    1u
#define NAMI_TA_OPS_ABI_VERSION         1u
#define NAMI_TA_FS_CB_ABI_VERSION       1u

#define NAMI_TA_APP_NAME_MAX         64u

/* Flags for struct nami_ta_cmd.flags */
#define NAMI_TA_CMD_INPLACE          0x01u /* req == resp, req_len == resp_len (single shared payload buffer) */
#define NAMI_TA_CMD_SERVICES         0x02u /* enable TEE host services (secure storage, time, etc.) during this call */
#define NAMI_TA_CMD_AUTH_WRITE       0x04u /* permit provider-validated credential storage writes during this call */

/* Flags for struct nami_ta_fs_cb.write */
#define NAMI_TA_FS_CREATE            0x01u /* create file if absent */
#define NAMI_TA_FS_EXCL              0x02u /* fail with EEXIST if file already exists (with CREATE) */
#define NAMI_TA_FS_TRUNC             0x04u /* truncate existing file to 0 before writing */

struct nami_fpcd_ops {
	NAMI_ABI_HEADER;
	void (*boot_start)(void);
	int  (*is_active)(void);
};

/* Vendor-neutral biometric daemon ops (SYS-73; layout-identical to nami_fpcd_ops). */
struct nami_bio_daemon_ops {
	NAMI_ABI_HEADER;
	void (*boot_start)(void);
	int  (*is_active)(void);
};

struct nami_qsee_fs_ops {
	NAMI_ABI_HEADER;
	int (*read_file)(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len);
	int (*write_file)(const char *dir, const char *tmp, const char *path, const uint8_t *data, size_t len);
};

/* Vendor-neutral TEE secure-storage FS ops (SYS-73; layout-identical to nami_qsee_fs_ops). */
struct nami_tee_fs_ops {
	NAMI_ABI_HEADER;
	int (*read_file)(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len);
	int (*write_file)(const char *dir, const char *tmp, const char *path, const uint8_t *data, size_t len);
};

/* Fingerprint sensor GPIO/IRQ ops (periph/nami_fpc.c -> consumers via core; SYS-34). */
struct nami_fpc_irq_ops {
	NAMI_ABI_HEADER;
	uint32_t (*irq_count)(void);
	int      (*level)(void);
	int      (*wait)(int ms);
	int      (*wait_edge)(int ms);
};

/* Vendor-neutral biometric sensor IRQ ops (SYS-73; layout-identical to nami_fpc_irq_ops). */
struct nami_bio_irq_ops {
	NAMI_ABI_HEADER;
	uint32_t (*irq_count)(void);
	int      (*level)(void);
	int      (*wait)(int ms);
	int      (*wait_edge)(int ms);
};

enum nami_bio_irq_op {
	NAMI_BIO_IRQ_COUNT     = 1,
	NAMI_BIO_IRQ_LEVEL     = 2,
	NAMI_BIO_IRQ_WAIT      = 3,
	NAMI_BIO_IRQ_WAIT_EDGE = 4,
};

/*
 * Optional virtual filesystem callbacks passed in struct nami_ta_cmd.fs so a
 * trusted app can perform sandboxed file operations (e.g. template DB load or
 * store) against caller-managed memory without touching the host filesystem.
 *
 * Contract:
 *   - Callbacks run synchronously on the thread calling nami_ta_send() while
 *     the TEE provider holds its internal transport lock.
 *   - Callbacks must NOT re-enter any nami_ta_* function or acquire a lock
 *     ordered outside the caller's own TA lock.
 *   - Buffers and path strings passed to callbacks are owned by the provider
 *     for the duration of the callback only and must not be retained.
 *   - Callbacks return 0 on success or a positive errno (ENOENT, EEXIST,
 *     EFBIG, ENOSPC, EINVAL, EROFS).
 */
struct nami_ta_fs_cb {
	NAMI_ABI_HEADER;
	bool (*owns_path)(void *ctx, const char *path, bool *is_dir_out);
	int  (*stat)(void *ctx, const char *path, uint64_t *size_out, bool *is_dir_out);
	int  (*read)(void *ctx, const char *path, uint64_t off, void *buf, size_t len, size_t *got_out);
	int  (*write)(void *ctx, const char *path, uint64_t off, const void *buf, size_t len, uint32_t flags);
	int  (*unlink)(void *ctx, const char *path);
	int  (*rename)(void *ctx, const char *from_path, const char *to_path);
};

/*
 * Command descriptor passed to nami_ta_send().
 *
 * Buffer ownership, contiguity, cache maintenance, sleeping and locking:
 *   - Ownership: req and resp are caller-owned ordinary kernel virtual buffers
 *     (stack or heap). The provider copies out/in as needed and must not retain
 *     pointers to cmd, req, resp, fs or fs_ctx after send() returns. The caller
 *     is responsible for zeroing any secret material in req/resp before freeing.
 *   - Physical contiguity: callers do NOT supply physically contiguous or DMA-
 *     aligned buffers. The provider allocates and manages any contiguous bounce
 *     memory required by its TEE transport, and zeroes bounce memory before
 *     reuse or release.
 *   - Cache maintenance: performed exclusively by the TEE provider on its
 *     transport/bounce buffers; callers perform no cache operations.
 *   - Sleeping: lookup(), load(), unload() and send() may sleep/block (memory
 *     allocation, firmware file reads, TEE waits, host service I/O). Call from
 *     sleepable thread context only (never interrupt or preemption-disabled).
 *   - Locking: the provider serializes concurrent calls internally. Lock order
 *     is caller TA lock -> provider transport lock -> caller fs_ctx.
 *   - Confidentiality: neither core nor provider may log req/resp payloads,
 *     biometric templates, credentials, or key material.
 */
struct nami_ta_cmd {
	uint32_t                    flags;       /* NAMI_TA_CMD_* */
	uint32_t                    reserved;    /* must be 0 */
	const char                 *tag;         /* short non-secret diagnostic label; may be NULL */
	const void                 *req;         /* request buffer (may alias resp when NAMI_TA_CMD_INPLACE) */
	size_t                      req_len;     /* request bytes */
	void                       *resp;        /* response buffer (overwritten on success) */
	size_t                      resp_len;    /* response capacity (must equal req_len when INPLACE) */
	size_t                      resp_actual; /* out: bytes written to resp */
	const struct nami_ta_fs_cb *fs;          /* optional TA-to-host file callbacks; NULL if unused */
	void                       *fs_ctx;      /* opaque context passed to fs callbacks */
};

struct nami_ta_stats {
	uint32_t calls;        /* total TEE transport calls */
	uint32_t service_reqs; /* host service / callback requests served */
	uint32_t errors;       /* transport or policy errors */
};

/*
 * Vendor-neutral Trusted Application provider ops table (SYS-64).
 *
 * Start-order rule: when no provider is registered yet, lookup/load/unload/send
 * return ENODEV. Callers must treat ENODEV as "no provider yet" rather than a
 * permanent failure for the boot (see nami_ta_available / nami_ta_wait_provider).
 */
struct nami_ta_ops {
	NAMI_ABI_HEADER;
	int  (*lookup)(const char *name, uint32_t *app_id_out);
	int  (*load)(const char *dir, const char *name, uint32_t *app_id_out);
	int  (*unload)(uint32_t app_id);
	int  (*send)(uint32_t app_id, struct nami_ta_cmd *cmd);
	void (*get_stats)(struct nami_ta_stats *out);
};

int      nami_fpcd_register(const struct nami_fpcd_ops *ops);
int      nami_bio_daemon_register(const struct nami_bio_daemon_ops *ops);
int      nami_qsee_fs_register(const struct nami_qsee_fs_ops *ops);
int      nami_tee_fs_register(const struct nami_tee_fs_ops *ops);
int      nami_fpc_irq_register(const struct nami_fpc_irq_ops *ops);
int      nami_bio_irq_register(const struct nami_bio_irq_ops *ops);
int      nami_ta_register(const struct nami_ta_ops *ops);
void     nami_touchid_register_rpmb_kset(int (*fn)(int value));
void     nami_touchid_register_fpc_kset(int (*fn)(int value));
void     nami_touchid_register_bio_kset(int (*fn)(int value));

void     nami_fpcd_boot_start(void);
int      nami_fpcd_is_active(void);
int      nami_qsee_read_file(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len);
int      nami_qsee_write_file(const char *dir, const char *tmp, const char *path, const uint8_t *data, size_t len);
int      nami_touchid_rpmb_kset(int value);
int      nami_touchid_fpc_kset(int value);

uint32_t nami_fpc_irq_count(void);
int      nami_fpc_level(void);
int      nami_fpc_wait(int ms);
int      nami_fpc_wait_edge(int ms);
int64_t  nami_bio_irq_ctl(uint32_t op, int arg);

bool     nami_ta_available(void);
int      nami_ta_wait_provider(uint32_t timeout_ms);
void     nami_ta_wake_waiters(void);
int      nami_ta_lookup(const char *name, uint32_t *app_id_out);
int      nami_ta_load(const char *dir, const char *name, uint32_t *app_id_out);
int      nami_ta_unload(uint32_t app_id);
int      nami_ta_send(uint32_t app_id, struct nami_ta_cmd *cmd);
void     nami_ta_get_stats(struct nami_ta_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_TOUCHID_H_ */
