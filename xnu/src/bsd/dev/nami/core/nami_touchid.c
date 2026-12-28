/*
 * NamiOS Touch ID / QSEE / RPMB driver registries (SYS-12 step 6).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/errno.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_touchid.h"

static const struct nami_fpcd_ops *_Atomic nami_fpcd_cur;
static const struct nami_qsee_fs_ops *_Atomic nami_qsee_fs_cur;
static const struct nami_fpc_irq_ops *_Atomic nami_fpc_irq_cur;
static int (*_Atomic nami_rpmb_kset_cb)(int value);
static int (*_Atomic nami_fpc_kset_cb)(int value);

int
nami_fpcd_register(const struct nami_fpcd_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_fpcd_ops", ops, NAMI_FPCD_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_fpcd_cur, ops, release);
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
nami_fpc_irq_register(const struct nami_fpc_irq_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_fpc_irq_ops", ops, NAMI_FPC_IRQ_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_fpc_irq_cur, ops, release);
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
nami_fpcd_boot_start(void)
{
	const struct nami_fpcd_ops *ops = os_atomic_load(&nami_fpcd_cur, acquire);
	if (ops != NULL && ops->boot_start != NULL) {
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

#endif /* ARM64_BOARD_CONFIG_NAMI */
