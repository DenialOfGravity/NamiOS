/*
 * NamiOS Wi-Fi driver-to-core transport contract (SYS-22).
 *
 * iOS Wi-Fi userland (wifid, CoreWiFi, Settings, hostapd) talks to en0 / ap1
 * through two vendor-neutral core/ bridges:
 *   - core/redwood_net.c + <sys/redwood_net.h>
 *       802.3 Ethernet data plane (en0 STA, ap1 SoftAP), link-up state, and
 *       SoftAP/powersave driver ops (nami_wlan_ap_register, nami_wlan_register_ps_state).
 *   - core/redwood_sta.c + <sys/redwood_sta.h>
 *       Serialized STA control plane (power, scan, heard BSS list, join, leave,
 *       channels, state) driven by core/redwood_apple80211.c (Apple80211 ioctls
 *       and KEV_IEEE80211_CLASS events).
 *
 * Any Wi-Fi chipset driver (Qualcomm WCN399x/WCN6750/WCN6855, Broadcom,
 * MediaTek, or a userland bridge) plugs into the same iOS stack by:
 *   1. Calling nami_wlan_set_info() with its driver/hardware strings and
 *      supported Apple80211 PHY mask (optional; defaults are vendor-neutral).
 *   2. Calling redwood_net_attach() once the radio is ready for Ethernet frames,
 *      passing RX frames to redwood_net_input() and link transitions to
 *      redwood_net_link_state().
 *   3. Calling redwood_sta_attach() with its struct redwood_sta_ops, calling
 *      redwood_sta_lost() on involuntary disconnect, and reporting periodic
 *      joined RSSI/rate updates via redwood_apple80211_signal().
 *   4. Optionally registering SoftAP + STA power-save callbacks via
 *      nami_wlan_ap_register() / nami_wlan_register_ps_state() and posting
 *      SoftAP events via redwood_apple80211_ap_event().
 *
 * Zero Qualcomm/WCN-specific state lives in core/.
 */
#ifndef _NAMI_WLAN_H_
#define _NAMI_WLAN_H_

#include <stdbool.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_WLAN_STR_MAX        64
#define NAMI_WLAN_PHY_DEFAULT    0x9eu   /* 11a | 11b | 11g | 11n | 11ac */

#define NAMI_WLAN_INFO_ABI_VERSION 1u

struct nami_wlan_info {
	NAMI_ABI_HEADER;
	const char *driver_version;      /* APPLE80211_IOC_DRIVER_VERSION (43); NULL keeps default */
	const char *hardware_version;    /* APPLE80211_IOC_HARDWARE_VERSION (44); NULL keeps default */
	uint32_t    phy_supported;       /* APPLE80211_IOC_PHY_MODE (14) mask; 0 => NAMI_WLAN_PHY_DEFAULT */
};

/* Register vendor-neutral WLAN driver identity & PHY capability mask (called once at driver init). */
int  nami_wlan_set_info(const struct nami_wlan_info *info);

/* Signal/RSSI policy bits (nami.net.wifi_sig) and live RSSI/rate reporting from the active driver. */
int  redwood_apple80211_sig(void);
void redwood_apple80211_signal(int rssi, unsigned tx_rate);

#ifdef __cplusplus
}
#endif

#endif /* _NAMI_WLAN_H_ */
