/*
 * NamiOS haptics driver interface (SYS-12 step 5).
 *
 * Peripheral haptic drivers (e.g. periph/sweet_haptic.c) register their ops
 * once at startup; core callers (sweet_audio.c, sweet_passcode.c) go through
 * these helpers and receive ENODEV when no haptic driver is present.
 */
#ifndef _NAMI_HAPTIC_H_
#define _NAMI_HAPTIC_H_

#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_HAPTIC_OPS_ABI_VERSION 1u

struct nami_haptic_ops {
	NAMI_ABI_HEADER;
	int (*drive)(unsigned ms, unsigned strength);
	int (*request)(unsigned ms, unsigned strength);
};

int  nami_haptic_register(const struct nami_haptic_ops *ops);
int  nami_haptic_drive(unsigned ms, unsigned strength);
int  nami_haptic_request(unsigned ms, unsigned strength);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_HAPTIC_H_ */
