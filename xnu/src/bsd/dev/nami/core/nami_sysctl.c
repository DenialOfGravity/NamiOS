/*
 * nami_sysctl.c — NamiOS top-level `nami.*` structured sysctl tree.
 *
 * All NamiOS kernel controls live under `nami.<subsys>.*` rather than cluttering
 * Apple's flat `kern.*` namespace.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include "nami_sysctl.h"
#include "nami_kpi.h"

SYSCTL_EXTENSIBLE_NODE(, OID_AUTO, nami, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "NamiOS subsystem controls");

SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, board,   CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Board pack metadata and defaults");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, gpu,     CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Adreno GPU, Metal transport, and coherency");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, display, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Display, framebuffer, scanout, and scaler");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, power,   CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Battery, charger, thermal, RPMh, SPMI, and sleep");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, sched,   CTLFLAG_RW | CTLFLAG_LOCKED, 0, "AMP/CLPC scheduler, cpufreq, and stall control");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, ufs,     CTLFLAG_RW | CTLFLAG_LOCKED, 0, "UFS storage and APFS volume controls");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, usb,     CTLFLAG_RW | CTLFLAG_LOCKED, 0, "USB Ethernet gadget and transport");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, net,     CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Wi-Fi, Bluetooth, cellular modem, IPA, and GNSS");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, audio,   CTLFLAG_RW | CTLFLAG_LOCKED, 0, "ADSP audio, speakers, voice, and haptics");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, cam,     CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Camera, ICP, torch, and Venus video");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, input,   CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Touch, keys, sensors, NFC, and Touch ID");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, sec,     CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Passcode, QSEE, ACM, DSC, and exec inject");
SYSCTL_EXTENSIBLE_NODE(_nami, OID_AUTO, debug,   CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Bring-up tracing and diagnostic controls");

/* AGT-16: physical vs synthetic input telemetry, root-only Wi-Fi-safe HID inject, and display power state */
extern volatile uint64_t nami_input_last_phys_touch_ms;
extern volatile uint64_t nami_input_last_phys_key_ms;
extern volatile uint64_t nami_input_phys_count;
extern uint64_t nami_input_now_ms(void);
extern void sweet_hid_touch(int finger, int down, int x, int y);
extern void sweet_hid_key(int key, int down);
extern volatile int sweet_display_off;

SYSCTL_QUAD(_nami_input, OID_AUTO, last_phys_touch_ms, CTLFLAG_RD | CTLFLAG_LOCKED,
    (uint64_t *)(uintptr_t)&nami_input_last_phys_touch_ms,
    "Monotonic uptime ms of last physical touch event (0 = none since boot)");
SYSCTL_QUAD(_nami_input, OID_AUTO, last_phys_key_ms, CTLFLAG_RD | CTLFLAG_LOCKED,
    (uint64_t *)(uintptr_t)&nami_input_last_phys_key_ms,
    "Monotonic uptime ms of last physical button event (0 = none since boot)");
SYSCTL_QUAD(_nami_input, OID_AUTO, phys_count, CTLFLAG_RD | CTLFLAG_LOCKED,
    (uint64_t *)(uintptr_t)&nami_input_phys_count,
    "Total physical touch and button events since boot");

static int
sysctl_nami_input_now_ms SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	uint64_t now_ms = nami_input_now_ms();
	return SYSCTL_OUT(req, &now_ms, sizeof(now_ms));
}
SYSCTL_PROC(_nami_input, OID_AUTO, now_ms, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_input_now_ms, "Q", "Current monotonic uptime ms for nami.input timestamps");

static bool
nami_parse_u64(const char **p, uint64_t *out)
{
	const char *s = *p;
	while (*s == ' ' || *s == '\t') {
		s++;
	}
	const char *start = s;
	uint64_t v = 0;
	while (*s >= '0' && *s <= '9') {
		if (v > (UINT64_MAX - 9ULL) / 10ULL) {
			return false;
		}
		v = v * 10ULL + (uint64_t)(*s - '0');
		s++;
	}
	if (s == start) {
		return false;
	}
	*p = s;
	*out = v;
	return true;
}

static int
sysctl_nami_input_inject SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char buf[96];
	strlcpy(buf, "tap X Y | swipe X1 Y1 X2 Y2 [MS] | key K [MS]", sizeof(buf));
	int changed = 0;
	int err = sysctl_io_string(req, buf, sizeof(buf), 0, &changed);
	if (err != 0 || !changed) {
		return err;
	}
	const char *p = buf;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (strncmp(p, "tap ", 4) == 0) {
		p += 4;
		uint64_t ux = 0, uy = 0;
		if (!nami_parse_u64(&p, &ux) || !nami_parse_u64(&p, &uy) || ux > 4095 || uy > 4095) {
			return EINVAL;
		}
		sweet_hid_touch(10, 1, (int)ux, (int)uy);
		nami_kpi_sleep_ms(80);
		sweet_hid_touch(10, 0, (int)ux, (int)uy);
		return 0;
	}
	if (strncmp(p, "swipe ", 6) == 0) {
		p += 6;
		uint64_t ux1 = 0, uy1 = 0, ux2 = 0, uy2 = 0, ums = 200;
		if (!nami_parse_u64(&p, &ux1) || !nami_parse_u64(&p, &uy1) ||
		    !nami_parse_u64(&p, &ux2) || !nami_parse_u64(&p, &uy2) ||
		    ux1 > 4095 || uy1 > 4095 || ux2 > 4095 || uy2 > 4095) {
			return EINVAL;
		}
		if (!nami_parse_u64(&p, &ums)) {
			ums = 200;
		}
		if (ums > 10000ULL) {
			ums = 10000ULL;
		}
		int steps = ums > 0 ? (int)(ums / 10ULL) : 20;
		if (steps < 2) {
			steps = 2;
		}
		int x1 = (int)ux1, y1 = (int)uy1, x2 = (int)ux2, y2 = (int)uy2;
		for (int i = 0; i <= steps; i++) {
			int x = x1 + (int)((int64_t)(x2 - x1) * i / steps);
			int y = y1 + (int)((int64_t)(y2 - y1) * i / steps);
			sweet_hid_touch(10, 1, x, y);
			nami_kpi_sleep_ms(10);
		}
		sweet_hid_touch(10, 0, x2, y2);
		return 0;
	}
	if (strncmp(p, "key ", 4) == 0) {
		p += 4;
		uint64_t uk = 0, ums = 100;
		if (!nami_parse_u64(&p, &uk) || uk > 3) {
			return EINVAL;
		}
		if (!nami_parse_u64(&p, &ums)) {
			ums = 100;
		}
		if (ums > 5000ULL) {
			ums = 5000ULL;
		}
		sweet_hid_key((int)uk, 1);
		nami_kpi_sleep_ms((uint32_t)ums);
		sweet_hid_key((int)uk, 0);
		return 0;
	}
	return EINVAL;
}
SYSCTL_PROC(_nami_input, OID_AUTO, inject, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_input_inject, "A", "Root-only synthetic HID injection (tap/swipe/key)");

static int
sysctl_nami_display_power_state SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int on = sweet_display_off ? 0 : 1;
	return SYSCTL_OUT(req, &on, sizeof(on));
}
SYSCTL_PROC(_nami_display, OID_AUTO, power_state, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_nami_display_power_state, "I", "Display power state (1=on, 0=off)");

#if !__ARM_RANGE_TLBI__
extern int sweet_pmap_refmod_range;
SYSCTL_INT(_nami_debug, OID_AUTO, pmap_refmod_range, CTLFLAG_RW | CTLFLAG_LOCKED,
    &sweet_pmap_refmod_range, 0, "Batch pmap_clear_refmod_range_options TLB flushes on SM7250");
#endif
#endif /* ARM64_BOARD_CONFIG_NAMI */
