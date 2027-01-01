/*
 * NamiOS Touch ID / TEE trusted-app & secure-storage / RPMB driver registries
 * (SYS-12 step 6, SYS-64).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_touchid.h"

static LCK_GRP_DECLARE(nami_ta_grp, "nami_ta");
static LCK_MTX_DECLARE(nami_ta_wait_mtx, &nami_ta_grp);
static int nami_ta_wait_chan;
static uint32_t nami_ta_wake_gen;

static const struct nami_fpcd_ops *_Atomic nami_fpcd_cur;
static bool _Atomic nami_fpcd_boot_pending;
static const struct nami_qsee_fs_ops *_Atomic nami_qsee_fs_cur;
static const struct nami_fpc_irq_ops *_Atomic nami_fpc_irq_cur;
static const struct nami_ta_ops *_Atomic nami_ta_cur;
static int (*_Atomic nami_rpmb_kset_cb)(int value);
static int (*_Atomic nami_fpc_kset_cb)(int value);

_Static_assert(sizeof(struct nami_bio_daemon_ops) == sizeof(struct nami_fpcd_ops),
    "nami_bio_daemon_ops must match nami_fpcd_ops layout");
_Static_assert(sizeof(struct nami_tee_fs_ops) == sizeof(struct nami_qsee_fs_ops),
    "nami_tee_fs_ops must match nami_qsee_fs_ops layout");
_Static_assert(sizeof(struct nami_bio_irq_ops) == sizeof(struct nami_fpc_irq_ops),
    "nami_bio_irq_ops must match nami_fpc_irq_ops layout");

int
nami_fpcd_register(const struct nami_fpcd_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_fpcd_ops", ops, NAMI_FPCD_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_fpcd_cur, ops, release);
	if (os_atomic_xchg(&nami_fpcd_boot_pending, false, acq_rel) && ops->boot_start != NULL) {
		ops->boot_start();
	}
	return 0;
}

int
nami_bio_daemon_register(const struct nami_bio_daemon_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_bio_daemon_ops", ops, NAMI_BIO_DAEMON_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	const struct nami_fpcd_ops *fpcd = (const struct nami_fpcd_ops *)(const void *)ops;
	os_atomic_store(&nami_fpcd_cur, fpcd, release);
	if (os_atomic_xchg(&nami_fpcd_boot_pending, false, acq_rel) && fpcd->boot_start != NULL) {
		fpcd->boot_start();
	}
	return 0;
}

int
nami_qsee_fs_register(const struct nami_qsee_fs_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_qsee_fs_ops", ops, NAMI_QSEE_FS_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_qsee_fs_cur, ops, release);
	return 0;
}

int
nami_tee_fs_register(const struct nami_tee_fs_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_tee_fs_ops", ops, NAMI_TEE_FS_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_qsee_fs_cur, (const struct nami_qsee_fs_ops *)(const void *)ops, release);
	return 0;
}

int
nami_fpc_irq_register(const struct nami_fpc_irq_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_fpc_irq_ops", ops, NAMI_FPC_IRQ_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_fpc_irq_cur, ops, release);
	return 0;
}

int
nami_bio_irq_register(const struct nami_bio_irq_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_bio_irq_ops", ops, NAMI_BIO_IRQ_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_fpc_irq_cur, (const struct nami_fpc_irq_ops *)(const void *)ops, release);
	return 0;
}

int
nami_ta_register(const struct nami_ta_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_ta_ops", ops, NAMI_TA_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_ta_cur, ops, release);
	lck_mtx_lock(&nami_ta_wait_mtx);
	nami_ta_wake_gen++;
	wakeup(&nami_ta_wait_chan);
	lck_mtx_unlock(&nami_ta_wait_mtx);
	return 0;
}

void
nami_touchid_register_rpmb_kset(int (*fn)(int value))
{
	os_atomic_store(&nami_rpmb_kset_cb, fn, release);
}

void
nami_touchid_register_fpc_kset(int (*fn)(int value))
{
	os_atomic_store(&nami_fpc_kset_cb, fn, release);
}

void
nami_touchid_register_bio_kset(int (*fn)(int value))
{
	os_atomic_store(&nami_fpc_kset_cb, fn, release);
}

void
nami_fpcd_boot_start(void)
{
	const struct nami_fpcd_ops *ops = os_atomic_load(&nami_fpcd_cur, acquire);
	if (ops != NULL && ops->boot_start != NULL) {
		ops->boot_start();
		return;
	}
	/*
	 * Start-order safety: if NamiMesa triggers boot_start before NamiFPC
	 * registers nami_fpcd_ops, record the pending request and re-check so
	 * a concurrent registration cannot miss it.
	 */
	os_atomic_store(&nami_fpcd_boot_pending, true, release);
	ops = os_atomic_load(&nami_fpcd_cur, acquire);
	if (ops != NULL && ops->boot_start != NULL &&
	    os_atomic_xchg(&nami_fpcd_boot_pending, false, acq_rel)) {
		ops->boot_start();
	}
}

int
nami_fpcd_is_active(void)
{
	const struct nami_fpcd_ops *ops = os_atomic_load(&nami_fpcd_cur, acquire);
	return (ops != NULL && ops->is_active != NULL) ? ops->is_active() : 0;
}

int
nami_qsee_read_file(const char *path, uint8_t **buf_out, size_t *len_out, size_t max_len)
{
	const struct nami_qsee_fs_ops *ops = os_atomic_load(&nami_qsee_fs_cur, acquire);
	if (ops == NULL || ops->read_file == NULL) {
		return ENODEV;
	}
	return ops->read_file(path, buf_out, len_out, max_len);
}

int
nami_qsee_write_file(const char *dir, const char *tmp, const char *path, const uint8_t *data, size_t len)
{
	const struct nami_qsee_fs_ops *ops = os_atomic_load(&nami_qsee_fs_cur, acquire);
	if (ops == NULL || ops->write_file == NULL) {
		return ENODEV;
	}
	return ops->write_file(dir, tmp, path, data, len);
}

int
nami_touchid_rpmb_kset(int value)
{
	int (*fn)(int) = os_atomic_load(&nami_rpmb_kset_cb, acquire);
	return fn != NULL ? fn(value) : ENODEV;
}

int
nami_touchid_fpc_kset(int value)
{
	int (*fn)(int) = os_atomic_load(&nami_fpc_kset_cb, acquire);
	return fn != NULL ? fn(value) : ENODEV;
}

uint32_t
nami_fpc_irq_count(void)
{
	const struct nami_fpc_irq_ops *ops = os_atomic_load(&nami_fpc_irq_cur, acquire);
	return (ops != NULL && ops->irq_count != NULL) ? ops->irq_count() : 0u;
}

int
nami_fpc_level(void)
{
	const struct nami_fpc_irq_ops *ops = os_atomic_load(&nami_fpc_irq_cur, acquire);
	return (ops != NULL && ops->level != NULL) ? ops->level() : 0;
}

int
nami_fpc_wait(int ms)
{
	const struct nami_fpc_irq_ops *ops = os_atomic_load(&nami_fpc_irq_cur, acquire);
	return (ops != NULL && ops->wait != NULL) ? ops->wait(ms) : -1;
}

int
nami_fpc_wait_edge(int ms)
{
	const struct nami_fpc_irq_ops *ops = os_atomic_load(&nami_fpc_irq_cur, acquire);
	return (ops != NULL && ops->wait_edge != NULL) ? ops->wait_edge(ms) : -1;
}

int64_t
nami_bio_irq_ctl(uint32_t op, int arg)
{
	switch (op) {
	case NAMI_BIO_IRQ_COUNT:
		return (int64_t)(uint64_t)nami_fpc_irq_count();
	case NAMI_BIO_IRQ_LEVEL:
		return (int64_t)nami_fpc_level();
	case NAMI_BIO_IRQ_WAIT:
		return (int64_t)nami_fpc_wait(arg);
	case NAMI_BIO_IRQ_WAIT_EDGE:
		return (int64_t)nami_fpc_wait_edge(arg);
	default:
		return -1;
	}
}

bool
nami_ta_available(void)
{
	return os_atomic_load(&nami_ta_cur, acquire) != NULL;
}

int
nami_ta_wait_provider(uint32_t timeout_ms)
{
	if (os_atomic_load(&nami_ta_cur, acquire) != NULL) {
		return 0;
	}
	lck_mtx_lock(&nami_ta_wait_mtx);
	if (os_atomic_load(&nami_ta_cur, acquire) != NULL) {
		lck_mtx_unlock(&nami_ta_wait_mtx);
		return 0;
	}
	uint32_t gen0 = nami_ta_wake_gen;
	struct timespec ts = {
		.tv_sec  = (long)(timeout_ms / 1000u),
		.tv_nsec = (long)((timeout_ms % 1000u) * 1000000u),
	};
	int err = msleep(&nami_ta_wait_chan, &nami_ta_wait_mtx, PZERO | PCATCH, "nami_ta_prov",
	    timeout_ms > 0u ? &ts : NULL);
	bool ready = os_atomic_load(&nami_ta_cur, acquire) != NULL;
	bool woken = (nami_ta_wake_gen != gen0);
	lck_mtx_unlock(&nami_ta_wait_mtx);
	if (ready) {
		return 0;
	}
	if (woken) {
		return EINTR;
	}
	return err == EWOULDBLOCK ? ETIMEDOUT : EINTR;
}

void
nami_ta_wake_waiters(void)
{
	lck_mtx_lock(&nami_ta_wait_mtx);
	nami_ta_wake_gen++;
	wakeup(&nami_ta_wait_chan);
	lck_mtx_unlock(&nami_ta_wait_mtx);
}

int
nami_ta_lookup(const char *name, uint32_t *app_id_out)
{
	if (name == NULL || name[0] == '\0') {
		return EINVAL;
	}
	const struct nami_ta_ops *ops = os_atomic_load(&nami_ta_cur, acquire);
	if (ops == NULL || ops->lookup == NULL) {
		return ENODEV;
	}
	return ops->lookup(name, app_id_out);
}

int
nami_ta_load(const char *dir, const char *name, uint32_t *app_id_out)
{
	if (dir == NULL || dir[0] == '\0' || name == NULL || name[0] == '\0') {
		return EINVAL;
	}
	const struct nami_ta_ops *ops = os_atomic_load(&nami_ta_cur, acquire);
	if (ops == NULL || ops->load == NULL) {
		return ENODEV;
	}
	return ops->load(dir, name, app_id_out);
}

int
nami_ta_unload(uint32_t app_id)
{
	const struct nami_ta_ops *ops = os_atomic_load(&nami_ta_cur, acquire);
	if (ops == NULL || ops->unload == NULL) {
		return ENODEV;
	}
	return ops->unload(app_id);
}

int
nami_ta_send(uint32_t app_id, struct nami_ta_cmd *cmd)
{
	if (cmd == NULL || cmd->reserved != 0u || cmd->req == NULL || cmd->resp == NULL ||
	    cmd->req_len == 0u || cmd->resp_len == 0u) {
		return EINVAL;
	}
	if ((cmd->flags & NAMI_TA_CMD_INPLACE) != 0u &&
	    (cmd->req != cmd->resp || cmd->req_len != cmd->resp_len)) {
		return EINVAL;
	}
	const struct nami_ta_fs_cb *adopted_fs = NULL;
	if (cmd->fs != NULL) {
		adopted_fs = NAMI_ABI_ADOPT("nami_ta_fs", cmd->fs, NAMI_TA_FS_CB_ABI_VERSION);
		if (adopted_fs == NULL) {
			return EINVAL;
		}
	}
	const struct nami_ta_ops *ops = os_atomic_load(&nami_ta_cur, acquire);
	if (ops == NULL || ops->send == NULL) {
		return ENODEV;
	}
	struct nami_ta_cmd local = *cmd;
	local.fs = adopted_fs;
	local.resp_actual = 0u;
	int rc = ops->send(app_id, &local);
	cmd->resp_actual = local.resp_actual;
	return rc;
}

void
nami_ta_get_stats(struct nami_ta_stats *out)
{
	if (out == NULL) {
		return;
	}
	bzero(out, sizeof(*out));
	const struct nami_ta_ops *ops = os_atomic_load(&nami_ta_cur, acquire);
	if (ops != NULL && ops->get_stats != NULL) {
		ops->get_stats(out);
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
