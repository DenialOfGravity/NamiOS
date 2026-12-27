/*
 * NamiOS baseband driver registry (SYS-12 step 5).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <os/atomic_private.h>
#include "nami_baseband.h"

static const struct nami_bb_ops *_Atomic nami_bb_cur;

void
nami_bb_register(const struct nami_bb_ops *ops)
{
	os_atomic_store(&nami_bb_cur, ops, release);
}

uint32_t
nami_bb_flags(void)
{
	const struct nami_bb_ops *ops = os_atomic_load(&nami_bb_cur, acquire);
	if (ops == NULL || ops->flags == NULL) {
		return 0;
	}
	return ops->flags();
}

void
nami_bb_c2w(unsigned pipe, uint32_t sess, unsigned type, const void *data, uint32_t len)
{
	const struct nami_bb_ops *ops = os_atomic_load(&nami_bb_cur, acquire);
	if (ops != NULL && ops->c2w != NULL) {
		ops->c2w(pipe, sess, type, data, len);
	}
}

int
nami_bb_link_state(void)
{
	const struct nami_bb_ops *ops = os_atomic_load(&nami_bb_cur, acquire);
	if (ops == NULL || ops->link_state == NULL) {
		return 0;
	}
	return ops->link_state();
}

#endif /* ARM64_BOARD_CONFIG_NAMI */
