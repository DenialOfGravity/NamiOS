/*
 * nami_qcom_chip.h — is this the chip the SM7250-only camera drivers were written for? (SYS-60)
 *
 * QcomCamera (`nami_cam.c`, `nami_ife.c`, `nami_icp.c`) carries SM7250 register offsets and Pixel 5 board
 * wiring. Every block with SM7250-only facts asks here before its first hardware access. Two sources name
 * the chip:
 *
 *   - the image: /chosen/nami-board "soc" (devices/<codename>/device.toml), nami_board_soc();
 *   - the phone: the root "compatible" of the bootloader's live device tree (nami_fdt), if it names a
 *     Qualcomm chip at all.
 *
 * The phone wins: an image packed for an SM7250 and started on another chip is refused. Either source alone
 * is enough when the other is silent. No register is read here, because an unclocked block hangs.
 *
 * Header only, so no kext has to link to another one for it. It belongs to qcom/: core/ knows no chips.
 */
#ifndef _BSD_DEV_NAMI_QCOM_CHIP_H_
#define _BSD_DEV_NAMI_QCOM_CHIP_H_

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_fdt.h"

/* compat/len: a device tree stringlist (NUL-separated), NULL/0 when there is no device tree. */
static inline bool
nami_qcom_is_sm7250(const char *board_soc, const char *compat, uint32_t len)
{
	bool names_qcom = false, names_sm7250 = false;

	for (uint32_t off = 0; compat != NULL && off < len;) {
		const char *s = compat + off;
		uint32_t n = (uint32_t)strnlen(s, len - off);
		if (n == len - off) {
			break;          /* not terminated: not a stringlist entry */
		}
		if (strncmp(s, "qcom,", 5) == 0) {
			names_qcom = true;
			/* "qcom,lito" is the SM7250's base device tree, "qcom,sm7250" Google's overlays */
			if (strcmp(s, "qcom,sm7250") == 0 || strcmp(s, "qcom,lito") == 0) {
				names_sm7250 = true;
			}
		}
		off += n + 1;
	}

	bool board_silent = board_soc == NULL || board_soc[0] == '\0';
	bool board_sm7250 = !board_silent && strcmp(board_soc, "sm7250") == 0;
	if (names_qcom) {
		return names_sm7250 && (board_sm7250 || board_silent);
	}
	return board_sm7250;
}

static inline bool
nami_qcom_chip_is_sm7250(void)
{
	static int known;       /* 0 not asked yet, 1 yes, -1 no; the answer cannot change */
	int k = __atomic_load_n(&known, __ATOMIC_RELAXED);

	if (k == 0) {
		uint32_t len = 0;
		const char *compat = NULL;
		if (nami_fdt_available()) {
			compat = (const char *)nami_fdt_get_prop(nami_fdt_root(), "compatible", &len);
		}
		k = nami_qcom_is_sm7250(nami_board_soc(), compat, len) ? 1 : -1;
		__atomic_store_n(&known, k, __ATOMIC_RELAXED);
	}
	return k > 0;
}

#endif /* _BSD_DEV_NAMI_QCOM_CHIP_H_ */
