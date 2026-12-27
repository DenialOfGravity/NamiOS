/*
 * Qualcomm PMIC arbiter (v5 & v7) access, gated strictly on FDT discovery.
 *
 * Reads use the observer channel, writes the read/write channel of the
 * peripheral's APID, which the arbiter only accepts when the apps EE owns
 * the peripheral. Register map as in Linux drivers/spmi/spmi-pmic-arb.c
 * and XNU xnu/src/bsd/dev/nami/qcom/sweet_spmi.c (SYS-14).
 */
#include <stdint.h>
#include "log.h"
#include "spmi.h"
#include "util.h"

#define CH_CMD		0x00
#define CH_STATUS	0x08
#define CH_WDATA0	0x10
#define CH_RDATA0	0x18

#define OP_EXT_WRITEL	0
#define OP_EXT_READL	1

#define NO_APID		0xffff

static uintptr_t core_pa, chnls_pa, obs_pa, cnfg_pa;
static uint32_t napids, spmi_ee;
static uint32_t apid_map_off, owner_off;
static uint32_t obs_ee_stride, obs_apid_stride, chnl_apid_stride;

int spmi_init(uintptr_t core, uintptr_t chnls, uintptr_t obs, uintptr_t cnfg, uint32_t ee)
{
	napids = 0;
	core_pa = chnls_pa = obs_pa = cnfg_pa = 0;
	if (!core || !chnls || !obs || !cnfg) {
		log_printf("spmi: absent in FDT, skipped\n");
		return -1;
	}
	uint32_t ver = rd32(core);
	uint32_t cnt = rd32(core + 4) & 0x7ffU;
	uint32_t max_apids = 0;

	if (ver >= 0x50000000U && ver < 0x70000000U) {
		/* PMIC Arbiter v5 (SM7250 / SM8150 / SM8250 / SM8350). */
		max_apids = 512U;
		apid_map_off = 0x900U;
		owner_off = 0x700U;
		obs_ee_stride = 0x10000U;
		obs_apid_stride = 0x80U;
		chnl_apid_stride = 0x10000U;
	} else if (ver >= 0x70000000U) {
		/* PMIC Arbiter v7 (SM8450+ / SM8550+). */
		max_apids = 1024U;
		apid_map_off = 0x2000U;
		owner_off = 0x4000U;
		obs_ee_stride = 0x8000U;
		obs_apid_stride = 0x20U;
		chnl_apid_stride = 0x1000U;
	}

	log_printf("spmi: core %lx arb version %x (%s) ee %u apids %u\n",
		   (uint64_t)core, ver, ver >= 0x70000000U ? "v7" : "v5", ee, cnt);
	if (!max_apids || !cnt || cnt > max_apids || ee >= 16U)
		return -1;

	core_pa = core;
	chnls_pa = chnls;
	obs_pa = obs;
	cnfg_pa = cnfg;
	spmi_ee = ee;
	napids = cnt;
	return 0;
}

/* APID for a PPID, preferring an entry the apps EE owns. */
static uint32_t find_apid(uint32_t ppid, uint32_t *owner)
{
	uint32_t found = NO_APID;
	for (uint32_t i = 0; i < napids; i++) {
		uint32_t map = rd32(core_pa + apid_map_off + 4UL * i);
		if (!map || ((map >> 8) & 0xfffU) != ppid)
			continue;
		uint32_t own = rd32(cnfg_pa + owner_off + 4UL * i) & 7U;
		if (found == NO_APID || own == spmi_ee) {
			found = i;
			*owner = own;
		}
	}
	return found;
}

static int wait_done(uintptr_t ch, uint32_t *status)
{
	uint64_t start = ticks_now();
	uint64_t timeout = ms_to_ticks(100);
	for (;;) {
		uint32_t st = rd32(ch + CH_STATUS);
		if (st & 1) {
			*status = st;
			return st & 0x0e ? -2 : 0;
		}
		if (ticks_now() - start > timeout) {
			*status = st;
			return -3;
		}
	}
}

int spmi_read(uint32_t sid, uint32_t addr, uint8_t *out)
{
	if (!napids)
		return -1;
	uint32_t owner = 7, st = 0;
	uint32_t apid = find_apid(sid << 8 | ((addr >> 8) & 0xffU), &owner);
	if (apid == NO_APID)
		return -1;
	uintptr_t ch = obs_pa + (uintptr_t)obs_ee_stride * spmi_ee + (uintptr_t)obs_apid_stride * apid;
	wr32(ch + CH_CMD, OP_EXT_READL << 27 | (addr & 0xffU) << 4);
	int rc = wait_done(ch, &st);
	if (rc) {
		log_printf("spmi: read %x:%x apid %u status %x\n", sid, addr, apid, st);
		return rc;
	}
	*out = rd32(ch + CH_RDATA0) & 0xffU;
	return 0;
}

int spmi_write(uint32_t sid, uint32_t addr, uint8_t val)
{
	if (!napids)
		return -1;
	uint32_t owner = 7, st = 0;
	uint32_t apid = find_apid(sid << 8 | ((addr >> 8) & 0xffU), &owner);
	if (apid == NO_APID || owner != spmi_ee) {
		log_printf("spmi: write %x:%x refused (apid %x owner %u)\n", sid, addr, apid, owner);
		return -1;
	}
	uintptr_t ch = chnls_pa + (uintptr_t)chnl_apid_stride * apid;
	wr32(ch + CH_WDATA0, val);
	wr32(ch + CH_CMD, OP_EXT_WRITEL << 27 | (addr & 0xffU) << 4);
	int rc = wait_done(ch, &st);
	if (rc)
		log_printf("spmi: write %x:%x apid %u status %x\n", sid, addr, apid, st);
	return rc;
}
