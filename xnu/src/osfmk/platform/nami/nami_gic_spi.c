/*
 * nami_gic_spi.c — NamiOS GICv3 SPI dispatch table, routing, CPU resume, and
 * Group 1 pe_init_fiq() setup extracted out of pexpert/arm/pe_fiq.c (SYS-42).
 *
 * Preserves all NAMI_KPI_ABI_VERSION=1 symbol names (sweet_spi_*, sweet_gic_*,
 * sweet_vtimer_intid) used by core, sleep, and drop-in kexts.
 */
#include <stdint.h>
#include <stdbool.h>
#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_NAMI) && HAS_GIC_V3

#include <libkern/section_keywords.h>
#include <arm64/proc_reg.h>
#include <arm64/nami_gic_spi.h>
#include <kern/debug.h>
#include <machine/atomic.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>

/* Overwritten from /arm-io/gic virtual-timer-intid in pe_init_fiq(); 27 is the ARMv8 default. */
SECURITY_READ_ONLY_LATE(uint32_t) sweet_vtimer_intid = 27;

#define GICD_ISENABLER(n)       (0x0100 + 4 * (n))
#define GICD_ICENABLER(n)       (0x0180 + 4 * (n))
#define GICD_IPRIORITYR(n)      (0x0400 + (n))
#define GICD_ICFGR(n)           (0x0C00 + 4 * (n))
#define GICD_IROUTER(n)         (0x6000 + 8 * (n))
#define NAMI_SPI_MAX            1020

static inline uint32_t
nami_gic_read32(vm_offset_t addr)
{
	return *((volatile uint32_t *)addr);
}

static inline void
nami_gic_write32(vm_offset_t addr, uint32_t value)
{
	*((volatile uint32_t *)addr) = value;
}

static struct { void (*fn)(void *arg); void *arg; } nami_spi[NAMI_SPI_MAX];
static uint32_t _Atomic nami_spi_lock;

static bool
nami_spi_lock_irqsave(void)
{
	bool ie = ml_set_interrupts_enabled(FALSE);
	while (!os_atomic_cmpxchg(&nami_spi_lock, 0u, 1u, acquire)) {
		__builtin_arm_yield();
	}
	return ie;
}

static void
nami_spi_unlock_irqrestore(bool ie)
{
	os_atomic_store(&nami_spi_lock, 0u, release);
	ml_set_interrupts_enabled(ie);
}

static void
nami_gicd_rwp(vm_offset_t gicd_base)
{
	for (uint32_t i = 0; i < 1000000u; i++) {
		if (!(nami_gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP)) {
			return;
		}
		__builtin_arm_yield();
	}
	static uint32_t _Atomic rwp_logged;
	if (!os_atomic_cmpxchg(&rwp_logged, 0u, 1u, relaxed)) {
		kprintf("SWEET GIC: GICD_CTLR_RWP timeout\n");
	}
}

void
nami_gic_init_vtimer(DTEntry entry)
{
	void const *timer_prop;
	unsigned int timer_size;
	if (SecureDTGetProperty(entry, "virtual-timer-intid", &timer_prop, &timer_size) == kSuccess) {
		if (timer_size != sizeof(uint32_t)) {
			panic("%s: invalid virtual-timer-intid size %u", __func__, timer_size);
		}
		uint32_t intid = *(const uint32_t *)timer_prop;
		if (intid < 16 || intid >= 32) {
			panic("%s: virtual timer INTID %u is not a PPI", __func__, intid);
		}
		sweet_vtimer_intid = intid;
	}
	kprintf("SWEET GIC: virtual timer INTID %u\n", sweet_vtimer_intid);
}

void
nami_gic_pe_init_tail(vm_offset_t gicd_base, vm_offset_t gicr_pe_base)
{
	nami_gic_write32(gicr_pe_base + GICR_IGROUPR0, 0xFFFFFFFF);
	for (unsigned int i = 0; i < 32; i += 4) {
		nami_gic_write32(gicr_pe_base + GICR_IPRIORITYR0 + i, 0xA0A0A0A0);
	}
	nami_gic_write32(gicr_pe_base + GICR_ISENABLER0,
	    (1U << sweet_vtimer_intid) | (1U << SWEET_IPI_SGI));

	uint64_t icc_sre = __builtin_arm_rsr64("ICC_SRE_EL1");
	icc_sre |= ICC_SRE_SRE;
	__builtin_arm_wsr64("ICC_SRE_EL1", icc_sre);
	__builtin_arm_isb(ISB_SY);

	__builtin_arm_wsr64("ICC_BPR1_EL1", 0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xFF);

	uint64_t icc_ctlr = __builtin_arm_rsr64("ICC_CTLR_EL1");
	icc_ctlr &= ~ICC_CTLR_EOIMODE;
	__builtin_arm_wsr64("ICC_CTLR_EL1", icc_ctlr);

	uint32_t gicd_ctlr = nami_gic_read32(gicd_base + GICD_CTLR);
	gicd_ctlr |= GICD_CTLR_ARE_NS | GICD_CTLR_ENABLEGRP1A | GICD_CTLR_ENABLEGRP1;
	nami_gic_write32(gicd_base + GICD_CTLR, gicd_ctlr);
	while (nami_gic_read32(gicd_base + GICD_CTLR) & GICD_CTLR_RWP) {
		;
	}
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);
	__builtin_arm_isb(ISB_SY);
}

bool
sweet_spi_attach(uint32_t intid, bool edge, void (*fn)(void *arg), void *arg)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (intid < 32 || intid >= NAMI_SPI_MAX || fn == NULL || gicd_base == 0) {
		return false;
	}
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1") & 0xFF00FFFFFFULL;
	bool ie = nami_spi_lock_irqsave();
	nami_gic_write32(gicd_base + GICD_ICENABLER(intid / 32), 1u << (intid % 32));
	nami_gicd_rwp(gicd_base);
	nami_spi[intid].arg = arg;
	nami_spi[intid].fn = fn;
	__builtin_arm_dmb(DMB_ISH);
	uint32_t cfg = nami_gic_read32(gicd_base + GICD_ICFGR(intid / 16));
	uint32_t bit = 2u << (2 * (intid % 16));
	nami_gic_write32(gicd_base + GICD_ICFGR(intid / 16), edge ? (cfg | bit) : (cfg & ~bit));
	*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid)) = 0xA0;
	*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = mpidr;
	nami_gic_write32(gicd_base + GICD_ISENABLER(intid / 32), 1u << (intid % 32));
	nami_gicd_rwp(gicd_base);
	nami_spi_unlock_irqrestore(ie);
	kprintf("SWEET GIC: SPI intid %u (%s) attached, routed to MPIDR 0x%llx\n",
	    intid, edge ? "edge" : "level", mpidr);
	return true;
}

bool
sweet_spi_route_any(uint32_t intid)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (intid < 32 || intid >= NAMI_SPI_MAX || gicd_base == 0 ||
	    (nami_gic_read32(gicd_base + 0x0004) & (1u << 25))) {
		return false;
	}
	*(volatile uint64_t *)(gicd_base + GICD_IROUTER(intid)) = 1ULL << 31;
	nami_gicd_rwp(gicd_base);
	return true;
}

void
sweet_spi_mask(uint32_t intid, bool masked)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (intid >= 32 && intid < NAMI_SPI_MAX && gicd_base != 0) {
		nami_gic_write32(gicd_base + (masked ? GICD_ICENABLER(intid / 32) : GICD_ISENABLER(intid / 32)),
		    1u << (intid % 32));
	}
}

void
sweet_gic_cpu_resume(void)
{
	vm_offset_t gicr_pe_base = sweet_gic_pe_base();
	if (gicr_pe_base != 0) {
		uint32_t waker = nami_gic_read32(gicr_pe_base + GICR_WAKER);
		if ((waker & GICR_WAKER_CHILDRENASLEEP) != 0 ||
		    (nami_gic_read32(gicr_pe_base + GICR_ISENABLER0) & (1u << SWEET_IPI_SGI)) == 0) {
			if (waker & GICR_WAKER_CHILDRENASLEEP) {
				waker &= ~GICR_WAKER_PROCESSORSLEEP;
				nami_gic_write32(gicr_pe_base + GICR_WAKER, waker);
				while (nami_gic_read32(gicr_pe_base + GICR_WAKER) & GICR_WAKER_CHILDRENASLEEP) {}
			}
			nami_gic_write32(gicr_pe_base + GICR_IGROUPR0, 0xFFFFFFFF);
			for (unsigned int i = 0; i < 32; i += 4) {
				nami_gic_write32(gicr_pe_base + GICR_IPRIORITYR0 + i, 0xA0A0A0A0);
			}
			nami_gic_write32(gicr_pe_base + GICR_ISENABLER0,
			    (1U << sweet_vtimer_intid) | (1U << SWEET_IPI_SGI));
			__builtin_arm_dsb(DSB_SY);
		}
	}
	__builtin_arm_wsr64("ICC_SRE_EL1", __builtin_arm_rsr64("ICC_SRE_EL1") | ICC_SRE_SRE);
	__builtin_arm_isb(ISB_SY);
	__builtin_arm_wsr64("ICC_BPR1_EL1", 0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xFF);
	__builtin_arm_wsr64("ICC_CTLR_EL1", __builtin_arm_rsr64("ICC_CTLR_EL1") & ~ICC_CTLR_EOIMODE);
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);
	__builtin_arm_isb(ISB_SY);
}

bool
sweet_spi_dispatch(uint32_t intid)
{
	if (intid >= NAMI_SPI_MAX || nami_spi[intid].fn == NULL) {
		return false;
	}
	nami_spi[intid].fn(nami_spi[intid].arg);
	return true;
}

void
sweet_gicd_rwp_wait(void)
{
	vm_offset_t gicd_base = sweet_gic_gicd_base();
	if (gicd_base != 0) {
		nami_gicd_rwp(gicd_base);
	}
}

#endif /* ARM64_BOARD_CONFIG_NAMI && HAS_GIC_V3 */
