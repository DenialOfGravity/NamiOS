/*
 * NamiOS vendor-neutral baseband driver registry (SYS-12 step 5, SYS-22).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <libkern/libkern.h>
#include <os/atomic_private.h>
#include "nami_sysctl.h"
#include "nami_baseband.h"

static const struct nami_bb_ops *_Atomic nami_bb_cur;

int
nami_bb_register(const struct nami_bb_ops *ops)
{
	ops = NAMI_ABI_ADOPT("nami_bb_ops", ops, NAMI_BB_OPS_ABI_VERSION);
	if (ops == NULL) {
		return EINVAL;
	}
	os_atomic_store(&nami_bb_cur, ops, release);
	return 0;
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
		return NAMI_BB_LINK_DOWN;
	}
	return ops->link_state();
}

const char *
nami_bb_driver_name(void)
{
	const struct nami_bb_ops *ops = os_atomic_load(&nami_bb_cur, acquire);
	if (ops == NULL || ops->name == NULL || ops->name[0] == '\0') {
		return "none";
	}
	return ops->name;
}

uint32_t
nami_bb_proto(void)
{
	const struct nami_bb_ops *ops = os_atomic_load(&nami_bb_cur, acquire);
	if (ops == NULL) {
		return NAMI_BB_PROTO_NONE;
	}
	return ops->proto;
}

static const char *
nami_bb_proto_name(uint32_t proto)
{
	switch (proto) {
	case NAMI_BB_PROTO_QMI_QMUX: return "qmi-qmux";
	case NAMI_BB_PROTO_AT:       return "at";
	case NAMI_BB_PROTO_MBIM:     return "mbim";
	case NAMI_BB_PROTO_ARI:      return "ari";
	case NAMI_BB_PROTO_OTHER:    return "other";
	default:                     return "none";
	}
}

static int
sysctl_nami_bb_transport SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[160];
	int n = snprintf(buf, sizeof(buf), "driver=%s proto=%s flags=0x%x link=%d",
	    nami_bb_driver_name(), nami_bb_proto_name(nami_bb_proto()),
	    nami_bb_flags(), nami_bb_link_state());
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_nami_net, OID_AUTO, bb_transport, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    sysctl_nami_bb_transport, "A", "SYS-22: active vendor-neutral baseband transport driver");

#endif /* ARM64_BOARD_CONFIG_NAMI */
