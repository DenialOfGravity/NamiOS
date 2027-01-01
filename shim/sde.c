/*
 * Display (Qualcomm MDSS/SDE) probing, gated on FDT discovery and DPU 5.x/6.x
 * hardware version (SM8150 DPU 5.0, SM7150 DPU 5.2, SM7250 DPU 6.1).
 *
 * When ABL leaves a command-mode panel running via MDSS/SDE, INTF's
 * autorefresh makes the hardware start one frame per TE pulse, turning
 * the panel into a scanned-out framebuffer. If the live FDT has no
 * Qualcomm MDSS/SDE node (mdp_base == 0), or MDSS_HW_VERSION is outside
 * DPU 5.x/6.x, every function here is a clean no-op and the shim falls
 * back to simple-framebuffer without touching CTL/INTF registers.
 */
#include <stdint.h>
#include "log.h"
#include "sde.h"
#include "util.h"

#define CTL(b, n)	((b) + 0x2000UL + 0x200UL * (n))
#define SSPP_VIG(b, n)	((b) + 0x5000UL + 0x2000UL * (n))
#define SSPP_DMA(b, n)	((b) + 0x25000UL + 0x2000UL * (n))
#define LM(b, n)	((b) + 0x45000UL + 0x1000UL * (n))
#define PP(b, n)	((b) + 0x71000UL + 0x800UL * (n))
#define DSC(b, n)	((b) + 0x81000UL + 0x400UL * (n))
#define INTF(b, n)	((b) + 0x6b000UL + 0x800UL * (n))

#define CTL_LAYER(lm)	(0x04 * (lm))
#define CTL_TOP		0x014
#define CTL_FLUSH	0x018
#define CTL_START	0x01c
#define CTL_DSC_ACTIVE	0x0e8
#define CTL_INTF_ACTIVE	0x0f4

#define SSPP_SRC_SIZE	0x00
#define SSPP_SRC_IMG	0x04
#define SSPP_SRC0_ADDR	0x14
#define SSPP_YSTRIDE0	0x24
#define SSPP_FORMAT	0x30
#define SSPP_UNPACK	0x34
#define SSPP_OP_MODE	0x38

#define INTF_TEAR_EN		0x284
#define INTF_TEAR_INT_COUNT	0x298
#define INTF_TEAR_LINE_COUNT	0x2b0
#define INTF_TEAR_AUTOREFRESH	0x2b4

struct sde_state sde;

static void dump_block(const char *name, uintptr_t base, uint32_t len)
{
	log_printf("sde %s @%lx:", name, (uint64_t)base);
	int printed = 0;
	for (uint32_t off = 0; off < len; off += 4) {
		uint32_t v = rd32(base + off);
		if (!v)
			continue;
		log_printf(" %x=%x", off, v);
		if (++printed % 8 == 0)
			log_printf("\n  ");
	}
	log_printf("\n");
}

/* Scan SSPP pipes and derive active framebuffer PA, stride, width, and height. */
static void probe_pipes(uintptr_t mdp)
{
	uint32_t first_w = 0, first_h = 0, img_w = 0, img_h = 0, sum_w = 0;

	for (int i = 0; i < 8; i++) {
		uintptr_t b = i < 4 ? SSPP_VIG(mdp, i) : SSPP_DMA(mdp, i - 4);
		uint32_t size = rd32(b + SSPP_SRC_SIZE);
		if (!size)
			continue;
		uint32_t w = size & 0xffffU;
		uint32_t h = size >> 16;
		uint32_t img = rd32(b + SSPP_SRC_IMG);
		uint64_t addr = (uint64_t)rd32(b + SSPP_SRC0_ADDR);
		uint32_t stride = rd32(b + SSPP_YSTRIDE0) & 0xffffU;
		log_printf("sspp %s%d: size %ux%u img %ux%u addr %lx stride %u fmt %x unpack %x op %x\n",
			   i < 4 ? "vig" : "dma", i & 3, w, h, img & 0xffffU, img >> 16,
			   addr, stride, rd32(b + SSPP_FORMAT), rd32(b + SSPP_UNPACK),
			   rd32(b + SSPP_OP_MODE));
		if (!sde.pipe && addr && stride) {
			uint64_t fb_bytes = (uint64_t)stride * (uint64_t)h;
			if (!fb_bytes || addr + fb_bytes < addr || addr + fb_bytes > 0x100000000ULL) {
				log_printf("sde: sspp addr %lx+%lx exceeds 32-bit SSPP_SRC0_ADDR range, skipped\n",
					   addr, fb_bytes);
				continue;
			}
			sde.pipe = b;
			sde.pipe_index = i;
			sde.fb_pa = (uintptr_t)addr;
			sde.fb_stride = stride;
			first_w = w;
			first_h = h;
			img_w = img & 0xffffU;
			img_h = img >> 16;
			sum_w = w;
		} else if (sde.pipe && h == first_h && stride == sde.fb_stride &&
			   addr >= (uint64_t)sde.fb_pa &&
			   addr < (uint64_t)sde.fb_pa + (uint64_t)sde.fb_stride) {
			/* Source-split companion pipe scanning the same framebuffer row. */
			sum_w += w;
		}
	}

	if (sde.pipe) {
		uint32_t w = first_w;
		uint32_t h = first_h;
		if (img_w >= first_w && img_h == first_h && img_w * 4U <= sde.fb_stride) {
			w = img_w;
		} else if (sum_w > first_w && sum_w * 4U <= sde.fb_stride) {
			w = sum_w;
		}
		sde.fb_w = w;
		sde.fb_h = h;
	}
}

int sde_fb_within_32bit_splash(uint64_t fb_pa, uint32_t stride, uint32_t h,
			       uint64_t splash_base, uint64_t splash_size)
{
	if (!fb_pa || !stride || !h)
		return 0;
	uint64_t fb_bytes = (uint64_t)stride * (uint64_t)h;
	if (fb_pa > 0x100000000ULL || fb_bytes > 0x100000000ULL - fb_pa)
		return 0;
	if (splash_size != 0) {
		if (splash_base >= 0x100000000ULL || splash_size > 0x100000000ULL - splash_base)
			return 0;
		if (fb_pa < splash_base || fb_pa - splash_base > splash_size ||
		    fb_bytes > splash_size - (fb_pa - splash_base))
			return 0;
	}
	return 1;
}

int sde_hw_supported(uint32_t hw)
{
	uint32_t major = hw >> 28;
	return major == 5 || major == 6;
}

int sde_probe(uintptr_t mdp_base)
{
	vzero(&sde, sizeof(sde));
	if (!mdp_base) {
		log_printf("sde: absent in FDT, skipped\n");
		return -1;
	}
	uint32_t hw = rd32(mdp_base);
	if (!sde_hw_supported(hw)) {
		log_printf("sde: unsupported hw %x at %lx (need DPU 5.x/6.x), skipped\n",
			   hw, (uint64_t)mdp_base);
		return -1;
	}
	sde.mdp_base = mdp_base;
	sde.intf_index = -1;

	log_printf("sde: base %lx hw %x\n", (uint64_t)mdp_base, hw);
	for (int i = 0; i < 6; i++) {
		uintptr_t c = CTL(mdp_base, i);
		uint32_t top = rd32(c + CTL_TOP), intf = rd32(c + CTL_INTF_ACTIVE);
		log_printf("ctl%d: layer0 %x layer1 %x top %x flush %x dsc %x intf %x\n", i,
			   rd32(c + CTL_LAYER(0)), rd32(c + CTL_LAYER(1)), top,
			   rd32(c + CTL_FLUSH), rd32(c + CTL_DSC_ACTIVE), intf);
		if (!sde.ctl && (intf & 0xfu)) {
			sde.ctl = c;
			for (int k = 0; k < 4; k++) {
				if (intf & (1u << k)) {
					sde.intf_index = k;
					break;
				}
			}
		}
	}
	probe_pipes(mdp_base);
	dump_block("ctl0", CTL(mdp_base, 0), 0x1e0);
	dump_block("lm0", LM(mdp_base, 0), 0x320);
	dump_block("lm1", LM(mdp_base, 1), 0x320);
	dump_block("pp0", PP(mdp_base, 0), 0xd4);
	dump_block("pp1", PP(mdp_base, 1), 0xd4);
	dump_block("dsc0", DSC(mdp_base, 0), 0x140);
	if (sde.intf_index >= 0) {
		sde.intf = INTF(mdp_base, sde.intf_index);
		dump_block("intf", sde.intf, 0x2b8);
		sde.tear_en = rd32(sde.intf + INTF_TEAR_EN);
	}
	if (sde.pipe)
		dump_block("pipe", sde.pipe, 0x1f0);
	log_printf("sde: ctl %lx pipe %lx intf%d tear %x autorefresh %x fb %lx %ux%u stride %u\n",
		   (uint64_t)sde.ctl, (uint64_t)sde.pipe, sde.intf_index, sde.tear_en,
		   sde.intf ? rd32(sde.intf + INTF_TEAR_AUTOREFRESH) : 0,
		   (uint64_t)sde.fb_pa, sde.fb_w, sde.fb_h, sde.fb_stride);
	return sde.pipe ? 0 : -1;
}

/* Sample the tear-check counters: a moving line count means frames are being sent. */
void sde_sample(const char *what, int n, unsigned ms)
{
	if (!sde.intf)
		return;
	log_printf("sde %s:", what);
	for (int i = 0; i < n; i++) {
		log_printf(" %x/%x", rd32(sde.intf + INTF_TEAR_INT_COUNT),
			   rd32(sde.intf + INTF_TEAR_LINE_COUNT));
		delay_ms(ms);
	}
	log_printf("\n");
}

void sde_kick(void)
{
	if (sde.ctl)
		wr32(sde.ctl + CTL_START, 1);
}

/*
 * No CTL_START here: a kick while autorefresh runs wedges the pipe, and the
 * panel keeps its last frame with noise on top (disptest phase D, 2026-10-20).
 * Autorefresh starts frames by itself; a kick is only for manual mode.
 */
void sde_autorefresh(int frames)
{
	if (!sde.intf || !sde.tear_en)
		return;
	wr32(sde.intf + INTF_TEAR_AUTOREFRESH, frames ? (1u << 31) | (uint32_t)frames : 0);
	log_printf("sde: autorefresh -> %x\n", rd32(sde.intf + INTF_TEAR_AUTOREFRESH));
}
