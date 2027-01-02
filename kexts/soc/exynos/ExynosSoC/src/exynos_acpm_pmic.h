/*
 * exynos_acpm_pmic.h — Pure-C GS101/GS201 S2MPG12 PMIC/MFD ACPM channel 2
 * request/response framing helpers (SYS-85).
 *
 * Keeps S2MPG12 protocol packing in the PMIC consumer while the unified ACPM
 * mailbox provider (`exynos_acpm_mbox.c`) owns shared SRAM & doorbells.
 */
#ifndef _EXYNOS_ACPM_PMIC_H_
#define _EXYNOS_ACPM_PMIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nami_mbox.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EXYNOS_ACPM_PMIC_CH          2u
#define EXYNOS_ACPM_PMIC_TIMEOUT_MS  50u

#define EXYNOS_ACPM_PMIC_FUNC_READ   0u
#define EXYNOS_ACPM_PMIC_FUNC_WRITE  1u
#define EXYNOS_ACPM_PMIC_FUNC_UPDATE 2u

static inline void
exynos_acpm_pmic_encode_req(uint8_t func, uint8_t type, uint8_t reg,
    uint8_t val, uint8_t mask, uint32_t out_cmd[4])
{
	if (out_cmd == NULL) {
		return;
	}
	out_cmd[0] = ((uint32_t)type << 8u) | (uint32_t)reg;
	out_cmd[1] = (uint32_t)func | ((uint32_t)val << 8u) | ((uint32_t)mask << 16u);
	out_cmd[2] = 0u;
	out_cmd[3] = 0u;
}

static inline bool
exynos_acpm_pmic_decode_resp(const uint32_t rep[4], uint8_t *val_out)
{
	if (rep == NULL) {
		return false;
	}
	if ((rep[1] >> 24u) != 0u) {
		return false;
	}
	if (val_out != NULL) {
		*val_out = (uint8_t)(rep[1] >> 8u);
	}
	return true;
}

static inline bool
exynos_acpm_pmic_mbox_op(nami_mbox_chan_t *chan, uint8_t func, uint8_t type,
    uint8_t reg, uint8_t val, uint8_t mask, uint8_t *val_out)
{
	if (chan == NULL) {
		return false;
	}
	uint32_t req[4];
	uint32_t rep[4] = { 0u, 0u, 0u, 0u };
	size_t rlen = 0u;
	exynos_acpm_pmic_encode_req(func, type, reg, val, mask, req);
	if (nami_mbox_xfer(chan, req, sizeof(req), rep, sizeof(rep), &rlen,
	    EXYNOS_ACPM_PMIC_TIMEOUT_MS) != 0 || rlen < sizeof(rep)) {
		return false;
	}
	return exynos_acpm_pmic_decode_resp(rep, val_out);
}

#ifdef __cplusplus
}
#endif

#endif /* !_EXYNOS_ACPM_PMIC_H_ */
