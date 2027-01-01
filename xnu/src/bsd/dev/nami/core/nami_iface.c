/*
 * nami_iface.c — Boot-time core/ interface registration tracker and
 * read-only `nami.debug.ifaces` diagnostic sysctl (SYS-61 step 5).
 *
 * Uses static storage and a lightweight atomic spinlock so it is safe to call
 * from PE_init_platform(FALSE) (pre-VM) through post-boot IOKit/BSD startup
 * without heap allocation or XNU lock-group initialization ordering issues.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <libkern/libkern.h>

#include "nami_iface.h"
#include "nami_kext.h"
#include "nami_startup.h"
#include "nami_sysctl.h"

#define NAMI_IFACE_MAX_RECS   128u
#define NAMI_IFACE_NAME_MAX   48u
#define NAMI_IFACE_OWNER_MAX  48u
#define NAMI_IFACE_DETAIL_MAX 80u
#define NAMI_IFACE_OUT_MAX    8192u

enum nami_iface_state {
	NAMI_IFACE_EMPTY    = 0u,
	NAMI_IFACE_OK       = 1u,
	NAMI_IFACE_DECLINED = 2u,
	NAMI_IFACE_REJECTED = 3u,
};

struct nami_iface_rec {
	uint32_t state;
	uint32_t count;
	char     iface[NAMI_IFACE_NAME_MAX];
	char     owner[NAMI_IFACE_OWNER_MAX];
	char     detail[NAMI_IFACE_DETAIL_MAX];
};

/*
 * Canonical list of all core/ driver registration interfaces. Interfaces not
 * registered (nor declined/rejected) by any driver appear as `state=none` in
 * `nami.debug.ifaces`.
 */
static const char *const g_known_core_ifaces[] = {
	"nami_amfi_ops",
	"nami_amfi_policy",
	"nami_amp_ops",
	"nami_bb_ops",
	"nami_bio_daemon_ops",
	"nami_bio_irq_ops",
	"nami_blkdev_ops",
	"nami_broadcast_timer_ops",
	"nami_bt_driver_info",
	"nami_camera_isp_ops",
	"nami_camera_ops",
	"nami_charger_ops",
	"nami_clk_ops",
	"nami_cpufreq_ops",
	"nami_display_caps",
	"nami_display_gpu_ops",
	"nami_display_ops",
	"nami_dpu_ops",
	"nami_fdt_soc_resolver",
	"nami_fpc_irq_ops",
	"nami_fpcd_ops",
	"nami_fuelgauge_ops",
	"nami_fw_ops",
	"nami_gpio_ops",
	"nami_gpu_accel_ops",
	"nami_gpu_caps",
	"nami_gpu_pm_ops",
	"nami_gpu_scanout_ops",
	"nami_gpu_surface_mem_ops",
	"nami_gpu_surface_ops",
	"nami_haptic_ops",
	"nami_i2c_ops",
	"nami_iommu_ops",
	"nami_log_sink_ops",
	"nami_m2scaler_ops",
	"nami_mbox_ops",
	"nami_mic_codec_ops",
	"nami_mic_ops",
	"nami_netlog_ops",
	"nami_nfc_ops",
	"nami_panel_ops",
	"nami_pcie_driver",
	"nami_pcie_rc_ops",
	"nami_pd_ops",
	"nami_phy_ops",
	"nami_pmic_ops",
	"nami_pmu_ops",
	"nami_power_supply_ops",
	"nami_profile_desc",
	"nami_qsee_fs_ops",
	"nami_reboot_ops",
	"nami_rpmb_ops",
	"nami_rtc_ops",
	"nami_scm_ops",
	"nami_sensor_ops",
	"nami_spi_ops",
	"nami_surface_mod_ops",
	"nami_surface_ops",
	"nami_syssleep_ops",
	"nami_ta_ops",
	"nami_tee_fs_ops",
	"nami_thermal_ops",
	"nami_torch_ops",
	"nami_uart_ops",
	"nami_video_ops",
	"nami_voice_modem_ops",
	"nami_voice_path_ops",
	"nami_vreg_ops",
	"nami_wake_keys_ops",
	"nami_wdt_ops",
	"nami_wlan_ap_ops",
	"nami_wlan_info",
	"nami_fb_hw_ops",
	"nami_regmap_ops",
	"nami_adc_ops",
};

#define NAMI_KNOWN_IFACE_COUNT (sizeof(g_known_core_ifaces) / sizeof(g_known_core_ifaces[0]))

static uint32_t              g_iface_spin;
static struct nami_iface_rec g_iface_recs[NAMI_IFACE_MAX_RECS];
static uint32_t              g_iface_rec_count;
static uint32_t              g_iface_dropped;

static inline void
iface_lock(void)
{
	while (__atomic_exchange_n(&g_iface_spin, 1u, __ATOMIC_ACQUIRE) != 0u) {
		__builtin_arm_yield();
	}
}

static inline void
iface_unlock(void)
{
	__atomic_store_n(&g_iface_spin, 0u, __ATOMIC_RELEASE);
}

static bool
iface_should_track(const char *iface)
{
	if (iface == NULL || iface[0] == '\0') {
		return false;
	}
	/* Only track core/ interfaces (ignore per-call nami_ta_fs and vendor-internal ops). */
	if (strncmp(iface, "nami_", 5) != 0) {
		return false;
	}
	if (strcmp(iface, "nami_ta_fs") == 0) {
		return false;
	}
	return true;
}

static const char *
iface_resolve_owner(const void *ops_ptr, const void *caller_pc)
{
	if (ops_ptr != NULL) {
		const char *o = nami_kext_owner_of_addr(ops_ptr);
		if (o != NULL && strcmp(o, "kernel") != 0 && strcmp(o, "unknown") != 0) {
			return o;
		}
	}
	if (caller_pc != NULL) {
		const char *c = nami_kext_owner_of_addr(caller_pc);
		if (c != NULL && strcmp(c, "unknown") != 0) {
			return c;
		}
	}
	return ops_ptr != NULL ? nami_kext_owner_of_addr(ops_ptr) : "unknown";
}

static void
copy_sanitized(char *dst, size_t cap, const char *src, const char *fallback)
{
	const char *s = (src != NULL && src[0] != '\0') ? src : fallback;
	size_t n = 0;
	while (s[n] != '\0' && n + 1u < cap) {
		unsigned char c = (unsigned char)s[n];
		dst[n] = (c <= 0x20 || c > 0x7e) ? '_' : (char)c;
		n++;
	}
	dst[n] = '\0';
}

static void
iface_upsert(const char *iface, const char *owner, uint32_t state, const char *detail)
{
	if (!iface_should_track(iface)) {
		return;
	}
	char clean_iface[NAMI_IFACE_NAME_MAX];
	char clean_owner[NAMI_IFACE_OWNER_MAX];
	copy_sanitized(clean_iface, sizeof(clean_iface), iface, "unknown");
	copy_sanitized(clean_owner, sizeof(clean_owner), owner, "unknown");

	iface_lock();
	struct nami_iface_rec *slot = NULL;
	for (uint32_t i = 0; i < g_iface_rec_count; i++) {
		if (strcmp(g_iface_recs[i].iface, clean_iface) == 0 &&
		    strcmp(g_iface_recs[i].owner, clean_owner) == 0) {
			slot = &g_iface_recs[i];
			break;
		}
	}
	if (slot == NULL) {
		if (g_iface_rec_count < NAMI_IFACE_MAX_RECS) {
			slot = &g_iface_recs[g_iface_rec_count++];
			strlcpy(slot->iface, clean_iface, sizeof(slot->iface));
			strlcpy(slot->owner, clean_owner, sizeof(slot->owner));
			slot->count = 0;
		} else {
			g_iface_dropped++;
		}
	}
	if (slot != NULL) {
		/* Preserve an OK registration if a later redundant decline occurs; always surface rejections. */
		if (!(slot->state == NAMI_IFACE_OK && state == NAMI_IFACE_DECLINED)) {
			slot->state = state;
			if (detail != NULL && detail[0] != '\0') {
				copy_sanitized(slot->detail, sizeof(slot->detail), detail, "");
			} else {
				slot->detail[0] = '\0';
			}
		}
		slot->count++;
	}
	iface_unlock();
}

void
nami_iface_record_ok(const char *iface, const void *ops_ptr, const void *caller_pc)
{
	if (!iface_should_track(iface)) {
		return;
	}
	const char *owner = iface_resolve_owner(ops_ptr, caller_pc);
	iface_upsert(iface, owner, NAMI_IFACE_OK, NULL);
	nami_startup_notify_provider(iface);
}

void
nami_iface_record_reject(const char *iface, const void *ops_ptr, const void *caller_pc,
    const char *reason, uint32_t got_ver, uint32_t want_ver, uint32_t got_sz, uint32_t want_sz)
{
	if (!iface_should_track(iface)) {
		return;
	}
	const char *owner = iface_resolve_owner(ops_ptr, caller_pc);
	char detail[NAMI_IFACE_DETAIL_MAX];
	if (reason != NULL && strcmp(reason, "null") == 0) {
		strlcpy(detail, "null", sizeof(detail));
	} else if (reason != NULL && strcmp(reason, "slots-full") == 0) {
		strlcpy(detail, "slots-full", sizeof(detail));
	} else {
		snprintf(detail, sizeof(detail), "%s(ver=%u/%u,sz=%u/%u)",
		    reason ? reason : "invalid",
		    (unsigned)got_ver, (unsigned)want_ver,
		    (unsigned)got_sz, (unsigned)want_sz);
	}
	iface_upsert(iface, owner, NAMI_IFACE_REJECTED, detail);
}

void
nami_iface_decline_at(const char *iface, const char *reason, const void *owner_addr)
{
	if (!iface_should_track(iface)) {
		return;
	}
	const char *owner = iface_resolve_owner(owner_addr, __builtin_return_address(0));
	iface_upsert(iface, owner, NAMI_IFACE_DECLINED,
	    (reason != NULL && reason[0] != '\0') ? reason : "chip-absent");
}

#undef nami_iface_decline
void nami_iface_decline(const char *iface, const char *reason);
void
nami_iface_decline(const char *iface, const char *reason)
{
	nami_iface_decline_at(iface, reason, __builtin_return_address(0));
}

static bool
is_known_iface(const char *iface)
{
	for (size_t i = 0; i < NAMI_KNOWN_IFACE_COUNT; i++) {
		if (strcmp(g_known_core_ifaces[i], iface) == 0) {
			return true;
		}
	}
	return false;
}

static const char *
state_str(uint32_t st)
{
	switch (st) {
	case NAMI_IFACE_OK:
		return "ok";
	case NAMI_IFACE_DECLINED:
		return "declined";
	case NAMI_IFACE_REJECTED:
		return "rejected";
	default:
		return "none";
	}
}

void
nami_iface_log_summary(void)
{
	static struct nami_iface_rec snap[NAMI_IFACE_MAX_RECS];
	uint32_t snap_n = 0;
	uint32_t dropped = 0;

	iface_lock();
	snap_n = g_iface_rec_count;
	if (snap_n > NAMI_IFACE_MAX_RECS) {
		snap_n = NAMI_IFACE_MAX_RECS;
	}
	if (snap_n > 0) {
		memcpy(snap, g_iface_recs, (size_t)snap_n * sizeof(snap[0]));
	}
	dropped = g_iface_dropped;
	iface_unlock();

	uint32_t n_ok = 0, n_declined = 0, n_rejected = 0, n_none = 0;
	for (uint32_t i = 0; i < snap_n; i++) {
		if (snap[i].state == NAMI_IFACE_OK) {
			n_ok++;
		} else if (snap[i].state == NAMI_IFACE_DECLINED) {
			n_declined++;
		} else if (snap[i].state == NAMI_IFACE_REJECTED) {
			n_rejected++;
		}
	}
	for (size_t k = 0; k < NAMI_KNOWN_IFACE_COUNT; k++) {
		bool seen = false;
		for (uint32_t i = 0; i < snap_n; i++) {
			if (strcmp(snap[i].iface, g_known_core_ifaces[k]) == 0) {
				seen = true;
				break;
			}
		}
		if (!seen) {
			n_none++;
		}
	}

	printf("NAMI IFACE: summary ok=%u declined=%u rejected=%u none=%u (known=%zu dropped=%u)\n",
	    (unsigned)n_ok, (unsigned)n_declined, (unsigned)n_rejected, (unsigned)n_none,
	    NAMI_KNOWN_IFACE_COUNT, (unsigned)dropped);
	for (uint32_t i = 0; i < snap_n; i++) {
		if (snap[i].state == NAMI_IFACE_REJECTED || snap[i].state == NAMI_IFACE_DECLINED) {
			printf("NAMI IFACE: %s state=%s kext=%s detail=%s\n",
			    snap[i].iface, state_str(snap[i].state), snap[i].owner,
			    snap[i].detail[0] ? snap[i].detail : "-");
		}
	}
}

static size_t
append_rec_line(char *buf, size_t cap, size_t off, const struct nami_iface_rec *r)
{
	if (off >= cap) {
		return off;
	}
	int n;
	if (r->detail[0] != '\0') {
		n = snprintf(buf + off, cap - off, "iface=%s state=%s kext=%s detail=%s\n",
		    r->iface, state_str(r->state), r->owner, r->detail);
	} else {
		n = snprintf(buf + off, cap - off, "iface=%s state=%s kext=%s\n",
		    r->iface, state_str(r->state), r->owner);
	}
	if (n <= 0) {
		return off;
	}
	size_t added = (size_t)n;
	return (off + added < cap) ? (off + added) : (cap - 1u);
}

static int
sysctl_nami_debug_ifaces SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static char out_buf[NAMI_IFACE_OUT_MAX];
	static struct nami_iface_rec snap[NAMI_IFACE_MAX_RECS];
	uint32_t snap_n = 0;

	iface_lock();
	snap_n = g_iface_rec_count;
	if (snap_n > NAMI_IFACE_MAX_RECS) {
		snap_n = NAMI_IFACE_MAX_RECS;
	}
	if (snap_n > 0) {
		memcpy(snap, g_iface_recs, (size_t)snap_n * sizeof(snap[0]));
	}
	iface_unlock();

	size_t off = 0;
	out_buf[0] = '\0';

	for (size_t k = 0; k < NAMI_KNOWN_IFACE_COUNT && off + 1u < sizeof(out_buf); k++) {
		bool found = false;
		for (uint32_t i = 0; i < snap_n; i++) {
			if (strcmp(snap[i].iface, g_known_core_ifaces[k]) == 0) {
				off = append_rec_line(out_buf, sizeof(out_buf), off, &snap[i]);
				found = true;
			}
		}
		if (!found && off + 1u < sizeof(out_buf)) {
			int n = snprintf(out_buf + off, sizeof(out_buf) - off,
			    "iface=%s state=none\n", g_known_core_ifaces[k]);
			if (n > 0) {
				size_t added = (size_t)n;
				off = (off + added < sizeof(out_buf)) ? (off + added) : (sizeof(out_buf) - 1u);
			}
		}
	}

	/* Also include any dynamically recorded core interface not in g_known_core_ifaces[]. */
	for (uint32_t i = 0; i < snap_n && off + 1u < sizeof(out_buf); i++) {
		if (!is_known_iface(snap[i].iface)) {
			off = append_rec_line(out_buf, sizeof(out_buf), off, &snap[i]);
		}
	}

	return SYSCTL_OUT(req, out_buf, off + 1u);
}

SYSCTL_PROC(_nami_debug, OID_AUTO, ifaces, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sysctl_nami_debug_ifaces, "A",
    "Boot-time core/ driver interface registration state (iface/state/kext/detail)");

#endif /* ARM64_BOARD_CONFIG_NAMI */
