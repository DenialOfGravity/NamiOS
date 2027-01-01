/*
 * nami_fb_sysctl.c — Qualcomm MDSS/DPU-specific display sysctls (QcomDisplayMDSS.kext).
 *
 * Generic AppleCLCD / IOMobileFramebuffer / NamiSurface / pacing / backlight /
 * color-management sysctls live in base-kernel `iokit/Kernel/arm/nami/NamiFramebuffer.cpp`
 * (SYS-79c); this file holds only the Qualcomm MDSS hardware-specific switches
 * backed by `qcom/nami_mdss_fb.c` within QcomDisplayMDSS.kext.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include "nami_sysctl.h"
#include "nami_kpi.h"

/*
 * DSP-08: nami.display.vsync_irq 0|1|2 (default 1 since step 6, set at AppleCLCD start;
 * boot-arg sweetvirq=0|2; 0 = timer ticks): MDSS interrupt (INTID 115) on INTF1 tear check rd_ptr.
 */
extern int sweet_fb_vsync_irq(int mode);
extern uint32_t sweet_vsync_irq;
static int
sysctl_sweet_vsync_irq SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int value = 0, changed = 0;
	int error = nami_kpi_sysctl_io_number(req, (int)sweet_vsync_irq, sizeof(value), &value, &changed);
	if (error || !changed) {
		return error;
	}
	return sweet_fb_vsync_irq(value);
}
SYSCTL_PROC(_nami_display, OID_AUTO, vsync_irq, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_vsync_irq, "I", "SWEET FB: MDSS vsync interrupt (DSP-08): 0 off, 1 IRQ tick, 2 count only");

extern uint32_t sweet_vsync_irq_lead;
SYSCTL_UINT(_nami_display, OID_AUTO, vsync_irq_lead, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_vsync_irq_lead, 0,
    "SWEET FB: vsync IRQ tick this many us before TE (DSP-08, default 500; applied at the next 5 s line)");

extern uint32_t sweet_scan_latch_irq;
SYSCTL_UINT(_nami_display, OID_AUTO, scan_latch_irq, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_scan_latch_irq, 0,
    "SWEET FB: RD_PTR_IRQ+750us phased latch sleep + flipVirqN [T_fc,TE] latch fix (GPU-25, default 1; 0=250us poll)");

extern uint32_t sweet_mdp_layers;
SYSCTL_UINT(_nami_display, OID_AUTO, mdp_layers, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_mdp_layers, 0,
    "SWEET FB DSP-01/02/05: bit 0=2L, bit 1=1L, bit 2=trace, bit 3=DMA0-2 1:1 (VIG1 free), bit 4=3L (DMA2), bit 5=VIG0 NV12/scaled");

/*
 * 1111/1120: MDSS UBWC decoder register overrides (read at each switch of pipes to compressed).
 */
int sweet_ubwc_sspp = 0;
int sweet_ubwc_mdss = 0;
SYSCTL_INT(_nami_display, OID_AUTO, ubwc_sspp, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_sspp, 0,
    "SWEET MDP: VIG UBWC_STATIC value for compressed scanout (1111, 0 = by decoder version)");
SYSCTL_INT(_nami_display, OID_AUTO, ubwc_mdss, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_mdss, 0,
    "SWEET MDP: MDSS UBWC_STATIC (1111, 0 = auto if zero, 1 = never write, else the value)");

int sweet_ubwc_errclr = 0;
int sweet_ubwc_mdss2 = 0;
SYSCTL_INT(_nami_display, OID_AUTO, ubwc_errclr, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_errclr, 0,
    "SWEET MDP: UBWC error clear 0 BIT31 (upstream) 1 BIT31 then 0 2 write-1-to-clear (1120)");
SYSCTL_INT(_nami_display, OID_AUTO, ubwc_mdss2, CTLFLAG_RW | CTLFLAG_LOCKED, &sweet_ubwc_mdss2, 0,
    "SWEET MDP: 0x1XY = MDSS UBWC_CTRL_2 Y, PREDICTION_MODE X at the next UBWC switch (1120, 0 never)");

#endif /* ARM64_BOARD_CONFIG_NAMI */
