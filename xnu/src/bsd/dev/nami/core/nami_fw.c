/*
 * NamiOS firmware file loader registry & FairPlay debug knob (SYS-12 step 6).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stddef.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_sysctl.h"
#include "nami_fw.h"

int sweet_fp_debug = 0;

SYSCTL_INT(_nami_audio, OID_AUTO, fp_debug, CTLFLAG_RW | CTLFLAG_LOCKED,
    &sweet_fp_debug, 0,
    "USR-13: log every FairPlayIOKit performAES call (0=rate-limited first calls + errors, 1=all)");

static const struct nami_fw_ops *_Atomic nami_fw_cur;

int
nami_fw_register(const struct nami_fw_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_fw_ops", ops, NAMI_FW_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_fw_cur, ops, release);
	return 0;
}

const uint8_t *
nami_fw_read_file(const char *name, uint64_t *size)
{
	const struct nami_fw_ops *ops = os_atomic_load(&nami_fw_cur, acquire);
	if (ops == NULL || ops->read_file == NULL) {
		if (size != NULL) {
			*size = 0;
		}
		return NULL;
	}
	return ops->read_file(name, size);
}

void
nami_fw_free_file(const uint8_t *data, uint64_t size)
{
	const struct nami_fw_ops *ops = os_atomic_load(&nami_fw_cur, acquire);
	if (ops != NULL && ops->free_file != NULL) {
		ops->free_file(data, size);
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
