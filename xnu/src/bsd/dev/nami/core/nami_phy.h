/*
 * nami_phy.h — Vendor-neutral PHY broker in core/ (SYS-70).
 *
 * Covers USB, UFS, PCIe, MIPI-DSI, MIPI-CSI, and DisplayPort PHYs across
 * SoC vendors (Qualcomm QMP/QUSB2, Samsung Exynos/Tensor USBDRD/UFS/PCIe/MIPI,
 * MediaTek T-PHY).
 *
 * Pure C99/C11/C++20 header with zero XNU-private dependencies.
 */
#ifndef _NAMI_PHY_H_
#define _NAMI_PHY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "nami_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NAMI_PHY_OPS_ABI_VERSION 1u

/* Generic PHY operating modes for nami_phy_set_mode(). */
#define NAMI_PHY_MODE_INVALID   0u
#define NAMI_PHY_MODE_USB_HOST  1u
#define NAMI_PHY_MODE_USB_DEV   2u
#define NAMI_PHY_MODE_UFS       3u
#define NAMI_PHY_MODE_PCIE      4u
#define NAMI_PHY_MODE_MIPI_DSI  5u
#define NAMI_PHY_MODE_MIPI_CSI  6u
#define NAMI_PHY_MODE_DP        7u

typedef struct nami_phy nami_phy_t;

struct nami_phy_ops {
	NAMI_ABI_HEADER;
	const char *name;
	void *(*get)(void *ctx, uint32_t phy_id, const char *phy_name);
	void  (*put)(void *ctx, void *phy_priv);                             /* optional */
	int   (*init)(void *ctx, void *phy_priv);                            /* optional */
	int   (*exit)(void *ctx, void *phy_priv);                            /* optional */
	int   (*power_on)(void *ctx, void *phy_priv);
	int   (*power_off)(void *ctx, void *phy_priv);                       /* optional */
	int   (*set_mode)(void *ctx, void *phy_priv, uint32_t mode, uint32_t submode); /* optional */
	int   (*calibrate)(void *ctx, void *phy_priv);                       /* optional */
	int   (*reset)(void *ctx, void *phy_priv);                           /* optional */
};

int         nami_phy_register(const struct nami_phy_ops *ops);
int         nami_phy_register_provider(const struct nami_phy_ops *ops, void *ctx,
                uint32_t fdt_phandle);
int         nami_phy_register_controller(const struct nami_phy_ops *ops, void *ctx,
                uint64_t ctrl_pa, uint32_t fdt_phandle);
nami_phy_t *nami_phy_get(uint32_t ctrl_phandle, uint32_t phy_id);
nami_phy_t *nami_phy_get_by_pa(uint64_t ctrl_pa, uint32_t phy_id);
nami_phy_t *nami_phy_get_by_name(const char *phy_name);
void        nami_phy_put(nami_phy_t *phy);
int         nami_phy_init(nami_phy_t *phy);
int         nami_phy_exit(nami_phy_t *phy);
int         nami_phy_power_on(nami_phy_t *phy);
int         nami_phy_power_off(nami_phy_t *phy);
int         nami_phy_set_mode(nami_phy_t *phy, uint32_t mode, uint32_t submode);
int         nami_phy_calibrate(nami_phy_t *phy);
int         nami_phy_reset(nami_phy_t *phy);

#ifndef KERNEL
void nami_phy_reset_for_test(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* !_NAMI_PHY_H_ */
