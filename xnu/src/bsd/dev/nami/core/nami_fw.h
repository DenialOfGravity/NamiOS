/*
 * NamiOS firmware file loader interface & FairPlay debug knob (SYS-12 step 6).
 */
#ifndef _NAMI_FW_H_
#define _NAMI_FW_H_

#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

extern int sweet_fp_debug;

#define NAMI_FW_OPS_ABI_VERSION 1u

struct nami_fw_ops {
	NAMI_ABI_HEADER;
	const uint8_t *(*read_file)(const char *name, uint64_t *size);
	void           (*free_file)(const uint8_t *data, uint64_t size);
};

int            nami_fw_register(const struct nami_fw_ops *ops);
const uint8_t *nami_fw_read_file(const char *name, uint64_t *size);
void           nami_fw_free_file(const uint8_t *data, uint64_t size);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_FW_H_ */
