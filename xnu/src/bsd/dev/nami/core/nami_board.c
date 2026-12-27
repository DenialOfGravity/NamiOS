/*
 * nami_board.c — NamiOS runtime board metadata & default boot-arg sysctls.
 *
 * Values are populated once in PE_init_platform(FALSE, ...) from the ADT
 * node /chosen/nami-board (or built-in fallback while transitioning).
 */
#if defined(ARM64_BOARD_CONFIG_NAMI) || defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/nami_board.h>
#include "nami_sysctl.h"

static int
sysctl_nami_board_str SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg2)
	const char *(*getter)(void) = (const char *(*)(void))arg1;
	const char *s = getter ? getter() : "";
	if (s == NULL) {
		s = "";
	}
	return SYSCTL_OUT(req, s, strlen(s) + 1);
}

SYSCTL_PROC(_nami_board, OID_AUTO, codename, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_codename, 0, sysctl_nami_board_str, "A",
    "NamiOS board pack codename");
SYSCTL_PROC(_nami_board, OID_AUTO, model, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_model, 0, sysctl_nami_board_str, "A",
    "NamiOS board model name");
SYSCTL_PROC(_nami_board, OID_AUTO, soc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_soc, 0, sysctl_nami_board_str, "A",
    "NamiOS SoC name");
SYSCTL_PROC(_nami_board, OID_AUTO, defaults, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_default_bootargs, 0, sysctl_nami_board_str, "A",
    "NamiOS board-default boot-args");
SYSCTL_PROC(_nami_board, OID_AUTO, source, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_source, 0, sysctl_nami_board_str, "A",
    "NamiOS board data source (adt, adt+builtin, or builtin)");
SYSCTL_PROC(_nami_board, OID_AUTO, missing, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    (void *)nami_board_missing, 0, sysctl_nami_board_str, "A",
    "Board keys absent from /chosen/nami-board that fell back to builtin");
#endif /* ARM64_BOARD_CONFIG_NAMI || ARM64_BOARD_CONFIG_SWEET */
