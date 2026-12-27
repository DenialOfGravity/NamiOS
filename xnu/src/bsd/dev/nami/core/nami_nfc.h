/*
 * NamiOS NFC controller user-client interface (SYS-12 step 6).
 *
 * Used by general iokit/SweetNFC.cpp; registered by periph/sweet_nfc.c.
 */
#ifndef _NAMI_NFC_H_
#define _NAMI_NFC_H_

#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_NFC_OPS_ABI_VERSION 1u

struct nami_nfc_ops {
	NAMI_ABI_HEADER;
	int  (*uc_call)(uint32_t sel, uint32_t nin, uint64_t v);
	void (*uc_event)(int open, uint32_t type);
};

int  nami_nfc_register(const struct nami_nfc_ops *ops);
int  nami_nfc_uc_call(uint32_t sel, uint32_t nin, uint64_t v);
void nami_nfc_uc_event(int open, uint32_t type);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_NFC_H_ */
